#include "muse_vision_look.h"

#include "sdkconfig.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "mbedtls/platform_util.h"
#include "nvs.h"

#include "muse_qwen_tts.h"

extern "C" {
#include "muse_audio.h"
#include "muse_cyber_desk.h"
#include "muse_board.h"
#include "muse_chat.h"
#include "muse_motion.h"
#include "muse_settings.h"
#include "muse_state.h"
#include "muse_ui.h"
#include "muse_wakeword_glue.h"
}

#if CONFIG_MUSE_LCKFB_CAMERA
#include "boards/lckfb_camera.h"
#endif

static const char *TAG = "muse_vision";

static portMUX_TYPE s_req_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_look_pending = false;
static char s_look_prompt[256];

static bool s_speak_pending = false;
static bool s_speak_chime = false;
static char s_speak_text[256];

static uint32_t s_tts_seq = 0;

extern "C" void muse_vision_look_request(const char *prompt)
{
    portENTER_CRITICAL(&s_req_lock);
    if (prompt && prompt[0]) {
        strlcpy(s_look_prompt, prompt, sizeof(s_look_prompt));
    } else {
        strlcpy(s_look_prompt, "请用一两句简短自然的口语化中文告诉我你眼前看到了什么。", sizeof(s_look_prompt));
    }
    s_look_pending = true;
    portEXIT_CRITICAL(&s_req_lock);
    muse_state_nudge();
}

extern "C" void muse_vision_speak_request(const char *text, bool celebratory_chime)
{
    if (!text || !text[0]) {
        return;
    }
    portENTER_CRITICAL(&s_req_lock);
    strlcpy(s_speak_text, text, sizeof(s_speak_text));
    s_speak_chime = celebratory_chime;
    s_speak_pending = true;
    portEXIT_CRITICAL(&s_req_lock);
    muse_state_nudge();
}

extern "C" bool muse_vision_has_pending(void)
{
    portENTER_CRITICAL(&s_req_lock);
    bool pending = s_look_pending || s_speak_pending;
    portEXIT_CRITICAL(&s_req_lock);
    return pending;
}

struct capture_job_t {
    char prompt[256]{};
    bool try_qwen_fallback{false};
    char *jpeg_b64{nullptr};
    char qwen_reply[512]{};
    char err[64]{};
    std::atomic<bool> cancelled{false};
    std::atomic<bool> captured{false};
    std::atomic<int> done{0};   /* 1 = jpeg ready for Muse VM, 2 = qwen_reply ready, -1 = error */
};

