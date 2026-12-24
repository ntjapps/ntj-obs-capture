# ntj-obs-capture — Agent Instructions

OBS Studio plugin (C++17, libobs and OBS's C frontend interface, no Qt) that records chosen sources and scenes to files of their own at very low cost. Behaviour and build: `README.md`. Design and the cost budget: `docs/design.md`.

## Rules

- **The cost budget in `docs/design.md` comes first.** Nothing runs while nothing is recorded; frames stay on the GPU; one canvas and one encoder per recorded item. Tests check it.
- Never overwrite an existing file. Names of sources are untrusted when they become file names.
- Do not copy code from other plugins (Source Record and others are GPL): write it from the OBS API.
- Logic that needs no libobs stays free of it, so that the unit tests run without OBS.
- Never commit OBS binaries. Downloads go to `.cache/`, results to `dist/`; both are git-ignored.
- Build and test only with `./build.sh` (capped containers). It must pass before every commit.
- This repository is public (GPL-2.0-or-later). Keep private names, e-mail addresses, server paths, host names and keys out of every file and of the history.

## Git

- `main` is the default branch; work goes on branches off `dev` and is merged into `dev`. Promote to `main` only when the owner asks.
- Every GitHub Actions workflow is `workflow_dispatch` (or `workflow_call`) only, because CI minutes cost money.
