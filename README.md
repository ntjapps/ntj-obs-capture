# ntj-obs-capture

An OBS Studio plugin that records chosen cameras, sources and scenes to files of their own while OBS streams or records: the raw footage for editing later. It is built to cost as little as possible: internal use, closed source, OBS 33 on Windows.

**State: in development.** The design is in `docs/design.md`.

## What it does

- Tick the sources and scenes to record. Each gets its own MP4 file, without what other sources put on top of it.
- All files start at the same frame, so they line up in an editor.
- Hardware encoders only, unless you choose otherwise.
- Nothing runs while nothing is recorded.

## Build

```bash
./build.sh            # Linux tests, Windows DLL, installer
./build.sh linux      # tests only
```

Everything runs in memory-capped Docker containers. Results are in `dist/` (git-ignored).
