/*
 * Jelly5 - PS VR2 support.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Jelly5's own interface, and its player, shown in the PS VR2: the picture the
 * app draws for the TV is projected per eye onto a curved screen in a dim room
 * that takes its light from that screen. Hold R3 to go in or out; tap R3 to
 * face the screen again.
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct jelly5_vr_probe_result {
    int loaded;          /* both libraries found and their table matched */
    const char *table;   /* "11.60", "13.60", "dlsym" or NULL */
    int init_rc;         /* sceHmd2Initialize */
    int open_rc;         /* sceHmd2Open: a handle (>= 0) or an error */
    unsigned status;     /* device status: 0 connected, 2 unplugged */
    int worn;
    int lens_mm;
    float fov[4];        /* tangents: out, in, up, down */
} jelly5_vr_probe_result;

/* Runs once (opens and closes Hmd2, nothing in the headset); later calls
 * return the first result. 0 when Hmd2 opened. Remembers the user. */
int jelly5_vr_probe(int user_id, jelly5_vr_probe_result *out);

/* Render thread, once per controller poll: hold R3 (0.8 s) toggles VR, a tap
 * recentres while in VR. R3 is taken out of `pressed`. */
void jelly5_vr_input(uint32_t *pressed, uint32_t held);
/* The PS VR2 Sense controllers (once the headset is set up): their buttons
 * in scePad's bits, and their sticks (left x, y, right x, y; 128 the
 * centre). 1 when one is connected. */
int  jelly5_vr_controllers(uint32_t *buttons, uint8_t sticks[4]);

int  jelly5_vr_active(void);
/* 1 once a PS VR2 has been found this session (its settings are shown then). */
int  jelly5_vr_seen(void);
/* Development builds: what is on screen, for the headset frames sent to the
 * Mac (a change sends one once it has drawn in). */
void jelly5_vr_shot_label(const char *label);
/* 1 VR started, 2 stopped, 3 a start failed (reason: what failed), 0 none
 * since the last call. */
int  jelly5_vr_take_event(const char **reason);
/* What a failed start's reason comes to: 1 no headset, 2 no memory, 0 other
 * (its error code, "0x...", in *code; the whole reason is in the log). */
int  jelly5_vr_reason_kind(const char *reason, const char **code);
int  jelly5_vr_start(void);
void jelly5_vr_stop(void);
/* Before drawing a frame while active: waits for the headset's 60 Hz slot and
 * fetches the pose to draw it with. */
void jelly5_vr_begin_frame(void);
void jelly5_vr_recenter(void);
/* 1 when the headset went on or off the head since the last call; *worn is
 * whether it is on now. */
int  jelly5_vr_take_worn_change(int *worn);
/* Once a loop pass (render thread, between frames): with `enabled`, the
 * headset going on starts VR and coming off ends it. */
void jelly5_vr_auto(int enabled);

/* The player: a film is on (the big screen, the lights down) and how its
 * picture holds the two eyes: 0 one picture, 1 side by side, 2 over/under. */
void jelly5_vr_set_cinema(int on);
void jelly5_vr_set_stereo(int layout);
/* Jellyfin's Video3DFormat as a layout (HalfSideBySide -> 1 ...). */
int  jelly5_vr_stereo_of(const char *video3d);
/* A VR film's projection from markers in its name: 180, 360 or 0 (a screen). */
int  jelly5_vr_projection_of(const char *name);

#ifdef __cplusplus
}
#endif
