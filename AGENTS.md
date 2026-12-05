# AGENTS.md

Guidance for coding agents working in this repository.

## Project

- InspIRCd is an IRC server (C++).
- Main source: `src/`, public/internal headers: `include/`, modules: `modules/` (core modules in `modules/core/`).
- Example/runtime config files: `docs/conf/`.
- Documentation site content lives in `inspircd-docs/` (squashed subtree in this repo). Configuration reference pages are YAML files under `inspircd-docs/docs/4/configuration/`; module docs under `inspircd-docs/docs/4/modules/`.

## Build

This tree uses CMake + Ninja:

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja -C build -j4
```

For a quick local install/run prefix (as used in CI):

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$PWD/run"
ninja -C build install
```

The built server binary is `build/src/inspircd` (and installed to `<prefix>/bin/inspircd`).

## Editing conventions

- Match existing C++ style and naming in the surrounding file.
- Keep changes minimal and consistent with existing module/core patterns.
- For command flood/penalty behavior, the relevant code paths are:
  - `include/command.h` (`Command::penalty`, default 1000)
  - `src/commands.cpp` (penalty applied per command)
  - `src/usermanager.cpp` (once-per-second penalty drain)
  - `modules/core/clients.cpp` (recvq processing / fakelag / Excess Flood)
  - `src/users.cpp` (`<connect>` commandrate/threshold parsing)
- When changing user-facing behavior, update the corresponding docs in `inspircd-docs/docs/4/`.

## Docs

- Connect/class config reference: `inspircd-docs/docs/4/configuration/_connect.yml`.
- Prefer precise, testable wording (units, defaults, boundaries). For penalty/flood docs, include the formula and a concrete example when it clarifies behavior.

## Commits

- Use small, focused commits.
- Follow existing commit style seen in history, e.g.:
  - `docs: document ...`
  - `<module-or-area>: <short change>`
- Do not commit build artifacts (`build/`, `run/`) or local temp files.
