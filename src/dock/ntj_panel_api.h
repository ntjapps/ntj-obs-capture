/* The C interface between a plugin and its side panel DLL.
 *
 * On Windows the plugin is built with mingw-w64 and the panel with Microsoft's compiler, so only plain data of fixed size
 * crosses it: nothing that one side allocates is freed by the other, and no C++ exception passes. Texts are UTF-8 and
 * always end with a 0. A change of anything here needs a new NTJ_PANEL_ABI. */
#ifndef NTJ_PANEL_API_H
#define NTJ_PANEL_API_H

#include <stddef.h>
#include <stdint.h>

#define NTJ_PANEL_ABI 1u
#define NTJ_PANEL_ROWS 8

/* The colour of a part of the panel. The words next to it say the same. */
enum { NTJ_NEUTRAL = 0, NTJ_GOOD = 1, NTJ_BUSY = 2, NTJ_WARN = 3, NTJ_BAD = 4 };

typedef struct {
	int32_t level;
	char name[128];
	char state[96];
	char detail[256];
} ntj_panel_row;

typedef struct {
	uint32_t size; /* sizeof(ntj_panel_state), set by the one who fills it */
	int32_t level; /* of the headline */
	char headline[64];
	char summary[256];
	char warning[512]; /* empty: no warning box */
	char note[256];
	int32_t can_start, can_stop;
	uint32_t row_count;
	ntj_panel_row rows[NTJ_PANEL_ROWS];
} ntj_panel_state;

/* What the panel may do. All of it is called on OBS's window thread. */
typedef struct {
	uint32_t abi, size; /* NTJ_PANEL_ABI and sizeof(ntj_panel_host) */
	void *ctx;
	int32_t (*read)(void *ctx, ntj_panel_state *out); /* 1: filled. 0: busy, keep the old picture */
	void (*start)(void *ctx);
	void (*stop)(void *ctx);
	void (*open_settings)(void *ctx);
} ntj_panel_host;

/* What the panel DLL exports (C names, the normal calling convention of x64). */
typedef uint32_t (*ntj_panel_abi_fn)(void);
typedef void *(*ntj_panel_create_fn)(const ntj_panel_host *host); /* a QWidget*, or NULL */
typedef void (*ntj_panel_detach_fn)(void); /* stops the timer and forgets the host */

/* Both compilers must lay the structures out the same way. */
#ifdef __cplusplus
static_assert(sizeof(ntj_panel_row) == 484, "layout of ntj_panel_row");
static_assert(offsetof(ntj_panel_row, state) == 132, "layout of ntj_panel_row");
static_assert(sizeof(ntj_panel_state) == 4980, "layout of ntj_panel_state");
static_assert(offsetof(ntj_panel_state, warning) == 328, "layout of ntj_panel_state");
static_assert(offsetof(ntj_panel_state, can_start) == 1096, "layout of ntj_panel_state");
static_assert(offsetof(ntj_panel_state, rows) == 1108, "layout of ntj_panel_state");
static_assert(sizeof(ntj_panel_host) == 48, "layout of ntj_panel_host");
static_assert(offsetof(ntj_panel_host, read) == 16, "layout of ntj_panel_host");
#endif

#endif
