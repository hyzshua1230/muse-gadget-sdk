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

#include "lckfb_camera.h"

#include <stdatomic.h>
#include <stdlib.h>

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_camera.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "img_converters.h"
#include "mbedtls/base64.h"

static const char *TAG = "lckfb_cam";

static bool s_inited;
static atomic_bool s_busy;

static esp_err_t ensure_init(void)
{
    if (s_inited) {
        return ESP_OK;
    }
    esp_err_t err = lckfb_szpi_set_camera_power(true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "camera power on failed: %s", esp_err_to_name(err));
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(50));

    camera_config_t cfg = {
        .pin_pwdn = GPIO_NUM_NC,
        .pin_reset = GPIO_NUM_NC,
        .pin_xclk = GPIO_NUM_5,
        .pin_sccb_sda = -1,            /* reuse board's initialized I2C_NUM_1 */
        .pin_sccb_scl = GPIO_NUM_2,
        .sccb_i2c_port = 1,
        .pin_d7 = GPIO_NUM_9,
        .pin_d6 = GPIO_NUM_4,
        .pin_d5 = GPIO_NUM_6,
        .pin_d4 = GPIO_NUM_15,
        .pin_d3 = GPIO_NUM_17,
        .pin_d2 = GPIO_NUM_8,
        .pin_d1 = GPIO_NUM_18,
        .pin_d0 = GPIO_NUM_16,
        .pin_vsync = GPIO_NUM_3,
        .pin_href = GPIO_NUM_46,
        .pin_pclk = GPIO_NUM_7,
        .xclk_freq_hz = 8000000,       /* 8 MHz keeps PSRAM DMA reliable alongside Wi-Fi/audio */
        .ledc_timer = LEDC_TIMER_2,
        .ledc_channel = LEDC_CHANNEL_2,
        .pixel_format = PIXFORMAT_RGB565,
        .frame_size = FRAMESIZE_QVGA,
        .jpeg_quality = 12,
        .fb_count = 1,
        .fb_location = CAMERA_FB_IN_PSRAM,
        .grab_mode = CAMERA_GRAB_WHEN_EMPTY,
    };

    /* Use ESP32-S3 LCD_CAM PSRAM DMA directly into the PSRAM frame buffer so
     * we do not need a 32 KB contiguous internal DMA buffer while Wi-Fi/audio
     * are active. */
    (void)esp_camera_set_psram_mode(true);
    err = esp_camera_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_camera_init failed: %s", esp_err_to_name(err));
        (void)lckfb_szpi_set_camera_power(false);
        return err;
    }

    sensor_t *s = esp_camera_sensor_get();
    if (s) {
        if (s->id.PID == GC0308_PID) {
            s->set_hmirror(s, 0);
        }
        ESP_LOGI(TAG, "camera ready: PID=0x%04x", s->id.PID);
    }
    s_inited = true;
    return ESP_OK;
}

static char *to_base64(const uint8_t *jpg, size_t len)
{
    size_t out_cap = ((len + 2) / 3) * 4 + 1;
    char *out = heap_caps_malloc_prefer(out_cap, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
    if (!out) {
        return NULL;
    }
    size_t olen = 0;
    if (mbedtls_base64_encode((unsigned char *)out, out_cap, &olen, jpg, len) != 0) {
        free(out);
        return NULL;
    }
    out[olen] = '\0';
    return out;
}

bool lckfb_camera_capture(char **jpeg_base64, const char **error)
{
    if (!jpeg_base64 || !error) {
        return false;
    }
    *jpeg_base64 = NULL;
    *error = NULL;
    if (atomic_exchange(&s_busy, true)) {
        *error = "camera busy";
        return false;
    }

    bool ok = false;
    if (ensure_init() != ESP_OK) {
        *error = "camera init failed";
        goto out;
    }

    /* Discard one stale frame so AEC/AWB settles after idle. */
    camera_fb_t *stale = esp_camera_fb_get();
    if (stale) {
        esp_camera_fb_return(stale);
    }
    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb) {
        *error = "camera capture failed";
        goto out;
    }

    uint8_t *jpg = NULL;
    size_t jpg_len = 0;
    bool converted = frame2jpg(fb, 80, &jpg, &jpg_len);
    size_t w = fb->width, h = fb->height;
    esp_camera_fb_return(fb);
    if (!converted || !jpg || !jpg_len) {
        free(jpg);
        *error = "jpeg encode failed";
        goto out;
    }

    char *b64 = to_base64(jpg, jpg_len);
    free(jpg);
    if (!b64) {
        *error = "camera memory allocation failed";
        goto out;
    }

    ESP_LOGI(TAG, "photo captured: %ux%u -> %u B JPEG", (unsigned)w, (unsigned)h, (unsigned)jpg_len);
    *jpeg_base64 = b64;
    ok = true;

out:
    if (s_inited) {
        (void)esp_camera_deinit();
        (void)lckfb_szpi_set_camera_power(false);
        s_inited = false;
    }
    atomic_store(&s_busy, false);
    return ok;
}

void lckfb_camera_done(void)
{
    /* Keep sensor initialized for fast subsequent captures. */
}
