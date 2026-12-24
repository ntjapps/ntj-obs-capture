# Design: separate recordings that cost almost nothing

## The budget

This is the reason why the plugin exists. A change that breaks one of these lines is a bug.

| State | Allowed cost |
|---|---|
| Loaded, nothing recorded, settings closed | no canvas, no encoder, no thread, no timer, nothing per frame |
| Each recorded source | one draw into a texture of its size, one colour conversion, one hardware encoder session, one file |
| Each recorded scene | its sources are drawn once more, the rest as above |
| Sound | one AAC encoder for all files together, plus one for each source that records its own sound |

Rules that follow from it:

- **Frames never go to main memory.** Only encoders that take GPU textures (`OBS_ENCODER_CAP_PASS_TEXTURE`) are chosen automatically: NVENC, AMF, Quick Sync. A software encoder is used only when the operator picks it, and the settings say what it costs.
- **Cheap encoder settings.** OBS's own NVENC defaults are preset P5, two passes at a quarter of the size, look-ahead and adaptive quantization. The last three use the 3D or compute part of the GPU. Here: preset P1, one pass, no look-ahead, no adaptive quantization, constant quality. A recording has room for more bits, so quality comes from the bitrate and not from the preset. NVIDIA's own figures for H.264 1080p per encoder chip are about 900 frames per second with P1 and 270 to 320 with P5.
- **One canvas per recorded item, only while it records.** OBS renders every canvas that has video on every frame, also when nobody takes the picture.
- **Written inside OBS.** `mp4_output` (hybrid MP4) writes the file in the process of OBS and keeps it readable after a crash. OBS's other recorder starts a helper process for every file.
- **At the size of the source**, never scaled up. It can be limited to 1080p or 720p, and to 30 frames per second when OBS runs at 60.

GeForce cards allow 12 encoder sessions at once in the whole PC, OBS's own stream and recording included. The plugin records at most 10 items, and says which one did not get an encoder instead of stopping the others.

## Recording

For each ticked item: a private canvas of the item's size, the item on channel 0, one video encoder, one `mp4_output`. All video encoders are in one encoder group (`obs_encoder_set_group`), so they start at the same frame.

An item that has no size yet (a camera that is still starting) waits, and joins when it has a picture. An item that changes its size keeps its file: the new picture is fitted into the old size. A source that is deleted ends its file.

Files: `<OBS's recording folder>/<date> <time>/<name>.mp4`.

- **Track 1**: OBS's mix (track 1 of OBS), the same in every file. It is what an editor lines the files up with.
- **Track 2**: the source's own sound, when it has one and "own sound" is ticked.

Recording stops by itself, with a message, before the disk is full (2 GB left).

"Raw" means without the overlays and other sources of a scene. Filters that sit on the source itself are part of its picture.

## Settings

OBS plugins that draw their own windows need Qt built with Microsoft's compiler. This one needs none: the Tools menu entries come from OBS's C interface, and `obs_frontend_open_source_properties` shows the properties of a private source as the settings window.

- Tools menu: "NTJ Capture settings", "NTJ Capture start / stop". A hotkey for start and stop.
- "Start and stop with": OBS's recording (default), OBS's stream, or by hand.
- The state of each file, its size and the free space are in the settings window.
- Stored in the folder of the OBS profile.

## Later: the phones of ntj-mcam without any encoder

A phone sends video that is already compressed. Today OBS decodes it and this plugin encodes it again. `ntj-obs-mcam` could hand the compressed stream over, and it could be written to the file as it is: no encoder session, no loss, almost no load. This needs a change in that plugin.
