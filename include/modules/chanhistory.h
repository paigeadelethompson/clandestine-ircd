/*
 * InspIRCd -- Internet Relay Chat Daemon
 *
 * This file is part of InspIRCd.  InspIRCd is free software: you can
 * redistribute it and/or modify it under the terms of the GNU General Public
 * License as published by the Free Software Foundation, version 2.
 */

#pragma once

#include "dynref.h"

namespace ChanHistory
{
	class API;
	class APIBase;
}

/** Defines the interface for the channel history API. */
class ChanHistory::APIBase
	: public Service::SimpleProvider
{
public:
	APIBase(const WeakModulePtr& parent)
		: Service::SimpleProvider(parent, "chanhistoryapi")
	{
	}

	/** Replays channel history to a local user.
	 * @param user The user to replay history to.
	 * @param chan The channel to replay history for.
	 * @param since Only replay entries at or after this timestamp (0 = no lower bound).
	 * @param maxlines Maximum number of lines to replay (0 = module default).
	 */
	virtual void Replay(LocalUser* user, Channel* chan, time_t since, size_t maxlines = 0) = 0;
};

/** Allows modules to replay channel history. */
class ChanHistory::API final
	: public dynamic_reference<ChanHistory::APIBase>
{
public:
	API(const WeakModulePtr& parent)
		: dynamic_reference<ChanHistory::APIBase>(parent, "chanhistoryapi")
	{
	}
};
