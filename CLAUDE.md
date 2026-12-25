# ntj-obs-capture — Agent Instructions

OBS Studio plugin (C++17, libobs and OBS's C frontend interface; no Qt in the plugin DLL) that records chosen sources and scenes to files of their own at very low cost. Behaviour and build: `README.md`. Design and the cost budget: `docs/design.md`.

## Rules

- **The cost budget in `docs/design.md` comes first.** Nothing runs while nothing is recorded; at most 8 items, one encoder each. Assume a PC without a usable graphics card: camera frames are taken in RAM before they reach it, a canvas is only for scenes and sources that are drawn. The stream goes first. Tests check it.
- Never overwrite an existing file. Names of sources are untrusted when they become file names.
- Do not copy code from other plugins (Source Record and others), also not when their licence would allow it: write it from the OBS API.
- Logic that needs no libobs stays free of it, so that the unit tests run without OBS.
- `src/doctor/` and `docs/doctor.md` are the NTJ Doctor, copied unchanged from ntj-obs-mcam; never edit them here (change them in one repository, raise `kVersion`, copy to the others). This plugin's own section is `src/doctor_section.*` (pure) and `src/doctor_provider.cpp` (libobs). The doctor must cost nothing while its window is closed.
- The side panel (`src/dock/panel/`) is the only Qt part: a DLL of its own, built with MSVC on Windows, behind the C interface `src/dock/ntj_panel_api.h`. `src/dock/` is identical in ntj-obs-vertical and ntj-obs-capture; change both together. The panel shows no address or path.
- Never commit OBS or Qt binaries, or OBS source files. Downloads go to `.cache/`, results to `dist/`; both are git-ignored.
- The version stays `0.1.2` (it is in `CMakeLists.txt` only). Raise it, or make a git tag, only when the owner asks. Tell installers apart by their SHA-256.
- `packaging/` and `src/platform/` (Linux and macOS packages, what differs between the systems) are the same in all NTJ plugins, except `packaging/plugin.env`; change them together. Packages for Linux are built on Ubuntu 26.04, those for macOS on GitHub's `macos-15`. There is no Apple developer certificate: ad-hoc signing only, and the README says what users must do.
- Full builds run on a GitHub runner, not on the developer PC (owner rule): push a work branch, start `release.yml` on it by hand (it builds and tries the plugin for Windows, Linux and macOS) and merge into `dev` only when it is green. Locally only short, scoped tests in capped containers. For a quick look at one test, use an empty build directory or touch the sources first: a kept one with sources that were copied with old time stamps mixes old and new objects without a word (that once gave a false alarm of 100 % lost pictures).

## Git

- `main` is the default branch; work goes on branches off `dev` and is merged into `dev`. Promote to `main` only when the owner asks.
- Every GitHub Actions workflow is `workflow_dispatch` (or `workflow_call`) only, because CI minutes cost money. `.github/workflows/release.yml` builds, tests and tries in the real OBS what a plugin has: Linux and Windows on GitHub-hosted `ubuntu-24.04`, the side panel on `windows-2022`, macOS on `macos-15` and `macos-15-intel` (free for a public repository). It keeps all files, named `<plugin>-<version>-<platform>.<ext>`, with the SHA-256 file for 1 day as an artifact named `<plugin>-<version>-<short commit>`. Started on a tag `vX.Y.Z` that equals the version in `CMakeLists.txt`, it also makes a DRAFT release. Third-party actions are pinned to full commit SHAs with the version in a comment; no caches, no secrets except `GITHUB_TOKEN`. The file is the same, byte for byte, in ntj-obs-mcam: change it there and copy it.
- Every promotion to `main` is followed by a build of the installer: start the release workflow by hand on `main` (`gh workflow run release.yml --ref main`). The workflow itself stays manual-only; no automatic trigger.
- Tags go on `main` only, after a promotion, and only when the owner asks.

## Public repository

This repository is public and the code is GPL-2.0-or-later (`LICENSE`, the same file as in ntj-obs-mcam; libobs is linked). Keep out of every tracked file and of the history: private names and e-mail addresses, paths of a developer PC, internal host names, keys and stream keys, and links to repositories that are not public (the phone app `ntj-mcam` stays private; describe what it does instead). What the Windows files contain of others is listed in `THIRD_PARTY_NOTICES.md`; update it when that changes. Costs and limits are written only as measured, with the PC and the settings; say what was not tested.
