/*
 * InspIRCd -- Internet Relay Chat Daemon
 *
 * This file is part of InspIRCd.  InspIRCd is free software: you can
 * redistribute it and/or modify it under the terms of the GNU General Public
 * License as published by the Free Software Foundation, version 2.
 */

#include "inspircd.h"
#include "clientprotocolmsg.h"
#include "extension.h"
#include "modules/account.h"
#include "modules/cap.h"
#include "modules/chanhistory.h"
#include "timeutils.h"

#include <limits>

namespace
{
	/** An I/O handler for a user who has no live connection but is still present. */
	class DetachedUserIO final
		: public LocalUserIO
	{
	public:
		void Close() override { }
		size_t GetRecvQSize() const override { return 0; }
		size_t GetSendQSize() const override { return 0; }
		bool Ping() override { return true; }
		void Process() override { }
		size_t Write(ClientProtocol::Message& /*msg*/) override { return 0; }
	};

	/** State attached to a user by the bouncer module. */
	struct BouncerState final
	{
		/** Whether the user has opted in to always-on behaviour. */
		bool enabled = false;

		/** Whether the user is currently detached from their connection. */
		bool detached = false;

		/** Whether the next quit should not be intercepted. */
		bool force_quit = false;

		/** The time at which the user was detached. */
		time_t detached_at = 0;

		/** The account the user was logged in to when they were detached. */
		std::string account;
	};
}

