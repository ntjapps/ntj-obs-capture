# ntj-obs-capture

An OBS Studio plugin that records chosen cameras, sources and scenes to files of their own while OBS streams or records: the raw footage for editing later. It is built to cost as little as possible: free and open source (GPL-2.0-or-later, see [LICENSE](LICENSE)), OBS 33 on Windows.

**State: in development. There is no finished release yet; the working code follows here soon.** The design is in `docs/design.md`.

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
