# ntj-obs-capture

A plugin for OBS Studio on Windows, Linux and macOS. It records chosen cameras, sources and scenes, each to a video file of its own, while OBS records (or streams, if you choose that). This is often called an "ISO recorder". You get the raw footage of every camera, for editing later. It can also record the multiview: all scenes in one picture, with a red box around the live one.

It is built to cost as little of the PC as possible. It is free and open source, licence GPL-2.0-or-later.

**State: version 0.1.2, an early version.** Test machines without a graphics card start the real OBS with it on Windows, Ubuntu and macOS and record a plain colour picture, and it is tested in depth on Linux. It has not been tried on a real streaming PC or Mac, with a real camera or with a hardware encoder. Treat the first run on your computer as a test, and do not make these files your only recording yet. Details: [What was tested](#what-was-tested).

## Contents

- For the media team: [What it does](#what-it-does) | [What you need](#what-you-need) | [Install](#install) | [First use](#first-use) | [The side panel](#the-side-panel) | [The files](#the-files) | [The multiview](#the-multiview) | [The switching log](#the-switching-log) | [All settings](#all-settings) | [Example setups](#example-setups) | [The other NTJ plugins](#together-with-the-other-ntj-plugins) | [NTJ Doctor](#ntj-doctor) | [Resource use and delay](#resource-use-and-delay) | [Problems and solutions](#problems-and-solutions) | [Known limits](#known-limits)
- For developers: [How it works](#how-it-works) | [Measured cost in full](#measured-cost-in-full) | [Building and testing](#building-and-testing) | [What was tested](#what-was-tested) | [Licence](#licence)

## What it does

- **One file for each thing you tick**: cameras, phones, NDI sources, other sources, whole scenes. At most 8 files in all.
- **It can record the multiview**, one file with all scenes in one picture: the live scene in a red box, the selected one in a green box. This is off by default. See [The multiview](#the-multiview).
- **It starts and stops with OBS's recording.** You can also let it follow the stream, or start it by hand.
- **Every file has OBS's main sound**, so you can line the files up in the editor. The camera's own microphone can go on a second sound track.
- **The stream goes first.** If the stream lags (OBS's own, or that of ntj-obs-vertical), the plugin slows its own files down, and if that does not help it ends one.
- **It tells you when something is lost**: a file that stopped, a camera without a picture, a full disk, a PC that is too slow.
- **It notes who was on air.** The [switching log](#the-switching-log) says which camera was live or only selected, and when.
- **It costs nothing while nothing is recorded.**
- **It has a side panel in OBS** that shows what records, with Start, Stop and Settings. See [The side panel](#the-side-panel).

What it does not do:

- It does not replace OBS's own recording. The finished program, with all cuts and titles, is OBS's own file. Keep recording that too.
- It does not stream. OBS does that, or [ntj-obs-vertical](#together-with-the-other-ntj-plugins).
- It does not make a file of the preview alone (the preview is one of the pictures in the multiview), and it does not edit.
- It does not record filters that draw on a camera (crop, colour, LUT, chroma key, sharpen). The raw picture is the point.
- It cannot end one single file while the others go on. You stop all, change the ticks and start again.

### Words used here

| Word | Meaning |
|---|---|
| Program | The picture that OBS sends to the stream and to its own recording |
| Preview | The picture on the left in OBS's Studio Mode: selected, but not on air yet |
| Multiview | One picture with preview, program and many scenes in small. OBS can show one in a window; this plugin records one. |
| Item | One thing that you ticked, or the multiview. Each item gets its own file. |
| Camera | Here: a source that sends finished pictures, such as a webcam, a capture card, a media file, an NDI camera, or a phone over SRT or NDI |
| Drawn source | A source that OBS has to draw first: a browser, a window, an image. A whole scene is drawn too. |
| Encoder | The part that makes a small video file from pictures |
| x264 | The encoder that runs on the processor. Every PC can use it. |
| Hardware encoder | An encoder in the graphics chip: Quick Sync (Intel), NVENC (NVIDIA), AMF (AMD) |
| 720p, 1080p | Pictures of 1280x720 and 1920x1080 |
| Studio Mode | A mode of OBS with two pictures side by side: preview and program |
| Lag | OBS cannot draw its pictures in time, so the stream jerks. OBS shows it in its Stats window. |
| Core | One part of the processor that works by itself. "0.3 of a core" means that one such part is busy for a third of the time. |
| WebRTC, SRT, NDI | Three ways in which a phone or network camera can send its picture to OBS |

## What you need

- **OBS Studio on one of these systems.** OBS refuses plugins that were built for a newer version than its own.

  | System | OBS Studio | Also needed |
  |---|---|---|
  | Windows, 64 bit | 33.0 or later | The right to install programs (administrator) |
  | Ubuntu 26.04, 64 bit (x86_64) | 32.1 from Ubuntu, or 33.0 from the OBS project's own `.deb` | The right to install programs (`sudo`), or use the `.tar.gz` |
  | macOS 13 or later, Apple Silicon or Intel | 33.0 or later | Nothing |

  On Linux only Ubuntu 26.04 was tried. Ubuntu 24.04 has OBS 30, which is too old. **OBS from Flathub (Flatpak) is not supported**: it brings its own system libraries and its own Qt, and nobody has tried the plugin there.
- **A processor with room to spare.** Without a hardware encoder, one file of 720p at 30 pictures per second needs about 0.3 to 0.4 of a processor core on a small, older PC, and 0.13 of a core of a server. See [Resource use and delay](#resource-use-and-delay).
- **Free disk space.** The plugin does not start with less than 2 GB, and it stops when less than 2 GB is left. See [How much disk space](#how-much-disk-space).
- **A disk that is formatted as NTFS or exFAT.** A FAT32 disk cannot hold a file of 4 GB or more.
- **A graphics card is not needed for cameras.** It matters for scenes, drawn sources and the multiview: without one, they cost much more. The multiview is off by default. Before you tick it, read [What the multiview costs](#what-the-multiview-costs).

## Install

### 1. Download

**A finished release.** Open the [Releases](../../releases) page of this repository. If the page is empty, there is no finished release yet. A release has these files:

| File | For |
|---|---|
| `ntj-obs-capture-<version>-windows-x64-installer.exe` | Windows. Most people want this one. |
| `ntj-obs-capture-<version>-windows-x64.zip` | A portable OBS on Windows |
| `ntj-obs-capture-<version>-linux-x86_64.deb` | Ubuntu |
| `ntj-obs-capture-<version>-linux-x86_64.tar.gz` | Ubuntu, for one user, without `sudo` |
| `ntj-obs-capture-<version>-macos-universal.pkg` | macOS, Apple Silicon and Intel in one file |
| `ntj-obs-capture-<version>-SHA256SUMS.txt` | The check numbers (SHA-256) of all files above. With them you can see that a download is complete and unchanged. |

Two test builds of the same version have the same file names. The check number tells them apart.

**A test build.** Open the [Actions](../../actions/workflows/release.yml) page, then a run with a green tick, and take the file `ntj-obs-capture-<version>-<commit>` at the bottom. It holds the same files. You must be signed in to GitHub, and GitHub deletes it after 1 day.

### 2. Install

**Windows**

1. Close OBS.
2. Run the installer. Windows asks for administrator rights. It also warns about an unknown publisher, because the installer is not signed. Choose "More info", then "Run anyway".
3. Start OBS.

**Ubuntu**

1. Close OBS.
2. Open a terminal in the folder of the download and run `sudo apt install ./ntj-obs-capture-<version>-linux-x86_64.deb`. Over an earlier build, add `--reinstall` ([Update](#update)).
3. Start OBS.

Without `sudo`, for your user only: unpack the `.tar.gz` into OBS's own folder for plugins instead.

```
mkdir -p ~/.config/obs-studio/plugins
tar -xzf ntj-obs-capture-<version>-linux-x86_64.tar.gz -C ~/.config/obs-studio/plugins
```

Use one of the two ways, not both.

**macOS**

1. Quit OBS.
2. Open the `.pkg`. **macOS stops it the first time**, because this project has no paid Apple developer certificate: the plugin is not checked by Apple ("notarized"), and macOS cannot say who made it. Compare the check number first (`shasum -a 256 <file>`).
3. If you trust it, open System Settings, Privacy & Security, scroll down to the message about the file and choose "Open Anyway". macOS asks for your password.
4. Open the `.pkg` again and follow the installer. It installs for you only, not for other users of the Mac.
5. Start OBS.

OBS itself loads the plugin without another question.

### 3. Check that OBS has loaded it

The Tools menu of OBS now has "NTJ Capture settings" and "NTJ Capture start / stop", and the Docks menu has **"NTJ ISO recorder"** ([the side panel](#the-side-panel)). In Help, Log Files, the current log has this line:

```
[ntj-obs-capture] version 0.1.2 loaded
```

### Update

Close OBS and install the newer file in the same way over the old one. On Ubuntu, use `sudo apt install --reinstall ./ntj-obs-capture-<version>-linux-x86_64.deb`: without `--reinstall`, apt can keep the old files without an error when both have the same version number, such as a test build and the release. With the `.tar.gz`, delete the old folder first. Your settings and recordings stay.

### Uninstall

Close OBS first.

| System | How |
|---|---|
| Windows | Open the installed apps in the Windows settings and remove "NTJ Capture for OBS Studio". |
| Ubuntu, `.deb` | `sudo apt remove ntj-obs-capture` |
| Ubuntu, `.tar.gz` | Delete the folder `~/.config/obs-studio/plugins/ntj-obs-capture`. |
| macOS | Delete `ntj-obs-capture.plugin` in `~/Library/Application Support/obs-studio/plugins`. In the Finder: menu Go, Go to Folder. |

This removes only the plugin's own program files. These things stay on the PC:

| What stays | Where |
|---|---|
| All your recordings | OBS's recording folder |
| The settings and ticks | `ntj-capture.json` and its copy `ntj-capture.json.bak`, in the folder of each OBS profile |
| The hotkey | in OBS's scene collection |
| Messages that could not be shown before OBS closed, if there are any | `unshown.txt` in `%APPDATA%\obs-studio\plugin_config\ntj-obs-capture` |
| Measurements and reports of the NTJ Doctor | `%APPDATA%\obs-studio\plugin_config\ntj-doctor` (shared with the other NTJ plugins) |

The folder `%APPDATA%\obs-studio` is for Windows. It is `~/.config/obs-studio` on Linux and `~/Library/Application Support/obs-studio` on macOS.

You can delete them by hand while OBS is closed. A portable OBS keeps them in its own folder.

### Portable OBS on Windows, or without the installer

1. Close OBS.
2. Unpack the zip.
3. Copy the folder `ntj-obs-capture` into the folder `plugins` inside the portable OBS. For a normal OBS, copy it to `C:\ProgramData\obs-studio\plugins\`.

The result must look like this:

```
...\plugins\ntj-obs-capture\ntj-obs-capture.dll
...\plugins\ntj-obs-capture\ntj-obs-capture-panel.dll
...\plugins\ntj-obs-capture\data\locale\en-US.ini
```

To update, replace the folder. To remove the plugin, delete the folder.

### Install without questions (Windows)

For somebody who looks after many PCs: `/S` after the installer's name installs without questions. To remove without questions, run `"C:\ProgramData\obs-studio\plugins\ntj-obs-capture\uninstall.exe" /S`. Both need administrator rights. With `/S` the installer:

- installs also when it does not find OBS on the PC,
- ends with exit code 3 when OBS is older than 33.0,
- ends with exit code 2 when OBS still uses the plugin. Close OBS and run it again.

## First use

Do this on a quiet day, not before a service.

1. **Check OBS's recording folder.** OBS, Settings, Output. The plugin writes into the same folder.
2. **Open Tools, "NTJ Capture settings".** Scroll down to the list of your scenes and sources.
3. **Tick one or two cameras.** Leave everything else as it is. Tick the camera itself, not the scene it is in: that is much cheaper. If you also want [the multiview](#the-multiview) as a file, tick "Record the multiview".
4. **Close the window with OK.** Cancel puts the old values back.
5. **Press "Start Recording" in OBS.** The camera files start with it.
6. **Look at the status.** Open "NTJ Capture settings" again and press **"Refresh this text"**. It should look like this:

   ```
   Recording into D:/Videos/2026-12-27 09.55.12
   A changed tick counts from the next start (Stop now, then Start now).
   Camera left: recording, 120.4 MB [obs_x264]
   Camera right: recording, 118.9 MB [obs_x264]
   Free space: 412.30 GB
   ```

7. **Press "Stop Recording" in OBS** after a few minutes. The files need a moment to finish.
8. **Play every file to the end.** Look for jerky pictures and listen to the sound.
9. **Repeat the test with everything that runs in a service**: the stream, all cameras, the other plugins. Add one camera at a time.

**You only stream and never press "Start Recording"?** Then set "Start and stop with" to "OBS stream". With the default setting nothing is recorded while OBS only streams.

**A change of the ticks or settings while files record** counts only from the next start. Press "Stop now", then "Start now". That makes a new folder.

**Phones:** hold the phone as you need it and go live on it **before** the recording starts. The size of the file is fixed by the first picture.

## The side panel

The plugin adds a panel to the OBS window: **NTJ ISO recorder**. It shows whether files are recorded, what each camera does and how long the disk lasts, and it has the buttons Start, Stop and Settings. The Tools menu entries work as before; you do not need the panel.

### Show it

1. In OBS, open the **Docks** menu and tick **"NTJ ISO recorder"**. The panel is hidden until you do this once.
2. It opens as a small window of its own. Drag it by its title bar to a side of the OBS window.
3. OBS remembers the place for the next start. If you cannot move it, untick **Lock Docks** in the Docks menu.

### What it shows

At the top, one coloured word for the whole recorder:

| Word | Colour | Meaning |
|---|---|---|
| "Not recording" | grey | Nothing is recorded |
| "Not recording" | red | The last recording ended early or lost pictures, or the last start did not work. The box under the word says why. |
| "Not recording" | yellow | The settings cannot be saved |
| "Starting", "Waiting for a picture", "Finishing the files" | blue | Wait |
| "RECORDING" | green | Files are recorded and nothing is wrong |
| "RECORDING" | yellow | Files are recorded, **but something is wrong or worth a look**: read the box and the lines below |
| "RECORDING", "Finishing the files" | red | Less than 10 minutes of disk space are left, or the disk does not answer |
| "State not up to date" | yellow | The panel could not read the state for some seconds, for example while OBS is busy. What is below is old. |

Under the word are the time since the start, how many files record and their size. Then a box with a warning when there is one. Then each file of the recording: the name of its camera or scene, one coloured word and a line with the lost pictures, the encoder and the size.

Next to the name of a file that is being recorded is a small round label with its **video format**, taken from the encoder that really runs (the setting is only a wish: without a graphics chip for it, H.265 becomes H.264):

| Label | Colour |
|---|---|
| "H.265" (HEVC) | green |
| "H.264" | blue |
| anything else | grey, with its name |

| Word of a file | Colour | Meaning |
|---|---|---|
| "Recording" | green | All is well |
| "Waiting for a picture" | blue | The camera sends nothing yet |
| "NO PICTURE since 10:12:05" | red | The camera went quiet. The file goes on with the last picture. |
| "PICTURES ARE LOST 12%" | red | See [What "PICTURES ARE LOST" means](#what-pictures-are-lost-means) |
| "Recording, pictures were lost" | yellow | It was so earlier; now it is fine |
| "Ended early", "Failed" | red | This file is not recorded any more. The line under it says why. |
| "Stopping", "Finishing" | blue | Wait |
| "Stopped" | grey, or yellow when pictures were lost | Stopped |

The last line is the **disk time**: how long the free space lasts, until the 2 GB at which the plugin ends the recording. It is an estimate from how fast the files grew in the last minute, so it moves with the pictures. It says "measuring" for the first 10 seconds, and there is a warning below 30 minutes. It is shown only while files record.

When it is ticked, the multiview is one of the files, with the name "Multiview". While nothing is recorded, the panel lists no files: what is ticked is in the settings.

### The buttons

- **Start** works with **one press**, like "Start now" in the settings. It works only while nothing records.
- **Stop needs two presses.** The first press turns the button red, "Press again to stop". Press it again within 4 seconds. A double click does not stop.
- **Settings** opens the settings window.

After Start or Stop, the OBS window can wait a moment, as with the Tools menu.

### What it never shows

The panel can be on a screen that other people see. It shows **no folder and no path of a file**, and no server address: where a message has one, the panel says "(hidden)". It does show the names of your sources.

The panel reads the state once a second while you can see it. Hidden, behind another panel's tab or with OBS minimized, it reads nothing.

### When the panel is missing

The Docks menu has no "NTJ ISO recorder": look in the log (Help, Log Files).

| Line in the log | What to do |
|---|---|
| "side panel added to the Docks menu" | It is there. Tick it in the Docks menu; it can be a small window behind the OBS window. |
| "side panel not installed" | The file of the panel is missing: `ntj-obs-capture-panel.dll` next to `ntj-obs-capture.dll` on Windows. Install the plugin again, or copy the whole folder of the zip. |
| "side panel not loaded, use the Tools menu" | The file cannot be used. Install the plugin again, and check that OBS is 33.0 or later. |

Everything else works without the panel. In OBS's Safe Mode there is no panel, because OBS loads no plugins there.

## The files

All files of one recording are in a new folder inside OBS's recording folder. Its name is the date and the time of the start, for example `2026-12-27 09.55.12`. An existing file is never overwritten.

| File | What it is |
|---|---|
| `<name>.mp4` | One for each item, named after the source or scene. Characters that Windows forbids become `_`. Equal names get " (2)" and so on. |
| `Multiview.mp4` | [The multiview](#the-multiview), if you tick it |
| `start-times.txt` | When each file begins, in milliseconds and pictures after the first one, and why a file ended early |
| `switch-log.jsonl`, `switch-segments.csv` | [The switching log](#the-switching-log) |

### Sound

- **Track 1** is OBS's main sound mix (OBS's track 1). It is the same in every file.
- **Track 2** is the sound of the source itself. It is off at first: tick "own sound of ..." under the camera. Use it for cameras with a good microphone.
- Track 2 has the filters of the source, but not its volume and not its sync offset. A source that is muted in OBS gives silence.
- Scenes and the multiview have no sound of their own, and "Bildfunk Phone" sources have no "own sound" tick. A phone's sound is in track 1 when it is in OBS's mix.

### Line the files up in the editor

The files do not start on the same picture. They can start up to about half a second apart. There are two ways to line them up:

- by the sound of track 1, which is the same in all of them, or
- by `start-times.txt`: move each file later by its time.

### How much disk space

These are rough estimates, made with the same formula that the NTJ Doctor uses before it has measured. They are for x264 and **not measured**. Busy pictures need more, calm ones less.

| One file, 30 pictures per second | Smaller files | Normal | Better |
|---|---|---|---|
| 1280x720 | about 1.6 GB per hour | about 2.4 GB per hour | about 3.4 GB per hour |
| 1920x1080 | about 3.4 GB per hour | about 5.4 GB per hour | about 7.6 GB per hour |

Four cameras at the default setting are then about 10 GB per hour. The multiview, if you tick it, counts as one more file. After 10 seconds of recording the [NTJ Doctor](#ntj-doctor) shows the measured figure for your own cameras.

## The multiview

The plugin can record a multiview into **`Multiview.mp4`**: the preview, the program and your scenes in one picture. It shows afterwards what the operator had to choose from, and what he took. **It is off by default.** To turn it on, tick "Record the multiview (all scenes in one picture: live in a red box, selected in a green box)" in the settings and close the window with OK. It counts from the next start, and it can also be recorded alone, with nothing else ticked. The multiview window of OBS need not be open.

### What it shows

| In the picture | Meaning |
|---|---|
| Red box | This scene is live. The box changes at the **start** of a transition, not at its end. It stays right when Studio Mode puts a copy of the scene on air ("Duplicate Scene") and the scene gets another name meanwhile. |
| Green box | This scene is selected, but not live yet. **Only in Studio Mode**; without it, nothing is only selected. |
| Red box, scene also selected | Live wins: there is no green box then |
| Grey box | Neither. A place without a scene is black. |
| Preview | The selected scene. Without Studio Mode it shows the program, as in OBS. |
| Program | The finished picture, as it goes to the stream |

### How many scenes

There is room for **at least 8 scenes**. The layout is the one that you choose in OBS: Settings, General, Multiview.

| Layout in OBS | Places for scenes |
|---|---|
| Horizontal or Vertical (8 Scenes) | 8, with preview and program |
| Horizontal, Top (18 or 24 Scenes) | 18 or 24, with preview and program |
| Scenes only (9, 16 or 25 Scenes) | 9, 16 or 25, without preview and program |
| Scenes only (4 Scenes) | **Not used**, because it has fewer than 8. The file has preview and program at the top and 8 scenes below. |

The scenes are in the order of OBS's scene list, from the top. When there are more scenes than places, the rest is not in the picture. To leave one out, right click on the scene in OBS and untick "Show in Multiview".

The scene names and the safe areas follow OBS's settings too ("Show scene names", "Draw safe areas"). A new name or setting is in the picture after about a second, also while it records.

### The file

- Size, frame rate, quality and encoder are those of [All settings](#all-settings), so 1280x720 at 30 by default. With 8 scenes, each small picture is then 320x180, with its box. "At most 1080p" makes them easier to see, and costs more.
- It has OBS's main sound on track 1, and no track 2.
- It is not in the switching log, because it is never live itself.
- **It makes room for the other files.** If the files lose pictures because the PC is too slow, the multiview is first redrawn half as often. If another file still loses pictures after some seconds, the multiview is ended and the others go on. A message tells you. `Multiview.mp4` then holds the time until there. When the multiview records alone, it is not ended for this.
- **It is the last of at most 8 files.** With 8 sources ticked it is not recorded. The status in the settings says so: "8 sources are ticked, so the multiview is not recorded." Nothing is wrong then, so the side panel gives no warning.

### What it changes in OBS

The scenes in the picture are held as visible while it records, but never as live: their sound does not get into the stream, and media does not start as if it were on air. The cameras and web pages in these scenes keep running, also those that are set to switch off when they are not shown. If one of the scenes holds such a browser or a scrolling text, the status names the multiview, see [Encoders and special sources](#encoders-and-special-sources).

### What the multiview costs

**Without a graphics card it costs much more than a camera file**, because every scene in it is drawn once more. It is drawn once for each picture of the file, not for each picture of OBS.

One measurement, in one run on one machine: a virtual machine with 4 processors (Intel Xeon, 2.30 GHz) without a graphics card, OBS at 1280x720 and 30, a file of 720p at 30 with x264, and 8 scenes with one simple drawing in each.

| What | Processor in all |
|---|---|
| OBS alone, nothing recorded | 0.05 of a core |
| With the multiview | 0.60 of a core, 0.55 of it for drawing. No picture was lost (0 of 269). |

Real scenes with cameras and web pages cost more. That was not measured. In another test, on the same kind of machine with OBS at 1920x1080 and 60, the file lost about 10 percent of its pictures. A graphics card was not tried.

**If the stream lags on a PC without a graphics card, untick the multiview first.** The [protection of the stream](#how-the-stream-is-protected) does this step by step by itself: it halves how often the multiview is redrawn, and then ends it before any camera file.

### Turn it off

Untick "Record the multiview" in the settings. While it is off, it costs nothing.

## The switching log

Next to the camera files the plugin writes down **which camera was live, which was only selected, and when**. With the camera files this makes a data set. You can use it to find the cuts again while you edit, or to teach and test a program that chooses cameras.

### What the files contain

**`switch-segments.csv`** opens in Excel or another spreadsheet. It is written when the recording ends. Each row is one stretch of time in which one camera or scene was live or selected. The most useful columns:

| Column | Meaning |
|---|---|
| `kind`, `name`, `file` | A recorded camera or source (`item`) or a scene (`scene`), its name, and its video file |
| `state` | `program`: it was live. `preview`: it was only selected. |
| `start_ms`, `end_ms` | When it started and ended, in milliseconds from the start of the log |
| `first_picture`, `last_picture` | The same stretch, as picture numbers in the camera's own file. Picture 0 is the first picture of that file. |
| `went_live` | For a selected camera: `yes` if it went live, `no` if it was dropped again |
| `ms_to_live` | How many milliseconds passed from selecting it to going live |
| `already_live` | `yes` if it was live already when it was selected |
| `selected_by` | `operator`: somebody chose it. `swap`: OBS put the old program there by itself after a cut. |
| `from_preview` | For a live camera: `yes` if it had been selected before |
| `transition`, `transition_ms` | Which transition was used, and how long it really took |

**`switch-log.jsonl`** has the same facts as a list of events, one on each line. It is written while recording. If OBS crashes, everything up to the last second or two is in it, and the table can be made again from it. A power cut or a crash of Windows can lose more: what the plugin has written may then still wait in Windows' memory.

The log is written only while a ticked camera, source or scene records. The multiview alone makes no log. All columns and all rules are in [docs/switch-log.md](docs/switch-log.md).

### "Selected but not live" needs Studio Mode

Studio Mode is the mode of OBS with two pictures: preview and program. Without it, every change goes live at once, so nothing is ever only selected, and the log has `program` rows only.

With Studio Mode you see also the cameras that the operator looked at and did not take. These are the rows with `state` = `preview` and `went_live` = `no`. A camera that was still selected when the recording ended has `no` too. Leave out the rows with `selected_by` = `swap`: nobody chose those.

### Use it as a data set

1. **Make one scene for each camera**, with only that camera in it. "Live" means "shown in the program scene". The log does not know whether another picture covers the camera. With two cameras in one scene, both count as live.
2. **Tick the cameras themselves** in the NTJ Capture settings, not only the scenes. Then each row has the picture numbers of a camera file.
3. **Switch on Studio Mode** if you want to know what was selected and dropped.
4. **Record as usual**, and copy the whole folder afterwards. Files and log belong together.
5. **Make one label for each picture** with the small tool `tools/switch_labels.py`. It needs Python 3 and nothing else. The tool is in this repository, not in the installer.

   ```
   python3 -I tools/switch_labels.py labels switch-log.jsonl -o labels.csv
   python3 -I tools/switch_labels.py labels switch-log.jsonl --file "Camera 1.mp4" --step-ms 100 -o labels.csv
   python3 -I tools/switch_labels.py segments switch-log.jsonl -o switch-segments.csv
   python3 -I tools/switch_labels.py check switch-log.jsonl
   ```

   The first line labels every picture of every file. The second gives one row for every 100 milliseconds of one file. The third makes the table again after a crash. The fourth only looks for problems in the log. On Windows the command may be `python` or `py` instead of `python3`.

6. **Read the labels.** Each row has the time, the picture number, the file and a `label`: `live`, `selected` or `off`. It also has the live scene, the seconds until the next cut (`next_cut_s`) and whether a transition is running (`in_transition`).
7. **Leave out the pictures close to a cut** when a label must be certain. In tests the first picture named by the log was never too early, and 0 to 2 pictures late (usually 0 or 1). Leave out two pictures on each side. When other programs overloaded the PC on purpose, one cut of thirty was 3 pictures late.

Good to know:

- To ask "was this choice taken?", use the rows with `already_live` = `no` and `selected_by` = `operator`.
- If a spreadsheet with a comma as decimal sign shows the times as text, import the file as text and choose the dot.
- The files hold the names of your scenes, cameras and scene collection. Look through them before you give them to somebody.

### Turn it off

Untick "Write a switching log (which camera was live or selected, and when)" in the settings. It is on by default. With it off, nothing is written and nothing listens to OBS. With it on, it does no work for each picture, only when somebody cuts, selects, shows or hides something. If the log cannot be written, OBS's log says so, and the camera files and the stream go on.

## All settings

Tools, **"NTJ Capture settings"**. Always close the window with OK. Do not press Ctrl+Z in OBS after a change while you are live: OBS's undo for this window can also switch the program scene.

| Setting | Default | What it does and when to change it |
|---|---|---|
| (status text) | | What happens now: the folder, each file with its size and encoder, free space, problems |
| Start now, Stop now | buttons | Start and stop the camera files by hand, without touching OBS's own recording |
| Refresh this text | button | Reads the status again. It does not renew itself. Right after a start it says "Preparing the folder.", after a stop "Finishing the files." |
| Start and stop with | OBS recording | "OBS stream": the files follow OBS's own stream (not the stream of ntj-obs-vertical). "By hand (Tools menu, hotkey)": only you start and stop them. |
| Encoder | Automatic: Quick Sync, NVENC, AMF, else software | "Software only (x264)" uses the processor. Choose it when the graphics chip is already busy with the stream, or when a hardware encoder makes trouble. On a PC with an AMD graphics card it leaves the card's encoding unit to the main stream. x264 is the tested way. |
| Codec | H.264 | "H.265 (hardware encoder only)" can only be made by a hardware encoder. Without one, the file is H.264. It was not tested. Some editors cannot read H.265. Leave it. |
| Quality | Normal | "Smaller files" when the disk is small, "Better" when you want to change colours or zoom in later. Better files are bigger. |
| Size | At most 720p (default, cheapest) | "At most 1080p (costs more)": a 1080p file cost about twice as much in the test. Use it for one or two cameras. "Size of the source (costs more)" records the picture as it comes, also 4K. |
| Frame rate | 30 (default, cheapest) | "60 (costs more)" for fast movement. A file never has more pictures than OBS makes: with OBS at 30 it stays 30. With OBS at 50, the choice 30 gives 25. |
| Put the stream first (end the last file if the stream lags) | on | Protects the stream, see [below](#how-the-stream-is-protected). Untick it only when the files matter more than the stream. |
| Write a switching log (which camera was live or selected, and when) | on | See [The switching log](#the-switching-log) |
| Record the multiview (all scenes in one picture: live in a red box, selected in a green box) | off | One more file, `Multiview.mp4`, see [The multiview](#the-multiview). Leave it off on a PC without a graphics card. |
| (the list of scenes and sources) | nothing ticked | Tick what to record, at most 8. With 8 ticked there is no room for the multiview. "(not found)" behind a name means that the source is gone: untick it. |
| own sound of ... | off | Puts the sound of this source on track 2. Costs about 0.02 to 0.06 of a processor core for each. |

Also:

- **Tools, "NTJ Capture start / stop"** starts or stops the files by hand. With the default setting, files that you started by hand also end when OBS's recording stops.
- **Hotkey:** OBS Settings, Hotkeys, "NTJ Capture start / stop". No key is set at first. It is kept in the scene collection.
- **The settings belong to the OBS profile.** If you change the profile while the settings window is open, close the window and open it again: it still shows the old profile, and what you do in it never changes the new one. The ticks belong to the scene collection in which you made them. OBS gives every source a new number when you copy a collection, so tick the cameras again in the copy.
- **A source that you delete and make again under the same name** keeps its tick.

### More about the size

The limit counts the **short side** of the picture, and the long side is limited too. So no file has more picture points than the limit allows, and a smaller picture is never made bigger.

| Camera | File at "At most 720p" |
|---|---|
| 1920x1080 | 1280x720 |
| 1080x1920 (phone held upright) | 720x1280 |
| 4:3 | 960x720 |
| square | 720x720 |
| 2560x1080 (very wide) | 1280x540 |
| 640x360 | 640x360 |

### How the stream is protected

Once a second the plugin looks whether OBS lags: a second counts as bad when 3 or more pictures were late, or found no room in the encoder of a stream. It allows for a PC that already lagged a little before the files started. It looks only while something streams or OBS records. The stream of another plugin, such as ntj-obs-vertical, is protected in the same way as OBS's own, also when OBS itself neither streams nor records. (The connection to the internet is not looked at: fewer camera files would not make it better.) All of this is off when you untick "Put the stream first".

1. **OBS lags:** the cameras update their picture in the files only every second frame, and the multiview is redrawn half as often. This happens after about 2 bad seconds, or at once when 20 percent of the frames are late.
2. **That does not help, and OBS streams:** the last item in the list is ended, after 5 more bad seconds or 2 very bad ones (20 percent late). When only ticked scenes and drawn sources record, step 1 is not possible, and a file is ended after 3 bad seconds. You get a message. If the stream still lags, the next file follows. **The multiview is the first to go.** The other items are in the order of their names, so after it a name that comes last in the alphabet is ended first.
3. **30 good seconds:** the full rate comes back. If OBS lags again within 5 minutes, the half rate stays until the recording ends.
4. **Ending files does not help at all:** after 2 files (or half of them, when more than 5 record) without one good second in between, the plugin gives up, says so, and leaves the other files alone.

**Without a stream, this protection ends no file.** Only the half rate applies then. The multiview can still be ended when the other files lose pictures, also without a stream and with "Put the stream first" unticked, see [The file](#the-file).

## Example setups

### Two or three cameras on a normal PC

- Settings: all defaults. Tick the two or three cameras.
- OBS: press "Start Recording" as usual.
- Result: OBS's own file with the finished program, and one 720p file for each camera.

### Gaming laptop with an AMD processor and AMD graphics

**This is a suggestion. Nothing here was measured on such a laptop**, and the AMD encoder (AMF) was never run by the NTJ plugins in a test.

| Part | Setting | Why |
|---|---|---|
| OBS's main stream | OBS Settings, Output: the AMD hardware encoder (AMF), H.264 | The stream is the most important part and gets the graphics chip for itself |
| ntj-obs-vertical | Frame rate 30, Encoder "Software (x264)" first. "720 x 1280 (weaker PC)" is the lighter size. | x264 is the tested way |
| ntj-obs-capture | Encoder **"Software only (x264)"**, "At most 720p", 30 | This leaves the encoding unit of the AMD card to the main stream. A card has only one or two such units, and all the hardware encoders of the PC share them. The price is processor time, see [What a file costs](#what-a-file-costs). |

1. Connect the charger. On battery a laptop is often slower.
2. Set it up as above, with one camera ticked. Open the NTJ Doctor and press "Measure this PC".
3. Stream to a private test for 15 minutes with everything on. Look at the status here, and at OBS's Stats window (lagged, skipped and dropped frames must stay near 0).
4. Add one camera at a time and test again.
5. Only when all of that is good, try "Automatic" here, or the AMD encoder in ntj-obs-vertical. Change one thing at a time. The status then shows an encoder with `amf` in its name.

### A small PC without a graphics card

- Tick cameras only. No scenes, no browser, no window.
- Leave "Record the multiview" unticked. It draws all scenes once more, and here the processor has to do that. Tick it only if a test with everything on shows that the stream does not lag.
- Set the cameras themselves to 1280x720 at 30, or 1920x1080 at 30. These sizes take the fast way.
- Record at most 3 cameras, and only when this PC does not stream. See [How many cameras](#how-many-cameras-can-a-pc-record).

### Only the stream, no OBS recording

- "Start and stop with": "OBS stream".
- The files start and stop with the stream.

### A data set for choosing cameras

- One scene for each camera, Studio Mode on, all cameras ticked, switching log on.
- Then follow [Use it as a data set](#use-it-as-a-data-set).
- Tick "Record the multiview" if you like: it shows the same choices to a person who looks at them. The program that you teach needs the camera files and the log.

## Together with the other NTJ plugins

Each plugin works alone. Install only what you need.

| Plugin | What it is for |
|---|---|
| [ntj-obs-mcam](https://github.com/ntjapps/ntj-obs-mcam) | Phones and NDI cameras into OBS, OBS out over NDI |
| [ntj-obs-vertical](https://github.com/ntjapps/ntj-obs-vertical) | A vertical picture from the program, streamed to YouTube, Instagram and others |
| **ntj-obs-capture** (this one) | Records chosen cameras, sources and scenes, each to a file of its own (ISO recorder) |

- **With ntj-obs-mcam, phones:** tick the "Bildfunk Phone" source. (It was called "NTJ MCam Phone" before; a source that you made then keeps the name that you see in OBS.) Use **SRT or NDI** on phones that you record: their picture is taken from memory, the cheap way. A phone on **WebRTC** is a web page for OBS. OBS has to draw it for the file, which costs much more on a PC without a graphics card.
- **Go live on the phone before you start the recording**, and do not change the protocol while files record. The plugin chooses the cheap or the expensive way for each source when the recording starts.
- **With ntj-obs-mcam, NDI cameras:** tick the "NTJ Camera (NDI®)" source. Its own sound can go on track 2.
- **With ntj-obs-vertical:** this plugin does not record the vertical picture that goes to YouTube or Instagram. The camera files are recorded as the cameras send them. "Start and stop with: OBS stream" follows OBS's own stream only. If you stream with ntj-obs-vertical alone, record in OBS too, or start the files by hand. The [protection of the stream](#how-the-stream-is-protected) works for the vertical stream too. Both plugins need the processor when they use x264, so test them together.
- **All together** the load adds up: every camera is decoded, the stream and the vertical picture are encoded, and every recorded camera is encoded again. If the PC gets too slow, untick the multiview first, then record fewer cameras.

NDI® is a registered trademark of Vizrt NDI AB, <https://ndi.video/>.

## NTJ Doctor

Tools, **"NTJ Doctor"** opens a window that says in plain English what this PC and this OBS can do, and what the settings of the NTJ plugins cost. There is one entry in the menu, also when several NTJ plugins are installed. While the window is closed, the doctor runs nothing.

It starts with a verdict and one piece of advice:

| Verdict | Meaning |
|---|---|
| Fine | It fits. |
| Fine as far as it is known | It seems to fit, but something could not be counted. The window says what. |
| Tight | It may just fit (for example the processor would be 70% busy or more, or the disk would be full in under 2 hours). A warning of a plugin gives this verdict too. Follow the advice. |
| Too much for this PC | It does not fit (for example the processor at 90% or more, or the disk full in under 30 minutes), or the stream would not start. Make something smaller before the show. |

For this plugin it shows:

- the camera files and the files of scenes and drawn sources, with their share of the processor,
- the extra drawing that scenes and drawn sources need. The multiview counts there as **one** drawn picture, so with many scenes in it the real cost is higher,
- the disk use per hour and how long the free space lasts (measured after 10 seconds of recording, a rough estimate before that),
- a warning when pictures are lost, with what to untick (the multiview first),
- "Only the multiview would be recorded.", when no source is ticked here but the multiview is on,
- a note when a ticked source is missing, or when a source sends no picture yet (it then assumes 1920x1080),
- a note with the plugin's own figure for x264: about 0.3 of a core for each 720p file at 30. **Read this note.** Until you press "Measure this PC", the doctor's own rough estimate for x264 is only about 40 percent of what this plugin measured on the small test PC, so its own count can look fine where 8 cameras are too many. The note becomes a warning when the files need more than 60 percent of what this PC can give.

The buttons:

- **"Check again"** reads everything again. Press it once more after about 10 seconds: late frames can only be judged after some time.
- **"Measure this PC"** tries the real video encoders with moving test pictures, for at most about 20 seconds. After that, rough estimates for encoders are replaced with measured numbers. It does not start while OBS streams or records or while an NTJ plugin is working, and it stops when one of them starts. Receiving cameras does not count as working (for example a live phone of NTJ MCam), so you can measure while cameras are kept ready. The doctor then says that the figures are less sure, and stops if a camera comes or goes. For the best figures measure once without cameras. For this plugin, a file that records counts as working. It does not try NVENC. While it runs, the button says "Cancel measuring". **Do not press it during a show.**
- **"Save report"** writes a text file. Choose its place in "Report file". When that is empty, the file is `ntj-doctor-report.txt` in `%APPDATA%\obs-studio\plugin_config\ntj-doctor` (a portable OBS: in `config\obs-studio\plugin_config\ntj-doctor` in its own folder). It has no keys, addresses or user names in it. It can show the names of your cameras, so look through it before you send it.

More, for developers: [docs/doctor.md](docs/doctor.md).

## Resource use and delay

<!-- MEASURED -->

The figures below come from tests during development. They are a guide, not a promise for your PC.

**Two machines were used.** OBS drew its picture in software on both, at 1920x1080 and 60 pictures per second, with **no graphics card**, on Linux. The test could use 2 processor threads. Files: x264, normal quality. The cameras were made by the test, not real ones. "Core" means one processor thread that is fully busy.

- **The server:** a rented virtual machine of GitHub with an AMD EPYC 9V74 processor. Nothing else ran there, so these are the valid costs.
- **The small PC:** Intel Core i3-6100T (2 cores, 4 threads). **It was never quiet:** the services of that PC took 0.2 to 0.6 of a core more in nearly every row, and its clock often fell to half. Its figures show what happens on a weak PC that has other things to do.

### What a file costs

| What | Server, quiet | Small PC, not quiet |
|---|---|---|
| Nothing is recorded | nothing | nothing |
| 1 camera, 720p file at 30 | 0.13 of a core | 0.4 of a core |
| 4 cameras, 720p files at 30 | 0.60 of a core | did not fit |
| 8 cameras, 720p files at 30 | 1.43 cores | did not fit |
| 1 camera of 1080p, made smaller to a 720p file | 0.12 of a core | 0.35 to 0.41 of a core |
| 1 camera, 1080p file at 30 | 0.27 of a core | 0.5 of a core |
| 4 cameras with a calm picture | 0.43 of a core | 1.3 to 1.4 cores, just at the limit |
| 4 cameras with a noisy picture | 1.21 cores | did not fit |
| Own sound (track 2) | about 0.02 of a core for each | about 0.06 of a core for each (an earlier run) |
| The multiview | [measured on another machine](#what-the-multiview-costs) | not measured |
| A drawn source or scene (OBS at 30) | 0.04 to 0.05 of a core for the file, and about 0.2 of a core for drawing it without a graphics card | 0.08, and 0.4 for drawing |

A real camera also needs decoding. That is not in these figures. The full tables are in [Measured cost in full](#measured-cost-in-full).

### How many cameras can a PC record

With 720p files at 30, x264, 2 processor threads, and **without the multiview**:

- **The small PC: 1 camera always fitted.** 4 cameras lost 24 % of their pictures in one run and 65 % in the other, while the services of that PC were running. In an earlier run on the same PC they lost nothing. 8 cameras lost about 90 %. 2 and 3 cameras were not measured. So start with 2 on such a PC, and test with everything that runs in a service before you tick more.
- **The server: 8 cameras fitted** and lost nothing, with 1.6 of the 2 threads busy. 4 cameras with a noisy picture, like that of a dark room, cost nearly as much as 8 ordinary ones.
- **Next to a live stream (x264, 1080p at 60) on the small PC: none.** It cannot even carry the stream alone. In an earlier run with all 4 threads, OBS was late for 170 of 360 frames without any camera file, and for 232 of 361 with 4 files. The server was not tried with a stream.
- **Scenes and drawn sources, while OBS draws in software:** on the small PC one fitted, and four lost 37 to 39 % of their pictures. On the server four fitted (OBS at 1280x720 and 30).

A PC with a graphics card has more of its processor free. That was **not measured**. The stream on a hardware encoder should help too; also not measured.

### Which cameras are cheap

- **Tick cameras, not scenes.** A camera's picture is copied once from memory. A scene must be drawn once more. The multiview draws all its scenes once more.
- **Set the camera to 1280x720 or 1920x1080.** Most picture formats then take a fast way that costs little. Other sizes, such as 4K or 1280x960, go through OBS's own slower scaler. OBS's log says once for each camera which way it takes, for example "a camera picture of 1920x1080 ... scaled by OBS's general scaler (slower)".
- **A camera at 60 into a file of 30** costs this plugin nothing extra: every second picture is left out before anything is copied.

### Delay

- **The stream and the program get no planned delay from this plugin.** The files are made beside the live picture. This was not measured as a delay.
- **Copying one camera picture** takes about 0.2 ms at 1080p when the PC is idle, and 0.5 to 0.7 ms when it is busy. With 8 cameras that is about 2 ms, or 4 to 6 ms when busy, of the 16.7 ms that OBS has for each frame at 60.
- **The files start** up to about half a second apart, see [Line the files up](#line-the-files-up-in-the-editor).

### What "PICTURES ARE LOST" means

When the processor is full, x264 cannot keep up. The plugin then puts the last picture into the file again. Often OBS does not lag and the stream is fine, **but the camera file jerks**. You cannot see this in OBS, so the plugin counts it, once a second for every file, from the first second to the last:

- **Camera files:** it counts the pictures of the camera that the file needed and that did not get in, also those that OBS threw away because it was late itself.
- **Files of scenes and drawn sources:** it counts the pictures that the encoder had no room for, and the frames that OBS itself drew too late.

When 5 percent or more are missing for a few seconds, you get the warning. The text in the status is:

```
PICTURES ARE LOST: the processor is too slow for all these files. In the settings, untick 'Record the multiview' first, then some cameras, then Stop now and Start now.
Camera left: recording, 96.2 MB [obs_x264] - PICTURES ARE LOST (12% so far): the processor is too slow
```

About 10 seconds after it is good again, the line changes to "pictures were lost earlier (12% in all)". There is also a message, once for the whole recording. While the multiview records beside other files, it waits 8 seconds, because the multiview can make room by itself. If the multiview is ended for this, another message says so, and the one about lost pictures only follows, 15 seconds later, when files still lose pictures. At the end the status lists every file that got the warning or lost 1 percent or more. **The multiview is the only file that the plugin ends for this.** The missing pictures cannot be brought back.

What to do: stop, untick "Record the multiview" first and then some cameras, start again. Or close other programs. After a recording, OBS's log has a line for every file, for example `'Camera left': pictures lost: 0 of 5400`. If a file jerks and the count is 0, look at the camera or its connection.

If the status says "**OBS cannot convert the pictures of this camera**" instead, the PC is not too slow: OBS has no conversion for what this camera sends, and its file repeats an old picture. Choose another video format (for example NV12 or YUY2) or another size in the properties of the camera. The count has it as lost too.

In the tests this count was compared with the pictures in the finished files. It was not compared with a real camera. So play the files of your test before you rely on it.

## Problems and solutions

First read the status: Tools, "NTJ Capture settings", "Refresh this text". For more, open OBS's log: Help, Log Files. The lines of this plugin start with `[ntj-obs-capture]`, those of the doctor with `[ntj-doctor]`.

**How messages reach you.** On Windows the taskbar button of OBS flashes and a box with the title "NTJ Capture" opens. macOS shows only the box, and Linux neither (look at the side panel or the log there). A message that says that **no camera file is written** opens at once, also while you stream. It also opens when only the multiview is on and its recording cannot start. What is lost **later** (a file that ended, lost pictures, a full disk, a quiet camera) waits until the stream has ended, because a box over a live program can take the keyboard. Until then only the taskbar button flashes, and the text is in the status and in the log. If you close OBS first, the message is shown at the next start of OBS, under the line "OBS was closed before these messages could be shown:". A stream of ntj-obs-vertical holds these messages back too. The box opens a few seconds after the last stream has ended.

### Nothing is recorded

| Message | What to do |
|---|---|
| "Not recording." while OBS only streams | Set "Start and stop with" to "OBS stream", or press "Start now". |
| "No source or scene is ticked in the NTJ Capture settings." | Nothing is ticked, also not the multiview (it is off by default). Tick at least one camera and close the window with OK. When OBS starts the files and nothing was ever ticked, this is only in the status and the log, with no box. |
| "Nothing is ticked for this scene collection: ... belong to another scene collection ..." | Nothing at all is recorded (the multiview is unticked too). Tick the cameras here again. OBS gives every source a new number when a collection is copied. |
| "Only the multiview is recorded: the sources ticked in the NTJ Capture settings belong to another scene collection ..." | **The cameras are not recorded.** Tick them here again, then "Stop now" and "Start now". The status and the side panel say it at each start. The box comes once for each scene collection until OBS is closed, and again each time a recording goes on after a change of the scene collection. |
| "The camera files could not go on in the new scene collection. Only the multiview is recorded: ..." | You changed the scene collection while recording, and none of the ticked sources is in the new one. Tick the cameras here, then "Stop now" and "Start now". |
| "None of the ticked sources is in this scene collection." | Nothing at all is recorded (the multiview is unticked too). Untick the old ones, tick the ones you want. |
| "OBS has no recording folder. Set one in Settings, Output." | Do what it says. |
| "Cannot create the folder ..." or "Cannot write in the folder ..." | The disk is missing or protected. Choose another recording folder in OBS. |
| "Less than 2 GB of disk space is left (...). Nothing was started." | Make room or choose another disk. |
| "The files of the last recording are still being finished. Try again in a moment." | Wait and try again. |
| "The files of the last recording are still being finished: the disk does not answer. Nothing was started, ..." | Check the disk and its cable. Leave OBS open. Try again when the disk is back. |
| "Already recording." | All is well. |
| "The camera files could not go on in the new scene collection: ..." | You changed the scene collection while recording. The rest of the text says why. |
| "OBS has no video yet." | OBS is still starting. Try again. |

### One item is missing or waits

| Message | What to do |
|---|---|
| "'...' is ticked in the NTJ Capture settings but not in this scene collection any more. It is not recorded. ..." | Untick it, or tick the new source. The status says "Not found in this scene collection: ...". |
| "More than 8 items ticked; the rest is not recorded." | Untick some. |
| "8 sources are ticked, so the multiview is not recorded." | Only information, in the status and the log. Untick one source if you want the multiview. |
| "The multiview cannot be drawn and is not recorded." | Close OBS and start it again. The other files are not affected. If nothing else is ticked, nothing is recorded. |
| "waiting for a picture" or "waiting for a picture size" | The camera sends nothing yet. Its file starts with the first picture. |
| "'...' has sent no picture for 10 seconds. Its file starts when the first one arrives." | Check the camera, its cable, or whether the phone is live. |
| "NO PICTURE from the camera since 10:12:05" or "'...' sends no picture since ..." | The camera went quiet for more than 5 seconds. The file goes on with the last picture. When the camera is back, the picture returns by itself. |
| "The file of '...' could not be started: ..." | The rest of the text says why. The other files go on. If it names an encoder, choose "Software only (x264)". |
| In the log: "a picture format of the camera (...) cannot be recorded" | Choose another video format in the properties of the camera. |

### A file ended or is damaged

| Message | What to do |
|---|---|
| "PICTURES ARE LOST in the file of '...': the processor is too slow for all the files. ..." | Record fewer files, the multiview first, see [What it means](#what-pictures-are-lost-means). |
| "PICTURES ARE LOST in the file of '...': OBS cannot convert the pictures of this camera, ..." | Choose another video format or size in the properties of the camera, then "Stop now" and "Start now". |
| "PICTURES WERE LOST (the processor was too slow):" | The list at the end, with the share for each file. The same advice. |
| "The file of the multiview was ended: the processor is too slow for all the files, ..." | The other files go on; they lost some pictures in the seconds before. Untick "Record the multiview" on this PC. |
| "The stream lags. The file of '...' was ended to protect the stream." | The PC cannot carry the stream and all files. If it was the multiview, untick it. If not, record fewer cameras. |
| "The stream still lags although files were ended. The other files go on: ..." | The files are not the cause. Look at the stream settings and at other programs. |
| "Recording stopped: less than 2 GB of disk space is left (...)." | Make room. The files up to here are finished normally. |
| "The file of '...' stopped: the disk is full" | Make room. |
| "The file of '...' stopped: ..." with another text, such as "the file stopped" | OBS ended the file. Look at the disk and in OBS's log. |
| In the log: "disk space is getting low: ... left" | Less than 4 GB is left. Make room before it reaches 2 GB. No box is shown for this. |
| "... the file reached 4 GB, which a disk formatted as FAT32 cannot hold (use NTFS or exFAT)" | Use a disk with NTFS or exFAT. |
| "The file of '...' was cut short: the PC was too slow to finish the file in time; the last seconds are missing." | The file can be used, but its end is missing. Record fewer things. This happens most with scenes and drawn sources. |
| "The file of '...' did not finish: the disk did not finish the file in time, ..." | Leave OBS open and the disk connected until it has finished. The end may be missing. |
| "the source was deleted" | Somebody deleted the source in OBS while it was recorded. The other files go on. |
| "The sound could not be written fast enough; the files were ended so that sound and picture stay in step." | The PC or the disk is much too slow. Record fewer cameras. |
| In the log: "start-times.txt cannot be written (disk full?); ..." | Make room. The file keeps what was in it before; the camera files are not affected. |
| "Not everything was recorded to the end:" | The list at the end: which files ended early, and why. |

### Encoders and special sources

| Message | What to do |
|---|---|
| In the log: "...; the next encoder is tried" | A hardware encoder did not start, and the next one was used. The status shows which one runs. |
| "No hardware encoder for H.265 here; recording H.264 ..." or "H.265 needs a hardware encoder; recording H.264 ..." | Only information. Choose H.264 to be rid of it. |
| "'...' holds a browser that shuts down when it is hidden: while it is recorded it keeps running off air, ..." | On air the page does not start from the beginning. In the browser's settings use "Refresh browser when scene becomes active" instead of "Shutdown source when not visible", or do not record this source. If the message names 'Multiview', the page is in one of the scenes of the multiview: change the page, untick "Show in Multiview" for that scene, or untick the multiview. |
| "'...' holds a scrolling text: ..." | On air the text does not start from the beginning. Do not record this source if that matters. With 'Multiview' in the message, do the same as in the row above. |

The status shows the encoder in brackets: `obs_x264` is the processor, `obs_qsv11...` is Quick Sync, `obs_nvenc...` is NVENC, and names with `amf` are the AMD encoder.

### The switching log

| Message in OBS's log | What to do |
|---|---|
| "the switching log cannot be made in ...; the recording goes on without it" or "the switching log cannot be written (disk full?); the recording goes on without it" | Check the disk. The camera files are not affected. |
| "the switching log cannot be written (disk full?): its last lines are missing" | The end of the log is missing. Make room before the next recording. |
| "the switching table ... cannot be written (disk full?)" | The table was not made at the end; a part of it is never left behind. Make it from `switch-log.jsonl`, see [Use it as a data set](#use-it-as-a-data-set). |

| What you see | What to do |
|---|---|
| No row has the state `preview` | OBS was not in Studio Mode. |
| There is no switching log at all | Only the multiview was recorded, or the log is unticked in the settings. Tick a camera, source or scene. |
| `switch-segments.csv` is missing | OBS stopped early, or the disk was full or did not answer at the end. Make it again with the tool, see [Use it as a data set](#use-it-as-a-data-set). |
| `first_picture` is empty | The camera has no file (not ticked), or the row ended before its file started. |

### What you see

| What you see | What to do |
|---|---|
| The Docks menu has no "NTJ ISO recorder" | See [When the panel is missing](#when-the-panel-is-missing). |
| My change of the ticks is gone | The window was closed with Cancel. Use OK. |
| "THE SETTINGS CANNOT BE SAVED (is the disk full?). ..." in the status | Make room, or check that you may write in the folder of the OBS profile. Then press "Refresh this text": the plugin saves again. |
| My last change of the settings is gone after a restart | It could not be saved: OBS's log says "cannot save the settings to ...". The settings before that change are still there. |
| "THIS WINDOW SHOWS THE SETTINGS OF ANOTHER PROFILE. ..." in the status | The profile was changed while the window was open. Close it and open it again. |
| A changed tick does nothing | It counts from the next start. Press "Stop now", then "Start now". |
| There is a file `Multiview.mp4` that I did not ask for | "Record the multiview" is ticked in the settings. Untick it. |
| The multiview has no green box | OBS is not in Studio Mode, or the selected scene is the live one, or it is not among the scenes in the picture. |
| A scene is missing in the multiview | "Show in Multiview" is unticked for it, or there are more scenes than places. Choose a layout with more scenes in OBS's settings. |
| The multiview has no names | "Show scene names" is off in OBS's settings, or this OBS has no text plugin. |
| `Multiview.mp4` is shorter than the other files | The PC was too slow for all files, or the stream lagged, and the multiview was ended first. See [What the multiview costs](#what-the-multiview-costs). |
| The multiview jerks | The PC is too slow to draw it, or the stream lagged and the plugin halved its rate. See [What the multiview costs](#what-the-multiview-costs). |
| The crop or colour of a camera is not in its file | This is normal: the raw picture is recorded. Tick the scene instead if you need them; that costs much more. |
| A phone's picture is small, with black bars | The phone was turned while recording. Turn it before you start. |
| The file stands still but the log says nothing is lost | The camera itself sent no new pictures. Check its cable or network. |
| The camera files go on while OBS's recording is paused | This is normal. |
| OBS needs some seconds to close | It waits up to 8 seconds until the files are finished. |

### Installing

| Message | What to do |
|---|---|
| "OBS Studio was not found on this PC. The plugin needs OBS Studio 33.0 or later. Install the plugin anyway?" | Install OBS first. For a portable OBS, press Cancel and use the zip. |
| "This PC has OBS Studio ... The plugin needs 33.0 or later. ..." | Update OBS, then run the installer again. |
| "OBS Studio is still using the plugin. Close OBS Studio, then press Retry." | Close OBS and press Retry. |

## Known limits

**Files**

- At most 8 files. The multiview is one of them.
- The first picture decides the size of a file. If a camera changes its size later, its picture is fitted into the file, with black bars when the shape is different. A phone that is turned while recording gives a picture of only 404x720 inside a 1280x720 file, and it costs more.
- The last 0.1 seconds of a camera file can be missing.
- After a crash of OBS, a file normally misses only about the last 2 seconds. Three cases lose more:
  - **A power cut or a crash of Windows**: what OBS has written may still wait in Windows' memory. This was not tested.
  - **A very calm picture with little sound**, such as a slide with silence. OBS writes a file only in pieces of at least 64 KB. A camera makes that in less than a second, but such a file made only 31 KB in 8 seconds in a test. So its last 10 to 20 seconds can be missing, and if it was shorter than that, it does not open.
  - **An overloaded PC**: what still waits in the encoder is lost as well.
- A file ends with the first picture after the stop. On an overloaded PC that can take long: two 1080p scenes, drawn in software, needed 11 seconds in a test. Files that are not finished 5 seconds after the stop are cut.
- A new recording can start while the last files are still being finished normally, but not while the disk does not answer.
- A source that you rename while it records keeps the old file name.
- The quality settings were not compared on real cameras.

**Cameras**

- Filters that draw on the graphics card (crop, colour, LUT, chroma key, sharpen), a Render Delay filter and a rotation that the camera reports are not in the file. Video Delay (Async) is.
- NVENC is used only for scenes and drawn sources, not for cameras: OBS would crash. On a PC with an NVIDIA card and no Quick Sync, camera files are made by the processor.

**Multiview**

- It is drawn by the plugin, like the one of OBS, because OBS gives plugins no way to read its own. Small things can look different.
- It shows at least 8 places and at most 25, the number of the layout in OBS. More scenes are not in it.
- A change of a name, of "Show in Multiview" or of the multiview settings can take about a second.
- Without OBS's text plugin there are no names.
- On a PC without a graphics card it can be too much, see [What the multiview costs](#what-the-multiview-costs).

**Sound**

- Own sound that arrives more than about 0.1 seconds late is left out. A short silence is the price for sound that stays in step.

**OBS**

- A change of the profile or the scene collection ends the files. After a change of the collection, the recording starts again by itself, in a new folder, if something is ticked there or the multiview is on. After a change of the profile it does not.
- A profile that is **new, duplicated or renamed** is an exception: files that you started by hand go on. "Start and stop with" of the new profile counts from then on. (While OBS itself streams or records, it does not let you change the profile.)
- The plugin keeps the PC awake while files record.
- Names that differ only by capital letters or accents are the same for Windows. The second file gets " (2)".

**Switching log**

- "Live" means shown in the program scene. A camera that is covered by another picture, made very small or moved out of the picture still counts as live.
- If a camera's file is started twice in one recording, the first file counts.

**Linux and macOS**

- On macOS the encoder is always x264, which runs on the processor, so there is no H.265. Apple's own video encoder is not used, because nobody has tried it here.
- Linux shows no message boxes. The messages are in OBS's log and in the side panel. On macOS the boxes are shown by the system; no test looks at them.

**Windows**

- Nothing is signed with a certificate, so Windows and macOS warn about it.
- The side panel is made for the Qt of OBS 33. A later OBS may need a new build of the plugin for the panel; without it, everything else still works.
- The messages in boxes, the taskbar flash and the keeping awake are parts for Windows that no test looks at.

---

The rest of this page is for developers.

## How it works

The design and the cost budget are in [docs/design.md](docs/design.md). In short:

- **Direct path**, for every async video source, and for a composite source whose only active child is one (the phone source of ntj-obs-mcam over SRT or NDI). A hidden filter copies each needed picture once on OBS's video thread, before OBS draws it. A worker thread scales it and writes it to an own `video_t`, from which the encoder reads. No drawing, no GPU work.
- **Canvas path**, for scenes, groups and drawn sources. OBS draws a private canvas of the size of the file and reads it back at its own rate (60 times a second with OBS at 60, also for a file of 30). The canvas has neither ACTIVATE nor MIX_AUDIO, so that nothing changes in the live mix. The source is held as "showing", which is why browsers that shut down and scrolling texts behave differently.
- **Multiview** (`src/multiview.*`, `src/multiview_layout.*`): a private source that draws preview, program and scenes, recorded over the canvas path as the last item. It draws the scenes once for each picture of the file and shows that picture again for the frames between.
- The path of an item is chosen when the recording starts.
- **Scaling.** A picture that is reduced by exactly 3:2 (1920x1080 to 1280x720, 1080x1920 to 720x1280, 1440x1080 to 960x720) is reduced by hand-written SSSE3 routines, for NV12, I420, I422 (what MJPEG decodes to), YUY2, UYVY (NDI), YVYU and BGRX/BGRA (NDI when OBS draws in software). At the size of the file, UYVY, YUY2, YVYU and BGRX/BGRA are converted by hand too (I420 for x264, NV12 for hardware encoders), and I422 into I420. Everything else goes through OBS's slower general scaler, which also gives a rougher picture: I420 or I422 into NV12 at the same size, every size that is not exactly 3:2 of the file (1280x960 into 960x720, 2560x1080 into 1280x540, 4K), and a CPU without SSSE3. The colour samples sit on the same place with or without the reduction.
- **Encoders.** "Automatic" tries, for each item: Quick Sync, NVENC (canvas path only), AMF, x264. An encoder that does not start gives way to the next. H.265 is followed by the whole H.264 chain. Hardware encoders run in their fastest constant-quality mode.
- **x264**: ultrafast, constant quantizer (qp 25, 21, 18 for small, normal, better), one thread, no B-frames, a key frame every 2 s. A quantizer instead of CRF avoids look-ahead and rate control; very busy pictures can give somewhat bigger files. On the direct path its thread has a lower priority.
- **Files**: OBS's hybrid MP4 output, written in fragments. AAC, 160 kbps for track 1 and 128 kbps for track 2. Each file has its own sound encoder.
- **The disk** is only touched on the recording's own thread, so a disk that hangs does not freeze OBS's window. Files that are not finished 5 s after the stop are ended by force; one that is still open 1 s later is given up: its source is let go of, its memory stays until OBS closes.
- **Lost pictures**: `LossMeter` and `LossWatch` in `src/logic.*`. Camera files count the tap's own `used` and `lost` pictures. Canvas files are counted from the clock, the counters of the `video_t`, and the frames for which OBS drew the canvas too late (`LateDraws`). Three net seconds with 5 percent or more set the flag; it clears about 10 s after the loss has ended.
- **Switching log**: `src/switch_log.*` (rules and files, no libobs) and `src/switch_log_obs.*` (listens to OBS's signals). It has no thread and no timer of its own. The recording's thread writes the file once a second.
- **Doctor**: `src/doctor_section.*` builds this plugin's section without libobs, `src/doctor_provider.cpp` reads OBS for it. The section has one encode workload for each size, rate and path, with the real encoder settings (x264 ultrafast as the way out), one canvas workload for each size of drawn sources, the disk use and the recording folder. The plugin's own note counts 0.33 of a core for each 720p30 x264 file against the capacity of the PC. Ticks of another scene collection are not counted as missing. `src/doctor/` is a copy of the doctor in ntj-obs-mcam; do not change it here.
- **Stream protection**: `Guard` in `src/logic.*` decides, `guard_step` in `src/session.cpp` reads OBS's lagged frames and the skipped frames of every live output that has a service.
- **Messages**: `hold_on_air` in `src/logic.hpp` is the one table of which message waits while something streams. Only one box is open at a time; texts that come meanwhile are shown together in the next one. While a text is held, and only then, one thread looks every 2 seconds whether a stream still runs. On Linux all messages are in the log only.
- **Settings**: a private source whose properties window is the settings window, so this needs no Qt. Stored as `ntj-capture.json` in the folder of the OBS profile, by the id of the source. Each profile has a source of its own, which saves only to the file of its profile.
- **Small files** (settings, `start-times.txt`, the table of the switching log) are written by `src/safe_file.*`, which knows whether every byte was accepted, and replace a good file only then. OBS's own helpers do not tell when the disk is full.
- **The side panel** is a second DLL, `ntj-obs-capture-panel.dll`, and the only part that uses Qt. It uses the Qt of the user's OBS and is built with Microsoft's compiler, as OBS's Qt is; the plugin itself is built with mingw-w64. The two talk through a small C interface (`src/dock/ntj_panel_api.h`). The plugin loads the panel when OBS has it beside the plugin, and works without it. What it shows is made in `panel_state` in `src/logic.cpp` from the facts that `session::panel_facts` reads without waiting for a lock.

### Files

```
CMakeLists.txt                 the version is here only
build.sh                       tests and builds, in Docker
docker/                        scripts that run inside the build containers
installer/windows.nsi          Windows installer (NSIS)
packaging/                     packages for Linux and macOS, and their trial in the real OBS
src/platform/                  threads and facts about the PC, where Windows, Linux and macOS differ
data/locale/en-US.ini
docs/design.md                 design and cost budget
docs/doctor.md                 contract of the doctor sections
docs/switch-log.md             format and rules of the switching log
src/plugin-main.cpp            module entry
src/settings.*                 settings window, Tools menu, hotkey, OBS's events
src/session.*                  one recording: items, files, messages, stream guard, disk
src/multiview.*                draws the multiview that is recorded
src/multiview_layout.*         where its pictures sit, no libobs
src/logic.*                    decisions and texts, no libobs
src/safe_file.*                writes small files and knows whether it worked, no libobs
src/frame_tap.*, src/pacing.*  the direct path and its timing
src/scale_*                    the hand-written scaling and conversion
src/own_sound.*, src/sound_window.hpp   main mix and own sound
src/switch_log.*, src/switch_log_obs.*  the switching log
src/doctor_section.*, src/doctor_provider.cpp   this plugin's section for the NTJ Doctor
src/doctor/                    the NTJ Doctor, the same in every NTJ plugin
src/dock/                      the side panel: C interface, loader, panel/ (Qt, built with MSVC), tests/,
                               try/ (the trial in the real OBS on Windows); the same in ntj-obs-vertical
tests/                         unit tests, tests in a real libobs, the CPU table,
                               panel-try/ (the steps of the trial in the real OBS)
tools/switch_labels.py         labels and table from a switching log
tools/ntj_debug_mcp.py         read-only MCP server for debugging (developers; not in the packages), with
                               tests/test_debug_mcp.py and .mcp.json
```

## Measured cost in full

A Docker container that may use 2 processors, software OpenGL (llvmpipe), **no graphics card**. OBS's main output is 1920x1080 at 60 fps, a black picture. The test cameras are not on the program, and there is no stream. Each row is measured for 6 seconds.

- The columns are processor seconds per second (1.00 is one thread fully busy).
- "plugin" is "rest" minus what OBS uses with nothing recorded: the encoders, the copy and the files. "draw" is OBS drawing the program in software, and not the plugin's. "cams" is the test making the pictures.
- "others" is what all other programs of the machine used in that time. **A row with more than 0.25 is not valid**, and neither is one that was held back by the container's cap.
- **"lost pictures"** is what the plugin itself counts, from its log line for each file. Tests compare that count with the pictures in the decoded files. **A row with more than 5 percent is marked DOES NOT FIT: its cost is the cost of files that were not made.**

**The quiet run.** A virtual machine of GitHub Actions (`ubuntu-24.04`, AMD EPYC 9V74, 4 processors), 2026-12-24, one run. Nothing else ran on it, and no row was held back. The clock cannot be read there. The first table is the direct path for cameras:

| case | total | draw | cams | rest | plugin | lagged / skipped | others | lost pictures |
|---|---|---|---|---|---|---|---|---|
| OBS alone, nothing recorded | 0.04 | 0.04 | 0.00 | 0.00 | **+0.00** | 0 / 0 of 360 | 0.02 | - |
| 1 camera 720p30, file 720p | 0.18 | 0.04 | 0.00 | 0.13 | **+0.13** | 0 / 0 of 360 | 0.02 | 0.0 % |
| 4 cameras 720p30, files 720p | 0.70 | 0.07 | 0.02 | 0.61 | **+0.60** | 0 / 0 of 390 | 0.01 | 0.0 % |
| 8 cameras 720p30, files 720p | 1.56 | 0.10 | 0.04 | 1.43 | **+1.43** | 0 / 0 of 390 | 0.01 | 0.0 % |
| 1 camera 1080p30, file 720p (scaled) | 0.18 | 0.05 | 0.01 | 0.13 | **+0.12** | 0 / 0 of 360 | 0.03 | 0.0 % |
| 4 cameras 1080p30, files 720p (scaled) | 0.74 | 0.09 | 0.03 | 0.63 | **+0.62** | 0 / 0 of 390 | 0.01 | 0.0 % |
| 1 camera 1080p30, file 1080p | 0.33 | 0.05 | 0.01 | 0.28 | **+0.27** | 0 / 0 of 360 | 0.03 | 0.0 % |
| 1 camera 1080p30 as I420, file 720p | 0.18 | 0.05 | 0.01 | 0.13 | **+0.12** | 0 / 0 of 360 | 0.02 | 0.0 % |
| 4 cameras 720p30 with a noisy picture | 1.28 | 0.07 | 0.00 | 1.21 | **+1.21** | 0 / 0 of 390 | 0.03 | 0.0 % |
| 4 cameras 720p30, quiet picture, no own sound | 0.50 | 0.07 | 0.00 | 0.43 | **+0.43** | 0 / 0 of 390 | 0.03 | 0.0 % |
| 4 cameras 720p30, quiet picture, own sound | 0.60 | 0.07 | 0.00 | 0.53 | **+0.52** | 0 / 0 of 390 | 0.02 | 0.0 % |

Drawn sources, canvas path (main output 1280x720 at 30 fps; "draw" includes the program and the canvases):

| case | total | draw | cams | rest | plugin | lagged / skipped | others | lost pictures |
|---|---|---|---|---|---|---|---|---|
| OBS alone, nothing recorded | 0.01 | 0.01 | 0.00 | 0.00 | **+0.00** | 0 / 0 of 180 | 0.05 | - |
| 1 drawn source 720p, canvas path | 0.26 | 0.22 | 0.00 | 0.05 | **+0.04** | 0 / 0 of 180 | 0.07 | 0.0 % |
| 4 drawn sources 720p, canvas path | 1.15 | 0.95 | 0.00 | 0.20 | **+0.20** | 0 / 0 of 180 | 0.06 | 0.0 % |

**The multiview.** `headless_test --canvas-cpu`, one run on a virtual machine with 4 processors (Intel Xeon, 2.30 GHz), software OpenGL, no graphics card. Main output 1280x720 at 30 fps, file 720p30 with x264, 8 scenes with one simple drawing in each. It is another machine than those of the other tables, so do not compare the rows:

| case | total | draw | lost pictures |
|---|---|---|---|
| OBS alone, nothing recorded | 0.05 | - | - |
| the multiview of 8 scenes, 720p | 0.60 | 0.55 | 0.0 % (0 of 269) |

In another test with a main output of 1920x1080 at 60 fps on the same kind of machine, the file lost about 10 percent of its pictures.

**The small PC.** Intel Core i3-6100T (2 cores, 4 threads), 2026-12-25, two runs, "first / second". **It was never quiet:** no other test ran, but the services of that PC used more than 0.25 of a core in nearly every row, and the clock was mostly far below the full 3200 MHz. So none of these is a valid cost. They show how a weak PC behaves when it has other work. Costs in brackets were also held back by the container's cap:

| case | plugin | other programs | clock, MHz | lagged | lost pictures |
|---|---|---|---|---|---|
| 1 camera 720p30, file 720p | +0.40 / +0.38 | 0.32 / 0.35 | 1872 / 1603 | 0 / 0 of 360 | 0.0 % / 0.0 % |
| 4 cameras 720p30, files 720p | (+1.52) / (+1.60) | 0.44 / 0.42 | 1431 / 1500 | 45 / 84 of 393 | **23.7 % (196 of 827)** / **65.2 % (490 of 752)** |
| 8 cameras 720p30, files 720p | (+1.57) / (+1.58) | 0.60 / 0.45 | 1553 / 1477 | 80 / 116 of 365 | **89.8 % (1256 of 1398)** / **93.0 % (1332 of 1433)** |
| 1 camera 1080p30, file 720p (scaled) | +0.35 / +0.41 | 0.31 / 0.29 | 2121 / 1531 | 0 / 0 of 360 | 0.0 % / 0.0 % |
| 4 cameras 1080p30, files 720p (scaled) | (+1.31) / (+1.40) | 0.53 / 0.70 | 2208 / 2166 | 12 / 38 of 391 | **6.9 % (62 of 904)** / **19.1 % (169 of 887)** |
| 1 camera 1080p30, file 1080p | +0.50 / +0.53 | 0.26 / 0.21 | 2575 / 2508 | 0 / 0 of 360 | 0.0 % / 0.0 % |
| 1 camera 1080p30 as I420, file 720p | +0.37 / +0.38 | 0.29 / 0.26 | 1643 / 1663 | 0 / 0 of 360 | 0.0 % / 0.0 % |
| 4 cameras 720p30 with a noisy picture | (+1.64) / (+1.69) | 0.47 / 0.44 | 800 / 1223 | 59 / 85 of 395 | **87.6 % (606 of 692)** / **86.2 % (575 of 667)** |
| 4 cameras 720p30, quiet picture, no own sound | (+1.41) / (+1.32) | 0.40 / 0.46 | 1261 / 1424 | 27 / 4 of 391 | **7.0 % (62 of 881)** / 1.0 % (9 of 932) |
| 4 cameras 720p30, quiet picture, own sound | (+1.68) / (+1.38) | 0.39 / 0.53 | 1358 / 2056 | 88 / 13 of 359 | **75.6 % (551 of 729)** / **5.1 % (47 of 929)** |
| 1 drawn source 720p, canvas path | +0.07 / +0.08 | 0.28 / 0.32 | 2385 / 2597 | 0 / 0 of 180 | 0.0 % / 0.0 % |
| 4 drawn sources 720p, canvas path | +0.30 / +0.33 | 0.21 / 0.25 | 2700 / 2700 | 65 / 69 of 179 | **36.5 % (350 of 960)** / **39.0 % (374 of 960)** |

**With a stream.** An older run on the same small PC with all 4 threads (`NTJ_CPUS=4 ./build.sh linux`). It was not checked whether other programs were busy, and the lost pictures were counted in an older way (repeats that found no room were counted too), so read them only as "fits" or "does not fit":

| case | total | draw | rest | plugin | lagged / skipped | lost pictures |
|---|---|---|---|---|---|---|
| 1 camera 720p30, file 720p | 0.71 | 0.27 | 0.43 | +0.41 | 0 / 0 of 361 | 0.0 % |
| 4 cameras 720p30, files 720p | 1.67 | 0.30 | 1.34 | +1.32 | 0 / 0 of 360 | 0.0 % |
| 8 cameras 720p30, files 720p | 3.03 | 0.33 | 2.64 | +2.62 | 0 / 0 of 361 | 0.7 % (10 of 1445) |
| 4 cameras 720p30, noisy picture | 2.51 | 0.27 | 2.25 | +2.23 | 0 / 0 of 360 | 0.0 % |
| stream alone (x264 veryfast, 6000 kbit/s) | 2.30 | 0.93 | 1.37 | +1.36 | **170** / 0 of 360 | - |
| stream + 4 cameras 720p30 | 3.43 | 0.72 | 2.68 | +1.31 | **232** / 0 of 361 | 0.0 % |
| stream + 8 cameras 720p30 | 3.76 | 0.54 | 3.16 | +1.79 | **293** / 0 of 388 | **30.7 % DOES NOT FIT** |

How to read the tables:

- **A low cost is not a fit.** The encoders run at a lower priority than OBS and fall behind first. A row that lost pictures did less work and looks cheap. Always read the cost together with the lost pictures.
- One 720p30 camera file costs 0.13 to 0.18 of a core on the server and about 0.4 on the small PC (x264 ultrafast, constant quantizer, one thread). A 1080p file costs about twice that on the server.
- A 1080p camera that sends NV12 or I420 and is scaled down to 720p costs about the same as a 720p camera.
- The picture matters: 4 files cost +0.43 with a quiet picture, +0.60 with the ordinary one and +1.21 with a noisy one. A real service is somewhere between.
- Own sound costs about 0.02 of a core for each source on the server (+0.09 for four files).
- A drawn source or scene costs about 0.05 of a core for the encoder, plus 0.2 of a core per 720p canvas for drawing in software with OBS at 30 (small PC: 0.08 and 0.4). Expect about twice that with OBS at 60 (not measured). With a graphics card that part goes to the card.
- The plugin was changed in one place after the quiet run: how it counts pictures that OBS threw away while it was late. That is a comparison of a few numbers for each picture.
- Not measured: eight 1080p cameras (the test cameras need too much memory for the container), 3, 5, 6 and 7 cameras, hardware encoders, OBS on Windows, real cameras, the multiview with real scenes or with a graphics card.

**Time for one picture, by format.** From a separate small program that is not in this repository: one core of the small PC, OBS's scaler and the hand-made routine in turns, with the pictures flushed from the processor's caches before each. Milliseconds, for an NV12 / I420 file:

| Format | 1080p to 720p, OBS's scaler | by hand | 720p to 720p, OBS's scaler | by hand |
|---|---|---|---|---|
| UYVY, YUY2 | 1.8 / 1.6 | 0.8 / 0.9 | 1.6 / 0.44 | 0.25 / 0.28 |
| YVYU | 3.2 / 2.9 | 0.8 / 0.8 | 2.5 / 2.3 | 0.25 / 0.28 |
| MJPEG (I422) | 1.4 / 1.3 | 0.7 / 0.75 | not listed | not listed |
| BGRX, BGRA | 3.2 / 3.0 | 1.5 / 1.5 | 3.6 / 3.5 | 0.73 / 0.73 |

**The switching log** (three 640x360 cameras recording, two processor threads, windows of 8 s, medians of three runs): about 8 microseconds more on OBS's window thread for each change, no extra thread, about 6 KB written in 8 s with one cut a second. The full table is in [docs/switch-log.md](docs/switch-log.md).

## Building and testing

Everything runs in Docker, in containers with 1500 MB of memory and 2 processors. Nothing is installed on the host. It needs Docker, network access and about 2.5 GB of free memory. Run one build at a time.

```bash
./build.sh                    # Linux tests, Windows DLL, installer, installer test in Wine
./build.sh linux              # tests only
./build.sh windows            # the Windows DLL and installer only
NTJ_CPUS=4 ./build.sh linux   # tests with 4 processors (adds the stream rows of the CPU table)
```

`build.sh` refuses to start when less than 2.5 GB of memory is free. Results are in `dist/` (not in git). There the zip is called `ntj-obs-capture-windows-x64.zip`; the workflow on GitHub adds the version to its name and makes the SHA-256 file. The version is in `CMakeLists.txt`.

`./build.sh linux` builds with `-Wall -Wextra -Werror` in Ubuntu 26.04 (OBS 32.1.0 packages), builds the side panel with the Qt 6 of Ubuntu and tests it without a screen (pictures in `dist/panel-pictures-linux`), then runs the unit tests, the tests of the direct path, the tests of the switching log, the test of the multiview, and the plugin in a real libobs, also with a stand-in for the side panel, and with the CPU table.

`./build.sh windows` downloads the OBS 33.0.3 sources and Windows zip, checks them against a pinned SHA-256, and only reads them. It cross-compiles the DLL with mingw-w64, checks its imports (only OBS's DLLs and Windows system DLLs) and exports, takes the side panel from `dist/panel/` and checks what it exports and imports, builds the installer with NSIS, and tries it in Wine without network: an OBS that is too old is refused, install (also without OBS), update, a plugin in use, removing only its own files.

The side panel needs Microsoft's compiler, so it is built on Windows: `pwsh src/dock/panel/build-panel.ps1` (Visual Studio 2022 with toolset 14.44, CMake; it downloads the Qt that OBS is built with and checks its SHA-256). It runs the panel's tests and writes `dist/panel/ntj-obs-capture-panel.dll`. Without this file `./build.sh windows` stops; `NTJ_WITHOUT_PANEL=1 ./build.sh windows` makes an installer without the panel.

### The packages for Linux and macOS

`packaging/` holds what makes and tries them. The scripts are the same in all NTJ plugins; `packaging/plugin.env` has the texts of this one.

- **Linux.** The last step of `./build.sh linux` makes the `.deb` and the `.tar.gz` (`packaging/linux/package.sh`). They are built on Ubuntu 26.04 with its OBS 32.1 and Qt 6.10, so that they load in that OBS and in OBS 33. The `.deb` puts the files where Ubuntu's OBS looks, and links to them under `/usr/local`, where the OBS project's own `.deb` looks. `./packaging/linux/try-in-obs.sh` installs both packages in a container with each of the two OBS versions and starts OBS.
- **macOS.** `./packaging/macos/build.sh` needs a Mac with Xcode's command line tools, CMake and Ninja. It builds against the headers of the OBS 33.0.3 source release, the libraries of its two macOS apps, and the Qt and obs-deps that OBS was built with, all checked against pinned SHA-256 numbers. Plugin and panel are universal and signed ad hoc, which is a signature without a name. `./packaging/macos/try-in-obs.sh` installs the `.pkg` and starts OBS; it is for a machine that is thrown away, because it writes OBS settings.

### Build on GitHub

Actions, "release", "Run workflow" (command line: `gh workflow run release.yml --ref <branch or tag>`). The workflow is manual only and has no automatic trigger. It runs the tests and builds the files for Windows, Linux and macOS. When all of them are built, it keeps them with the SHA-256 file as an artifact named `ntj-obs-capture-<version>-<commit>`. Then it starts the real OBS 33.0.3 with these files on Windows and on macOS (Apple Silicon and Intel); on Linux that is part of the build job. Pictures of the panel and OBS's logs are in the artifacts `obs-proof-*`. GitHub deletes the artifacts after 1 day. This is the main run: the repository is public, and GitHub's own runners are free for it. CircleCI and Codemagic (below) are the second option.

Started on a tag `vX.Y.Z` that equals the version in `CMakeLists.txt`, it also makes a draft release. Only maintainers see a draft, until one of them publishes it.

### CircleCI: Windows, and the test on macOS

`.circleci/config.yml` tests and builds for Windows and tests on macOS. It is manual only, because CircleCI minutes cost money: a push runs no job. To start it, open the project in the CircleCI web app, choose "Trigger Pipeline", pick the branch and set the parameter `target` to `windows`, `macos` or `all`. A tag `vX.Y.Z` that equals the version in `CMakeLists.txt` is started through the CircleCI API only.

- `windows`: the side panel on Windows, then the installer and zip on Linux (`./build.sh windows`, tried in Wine), then the zip in the real OBS on Windows (`src/dock/try/try-in-obs.ps1`).
- `macos`: a test only: `packaging/macos/build.sh` (build, unit tests, checks of the files), then the plugin in the real OBS on the same machine. The `.pkg` that this trial installs is not kept. Apple Silicon only: CircleCI has no Intel Mac, so there is no trial on one.

The Windows files with their SHA-256 file, and OBS's logs and the pictures of the panel of both systems, are artifacts of the jobs; treat them and the job logs as public. No release is made and the Linux packages are not built there. Cost in credits, estimated and not measured: `windows` about 700, `macos` about 2,500, `all` both together. The Free plan has 30,000 credits a month.

### Codemagic: the macOS package

`codemagic.yaml` builds the macOS package: `packaging/macos/build.sh` (build, unit tests, checks of the files) on an Apple Silicon Mac with Xcode 27.2. It keeps the unsigned `.pkg` and its SHA-256 file as artifacts, and for this plugin the pictures of the panel's tests. To start it, open the project in the Codemagic web app, choose "Start new build", pick the branch or tag and the workflow "macOS package". It is manual only, because build minutes cost money. It publishes nothing and uses no secrets. This `.pkg` is not tried in the real OBS: the CircleCI `macos` target tries a separate build of the same commit. It has not been run yet.

### Debugging with an MCP client

`tools/ntj_debug_mcp.py` is a read-only MCP server for a developer who looks into a problem with an assistant. It is not part of any package, needs Python 3 and nothing else, opens no port, starts no program and writes no file. It reads OBS's logs, the report saved with **Tools, NTJ Doctor, Save report** and the names of crash files; it cannot run the Doctor or ask a running OBS.

| Tool | What it returns |
|---|---|
| `obs_list_files` | logs, saved reports or crash files (name, size, time), newest first, in pages |
| `obs_log_summary` | OBS version and PC, which NTJ plugins loaded, counts of suspicious lines and lost frames of one log |
| `obs_log_lines` | the lines of the NTJ plugins in one log, in pages; other lines only on request |
| `doctor_report` | the saved NTJ Doctor report and how old it is |
| `switch_log_check` | the `switch-log.jsonl` of a recording: did it end, which files were cut off, lost pictures (files by name, no scene names). Start the server with `--allow <recording folder>` |

Registration: `.mcp.json` in this repository starts it for Claude Code on the PC that runs OBS. On Windows, where `python3` may not be Python, use `claude mcp add --scope local ntj-obs-debug -- py -3 -I -B <repository>\tools\ntj_debug_mcp.py`. It looks in OBS's usual configuration folder; `--obs-config <folder>` (or `NTJ_OBS_CONFIG`) names another one, for a portable OBS, and `--allow <folder>` adds a folder with logs or reports that somebody sent.

What is hidden: stream keys, tokens and server addresses that are in the settings files are replaced by their exact value, and addresses, e-mail addresses, paths and words that look like keys are removed as in a saved report. When a settings file cannot be read, every tool refuses, because it could not know what to hide. For a file under an `--allow` folder the settings files are also looked for in the folders above it. When none of them holds stream keys (a log that was sent alone), the sender's keys are not known and only the patterns hide them: the result says `secrets_known: false` and the other lines of the log are not given. **The names of sources, cameras, phones and destinations are kept**, and text from a log or a report is untrusted data. The server does not stop an assistant that has ordinary file tools from opening the settings files itself: deny it the files `ntj-vertical.json*`, `whip_output.json*` and `service.json*`.

Its tests: `python3 -I -B tests/test_debug_mcp.py` (invented keys only, no OBS and no container needed).

## What was tested

The machines of GitHub have no graphics card and no camera. "OBS starts" means: the package is installed, the real OBS runs, its log says that the plugin and the side panel are loaded, and a test module clicks through the panel.

| System | Tested | Not tested |
|---|---|---|
| Windows | OBS 33.0.3 starts on Windows Server 2022. The installer in Wine. | A real streaming PC, the installer on real Windows |
| Ubuntu 26.04 | Unit tests and all tests in a real libobs 32.1. OBS 33.0.3 (`.deb` of the OBS project) and OBS 32.1.0 (Ubuntu) start, each with the `.deb` and with the `.tar.gz`. | A desktop with Wayland or a graphics card, other distributions, other versions of Ubuntu, Flatpak |
| macOS | OBS 33.0.3 starts on macOS 15 on Apple Silicon and on Intel, with the `.pkg` installed for the user. The unit tests and the tests of the panel, on both kinds of processor (Intel also through Rosetta). On both it records a plain colour picture, with OBS's own preview switched off (see below). | A Mac with a screen and a user: the steps in System Settings, macOS 13, 14 and 26, a long session, Apple's video encoder (not used) |

**About the Mac with an Intel processor:** it is a virtual machine without a graphics card, and it is too slow for a clean recording. It is late with 15 to 27% of OBS's pictures while the plugin does nothing, and stands still for up to a second now and then. With OBS's own preview on (about 27 of the 33 ms that OBS has for a picture) and one file recorded (about 11 ms more, nearly all of it drawing; x264 took less than 1 ms), the file lost 170 of 713 pictures, and the panel said so. So this test records with the preview off (in OBS: right click on the preview, "Enable Preview"); it still lost 76 of 720. The machine with Apple Silicon lost 6 of 730. These figures are from before the multiview. With it as a second file both machines were too slow: before the plugin could end the multiview by itself, the one with Apple Silicon lost 413 of 749 pictures in both files. Now, in one run on the Intel machine, the multiview was ended after about 7 seconds. The other file went on and lost 296 of 735 in all, nearly all of them until the multiview's file was closed (33 of the last 260). So on such a machine untick the multiview. The files of scenes and drawn sources need drawing time, so a Mac or PC without a working graphics card has little room for them. How a real Mac does was not measured.

And by part:

| Part | Tested | Not tested |
|---|---|---|
| Windows DLL | Compiled, imports and exports checked. Loaded into OBS 33.0.3 on a Windows machine of GitHub without a graphics card, where it records a colour picture (canvas path, x264) | **A real streaming PC.** A camera (the direct path) on Windows. Thread priority, keeping awake and message boxes are not checked. |
| Side panel | Its own tests on Linux, Windows and macOS. In OBS 33.0.3 on the machines of GitHub: hidden at first, docked again at the next start, Start, Stop with two presses, Settings, the disk time, the label "H.264" while a file records, no folder shown, light and dark theme, and OBS works with a broken panel file | The label "H.265" with a real encoder: it is only tested with made-up states. A real PC, dragging it by hand, a later OBS |
| Installer | In Wine only | Real Windows |
| Encoders | x264; the order and the way out with a stand-in | **Quick Sync, NVENC, AMF: never run.** Their settings are from OBS's source. Expect that one of them needs a change on first use. |
| Cameras | Test cameras made by the test: many formats, sizes, rates and delays, 8 at once | Real cameras, the phone source of ntj-obs-mcam |
| Disk | A folder that cannot be written, files that never finish (a stand-in for the output); on Linux the settings and the switching table on a small file system that is full | Camera files on a disk that is really full, a disk that hangs, a full disk on Windows, eight items on a slow disk |
| Length | Short recordings | Hours |
| Multiview | Linux, real libobs with software OpenGL and a stand-in for OBS's window (`headless_test --multiview`, all 55 checks passed): 4 scenes with one drawing in each, and one test camera beside it. The trial in the real OBS records it as a second file beside a colour picture, 640x360 at 30, one scene, about 26 seconds, no graphics card: 4 of 776 pictures lost on Linux and 4 of 768 on Windows. The two Macs were too slow for it, see the Mac with an Intel processor above. | A graphics card, a real Mac, a real camera, scenes with web pages, hours. No test looks at the names and the safe areas in the picture, at the other layouts in a recorded file, or at the half rate of the multiview when the stream lags. |
| Switching log | Linux, real libobs, test cameras | OBS on Windows, a real camera, hours |
| NTJ Doctor section | Unit tests, and in a real libobs | The window in OBS on Windows |

In more detail, what `./build.sh linux` checks:

- **The side panel:** its own tests without a screen; what it is told for each state of the recorder (also the disk time, the format of each file and that no folder is in it), in unit tests; and in a real libobs with a stand-in for the panel: that reading never waits for a lock, Start, Stop and Settings, a panel that does not fit, a dock name that is taken, and that the panel goes before the files are finished when OBS closes.
- **Unit tests (without OBS):** the doctor's section (workloads, settings, measured and estimated disk, lost pictures, 8 items, nothing ticked, only the multiview, which to untick first, a round trip through the doctor's strict reader), the lost-pictures watch and its meter, which message waits while OBS streams, the H.265 chain, the guard (its allowance for a PC that lagged before, half rate, ending only with a stream, giving up, the streams of other plugins), the message queue, the message for missing sources, file names (forbidden characters, reserved names, length, equal names), sizes and rates, the encoder order with a stand-in list (the three encoders that crash OBS with pictures from memory are never offered), the disk rule, the status texts, the SSSE3 routines against plain C, the time line of the own sound, and small files on a full disk (two saves in a row change neither the file nor its `.bak`).
- **The direct path (`tests/tap_test.cpp`):** timing, rates, formats (also 4:2:2, YUY2, YVYU, UYVY and BGRA) and which way each takes, the 3:2 reduction, the conversion at the same size, upright and square cameras, sizes that do not come out even (1366x768, 2340x1080: no black line at an edge), a camera that is turned or changes its size, format or range while recorded, a deleted source, 8 cameras at once. Its pacing, also with a delay that rises for good, and a 60 fps camera at half rate.
- **The real plugin in a real libobs** (software OpenGL, a stand-in for OBS's window), with the files checked by ffprobe and ffmpeg:
  - a camera, a drawn source with sound and a scene at once: size, rate, frame counter, colours, overlay, the tone in track 2; the default settings (a 1080p60 camera gives 1280x720 at 30, 640x360 stays); "size of the source"
  - the recording does not change the main mix and does not activate scenes that are not on air
  - a source without sound as the first item, a source renamed or deleted while recording, equal names, a camera made again under its name, a camera that stops sending, nothing ticked, ticks of another collection
  - a folder that cannot be written, an encoder that does not start
  - closing OBS, changing the scene collection (the recording starts again, also when it was started by hand) and the profile while recording
  - the guard ends no file without a stream and ends one with a stream; also when only another plugin streams and its encoder falls behind. The message about it waits until that stream has ended
  - the doctor counts a camera with its raw size, also when a filter makes it smaller
  - a new start while the last files are still finishing
  - lost pictures: status, one message, the end message, also when OBS's own thread lags. The count is compared with the pictures in the decoded files, for cameras of several rates and for a drawn source, with and without overload; without overload it has as many pictures as the file, so the first and the last second are in it
  - files that are ended by force or never finish are named; a new start is refused while the disk hangs, and works when it is back; OBS gets control back in time and nothing is freed under its threads
  - `start-times.txt`, also when the disk is full at the end: the version before stays
  - the settings on a full disk: two saves in a row, the message, and the save when there is room again
  - a settings window that stays open while the profile changes, and Cancel in it; a duplicated or renamed profile while files record
  - a camera whose pictures OBS cannot convert (a stand-in lets OBS's scaler fail)
  - the process killed in the middle: the files open, as soon as OBS has written their first piece (64 KB, see [Known limits](#known-limits))
  - nothing exists before the start and after the stop, and the stop returns at once
- **The multiview:** in unit tests, that each layout has at least 8 places and that no picture is stretched or covers another. In a real libobs, from the colours in the recorded file: it is off by default and recorded when only its tick is set, red around the live scene, green around the selected one in Studio Mode, red during a fade before OBS reports the new scene, preview and program, a scene that is deleted while it records, and red around a scene that gets another name while its copy is on air. Also that scenes are held as visible and never as active, that all are let go of after the stop and when the scene collection changes, that no file is made when it is unticked, and that it gives way to 8 cameras and the status says so. With ticks of another scene collection, the status says at each start that only the multiview is recorded, and the box comes at the first start only.
- **Not in `build.sh`: the trial in the real OBS** (`tests/panel-try/`, run by the release workflow). The first start of OBS looks at the panel and the settings window, and at a start that is refused because nothing is ticked. The second start records two files, a colour source and the multiview, and checks the panel.
- **The switching log:** the table and the files, what listens to OBS in a real libobs, and the whole plugin: cuts, a fade, a camera shown for a quarter of a second, Studio Mode with a choice that goes live and one that is dropped, the setting off, a folder that cannot be written, a process that is killed. The picture numbers were compared with OBS's program picture: 0 to 2 pictures late, never early (3 once, on a PC that was overloaded on purpose). Not part of `build.sh`: `tests/run_tests.sh` runs the tests of the table also with the address, undefined-behaviour and thread checkers, and `tests/crosscheck.sh` compares the tables of the plugin and of `tools/switch_labels.py`.

## Licence

GPL-2.0-or-later. The full text of version 2 is in [LICENSE](LICENSE). You may use, change and share the plugin under version 2 of the licence, or (at your option) any later version. It comes without any warranty.

The plugin links against libobs, the core of OBS Studio, which is GPL-2.0-or-later, so the plugin has the same licence. This plugin is not made, approved or supported by the OBS Project.

The Windows files contain small parts of other projects (the runtime of the compiler and the frame of the installer). Their names and licences are in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). The installer and the zip carry that file and `LICENSE`. OBS itself and its encoders are not included: the plugin uses the ones of your OBS.