static bool try_dashscope_vl(const char *prompt, const char *jpeg_b64, size_t b64_len,
                             char *out_reply, size_t reply_cap, int *out_http_status,
                             const std::atomic<bool> &cancelled)
{
    *out_http_status = 0;
    nvs_handle_t nvs;
    char key[240] = {};
    size_t klen = sizeof(key);
    if (nvs_open("muse_qwen", NVS_READONLY, &nvs) != ESP_OK) return false;
    bool has_key = nvs_get_str(nvs, "api_key", key, &klen) == ESP_OK && klen > 1;
    nvs_close(nvs);
    if (!has_key) {
        mbedtls_platform_zeroize(key, sizeof(key));
        return false;
    }

    cJSON *pjson = cJSON_CreateString(prompt);
    char *esc = pjson ? cJSON_PrintUnformatted(pjson) : nullptr;
    cJSON_Delete(pjson);
    if (!esc) {
        mbedtls_platform_zeroize(key, sizeof(key));
        return false;
    }

    static const char k_head[] =
        "{\"model\":\"qwen-vl-plus\",\"input\":{\"messages\":["
        "{\"role\":\"system\",\"content\":[{\"text\":\"你是桌面小黑猫助手Muse。根据用户问题和照片，用简短自然的中文回答，不使用星号。读字时保留原文，翻译时给出中文含义。画面模糊或文字看不清时直接说明，请用户靠近或补光，不猜测。\"}]},"
        "{\"role\":\"user\",\"content\":[{\"image\":\"data:image/jpeg;base64,";
    static const char k_mid[] = "\"},{\"text\":";
    static const char k_tail[] = "}]}]}}";

    size_t bcap = sizeof(k_head) + b64_len + sizeof(k_mid) + strlen(esc) + sizeof(k_tail) + 16;
    char *body = static_cast<char *>(heap_caps_malloc(bcap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    char *rbuf = static_cast<char *>(heap_caps_calloc(1, 8192, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!body || !rbuf) {
        cJSON_free(esc);
        mbedtls_platform_zeroize(key, sizeof(key));
        free(body);
        free(rbuf);
        return false;
    }
    int blen = snprintf(body, bcap, "%s%s%s%s%s", k_head, jpeg_b64, k_mid, esc, k_tail);
    cJSON_free(esc);

    esp_http_client_config_t cfg = {};
    cfg.url = "https://dashscope.aliyuncs.com/api/v1/services/aigc/multimodal-generation/generation";
    cfg.method = HTTP_METHOD_POST;
    cfg.timeout_ms = 12000;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.buffer_size = 2048;
    cfg.buffer_size_tx = 2048;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    char auth[280];
    snprintf(auth, sizeof(auth), "Bearer %s", key);
    mbedtls_platform_zeroize(key, sizeof(key));

    int rused = 0;
    if (client) {
        esp_http_client_set_header(client, "Content-Type", "application/json");
        esp_http_client_set_header(client, "Authorization", auth);
        if (!cancelled.load() && esp_http_client_open(client, blen) == ESP_OK) {
            int woff = 0;
            while (woff < blen && !cancelled.load()) {
                int w = esp_http_client_write(client, body + woff, blen - woff);
                if (w <= 0) break;
                woff += w;
            }
            if (woff == blen && !cancelled.load()) {
                esp_http_client_fetch_headers(client);
                *out_http_status = esp_http_client_get_status_code(client);
                while (rused < 8190 && !cancelled.load()) {
                    int r = esp_http_client_read(client, rbuf + rused, 8190 - rused);
                    if (r <= 0) break;
                    rused += r;
                }
                rbuf[rused] = '\0';
            }
        }
        esp_http_client_cleanup(client);
    }
    mbedtls_platform_zeroize(auth, sizeof(auth));
    free(body);

    bool ok = false;
    if (!cancelled.load() && *out_http_status == 200 && rused > 0) {
        cJSON *root = cJSON_Parse(rbuf);
        cJSON *output = cJSON_GetObjectItem(root, "output");
        cJSON *choices = cJSON_GetObjectItem(output ? output : root, "choices");
        if (cJSON_IsArray(choices) && cJSON_GetArraySize(choices) > 0) {
            cJSON *msg = cJSON_GetObjectItem(cJSON_GetArrayItem(choices, 0), "message");
            cJSON *cnt = cJSON_GetObjectItem(msg, "content");
            const char *ans = cJSON_IsString(cnt) ? cnt->valuestring :
                (cJSON_IsArray(cnt) && cJSON_GetArraySize(cnt) > 0) ?
                cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(cnt, 0), "text")) : nullptr;
            if (ans && ans[0]) {
                strlcpy(out_reply, ans, reply_cap);
                ok = true;
            }
        }
        cJSON_Delete(root);
    }
    free(rbuf);
    return ok;
}

static void capture_worker(void *arg)
{
    auto *job = static_cast<capture_job_t *>(arg);
#if !CONFIG_MUSE_LCKFB_CAMERA
    strlcpy(job->err, "摄像头未启用", sizeof(job->err));
    job->done.store(-1);
#else
    const char *cam_err = nullptr;
    int64_t t0 = esp_timer_get_time();
    bool ok = lckfb_camera_capture(&job->jpeg_b64, &cam_err);
    lckfb_camera_done();
    if (ok && job->jpeg_b64) {
        job->captured.store(true);
        size_t b64_len = strlen(job->jpeg_b64);
        int ms = (int)((esp_timer_get_time() - t0) / 1000);
        ESP_LOGI(TAG, "look snapshot captured in %d ms (b64=%u B)", ms, (unsigned)b64_len);
        if (job->cancelled.load()) {
            free(job->jpeg_b64);
            job->jpeg_b64 = nullptr;
            job->done.store(-1);
            vTaskDeleteWithCaps(nullptr);
            return;
        }
        if (job->try_qwen_fallback) {
            int http_st = 0;
            if (try_dashscope_vl(job->prompt, job->jpeg_b64, b64_len,
                                 job->qwen_reply, sizeof(job->qwen_reply), &http_st, job->cancelled)) {
                free(job->jpeg_b64);
                job->jpeg_b64 = nullptr;
                job->done.store(2);
                vTaskDeleteWithCaps(nullptr);
                return;
            }
            ESP_LOGW(TAG, "Muse offline & Qwen-VL fallback returned HTTP %d", http_st);
            free(job->jpeg_b64);
            job->jpeg_b64 = nullptr;
            strlcpy(job->err, "Muse服务离线，请稍后重试", sizeof(job->err));
            job->done.store(-1);
            vTaskDeleteWithCaps(nullptr);
            return;
        }
        job->done.store(1);
    } else {
        free(job->jpeg_b64);
        job->jpeg_b64 = nullptr;
        strlcpy(job->err, cam_err ? cam_err : "拍照失败，请重试", sizeof(job->err));
        job->done.store(-1);
    }
#endif
    vTaskDeleteWithCaps(nullptr);
}

static void speak_text_on_voice_task(const char *text, bool (*should_abort)(void), bool show_face)
{
    if (show_face) {
        muse_ui_image_hide();
        muse_board->display_lock(-1);
        muse_ui_show_face();
        muse_board->display_unlock();
    }
    muse_state_set_asleep(false);
    muse_state_poke();
    muse_state_set_caption("%s", text);

    bool can_speak = false;
#if CONFIG_MUSE_QWEN_TTS
    can_speak = muse_settings_speaker_on() && muse_settings_volume() > 0 &&
                !muse_motion_quiet() && muse_qwen_tts_ready();
#endif
    if (!can_speak) {
        muse_state_set_mode(MUSE_MODE_SPEAKING);
        int64_t until = esp_timer_get_time() + 3500000LL;
        while (esp_timer_get_time() < until) {
            if (should_abort && should_abort()) break;
            vTaskDelay(pdMS_TO_TICKS(40));
        }
        muse_state_make_happy();
        muse_state_set_mode(MUSE_MODE_IDLE);
        return;
    }

#if CONFIG_MUSE_QWEN_TTS
    uint32_t gen = 0x70000000u | (++s_tts_seq & 0x0fffffffu);
    muse_qwen_tts_cancel();
    vTaskDelay(pdMS_TO_TICKS(20));
    if (!muse_qwen_tts_start(text, gen)) {
        muse_state_make_happy();
        muse_state_set_mode(MUSE_MODE_IDLE);
        return;
    }

    int16_t *pcm24 = nullptr;
    size_t frames24 = 0;
    int res = 0;
    int64_t wait_deadline = esp_timer_get_time() + 15000000LL;
    while (res == 0 && esp_timer_get_time() < wait_deadline) {
        if (should_abort && should_abort()) {
            muse_qwen_tts_cancel();
            muse_state_set_mode(MUSE_MODE_IDLE);
            return;
        }
        res = muse_qwen_tts_result(gen, &pcm24, &frames24);
        if (res == 0) {
            vTaskDelay(pdMS_TO_TICKS(25));
        }
    }
    if (res <= 0 || !pcm24 || frames24 < 3) {
        muse_qwen_tts_cancel();
        free(pcm24);
        muse_state_make_happy();
        muse_state_set_mode(MUSE_MODE_IDLE);
        return;
    }

    /* Resample 24 kHz mono PCM16 -> 16 kHz mono PCM16 (exact 3:2 ratio) with lip-sync. */
    muse_state_set_mode(MUSE_MODE_SPEAKING);
    int16_t chunk16[MUSE_AUDIO_CHUNK];
    static const int16_t silence[MUSE_AUDIO_CHUNK] = {};
    size_t out_total = (frames24 * 2) / 3;
    size_t out_pos = 0;

    while (out_pos < out_total) {
        if (should_abort && should_abort()) {
            break;
        }
        size_t n = out_total - out_pos;
        if (n > MUSE_AUDIO_CHUNK) n = MUSE_AUDIO_CHUNK;
        for (size_t i = 0; i < n; i++) {
            size_t idx = out_pos + i;
            size_t s0 = (idx * 3) / 2;
            if (s0 + 1 < frames24 && ((idx * 3) & 1)) {
                chunk16[i] = (int16_t)(((int32_t)pcm24[s0] + (int32_t)pcm24[s0 + 1]) / 2);
            } else if (s0 < frames24) {
                chunk16[i] = pcm24[s0];
            } else {
                chunk16[i] = 0;
            }
        }
        muse_state_set_level(muse_audio_level(chunk16, n));
        muse_state_set_progress((float)(out_pos + n) / (float)(out_total ? out_total : 1));
        muse_audio_write(chunk16, n);
        out_pos += n;
    }

    free(pcm24);
    muse_audio_write(silence, MUSE_AUDIO_CHUNK);
    muse_state_set_level(0);
    muse_state_set_progress(0);
    muse_state_make_happy();
    muse_state_set_mode(MUSE_MODE_IDLE);
#endif
}

extern "C" bool muse_vision_run_pending(bool after_call, bool (*should_abort)(void))
{
    bool do_look = false;
    bool do_speak = false;
    bool chime = false;
    char prompt[256] = {};
    char speak_buf[256] = {};

    portENTER_CRITICAL(&s_req_lock);
    if (s_look_pending) {
        do_look = true;
        s_look_pending = false;
        strlcpy(prompt, s_look_prompt, sizeof(prompt));
    } else if (s_speak_pending) {
        do_speak = true;
        chime = s_speak_chime;
        s_speak_pending = false;
        strlcpy(speak_buf, s_speak_text, sizeof(speak_buf));
    }
    portEXIT_CRITICAL(&s_req_lock);

    if (!do_look && !do_speak) {
        return false;
    }

    if (after_call) {
        vTaskDelay(pdMS_TO_TICKS(250));
    }

    muse_wakeword_set_playback(true);
    muse_state_set_asleep(false);
    muse_state_poke();

    if (do_speak) {
        muse_state_make_happy();
        if (chime && muse_settings_speaker_on() && muse_settings_volume() > 0 && !muse_motion_quiet()) {
            muse_audio_chirp(2);
        }
        speak_text_on_voice_task(speak_buf, should_abort, !muse_cyber_desk_is_visible());
        muse_wakeword_set_playback(false);
        return false;
    }

    /* Hands-free Look & Answer: snap 320x240 photo -> send native Muse VM multimodal photo turn! */
    muse_board->display_lock(-1);
    muse_ui_show_face();
    muse_board->display_unlock();
    muse_state_set_mode(MUSE_MODE_THINKING);
    muse_state_set_caption("正在拍照，请保持稳定...");
    if (muse_settings_speaker_on() && muse_settings_volume() > 0 && !muse_motion_quiet()) {
        muse_audio_chirp(1);
    }

    auto *job = static_cast<capture_job_t *>(heap_caps_calloc(1, sizeof(capture_job_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!job) {
        muse_state_set_mode(MUSE_MODE_IDLE);
        muse_state_set_caption("内存不足");
        muse_wakeword_set_playback(false);
        return false;
    }
    new (job) capture_job_t();
    strlcpy(job->prompt, prompt, sizeof(job->prompt));
    muse_hatch_status_t hst;
    muse_hatch_status(&hst);
    job->try_qwen_fallback = (hst.state != MUSE_HATCH_REACHABLE);

    if (xTaskCreateWithCaps(capture_worker, "look_cap", 12288, job, 4, nullptr,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        job->~capture_job_t();
        heap_caps_free(job);
        muse_state_set_mode(MUSE_MODE_IDLE);
        muse_state_set_caption("拍照启动失败");
        muse_wakeword_set_playback(false);
        return false;
    }

    bool cancelled = false;
    bool identifying = false;
    while (job->done.load() == 0) {
        if (!cancelled && should_abort && should_abort()) {
            cancelled = true;
            job->cancelled.store(true);
#if CONFIG_MUSE_LCKFB_CAMERA
            lckfb_camera_preview_stop();
#endif
            muse_ui_image_hide();
            muse_state_set_caption("已取消识图");
            muse_state_set_mode(MUSE_MODE_IDLE);
        }
        if (!cancelled && !identifying && job->captured.load()) {
            identifying = true;
            muse_state_set_caption("正在识图，请稍候...");
        }
        vTaskDelay(pdMS_TO_TICKS(25));
    }

    int st = job->done.load();
    char *jpeg_b64 = job->jpeg_b64;
    job->jpeg_b64 = nullptr;
    char qwen_reply[512] = {};
    char err_msg[64] = {};
    strlcpy(qwen_reply, job->qwen_reply, sizeof(qwen_reply));
    strlcpy(err_msg, job->err, sizeof(err_msg));
    job->~capture_job_t();
    heap_caps_free(job);

    if (cancelled || (should_abort && should_abort())) {
        free(jpeg_b64);
        muse_ui_image_hide();
        muse_state_set_caption("已取消识图");
        muse_state_set_mode(MUSE_MODE_IDLE);
        muse_wakeword_set_playback(false);
        printf("@look cancelled=1\n");
        return false;
    }

    if (st == 2 && qwen_reply[0]) {
        printf("@look ok=1 mode=\"qwen_vl\" reply_bytes=%u\n", (unsigned)strlen(qwen_reply));
        fflush(stdout);
        speak_text_on_voice_task(qwen_reply, should_abort, true);
        muse_wakeword_set_playback(false);
        return false;
    }

#if CONFIG_MUSE_PHOTO_NOTES
    if (st == 1 && jpeg_b64) {
        size_t b64_len = strlen(jpeg_b64);
        char full_prompt[384];
        snprintf(full_prompt, sizeof(full_prompt),
                 "%s（结合实拍照片简短回答。读字保留原文，翻译给出中文含义。看不清时请说明，不猜测。）", prompt);
        if (muse_hatch_photo_turn(full_prompt, jpeg_b64, b64_len)) {
            printf("@look ok=1 mode=\"muse_vm\" b64_len=%u\n", (unsigned)b64_len);
            fflush(stdout);
            /* hatch_reply() in muse_voice.c takes over playback & wakeword state! */
            return true;
        }
        err_msg[0] = '\0';
        strlcpy(err_msg, "无法发送照片到 Muse", sizeof(err_msg));
    }
#else
    free(jpeg_b64);
#endif

    printf("@look ok=0 err=\"%s\"\n", err_msg);
    fflush(stdout);
    muse_ui_image_hide();
    muse_state_set_mode(MUSE_MODE_IDLE);
    muse_state_set_caption("%s", err_msg[0] ? err_msg : "拍照失败，请重试");
    muse_wakeword_set_playback(false);
    return false;
}
