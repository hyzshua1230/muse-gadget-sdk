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

/* Provided by board_lckfb_szpi_esp32s3.c (PCA9557 IO2 active-low PWDN). */
esp_err_t lckfb_szpi_set_camera_power(bool on);

/* Takes one QVGA photo on the LCKFB SZPI DVP camera, encodes it as a malloc'd
 * base64 JPEG string, and writes it to *jpeg_base64. */
bool lckfb_camera_capture(char **jpeg_base64, const char **error);
void lckfb_camera_done(void);

#ifdef __cplusplus
}
#endif
