#pragma once

#include <stdbool.h>
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef const lv_font_t *(*muse_cyber_desk_font_fn_t)(const char *text);

/* Build the Cyber Desk tile at column (0, 0) of the main tileview (right-swipe from face). */
lv_obj_t *muse_cyber_desk_build(lv_obj_t *tv, muse_cyber_desk_font_fn_t font_for);

/* Return the Cyber Desk tile object (or NULL if not built). */
lv_obj_t *muse_cyber_desk_tile(void);

/* Notify visibility changes when user swipes to/from the Cyber Desk tile. */
void muse_cyber_desk_set_visible(bool visible);
bool muse_cyber_desk_is_visible(void);

/* Periodic tick called from LVGL frame_tick (~30 Hz; internally throttled to 4 Hz). */
void muse_cyber_desk_tick(void);

/* Keep screen awake while viewing Cyber Desk or running an active Pomodoro on USB power. */
bool muse_cyber_desk_keep_awake(void);

/* Pomodoro & weather controls (callable from UI, voice commands, or serial console). */
void muse_cyber_desk_pomo_start(void);
void muse_cyber_desk_pomo_pause_toggle(void);
void muse_cyber_desk_pomo_set_paused(bool paused);
void muse_cyber_desk_pomo_reset(void);
void muse_cyber_desk_pomo_set_minutes(int mins);
void muse_cyber_desk_pomo_cycle_preset(void);
void muse_cyber_desk_pomo_demo_seconds(int seconds);
void muse_cyber_desk_refresh_weather(void);
void muse_cyber_desk_status_json(char *out, size_t cap);

#ifdef __cplusplus
}
#endif
