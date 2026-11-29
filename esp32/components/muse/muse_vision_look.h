#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Queue a hands-free camera snapshot + vision Q&A ("看一眼就回答").
 * Safe to call from any task (voice call callback, console, UI). */
void muse_vision_look_request(const char *prompt);

/* Queue a spoken voice reminder with mouth lip-sync (e.g. Pomodoro rest alert).
 * Safe to call from any task (LVGL timer, console). */
void muse_vision_speak_request(const char *text, bool celebratory_chime);

/* True when a look or speak request is waiting for the voice task. */
bool muse_vision_has_pending(void);

/* Run pending look/speak work on the voice task.
 * Returns true if a native Muse Hatch multimodal turn was started and the
 * caller (`voice_task`) should immediately drive `hatch_reply()`. */
bool muse_vision_run_pending(bool after_call, bool (*should_abort)(void));

#ifdef __cplusplus
}
#endif
