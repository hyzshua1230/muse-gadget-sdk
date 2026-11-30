/*
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Board-level PCA9557 IO2 power control implemented in board_lckfb_szpi_esp32s3.c. */
esp_err_t lckfb_szpi_set_camera_power(bool on);

/* Capture one QVGA JPEG frame, base64-encoded (caller frees *jpeg_base64). */
bool lckfb_camera_capture(char **jpeg_base64, const char **error);

/* Called by muse_photo_note after capture finishes. */
void lckfb_camera_done(void);

/* Full-screen live viewfinder on the 320x240 LCD (tap screen to close). */
bool lckfb_camera_preview_active(void);
void lckfb_camera_preview_start(void);
void lckfb_camera_preview_stop(void);
void lckfb_camera_preview_toggle(void);
enum { LCKFB_COLOR_NONE, LCKFB_COLOR_RED, LCKFB_COLOR_GREEN, LCKFB_COLOR_BLUE,
       LCKFB_COLOR_RETRY };
bool lckfb_camera_color_start(int target);
int lckfb_camera_color_target(void);
bool lckfb_camera_color_sample(void);
int lckfb_camera_color_result(void);
/* Defer preview start until the active voice call releases TLS/audio RAM. */
void lckfb_camera_preview_request_after_call(void);
bool lckfb_camera_preview_pending(void);
void lckfb_camera_preview_check_pending(void);

#ifdef __cplusplus
}
#endif
