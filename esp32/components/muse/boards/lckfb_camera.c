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
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "img_converters.h"
#include "mbedtls/base64.h"
#include "muse_ui.h"

static const char *TAG = "lckfb_cam";

#define PREVIEW_TIMEOUT_MS 60000
#define PREVIEW_FRAME_DELAY_MS 60
#define SNAPSHOT_SHOW_MS 2000

static bool s_inited;
static atomic_bool s_busy;
static atomic_bool s_preview_active;
static atomic_bool s_preview_stop_req;
static atomic_bool s_preview_after_call;

/* Zero-reinit handoff from live preview directly to lckfb_camera_capture(). */
static SemaphoreHandle_t s_handoff_sem;
static atomic_bool s_handoff_req;
static uint8_t *s_handoff_jpg;
static size_t s_handoff_len;
static uint16_t s_handoff_w;
static uint16_t s_handoff_h;

static void deinit_camera(void)
{
    if (s_inited) {
        (void)esp_camera_deinit();
        (void)lckfb_szpi_set_camera_power(false);
        s_inited = false;
    }
}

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

static void preview_task(void *arg)
{
    (void)arg;
    bool handed_off = false;
    if (ensure_init() != ESP_OK) {
        ESP_LOGW(TAG, "preview init failed");
        if (atomic_exchange(&s_handoff_req, false) && s_handoff_sem) {
            xSemaphoreGive(s_handoff_sem);
        }
        goto out;
    }

    muse_ui_camera_hint(true);
    int64_t deadline = esp_timer_get_time() + (int64_t)PREVIEW_TIMEOUT_MS * 1000;
    uint32_t frames = 0;

    while (!atomic_load(&s_preview_stop_req) && esp_timer_get_time() < deadline) {
        camera_fb_t *fb = esp_camera_fb_get();
        if (fb) {
            if (fb->format == PIXFORMAT_RGB565 && fb->buf && fb->width <= 320 && fb->height <= 240) {
                muse_ui_image_draw(0, 0, (int)fb->width, (int)fb->height, (const uint16_t *)fb->buf);
                frames++;
            }
            if (atomic_exchange(&s_handoff_req, false)) {
                /* Direct fast handoff: encode this warm frame without deinit+reinit. */
                uint8_t *jpg = NULL;
                size_t jpg_len = 0;
                if (frame2jpg(fb, 80, &jpg, &jpg_len) && jpg && jpg_len) {
                    s_handoff_jpg = jpg;
                    s_handoff_len = jpg_len;
                    s_handoff_w = (uint16_t)fb->width;
                    s_handoff_h = (uint16_t)fb->height;
                } else {
                    free(jpg);
                }
                esp_camera_fb_return(fb);
                handed_off = true;
                break;
            }
            esp_camera_fb_return(fb);
        }
        vTaskDelay(pdMS_TO_TICKS(PREVIEW_FRAME_DELAY_MS));
    }

    ESP_LOGI(TAG, "preview closed after %u frames%s",
             (unsigned)frames, handed_off ? " (fast handoff)" : "");
    muse_ui_camera_hint(false);
    if (handed_off) {
        /* Keep the exact captured frame visible for 2s as confirmation. */
        muse_ui_image_hide_after(SNAPSHOT_SHOW_MS);
    } else {
        muse_ui_image_hide();
    }

out:
    deinit_camera();
    atomic_store(&s_preview_active, false);
    atomic_store(&s_preview_stop_req, false);
    atomic_store(&s_busy, false);
    if (handed_off && s_handoff_sem) {
        xSemaphoreGive(s_handoff_sem);
    } else if (atomic_exchange(&s_handoff_req, false) && s_handoff_sem) {
        xSemaphoreGive(s_handoff_sem);
    }
    vTaskDeleteWithCaps(NULL);
}

bool lckfb_camera_preview_active(void)
{
    return atomic_load(&s_preview_active);
}