class ModuleBouncer final
	: public Module
	, public Account::EventListener
{
private:
	SimpleExtItem<BouncerState> stateext;
	BoolExtItem alwaysonext;
	Account::API accountapi;
	dynamic_reference<Cap::Manager> capmanager;
	ChanHistory::API historyapi;
	std::set<LocalUser*> detached;
	unsigned long timeout;
	unsigned long maxdetached;
	unsigned long historylines;
	bool requireaccount;
	std::string quitmessage;

	BouncerState* GetState(User* user)
	{
		return stateext.Get(user);
	}

	BouncerState* GetOrCreateState(User* user)
	{
		BouncerState* state = stateext.Get(user);
		if (!state)
		{
			state = new BouncerState;
			stateext.Set(user, state);
		}
		return state;
	}

	bool IsDetached(LocalUser* user) const
	{
		BouncerState* state = stateext.Get(user);
		return state && state->detached;
	}

	unsigned long GetTimeout(LocalUser* user) const
	{
		if (!user->GetClass())
			return timeout;
		return user->GetClass()->config->getDuration("bouncertimeout", timeout);
	}

	unsigned long GetMaxDetached(LocalUser* user) const
	{
		if (!user->GetClass())
			return maxdetached;
		return user->GetClass()->config->getNum<unsigned long>("bouncermaxdetached", maxdetached);
	}

	size_t CountDetachedInClass(const std::string& classname) const
	{
		size_t count = 0;
		for (auto* user : detached)
		{
			if (user->GetClass() && user->GetClass()->name == classname)
				count++;
		}
		return count;
	}

	void MarkAttached(LocalUser* user)
	{
		BouncerState* state = stateext.Get(user);
		if (state)
			state->detached = false;
		detached.erase(user);
	}

	void ForceQuit(LocalUser* user, const std::string& message)
	{
		BouncerState* state = GetOrCreateState(user);
		state->force_quit = true;
		MarkAttached(user);
		ServerInstance->Users.QuitUser(user, message);
	}

	bool CanDetach(LocalUser* user, const std::string& message) const
	{
		if (user->quitting_sendq)
			return false;

		BouncerState* state = stateext.Get(user);
		if (state && (state->detached || state->force_quit))
			return false;

		if ((!state || !state->enabled) && !alwaysonext.Get(user))
			return false;

		if (requireaccount && (!accountapi || !accountapi->GetAccountName(user)))
			return false;

		if (detached.size() >= maxdetached)
			return false;
		if (CountDetachedInClass(user->GetClass()->name) >= GetMaxDetached(user))
			return false;

		// Never keep users around when the server is going away or they are
		// being forcibly removed by an operator or an X-line.
		if (message.find("Server shutting down") != std::string::npos)
			return false;
		if (message.compare(0, 6, "Killed") == 0)
			return false;
		if (message.find("-Lined") != std::string::npos)
			return false;

		return true;
	}

	void Detach(LocalUser* user)
	{
		BouncerState* state = GetOrCreateState(user);
		state->detached = true;
		state->detached_at = ServerInstance->Time();
		if (accountapi)
		{
			const std::string* account = accountapi->GetAccountName(user);
			if (account)
				state->account = *account;
		}

		LocalUserIO* oldio = user->io;
		auto* newio = new DetachedUserIO;
		newio->user = user;
		user->io = newio;

		oldio->user = nullptr;
		oldio->Close();
		ServerInstance->GlobalCulls.AddItem(oldio);

		// Stop the ping timeout from removing the detached user.
		user->nextping = std::numeric_limits<time_t>::max();
		user->lastping = 1;

		detached.insert(user);
	}

	LocalUser* FindDetachedByAccount(const std::string& account) const
	{
		for (auto* user : detached)
		{
			BouncerState* state = stateext.Get(user);
			if (state && state->detached && state->account == account)
				return user;
		}
		return nullptr;
	}

	bool Reattach(LocalUser* newuser, LocalUser* olduser)
	{
		if (!newuser || !olduser || newuser == olduser)
			return false;
		if (!newuser->IsFullyConnected() || olduser->quitting)
			return false;
		if (!newuser->chans.empty() || !IsDetached(olduser))
			return false;

		LocalUserIO* newio = newuser->io;
		LocalUserIO* oldio = olduser->io;

		olduser->io = newio;
		newio->user = olduser;

		newuser->io = oldio;
		oldio->user = newuser;

		olduser->serializer = newuser->serializer;
		if (capmanager)
			capmanager->SetCapMask(olduser, capmanager->GetCapMask(newuser));
		olduser->server_sa = newuser->server_sa;
		olduser->nextping = Time::In(olduser->GetClass()->pingtime);
		olduser->lastping = 1;
		olduser->idle_lastmsg = ServerInstance->Time();
		olduser->CommandFloodPenalty = 0;

		BouncerState* state = stateext.Get(olduser);
		const time_t since = state ? state->detached_at : 0;

		MarkAttached(olduser);

		if (!insp::casemapped_equals(newuser->nick, olduser->nick))
		{
			ClientProtocol::Messages::Nick nickmsg(newuser, olduser->nick);
			ClientProtocol::Event nickevent(ServerInstance->GetRFCEvents().nick, nickmsg);
			olduser->Send(nickevent);
		}

		olduser->WriteNotice("Bouncer: reattached to your existing session.");

		// The new user has no channels so this will not send a visible QUIT.
		ServerInstance->Users.QuitUser(newuser, "Bouncer reattach");

		if (historyapi)
		{
			for (auto* memb : olduser->chans)
				historyapi->Replay(olduser, memb->chan, since, historylines);
		}
		return true;
	}

public:
	ModuleBouncer()
		: Module(VENDOR, "Keeps users with an account online when their connection is lost.")
		, Account::EventListener(weak_from_this())
		, stateext(weak_from_this(), "bouncer-state", ExtensionType::USER)
		, alwaysonext(weak_from_this(), "bouncer-always-on", ExtensionType::USER, true)
		, accountapi(weak_from_this())
		, capmanager(weak_from_this(), "capmanager")
		, historyapi(weak_from_this())
		, timeout(30 * 60)
		, maxdetached(100)
		, historylines(0)
		, requireaccount(true)
		, quitmessage("Bouncer session expired")
		, cmd(weak_from_this(), *this)
	{
	}

	void ReadConfig(ConfigStatus& /*status*/) override
	{
		const auto& tag = ServerInstance->Config->ConfValue("bouncer");
		timeout = tag->getDuration("timeout", 30 * 60);
		maxdetached = tag->getNum<unsigned long>("maxdetached", 100);
		historylines = tag->getNum<unsigned long>("historylines", 0);
		requireaccount = tag->getBool("requireaccount", true);
		quitmessage = tag->getString("quitmessage", "Bouncer session expired");
	}

	void OnBackgroundTimer(time_t now) override
	{
		std::vector<LocalUser*> expired;
		for (auto* user : detached)
		{
			BouncerState* state = stateext.Get(user);
			if (!state || !state->detached)
				continue;
			if (now - state->detached_at >= static_cast<time_t>(GetTimeout(user)))
				expired.push_back(user);
		}

		for (auto* user : expired)
			ForceQuit(user, quitmessage);
	}

	ModResult OnUserPreQuit(LocalUser* user, std::string& message, std::string& /*oper_message*/) override
	{
		if (!user->IsFullyConnected() || !CanDetach(user, message))
			return MOD_RES_PASSTHRU;

		Detach(user);
		return MOD_RES_DENY;
	}

	void OnUserQuit(User* user, const std::string& /*message*/, const std::string& /*oper_message*/) override
	{
		auto* localuser = user->AsLocal();
		if (localuser)
			detached.erase(localuser);
	}

	void OnAccountChange(User* user, const std::string& account) override
	{
		auto* localuser = user->AsLocal();
		if (!localuser || !localuser->IsFullyConnected() || account.empty())
			return;

		LocalUser* olduser = FindDetachedByAccount(account);
		if (!olduser || olduser == localuser)
			return;

		BouncerState* state = stateext.Get(olduser);
		if ((state && state->enabled) || alwaysonext.Get(olduser) || alwaysonext.Get(localuser))
		{
			if (alwaysonext.Get(localuser))
				alwaysonext.Set(olduser);
			Reattach(localuser, olduser);
		}
	}

	void OnPostConnect(User* user) override
	{
		auto* localuser = user->AsLocal();
		if (!localuser || !accountapi)
			return;

		const std::string* account = accountapi->GetAccountName(user);
		if (!account)
			return;

		LocalUser* olduser = FindDetachedByAccount(*account);
		if (!olduser)
			return;

		BouncerState* state = stateext.Get(olduser);
		if (state && state->enabled)
			Reattach(localuser, olduser);
	}

	void OnUnloadModule(const ModulePtr& mod) override
	{
		if (mod.get() != this)
			return;

		std::vector<LocalUser*> users(detached.begin(), detached.end());
		for (auto* user : users)
			ForceQuit(user, "Bouncer module unloaded");
	}

	bool IsEnabled(User* user)
	{
		BouncerState* state = GetState(user);
		return state && state->enabled;
	}

	void SetEnabled(User* user, bool enabled)
	{
		GetOrCreateState(user)->enabled = enabled;
		if (enabled)
			alwaysonext.Set(user);
		else
			alwaysonext.Unset(user);
	}

	size_t GetDetachedCount() const { return detached.size(); }

	class CommandBouncer final
		: public Command
	{
	private:
		ModuleBouncer& parent;

	public:
		CommandBouncer(const WeakModulePtr& me, ModuleBouncer& Parent)
			: Command(me, "BOUNCER", 1, 2)
			, parent(Parent)
		{
			access_needed = CmdAccess::OPERATOR;
			syntax = { "<ENABLE|DISABLE|STATUS|QUIT|REATTACH> [<nick>]" };
		}

		CmdResult Handle(User* user, const Params& parameters) override
		{
			const std::string& subcmd = parameters[0];
			auto* localuser = user->AsLocal();

			if (insp::ascii_equals(subcmd, "ENABLE"))
			{
				if (!localuser)
					return CmdResult::FAILURE;
				parent.SetEnabled(localuser, true);
				user->WriteNotice("Bouncer: always-on enabled for your session.");
				return CmdResult::SUCCESS;
			}

			if (insp::ascii_equals(subcmd, "DISABLE"))
			{
				if (!localuser)
					return CmdResult::FAILURE;
				parent.SetEnabled(localuser, false);
				user->WriteNotice("Bouncer: always-on disabled for your session.");
				return CmdResult::SUCCESS;
			}

			if (insp::ascii_equals(subcmd, "STATUS"))
			{
				LocalUser* target = localuser;
				if (parameters.size() > 1)
					target = ServerInstance->Users.FindNick<LocalUser>(parameters[1]);

				if (!target)
				{
					user->WriteNotice("Bouncer: no such user.");
					return CmdResult::FAILURE;
				}

				BouncerState* state = parent.stateext.Get(target);
				user->WriteNotice(FMT::format("Bouncer: {} is {} (metadata: {}) and {}detached (account: {}).",
					target->nick, parent.IsEnabled(target) ? "enabled" : "disabled",
					parent.alwaysonext.Get(target) ? "on" : "off",
					parent.IsDetached(target) ? "" : "not ",
					state ? state->account : std::string("none")));
				return CmdResult::SUCCESS;
			}

			if (insp::ascii_equals(subcmd, "REATTACH"))
			{
				LocalUser* target = parameters.size() > 1 ? ServerInstance->Users.FindNick<LocalUser>(parameters[1]) : nullptr;
				if (!target || !parent.IsDetached(target))
				{
					user->WriteNotice("Bouncer: no detached user with that nick.");
					return CmdResult::FAILURE;
				}

				if (!localuser || !parent.Reattach(localuser, target))
				{
					user->WriteNotice("Bouncer: reattach failed.");
					return CmdResult::FAILURE;
				}
				return CmdResult::SUCCESS;
			}

			if (insp::ascii_equals(subcmd, "QUIT"))
			{
				LocalUser* target = nullptr;
				if (parameters.size() > 1)
					target = ServerInstance->Users.FindNick<LocalUser>(parameters[1]);
				else
					target = localuser;

				if (!target)
				{
					user->WriteNotice("Bouncer: no such user.");
					return CmdResult::FAILURE;
				}

				parent.ForceQuit(target, "Bouncer session terminated by operator");
				return CmdResult::SUCCESS;
			}

			user->WriteNotice("Bouncer: unknown subcommand. Use ENABLE, DISABLE, STATUS or QUIT.");
			return CmdResult::FAILURE;
		}
	};

	CommandBouncer cmd;
};

MODULE_INIT(ModuleBouncer)
