# NTJ Doctor

One entry, "NTJ Doctor", in OBS's Tools menu, however many of the three NTJ plugins (mcam, vertical, capture) are installed. It opens a window that says in plain English what this PC and this OBS can do, and what the settings of every installed NTJ plugin cost.

The code that does this is the module `src/doctor/`. It is **copied unchanged** into every plugin repository. Everything that belongs to one plugin stays outside the module, in that plugin's *section provider* (in this repository: `src/doctor_section.*`).

While the window is closed the doctor costs nothing: no thread, no timer, no tick, no callback. It only registers two procedures and one private source at load time.

## What the window shows

0. **In total**: the processor use when everything runs (now plus what is not running yet), the upload, the reasons for the verdict (worst first) and what could not be counted.
1. **Verdict**: "Fine", "Fine as far as it is known" (something could not be counted, and the window says what), "Tight" or "Too much for this PC", and the single most useful advice for the worst reason: a processor saving only when the processor is the reason, else the disk, the network or the plugin's own warning.
2. **This PC**: processor and cores, processor use now, memory, graphics adapter (and whether OBS draws in software: Basic Render Driver, WARP, llvmpipe), free disk space.
3. **OBS**: version, canvas and output size, frames per second, stream encoder and preset, lagged and skipped frames (the totals since OBS started, and the last seconds, which are what the verdict uses), frames dropped on the network, render time against frame time. OBS's own stream is counted like a plugin ("Impact of OBS stream") when it does not run yet, at the size it really has: the size of the running stream encoder, else, in Advanced output mode, the size of `AdvOut/RescaleRes` when `AdvOut/RescaleFilter` is not off, else the output size. OBS swaps a hardware stream encoder for x264 only in Simple output mode and only when its id is not registered (this OBS does not have it); then the stream is counted as x264. In every other case a hardware stream encoder that does not work is not swapped: a registered encoder whose trial failed (a Quick Sync fault, say) stops the stream in both modes, and a missing one stops it in Advanced mode. The stream would not start, so it is not counted as x264; the window says so as a reason ("Too much for this PC", with the advice to choose x264 in Settings, Output).
4. **Available**: the encoders Intel Quick Sync (`obs_qsv11_soft_v2`), NVIDIA NVENC (`obs_nvenc_h264_soft`), AMD AMF (`h264_fallback_amf`) and x264, whether each is registered in this OBS, and whether a trial worked (NVENC is never tried, see below); an NDI camera source; SRT in the Media Source; the Browser Source (for WebRTC).
5. **Impact per plugin**: processor use as a share of the whole processor, upload, download, disk per hour and how long the free space lasts, the cost of every part, and cheaper choices with their saving ("720x1280 instead of 1080x1920 saves about 6% of the processor").
6. Buttons: "Check again", "Measure this PC", "Save report".

Figures without a measurement are labelled "a rough estimate". A figure is called "measured on this PC" only when a measurement has the same encoder, preset, picture size and frame rate; a measurement of another size gives "calculated from a measurement at 1280x720".

## How the menu owner is chosen

Each plugin registers two procedures in OBS's global procedure handler (`obs_get_proc_handler()`) in `obs_module_load`:

```
void ntj_doctor_offer_<plugin>(out int version)
void ntj_doctor_section_<plugin>(out string json)
```

`<plugin>` is `mcam`, `vertical` or `capture`. `version` is `ntj::doctor::kVersion` of the copy of the module inside that plugin.

In `obs_module_post_load` (when every module is loaded) each plugin reads the offers of all three names. The plugin whose copy has the **highest version** adds the menu entry. A tie goes to the first in the order **mcam, vertical, capture**. The others do nothing. `choose_owner` in `src/doctor/owner.cpp` is a pure function with unit tests. So the newest copy of the window code always wins, and with equal versions exactly one entry exists.

Plugins with different doctor versions can be installed together. Only the owner's copy draws the window, measures and writes files; every other copy only answers the two procedures, and the sections are still contract 1. So what a newer version repairs is there as soon as one installed plugin carries it, and an older copy beside it changes nothing.

The window is a private source, `ntj_doctor_window_<plugin>`, opened with `obs_frontend_open_source_properties`. Its window is made of `obs_properties`, so it needs no Qt.

## How a plugin adds its section