void lckfb_camera_preview_start(void)
{
    if (atomic_load(&s_preview_active) || atomic_exchange(&s_busy, true)) {
        return;
    }
    atomic_store(&s_preview_stop_req, false);
    atomic_store(&s_preview_active, true);
    if (xTaskCreateWithCaps(preview_task, "cam_prev", 6144, NULL, 3, NULL,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGW(TAG, "preview task create failed");
        atomic_store(&s_preview_active, false);
        atomic_store(&s_busy, false);
    }
}

void lckfb_camera_preview_stop(void)
{
    if (atomic_load(&s_preview_active)) {
        atomic_store(&s_preview_stop_req, true);
    }
}

void lckfb_camera_preview_toggle(void)
{
    if (atomic_load(&s_preview_active)) {
        lckfb_camera_preview_stop();
    } else {
        lckfb_camera_preview_start();
    }
}

void lckfb_camera_preview_request_after_call(void)
{
    atomic_store(&s_preview_after_call, true);
}

bool lckfb_camera_preview_pending(void)
{
    return atomic_load(&s_preview_after_call);
}

void lckfb_camera_preview_check_pending(void)
{
    if (atomic_exchange(&s_preview_after_call, false)) {
        lckfb_camera_preview_start();
    }
}

bool lckfb_camera_capture(char **jpeg_base64, const char **error)
{
    if (!jpeg_base64 || !error) {
        return false;
    }
    *jpeg_base64 = NULL;
    *error = NULL;

    /* Fast path: if live preview is running, grab its next warm frame directly
     * without paying ~1.5s for deinit + reinit. */
    if (atomic_load(&s_preview_active)) {
        if (!s_handoff_sem) {
            s_handoff_sem = xSemaphoreCreateBinary();
        }
        if (s_handoff_sem) {
            int64_t t0 = esp_timer_get_time();
            xSemaphoreTake(s_handoff_sem, 0);
            s_handoff_jpg = NULL;
            s_handoff_len = 0;
            atomic_store(&s_handoff_req, true);
            if (xSemaphoreTake(s_handoff_sem, pdMS_TO_TICKS(1500)) == pdTRUE &&
                s_handoff_jpg && s_handoff_len) {
                uint8_t *jpg = s_handoff_jpg;
                size_t jpg_len = s_handoff_len;
                uint16_t w = s_handoff_w, h = s_handoff_h;
                s_handoff_jpg = NULL;
                s_handoff_len = 0;
                char *b64 = to_base64(jpg, jpg_len);
                free(jpg);
                if (b64) {
                    int ms = (int)((esp_timer_get_time() - t0) / 1000);
                    ESP_LOGI(TAG, "photo captured (fast handoff %d ms): %ux%u -> %u B JPEG",
                             ms, (unsigned)w, (unsigned)h, (unsigned)jpg_len);
                    *jpeg_base64 = b64;
                    return true;
                }
                *error = "camera memory allocation failed";
                return false;
            }
            atomic_store(&s_handoff_req, false);
        }
        /* Fallback: stop preview cleanly before cold capture. */
        lckfb_camera_preview_stop();
        for (int i = 0; i < 30 && atomic_load(&s_busy); i++) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }

    if (atomic_exchange(&s_busy, true)) {
        *error = "camera busy";
        return false;
    }

    bool ok = false;
    if (ensure_init() != ESP_OK) {
        *error = "camera init failed";
        goto out;
    }

    /* Discard one stale frame so AEC/AWB settles after power-on. */
    camera_fb_t *stale = esp_camera_fb_get();
    if (stale) {
        esp_camera_fb_return(stale);
    }
    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb) {
        *error = "camera capture failed";
        goto out;
    }

    /* Briefly display the captured frame on the LCD so the user can confirm framing. */
    if (fb->format == PIXFORMAT_RGB565 && fb->buf && fb->width <= 320 && fb->height <= 240) {
        if (muse_ui_image_draw(0, 0, (int)fb->width, (int)fb->height, (const uint16_t *)fb->buf)) {
            muse_ui_image_hide_after(SNAPSHOT_SHOW_MS);
        }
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
    deinit_camera();
    atomic_store(&s_busy, false);
    return ok;
}

void lckfb_camera_done(void)
{
    /* Capture already powered down the sensor; nothing extra to close. */
}
