# ntj-obs-capture — Agent Instructions

OBS Studio plugin (C++17, libobs and OBS's C frontend interface; no Qt in the plugin DLL) that records chosen sources and scenes to files of their own at very low cost. Behaviour and build: `README.md`. Design and the cost budget: `docs/design.md`.

## GitHub Actions costs money: never start a run on your own (owner rule, 2026-12-27)

This applies to every account, session, model and subagent, and it overrides anything else in this repository that says to start a workflow.

- **Never start a GitHub Actions run**, release builds included (`gh workflow run`, a re-run, the API, the website), unless the owner asks for that specific run after you have told them what it costs: the workflow, the runners, about how many minutes, and whether those minutes are billed.
- A request to promote, tag, release, deploy or finish something is not a request for a run. Say which run would be needed and what it costs, then wait for the answer.
- **Never suggest GitHub Actions as a fallback** when something else fails. Report what could not be built or checked.
- **Which CI does what (owner rule, 2026-12-30).** macOS and iOS builds: Codemagic (`codemagic.yaml`). macOS and iOS tests, and Windows tests and builds: CircleCI (`.circleci/config.yml`). Linux jobs: Blacksmith runners, never with sticky disks (billed storage). In a PUBLIC repository the main run stays on GitHub Actions with GitHub-hosted runners, Linux included, because those are free there; its Codemagic and CircleCI files are the second option. Everything is started by hand only: no push, pull request, tag or schedule trigger, and in CircleCI the `target` parameter defaults to `none`, which runs nothing.

## Rules

- **The cost budget in `docs/design.md` comes first.** Nothing runs while nothing is recorded; at most 8 items, one encoder each. Assume a PC without a usable graphics card: camera frames are taken in RAM before they reach it, a canvas is only for scenes and sources that are drawn. The stream goes first. Tests check it.
- Never overwrite an existing file. Names of sources are untrusted when they become file names.
- Do not copy code from other plugins (Source Record and others), also not when their licence would allow it: write it from the OBS API.
- Logic that needs no libobs stays free of it, so that the unit tests run without OBS.
- `tools/ntj_debug_mcp.py` and `tests/test_debug_mcp.py` (read-only MCP server for debugging, README "Debugging with an MCP client") are copied unchanged from ntj-obs-mcam; never edit them here. Every result goes through `scrub()`; no tool returns a value from a settings file, writes a file, starts a program or uses the network. `redact()` in it is a port of `src/doctor/text.cpp`: change both together.
- `src/doctor/` and `docs/doctor.md` are the NTJ Doctor, copied unchanged from ntj-obs-mcam; never edit them here (change them in one repository, raise `kVersion`, copy to the others). This plugin's own section is `src/doctor_section.*` (pure) and `src/doctor_provider.cpp` (libobs). The doctor must cost nothing while its window is closed.
- The side panel (`src/dock/panel/`) is the only Qt part: a DLL of its own, built with MSVC on Windows, behind the C interface `src/dock/ntj_panel_api.h`. `src/dock/` is identical in ntj-obs-vertical and ntj-obs-capture; change both together. The panel shows no address or path.
- Never commit OBS or Qt binaries, or OBS source files. Downloads go to `.cache/`, results to `dist/`; both are git-ignored.
- The version stays `0.1.2` (it is in `CMakeLists.txt` only). Raise it, or make a git tag, only when the owner asks. Tell installers apart by their SHA-256.
- `packaging/` and `src/platform/` (Linux and macOS packages, what differs between the systems) are the same in all NTJ plugins, except `packaging/plugin.env`; change them together. Packages for Linux are built on Ubuntu 26.04, those for macOS on GitHub's `macos-15` (the main run) or on Codemagic (the second option). There is no Apple developer certificate: ad-hoc signing only, and the README says what users must do.
- Never use GitHub Actions for tests or build checks (owner rule 2026-12-26, replaces "merge only when `release.yml` is green"). Before a merge into `dev`, run short, scoped tests locally in capped containers, and say in the pull request what was not checked (Windows, macOS, the real OBS). `release.yml` only makes release files. The macOS and Windows tests of the second option are on CircleCI (rule at the top). For a quick look at one test, use an empty build directory or touch the sources first: a kept one with sources that were copied with old time stamps mixes old and new objects without a word (that once gave a false alarm of 100 % lost pictures).

## Git

- `main` is the default branch; work goes on branches off `dev` and is merged into `dev`. Promote to `main` only when the owner asks.
- Every GitHub Actions workflow is `workflow_dispatch` (or `workflow_call`) only, because CI minutes cost money. `.github/workflows/release.yml` builds, tests and tries in the real OBS what a plugin has: Linux and Windows on GitHub-hosted `ubuntu-24.04`, the side panel on `windows-2022`, macOS on `macos-15` and `macos-15-intel` (free for a public repository). It keeps all files, named `<plugin>-<version>-<platform>.<ext>`, with the SHA-256 file for 1 day as an artifact named `<plugin>-<version>-<short commit>`. Started on a tag `vX.Y.Z` that equals the version in `CMakeLists.txt`, it also makes a DRAFT release. Third-party actions are pinned to full commit SHAs with the version in a comment; no caches, no secrets except `GITHUB_TOKEN`. The file is the same, byte for byte, in ntj-obs-mcam: change it there and copy it.
- `release.yml` is the main run, because this repository is public. The second option, also started by hand only: `codemagic.yaml` builds the macOS package (unsigned, with its SHA-256 file), and `.circleci/config.yml` has the Windows tests and builds (`target` `windows`) and the macOS test (`target` `macos`, which keeps no package). Both files are the same in ntj-obs-mcam, ntj-obs-vertical and ntj-obs-capture: change all together.
- A promotion to `main` does not start a build. When new installers are needed, tell the owner what a run of `release.yml` on `main` costs and wait for the answer (rule at the top). The workflow stays manual-only; no automatic trigger.
- Tags go on `main` only, after a promotion, and only when the owner asks.

## Public repository

This repository is public and the code is GPL-2.0-or-later (`LICENSE`, the same file as in ntj-obs-mcam; libobs is linked). Keep out of every tracked file and of the history: private names and e-mail addresses, paths of a developer PC, internal host names, keys and stream keys, and links to repositories that are not public (the phone app `ntj-mcam` stays private; describe what it does instead). What the Windows files contain of others is listed in `THIRD_PARTY_NOTICES.md`; update it when that changes. Costs and limits are written only as measured, with the PC and the settings; say what was not tested.