1. Copy `src/doctor/` unchanged. Add to CMake the two static libraries as in this repository's `CMakeLists.txt`: `doctor_core` (everything without libobs) and `doctor_obs` (`collect.cpp`, `measure.cpp`, `doctor.cpp`; links libobs only). On macOS, `src/platform/doctor_sysinfo_mac.cpp` takes the place of `src/doctor/sysinfo.cpp`. The plugin links `obs-frontend-api` too. For the Windows cross build that needs an import library for `obs-frontend-api.dll` and `obs-frontend-api.h` (see `docker/build-windows.sh`).
2. Write the section provider: a pure function that returns an `ntj::doctor::Section` from the plugin's own settings. Test it without libobs.
3. In the module file:

```cpp
extern "C" bool obs_module_load(void)
{
	ntj::doctor::Provider p;
	p.plugin = "vertical"; // one of the three names
	p.section = [] { return ntj::doctor::section_to_json(build_my_section()); };
	ntj::doctor::register_provider(p);
	return true;
}
extern "C" void obs_module_post_load(void) { ntj::doctor::post_load(); }
extern "C" void obs_module_unload(void) { ntj::doctor::unload(); }
```

4. Export `obs_module_post_load` and `obs_module_unload` (add them to `exports.def` on Windows).
5. The `section` function is called on OBS's user interface thread, only while the window is opened or refreshed. It must be quick, and must not start work.

Do not change anything in `src/doctor/`. If it needs a change, change it in one repository, raise `kVersion`, and copy it to the others.

## The section (contract version 1)

A section is one JSON object, at most **64 kB**. It comes from another DLL, so the doctor does not trust it: every field is checked, unknown fields are ignored, wrong fields are left out (and named in the log), and every text is cleaned (control characters, `<` and `>` removed, length cut). The whole section is refused only when it is not JSON, is too big, is not an object, names another plugin than the one asked for, or has no `contract` number.

| Field | Type | Meaning |
|---|---|---|
| `plugin` | string | `mcam`, `vertical` or `capture`. Must equal the name that was asked for. |
| `plugin_version` | string | Shown as "installed, version ...". At most 24 bytes. |
| `contract` | int | `1`. |
| `state` | string | One plain sentence about what the plugin does now. At most 200 bytes. |
| `workloads` | array | At most 16 objects, see below. They describe the **configuration**, also while nothing runs. |
| `network_up_kbps` | number | Upload at the plugin's settings. **Missing means "not known"** and the window says so; nothing is guessed from the bitrates, because a recording to disk has a bitrate too. Give `0` when nothing goes out. |
| `network_down_kbps` | number | Download at the plugin's settings. Missing: not known. `0`: nothing comes in. |
| `disk_kb_per_s` | number | What the plugin writes per second. |
| `disk_path` | string | Where it writes. Only the drive is ever shown or saved. |
| `measured_cpu_cores` | number | Optional. Processor time that the plugin really uses now, in cores (1 = one core). Only while it works. |
| `notes` | array | At most 12 objects, see below. |

Workload fields:

| Field | Type | Meaning |
|---|---|---|
| `kind` | string | `encode` (a video encoder), `compose` (a picture made in memory from one that OBS already has; the renderer is not involved), `canvas` (an extra canvas that draws sources again; OBS draws it at **its own** frame rate, so give OBS's rate as `fps`), `receive` (a picture that arrives from outside and is decoded), `send` (a picture that OBS already has, compressed and sent over the local network with NDI). |
| `label` | string | At most 48 bytes. |
| `count` | int | How many of these. |
| `width`, `height` | int | Picture size. |
| `fps` | number | Frames per second. |
| `encoder` | string | `x264`, `quicksync`, `nvenc` or `amf` (for `encode`). |
| `preset` | string | The name the encoder itself uses (x264: `veryfast`; Quick Sync: `TU1` to `TU7`; NVENC: `p1` to `p7`; AMF: `speed`, `balanced`, `quality`). |
| `threads` | int | 0: the encoder decides. |
| `bitrate_kbps` | int | The encoder's bitrate; used to choose the measurement, not for the network figure. |
| `rate_control` | string | Optional, for `encode`: `cbr` (the default), `crf`, `cqp` or `icq`. x264 takes `crf` or `cqp`; Quick Sync takes `icq` or `cqp`; NVENC and AMF take `cqp`. For x264 `cqp` is a constant quantizer without CRF's lookahead: OBS has no such rate control for x264, so the measurement keeps it on CRF and adds `qp=<quality>` to `x264opts` (after `threads=`), as NTJ Capture does (`threads=1 qp=21`). |
| `quality` | int | Optional: the value that goes with `crf`, `cqp` or `icq`. 0 or missing: the encoder's own default. |
| `bframes` | int | Optional: the number of B-frames. Missing: the encoder's own default. |
| `profile` | string | Optional: `high`, `main`, `baseline`. Missing: the encoder's own default. |
| `fallback_encoder` | string | Optional: the encoder the plugin takes when this hardware encoder is not in this OBS or does not work: `x264`, `quicksync`, `nvenc` or `amf`. Missing: `x264`. `none`: the plugin takes nothing (NTJ Vertical when the encoder was chosen by hand); it does not start, so the doctor counts **no load** for that workload and gives the reason "NTJ Vertical is set to Intel Quick Sync, which does not work on this PC, so it will not start" ("Too much for this PC") with the advice to choose Automatic. `fallback_preset` is then ignored. |
| `fallback_preset` | string | Optional: the preset of that fallback encoder. Missing: the doctor assumes `veryfast` and says in the window that it is a guess. The capture plugin falls back to `ultrafast`, so it should say so. |
| `active` | bool | `true` while it runs now. Inactive workloads are what "would be added" when the plugin starts. |

Note fields: `level` (`ok`, `advice` or `warning`) and `text` (at most 240 bytes). A `warning` makes the verdict at least "Tight".

Example:

```json
{"plugin":"mcam","plugin_version":"0.1.2","contract":1,
 "state":"2 phones reached, 1 live.",
 "workloads":[{"kind":"receive","label":"Cam 1 (SRT)","count":1,"width":1280,"height":720,"fps":30,"bitrate_kbps":6000,"active":true}],
 "network_down_kbps":6000,
 "notes":[{"level":"ok","text":"WebRTC and SRT are about 10 Mbps, at most 20 Mbps."}]}
```

A plugin may add fields: doctors ignore what they do not know. A change that old doctors cannot read raises `contract`. The optional workload fields `rate_control`, `quality`, `bframes`, `profile`, `fallback_encoder` and `fallback_preset` were added while the module was still only in this repository; older readers ignore them, so the contract stays at 1. Give them exactly as the plugin sets the encoder: a figure is only called "measured on this PC" when a measurement was made with the same encoder, preset, size, rate, rate control, quality, B-frames, profile, threads and bitrate (bitrate only counts for `cbr`).

## Section of NTJ MCam

Each phone source is one `receive` workload of the size and frame rate the phone reports. A phone that is configured but cannot be reached now is counted too (not running, so planned) with its last known picture, or 1280x720 at 30 when nothing is known, and a note says so. The download of a phone on WebRTC or SRT is a rough figure from its size: about 10 Mbps at 1080p, 6 Mbps at 720p, 3 Mbps below that, 1.5 times that above 35 frames per second, at most 20 Mbps. A phone on NDI that names a codec sends compressed NDI and is counted with the same figures. One that names none is counted as full NDI, the app's default, with the figures measured for the NDI output (113 Mbps at 1080p30, 75 at 720p30); an older app names none with "Full NDI" off either, and then needs about a tenth of that. The label of the workload names a codec only while the picture comes to this PC. A warning comes when all phones together send more than 700 Mbps, or the WebRTC and SRT phones more than 25 Mbps. No address of a phone appears anywhere in the section.

Other NDI cameras ("NTJ Camera (NDI)" and sources taken over from DistroAV) are one `receive` workload each while they are connected, with their real size and rate; how much they need on the network is not known, and a note says so. The NDI output is one `send` workload while it is switched on: `active` only while somebody is watching. Its network load is a note and not part of the upload figure, because it stays in the local network. When NDI is used and the NDI 6 Runtime is missing, too old or does not run, a warning says so.

## What is measured and how the estimate is made

### Read from OBS and the PC (no cost)

Processor use between two reads 250 ms apart, taken afresh on every refresh (a reading older than 2 seconds is not reused); a reading is time that threads are busy, not work, so it is converted (see "The verdict"); the number of physical cores (hyper-threading); memory; free disk space of the drives that plugins write to; OBS's own counters (lagged and skipped frames, dropped network frames, average render time); the graphics adapter (matched to the one OBS uses; on Windows an adapter that OBS does not list is reported as software); the stream encoder, preset and bitrate (from the running output, or else from the profile: in Simple mode from the profile's settings, in Advanced mode from `streamEncoder.json` in the profile folder, of which only `preset` (or `target_usage`) and `bitrate` are taken; that file holds no stream key). An x264 stream whose preset cannot be read is counted as `veryfast` and the window says so; an encoder that is not one of the four is named as "not counted". Lagged and skipped frames are judged on the change over the last 10 seconds or more (`FrameHistory`), not on OBS's counters since it started. A reference reading older than about 60 seconds is dropped, so a long time between two presses of "Check again" gives no figure at all instead of an average over hours.

### Estimate

Core-milliseconds per picture, per megapixel of picture:

