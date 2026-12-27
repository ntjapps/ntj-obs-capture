// The multiview as a source that can be recorded: preview, program and the scenes in one picture, the live scene in a red box
// and the selected one in a green box. OBS draws its own multiview straight into a window and gives plugins no way to read it,
// so this draws one like it, with the layout, the names and the safe areas that are chosen in OBS's settings.
//
// It exists only while it is recorded. The scenes are held as "showing", never as active, so that their cameras send pictures
// and nothing changes on air. The program is OBS's finished picture, which is not drawn a second time.
#pragma once

#include <obs.h>

namespace ntjc {
namespace multiview {

constexpr const char *kName = "Multiview";

// At load, on OBS's user interface thread: the source type; remembers the thread.
void register_source();
// A private source of the size of OBS's canvas; null when OBS has no video. Release it after close().
obs_source_t *create();
// The scenes were changed, cut, selected or renamed. On OBS's user interface thread. Costs nothing while no multiview exists.
void refresh();
// Lets go of all scenes at once. The source draws only black afterwards. A picture that is being drawn just now
// keeps them until it is finished. Safe to call again.
void close(obs_source_t *source);
// The same for every multiview: for recordings that are given up because the disk does not answer.
void close_all();
// The scenes are drawn anew for every `frames` frames of OBS (at first: for each).
void draw_every(obs_source_t *source, uint32_t frames);
// Calls `cb` for each scene that is shown.
void each_scene(obs_source_t *source, void (*cb)(obs_source_t *scene, void *param), void *param);

} // namespace multiview
} // namespace ntjc
