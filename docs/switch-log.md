# The switching log (data set of an ISO recording)

An ISO recording gives one file for each chosen camera or scene. The switching log is the data set that goes with them: for every moment, which of the recorded cameras was **live** (in OBS's program), which was only **selected** (in the preview of Studio Mode), whether a selection went live or was dropped again, and when. With the picture numbers in each ISO file it can teach or test a program that chooses cameras.

It is written next to the ISO files, in the folder of the recording, only when the setting **Write a switching log** is on (default: on):

| File | Written | For |
|---|---|---|
| `switch-log.jsonl` | while recording, by the session's own thread (once a second); after a crash of OBS everything up to the last second or two is there; a power cut or a crash of the system can lose more, because the log is not flushed to the disk | the raw events, in order; the source of truth |
| `switch-segments.csv` | at the end | one row for each time a camera or scene was live or selected; opens in a spreadsheet |

If OBS or the plugin stopped before `switch-segments.csv` was written, `tools/switch_labels.py segments switch-log.jsonl` builds the same table again from the log (byte for byte, for a log that is whole).

All text is UTF-8. Names come from the user and are untrusted: they are cleaned and cut (see "Names").

## Words

- **Program**: the scene in OBS's program picture (what goes to the stream and to OBS's own recording). Exactly one scene is the program at any time. With a fade the new scene counts as the program **from the start of the transition**; the row says how long the transition took.
- **Preview**: in Studio Mode, the scene that is selected and is not the program. If the preview shows the same scene as the program, the scene is not selected, and it has no preview row. But with OBS's "duplicate scene" (its default) the program is a copy, and the operator can prepare another look in the same scene: a recorded camera that he shows there and that is not on air **is selected** and gets a preview row (hidden again: dropped; taken: went live). Outside Studio Mode there is no preview.
- **Visible** means: shown in the scene (the eye in OBS's source list), in every scene and group around it, and the source is enabled. It does **not** mean that a viewer can see it: a camera that is covered by another one on top of it, made very small, moved out of the picture or fully transparent still counts. If two cameras are shown in one scene, both are live at the same time. For a data set with exactly one answer for each moment, use scenes in which only the chosen camera is shown.
- **Entity**: something that can be live or selected. A *scene* (every scene that was program or preview, recorded or not) or an *item* (a recorded camera or source that is visible in the scene). A recorded scene is one entity: a scene row with its file. A scene can also be an item inside another scene (nested): then it is live as long as it is visible in the program.
- **Row**: one entity in one state (`program` or `preview`) for one stretch of time. It goes on as long as the entity stays in that state, also when the scene around it changes: a camera that is visible in scene A and then in scene B (one cut after the other) is **one item row** and **two scene rows**.
- **Swap**: after a transition OBS (with "Swap Preview and Program") puts the old program scene in the preview. That is not a choice of the operator. Rows that start like that say `swap` in `selected_by`.

## Times

- `t_ms` is milliseconds from the start of the log, OBS's own clock (`os_gettime_ns`), at most three decimals (a microsecond). It never goes back: a time that is earlier than the one before is raised to it.
- `start_utc` and `utc` use the wall clock of the moment the log started plus the same offset, so they are as exact as the offset.
- The **picture number** of a time is exact integer arithmetic on microseconds, never floating point: picture `k` of a file that has `fps_num/fps_den` and whose picture 0 is at `t0` has the time `t0 + k * fps_den / fps_num` seconds. A row from `s` to `e` (start included, end not) holds the pictures `k` with `s <= time(k) < e`:
  `first = max(0, ceil((s - t0) * fps_num / (fps_den * 10^6)))`, `last = ceil((e - t0) * fps_num / (fps_den * 10^6)) - 1` (`s`, `e`, `t0` in microseconds), and `last` is at most `pictures - 1` if the file ended and said how many pictures it has. Both are empty if the row holds no picture (it ended before the file started, the row is shorter than one picture, the file has no pictures, or the item has no file). Picture numbers are never negative. At 29.97 fps (30000/1001) after 6 hours this is still exact (using 29.97 as a decimal number would be about 0.65 pictures off).
- A cut that is exactly at the time of a picture belongs to the new row (the picture is already the new camera).
- Times have microsecond resolution, so a cut that is within one microsecond of a picture time can fall on either side of it; the rebuilt table is identical to the written one because both use the microseconds of the log.

## switch-log.jsonl

One JSON object for each line, every line complete. Common fields: `t_ms` (number), `event` (text). Unknown events and fields must be ignored by readers.

| `event` | Fields | When |
|---|---|---|
| `start` | `log_version` (1), `utc`, `plugin_version`, `obs_version`, `collection`, `items` (list of `uuid`, `name`, `scene`), `studio_mode`, `streaming`, `recording` | first line, `t_ms` 0 |
| `program` | `scene`, `scene_uuid`, `visible` (uuids of the recorded items that are visible in that scene), `transition` (name; empty if the scene was not taken by a transition: an item was shown or hidden, Studio Mode was switched, a forced change), `transition_ms` (the length that OBS's window shows, which is not that of a quick transition, a scene's own transition, a stinger or the T-bar) | the program scene changed, or what is visible in it changed. The same look again is not written |
| `preview` | `scene`, `scene_uuid`, `visible` | the selection in Studio Mode changed |
| `transition_end` | | a transition ended (only written after a `program` with a transition longer than 0). The real length is this time minus that of the `program` line |
| `studio_mode` | `on` | Studio Mode switched; off means no preview |
| `on_air` | `streaming`, `recording` | OBS's own stream / recording started or stopped |
| `program_file` | `file` | OBS's own recording of the program started (the file to line up with) |
| `file_started` | `file`, `item` (uuid), `fps_num`, `fps_den`, `width`, `height`, `logged_ms` | the first picture of an ISO file is in. **`t_ms` is the time of picture 0**, which can be before the lines above it; `logged_ms` is when the line was written (it never goes back) |
| `file_ended` | `item`, `reason`, `pictures`, `lost` | an ISO file ended (`pictures` written, `lost` pictures that the encoder could not keep) |
| `dropped` | `lines` | the plugin's thread did not fetch the lines for a long time (disk hung) and `lines` were left out; rows of the table may be missing and a table rebuilt from this log will differ |
| `end` | `until_ms`, `rows`, `dropped_rows`, `dropped_lines` | last line. `until_ms` is when the log stopped listening (the stop was asked); the files are closed a little later, and what was live after `until_ms` is not known. `dropped_rows` is above 0 only if more than 100000 rows were made |

## switch-segments.csv

UTF-8 **with a byte order mark** (Excel needs it to read non-ASCII names), CRLF line ends, RFC 4180 quoting. Numbers use a dot as decimal separator: a spreadsheet with a comma locale should use "import text" with that setting.

| Column | Meaning |
|---|---|
| `kind` | `scene` or `item` |
| `name`, `uuid` | of the scene or item (when the row started) |
| `file` | the ISO file of the entity, empty if it is not recorded. One file for each item: if an item got a second file in the same recording, the first counts |
| `state` | `program` (live) or `preview` (selected) |
| `scene` | the scene in which the entity was visible. When the row went on through several scenes: the names in order, joined with ` \| ` (at most 16, then ` \| ...`) |
| `start_ms`, `end_ms` | log time, three decimals; the row ends when the state ends or when the stop is asked (`until_ms`). The last pictures of a file can come after that: they have no label |
| `start_utc` | wall clock of `start_ms`, `2026-12-24T09:15:02.123400Z`; empty if the log's own `utc` was not a time |
| `first_picture`, `last_picture` | pictures of the entity's own ISO file inside the row (see Times); empty if none |
| `went_live` | preview rows: `yes` if the entity was in the program at some time while it was selected (or already was), `no` if it was only selected and then dropped or the recording ended |
| `ms_to_live` | preview rows: milliseconds from the selection to the entity being in the program. `0.000` if it was already live when selected |
| `already_live` | preview rows: `yes` if the entity was live already when it was selected (for example a camera in the preview scene that is also in the program scene) |
| `selected_by` | preview rows: `operator`, or `swap` if the row only exists because OBS put the old program in the preview and the operator has not chosen anything that holds it since |
| `from_preview` | program rows: `yes` if the entity was selected (in the preview) just before it went live. A cut without a preview is `no`. Rows that go on from an earlier row (the same camera in the next scene) say what they said when they started |
| `transition`, `transition_ms` | program rows: the transition that took the scene into the program, and how long it really took (measured; the length that OBS shows if no end was seen), if the row started with a transition (empty for a row that started because something became visible) |
| `streaming`, `recording` | OBS's own outputs at the start of the row (`yes`/`no`); a change of them does not split a row |

Order: by `start_ms`, then in the order the rows started. For a preview row of Camera 2 and a program row of Camera 2 at the same time, both exist.

### The rules in short

- **Dropped for another**: preview P, then preview Q: the row of P ends at that moment with `went_live` `no`; Q begins.
- **Selected, then taken**: the program event comes while the entity is in the preview (or in the few ms before): preview row `went_live` `yes`, program row `from_preview` `yes`. OBS sends the swap's preview change and the program change in either order within microseconds; the program event and the preview event of the same switch that are less than 100 ms apart are put together.
- **Preview equals program**: the preview row of the scene (and of everything in it) ends at the moment the scene goes live.
- **Selection of a camera that is live already**: `went_live` is `yes` with `already_live` `yes` and `ms_to_live` `0.000`, also when the selected scene is dropped later. To ask whether a *choice* was taken, use the `scene` rows, or the item rows with `already_live` `no`.
- **Swap**: a preview row is a `swap` if the scene that just left the program appears in the preview during the transition or within 250 ms after it.
- **Same camera in both**: a camera that is visible in the program scene and in the preview scene has a program row and a preview row at the same time (`already_live` `yes`).
- **Studio Mode off**: all preview rows end; preview events outside Studio Mode are ignored (Studio Mode must be on first, then the preview is sent).

### Names

Every text is cut to at most 256 bytes (uuids and transition names to 64). Wrong UTF-8 becomes U+FFFD. In `switch-log.jsonl` the rest is escaped as JSON requires (`"`, `\`, control characters as `\uXXXX`, U+2028 and U+2029 too). In the CSV: control characters (line breaks, tabs) become spaces, a cell with `,` or `"` is quoted, and a cell whose first character (after spaces) is `=`, `+`, `-` or `@` gets a `'` in front, so that a spreadsheet never takes a name for a formula. The exact name is in the log.

## Example

`switch-log.jsonl` (a few lines):

```
{"t_ms":0,"event":"start","log_version":1,"utc":"2026-12-24T09:15:02.123Z","plugin_version":"1.2.0","obs_version":"33.0.3","collection":"Sunday","items":[{"uuid":"c1","name":"Camera 1","scene":false},{"uuid":"c2","name":"Camera 2","scene":false}],"studio_mode":true,"streaming":true,"recording":false}
{"t_ms":0.4,"event":"program","scene":"Wide","scene_uuid":"s1","visible":["c1"],"transition":"","transition_ms":0}
{"t_ms":812.5,"event":"file_started","logged_ms":830.2,"file":"Camera 1.mp4","item":"c1","fps_num":30,"fps_den":1,"width":1280,"height":720}
{"t_ms":4000.25,"event":"preview","scene":"Pulpit","scene_uuid":"s2","visible":["c2"]}
{"t_ms":6100,"event":"program","scene":"Pulpit","scene_uuid":"s2","visible":["c2"],"transition":"Fade","transition_ms":300}
{"t_ms":6400,"event":"preview","scene":"Wide","scene_uuid":"s1","visible":["c1"]}
{"t_ms":6400.02,"event":"transition_end"}
```

`switch-segments.csv` for it (shortened to the main columns):

```
kind,name,state,scene,start_ms,end_ms,first_picture,last_picture,went_live,ms_to_live,selected_by,from_preview,transition
item,Camera 1,program,Wide,0.400,6100.000,0,158,,,,no,
item,Camera 2,preview,Pulpit,4000.250,6100.000,,,yes,2099.750,operator,,
item,Camera 2,program,Pulpit,6100.000,12000.000,,,,,,yes,Fade
item,Camera 1,preview,Wide,6400.000,12000.000,168,335,no,,swap,,
```

Camera 1 was live for pictures 0 to 158 of `Camera 1.mp4` (its file started at 812.5 ms), Camera 2 was selected for 2.1 s before it went live by a fade, and from 6.4 s Camera 1 is in the preview only because OBS swapped it there.

## tools/switch_labels.py

Python 3, standard library only (`python3 -I tools/switch_labels.py ...`).

```
switch_labels.py labels   switch-log.jsonl [--all | --file NAME ...] [--step-ms N] [--from-ms T] [--to-ms T] [-o out.csv]
switch_labels.py segments switch-log.jsonl [-o switch-segments.csv]
switch_labels.py check    switch-log.jsonl [--strict]
```

`labels` writes one row for each picture of an ISO file (`--file` takes the file name, the item name or the item uuid; `--all` or no `--file` means every file), or one row for each `N` milliseconds from picture 0 of the file (`--step-ms 100`; N may have up to three decimals):

| Column | Meaning |
|---|---|
| `time_ms` | log time of the picture (or of the step) |
| `picture` | the picture number in that file (in a step table: the picture that is on screen at that time) |
| `file` | the ISO file |
| `label` | `live` if the file's entity is in the program at that time, else `selected` if it is in the preview, else `off`. A state that starts exactly at a time applies to that time |
| `live_scene` | the program scene |
| `next_cut_s` | seconds until the next change of the program scene (the first program is not a cut); empty after the last |
| `in_transition` | `yes` while a transition runs (from the program event until `transition_end`; only if there is none, until `transition_ms` has passed). The new scene is the live one during it |
| `selected_by` | for `selected`: `operator` or `swap` |

A table of one file ends with the last picture of the file (`file_ended` says how many) or with `until_ms`, whichever comes first (if the log has no end: with its last line). `--from-ms` and `--to-ms` cut a window out of it.

The tool reads the log twice and writes while it makes the rows: memory is only for the events (about 20 MB for 8 files of an hour at 30 fps, 864000 rows, 4 s). It checks the input: a line that is too long (over 1 MiB), not UTF-8, not JSON, with a missing or wrong field, an event before `start` or after `end`, or a time that goes back is reported with its line number and skipped (times are raised); `--strict` stops at the first. A last line that was cut by a crash is not an error. Exit code 0: fine, 1: problems were skipped, 2: the input cannot be used (no `start`, unknown `log_version`, file missing).

The same rules as in `src/switch_log.cpp` are in the tool (`tests/crosscheck.sh` rebuilds 21 random sessions and compares the tables byte for byte).

## How exact are the picture numbers (measured)

`tests/switch_log_e2e_test.cpp` records three test cameras with the real plugin in a real libobs (640x360, 30 fps; every camera writes its own picture number and an identity block in each picture), cuts the program ten times at times that are not a multiple of the picture time, reads `first_picture` of the new camera from `switch-segments.csv`, decodes that picture from the ISO file, and compares its camera picture number with the first picture of OBS's main video output that shows the new camera (raw video callback):

- **ISO picture minus program picture: 0 or +1 in most cuts, +2 at the worst** (seven runs of ten cuts on a busy two-core container: means +0.2, +0.4, +0.4, +0.5, +0.7, +1.0 and +1.1; the +2 came on the two slowest runs). Never earlier than the program. So the first picture that the log names is the picture that was on air, or one or two after it (one picture is 33 ms at 30 fps). The difference is a quantisation: the cut falls between two pictures, and OBS shows a camera 5 to 7 pictures (about 170 to 230 ms in this test) after the camera sent it (OBS's source buffer), while the time line of the ISO file is the same delayed time line (the log puts picture 0 of a file about 135 to 216 ms after the camera sent its content). The two delays are not equal to the picture, so there is no fixed offset to take out: the rule is "never early, up to two pictures late, usually 0 or 1". On a PC that is overloaded, so that OBS itself lags, it can be more: with two other programs taking the processors on purpose, one cut of thirty was 3 pictures late, and none was early. OBS's delay is also not the same for every camera and grows by a picture when pictures come late (297 and 331 ms for two cameras in one run).
- **What the labels mean**: picture `k` of an ISO file is labelled live if the camera was in OBS's program at the time that the file's time line gives it, which is the time that viewers saw it (the picture on air at the cut), not the time at which the camera captured it. For a real camera the delay of OBS's source buffer can be different; the test measures it for a camera that sends pictures from its own thread. If you need a label that is sure, ignore the pictures within one or two of a cut (`labels` writes `next_cut_s` for that).
- **Time in the log against the call**: the log stamps a cut with OBS's clock inside the call (`source_transition_start`); the stamps of ten cuts against the test's own clock differ by 0.01 to 0.16 ms.
- A file can hold one or two pictures less than the `pictures` of `file_ended` says (the last pictures are still in the encoder when the file is closed): `last_picture` of the last row can be one or two above the real last picture.
- `lost` in `file_ended` is the plugin's own count of pictures that the file lost (the number that the status window shows). For a camera file these are the pictures of the camera that the file needed and does not hold, counted at the moment they are lost; for a scene or drawn source they are counted from the clock and OBS's counters. The tests compare it with the pictures in the files (`headless_test --loss`).

## What it costs (the budget)

- Setting off: nothing is created: no handler, no thread, no memory (the test: same thread count, no file).
- Setting on: nothing for each picture (no callback of the video or audio path: only libobs signals of scenes, items and transitions are connected, and only while a log exists), nothing on a timer of its own, no thread. Work happens only when the operator, or a script, does something: a cut or transition, a camera shown or hidden (one short lock and one queued task for OBS's destroy thread, an existing thread that runs small jobs; it walks the live and selected scenes once for any number of changes made before it runs, twice after a cut to look again once the new scene is followed; about 80 microseconds a walk with 60 sources in 7 scenes: a camera that is shown for a quarter of a second is in the log), Studio Mode, OBS's recording or stream. The session's own thread, which wakes once a second anyway, fetches the new lines and appends them to the file; the table is written when the files are closed. Nothing waits for a disk on OBS's user interface, video or audio thread. Nothing is walked inside a signal of libobs, because libobs sends some of them with a scene locked, and OBS's renderer locks the same scenes in another order: OBS would freeze (the test `switch_log_obs_test` 9 does it 3000 times). And nothing is walked on OBS's user interface thread (except once at the start and once at the stop), because a walk waits while the renderer draws the scene.
- Measured (the e2e test: three 640x360 cameras recording, two cores, windows of 8 s, two or three runs of each; the numbers are medians, log off then on):

| changes a second | user interface thread, in the calls | user interface thread, whole window | process CPU in 8 s | threads | bytes written in 8 s |
|---|---|---|---|---|---|
| none (idle) | 0 and 0 ms | 18.5 and 18.6 ms | 5.2 and 5.1 s | 26 and 26 | 0 and 2 KB (start, end, table) |
| 1 (a cut) | 0.27 and 0.27 ms | 36.8 and 37.1 ms | 5.4 and 5.5 s | 26 and 26 | 0 and 6 KB |
| 100 (a camera shown and hidden) | 7.5 and 13.5 ms for 800 changes | 230 and 240 ms for 800 changes | 5.6 and 5.8 s | 26 and 26 | 0 and 137 to 203 KB |

  That is about 8 microseconds on the user interface thread for each change (the note and the queued task; the walk is on the destroy thread), below 0.1 percent of a core at 100 changes a second. The process CPU of the whole recording moves by more from run to run (0.2 to 0.6 s) than the log adds. The bytes differ at 100 changes a second because changes that come before one walk are looked at together: a camera that is shown for 10 ms only can be missing. Memory does not grow in a window (the lines that nobody fetched are capped at 4 MiB, the rows at 100000).
- If writing fails (disk full, no permission, a folder that cannot be made) the live stream and the ISO files go on: one line in OBS's log and nothing else (tested with a folder in which every name of the log is taken, and with a file system that is full when the table is written). A table that cannot be written whole is deleted again: make it from the log.

## For the part that talks to OBS

Order that works for every case above:

1. Make a `Recorder` with `Start` when the session starts (before the first file).
2. `studio_mode(on)` before `preview(...)` when Studio Mode is switched on; `preview` is ignored while it is off.
3. `program(...)` with the transition's name and duration at the start of a transition (or when OBS reports the new scene, then the times of the transition are those of OBS's event). `transition_ended` at its end. If the program event only comes at the end, call it with the same `transition_ms`: the table is right either way. The preview change of a swap may come before or after the program event.
4. `file_started` when the first picture of a file is in (with the time of picture 0, `os_gettime_ns` of that picture), `file_ended` when it ends.
5. Every few seconds (the session's tick): `take_lines()` appended to `switch-log.jsonl`. At the end: `finish(now)`, write the result to `switch-segments.csv`, then `take_lines()` once more for the `end` line.