| What | Cost |
|---|---|
| x264 | ultrafast 5, superfast 8, veryfast 13, faster 20, fast 27, medium 40, slow 75, slower 140, veryslow 250, placebo 400 |
| Hardware encoder (Quick Sync, NVENC, AMF), pictures taken from memory | 2.5 |
| Receive and decode | 6 |
| Send full NDI | 4.7 (measured on an i3-6100T: 0.29 of a thread for 1080p at 30, 0.53 at 60) |
| Compose (made in memory) | 1.2, with or without a graphics adapter (about 2.5 ms for a 1080x1920 picture) |
| Canvas (drawn by the renderer) | 1.0 with a graphics adapter, 30 when OBS draws in software; at OBS's frame rate |

The processor share is `cores / capacity * 100`, with `cores = ms per picture * pictures per second * count / 1000`. `capacity` is the number of logical processors, or with hyper-threading 1.25 times the physical cores (two threads on one core do about 1.25 times the work of one). These numbers are a rough guide. As soon as a measurement exists on this PC for the same encoder, preset **and the same setting** (rate control, quality, B-frames, profile, threads, bitrate), **the measurement replaces the table value**, using the measured picture size that is nearest; it is called "measured" only at the same size and rate. A measurement of another setting is not used at all. A hardware encoder that this OBS does not have (OBS registers Quick Sync only when an Intel adapter exists), or whose newest trial did not work, is counted as its fallback (`fallback_encoder`, x264 when not given) with `fallback_preset`; without a preset `veryfast` is assumed and the line says "a guess". With `fallback_encoder` `none` it is not counted at all and the verdict says that the plugin will not start. No measurement is used for a fallback, because the plugin's setting for it is not known. NVENC that is in this OBS is neither: it cannot be tried, so it is counted at the hardware value.

**Why a measurement of a small picture is not the table's value times the pixels.** An encoder has a cost for every picture that does not shrink with the size of the picture (the frame setup, the lookahead, the rate control and the threads that have to meet at the end of every picture), and a cost for every row of macroblocks (threads wait for each other row by row). At 160x90 or 320x180 those fixed parts are most of the time, so the milliseconds per megapixel come out many times higher than at 1280x720, where the table is meant to hold. The test prints them (x264 veryfast, in the build container with 2 shared processors, idle load taken off; the figures move by a third from run to run): 160x90 about 5 ms per picture (330 ms per megapixel), 320x180 about 15 ms (265), 640x360 about 22 ms (100), 1280x720 about 38 ms (41). Sixty-four times the pixels cost about eight times as much. The table says 13 ms per megapixel, so a measurement at 320x180 is about 20 times the table, which is the "factor of about 10" that was open before, and most of it is this fixed cost. What stays is a factor of about 3 at 1280x720 (41 against 13): the synthetic pictures, the other work of that shared machine and OBS's own video threads are in the figure, and it was not measured on the owner's PC, so the table was **not** changed. Because of this a measurement is scaled to another picture size only when the pixels differ at most by a factor of 4 (`kMaxScaleRatio`); beyond that the table is used and the line says "a rough estimate". So a measurement is best made at the real size, and "Measure this PC" does that: it takes the size of every workload. A figure calculated from a measurement of another size says so ("calculated from a measurement at ...") and is less sure the further apart the sizes are.

### "Measure this PC"

It encodes a few seconds of moving synthetic pictures from memory with the real OBS encoders and the settings of the configured workloads (preset, threads, bitrate, size, frame rate). It uses its own `video_t` and an output that discards every packet, so nothing is streamed or recorded and nothing touches the OBS output. Processor time per picture is `(process time - feeder thread time - idle load * time) / packets`, where the idle load was measured for one second before. Hardware encoders are tried as well (with a cheap trial setting): the result is "works" with its cost, or "does not work" with the reason. **NVENC is never tried**: `obs_nvenc_h264_soft` asks OBS for the mix of its video (`obs_encoder_video_tex_active`), a `video_t` of our own has none, and OBS crashes. A plugin must not give that encoder a private `video_t` either. The test pictures carry only a slight noise; the rate control, quality, B-frames and profile of the workload are set on the encoder, but what the encoder spends depends on the pictures too, so a figure for a recording is still a guide; sizes above 3840x2160 are left out.

- It runs on its own thread, named `ntj-doctor-meas`, at low priority (the threads of the video output and of the encoder too). The output type it needs is registered while the module loads.
- It is refused while OBS streams or records, or while a plugin works: a workload other than `receive` is active. The window says why. Active `receive` workloads do not count, because a camera that is kept ready is received all the time and measuring would never be possible. Their processor time is part of the idle load, which is taken off, so the figures are still the encoder's; the two share the processor though, so they are less sure, and the window says so when the measurement ends ("NTJ MCam was receiving cameras meanwhile. ..."). The stored figures and the report carry no such mark.
- It stops by itself, and keeps nothing, when OBS starts streaming or recording meanwhile (checked while it feeds pictures), when a plugin starts working meanwhile ("Stopped because NTJ Vertical started working. Nothing was kept."), or when the number of received pictures changes, because the idle load was measured with the old number. The plugins' sections are for the user interface thread, so these two checks are made when the window is drawn while measuring (after each step), not by the measuring thread; a change in the last step is noticed too late.
- Cancel at any time. At most about 20 seconds (a plan is built to fit 18 seconds, a hard stop at 20). Cancelled runs keep nothing.
- It leaves nothing behind: output, encoder and video output are stopped and released at the end, also when cancelled.
- Results are stored per processor name and OBS version in `plugin_config/ntj-doctor/measurements.json` in the OBS configuration folder (at most 8 sets). That folder follows OBS's portable mode: the doctor takes it from the settings folder that OBS gives a loaded module. The report goes to `ntj-doctor-report.txt` in the same folder unless another file is chosen; the "Report file" box is empty on purpose, because OBS would show a default path in it, and that path holds the Windows user name.

### The verdict

`projected = processor use now + the planned share of every workload that is not active yet` (OBS's own stream included). "Tight" from 70%, "Too much for this PC" from 90%. The processor use now is converted from the reading to work: with 4 cores and 8 threads the capacity is 5 cores, and `busy = reading * 8; work = min(busy, 4) + max(0, busy - 4) * (5 - 4) / (8 - 4); now = work / 5`. So 50% is 80%, 57% is 83% (not 91%), 75% is 90% and 100% is 100%; without hyper-threading the reading is used as it is. The window's total says "83% of what this processor can do now, which Task Manager shows as 57%" ("Activity Monitor" on macOS, "the system monitor" on Linux). Also considered: lagged or skipped frames in the last seconds (1% and 5%, after at least 120 frames; with fewer, for example when the window has just opened and there is only one reading, the verdict says "Late frames are not checked yet. Press Check again in 10 seconds." and the headline is "Fine as far as it is known"), render time against frame time (70% and 100%), frames dropped on the network (1% and 5%), disk left for a plugin's disk path (under 2 hours and under 30 minutes), and warnings in a plugin's notes (at least "Tight").

## Lifetime

- A button press only changes the doctor's state; OBS's properties window then draws the properties it already has, so each press starts a short thread that sends the "update properties" signal (queued, so it runs after the callback has returned) and the window asks for new properties.
- The window is a private source. OBS's properties dialog holds a reference while it is open, so the doctor drops its own reference right after opening. The source's destruction is the signal "window closed". A running measurement holds only a small notifier (a weak reference and a flag), never the window itself, and just asks OBS to refresh the properties.
- If the window closes during a measurement, the measurement is cancelled and its thread ends within moments. If it cannot be stopped in 2 seconds it is parked and joined at unload.
- `obs_module_unload` calls `unload()`, which cancels and joins every measurement thread. OBS finishes its destroy queue before it unloads modules.
- OBS has no way to remove a procedure again, so the procedure data is never freed and a flag turns it off after unload.
- Each plugin carries its own copy of the module. Names that must be unique (the output that discards packets) carry an address of the copy.

## Privacy

Stream keys, server paths with keys, passwords, IP addresses, Wi-Fi names, user names and home folder names never reach the window text, the report file or the OBS log. All text goes through `redact()` (addresses and URLs, also inside a word such as `url=rtmp://...`, e-mail, words such as key, password, token, ssid, user or host followed by a value, long mixed tokens also with `?` and `&` in them such as Instagram keys, paths with or without spaces in them: `C:\...`, `\\server\...`, `//server/...`, `/home/<name>`; a path is cut from its start to the end of the line, or to the closing quote when it is quoted, because nothing says where a folder name with spaces ends). The names that the operator gave to cameras, phones and stream destinations are shown in the report; the window says so. A disk path is shortened to the drive. Plugins should still not put such things into their section.

## Limits

Quick Sync, NVENC and AMF were not run on real hardware, and the window was not seen in the real OBS on Windows. The costs of the table are for pictures of typical size (about 1280x720 and up); at a small size the real cost per megapixel is higher (see above). The tests use a stand-in for the OBS user interface (`tests/fake_frontend.cpp`) and run the real libobs with its x264 encoder.
