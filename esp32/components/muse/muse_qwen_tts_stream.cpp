#include "muse_qwen_tts_stream.h"
#include "muse_qwen_error.h"
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include "cJSON.h"
#include "esp_websocket_client.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_tls_errors.h"
#include "mbedtls/base64.h"
#include <cerrno>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "qwen_tts_ws";

static std::atomic<uint32_t> s_generation{0};
// 0: idle, 1: connecting/updating, 2: ready/idle, 3: synthesizing, 4: finished, -1: error
static std::atomic<int> s_status{0};
static std::atomic<const char *> s_error{"service"};
const char *muse_qwen_tts_stream_error(void) { return s_error.load(); }

static std::atomic<bool> s_created{false};
static std::atomic<bool> s_ready{false};
static esp_websocket_client_handle_t s_client{nullptr};

static char *s_rx{nullptr}, *s_tx{nullptr};
static int16_t *s_pcm{nullptr};
static size_t s_frames{0};
static size_t s_rx_used{0};
static int s_frame_read{0};
static bool s_rx_active{false};
static bool s_update_sent{false};
static uint32_t s_event{0};
static int64_t s_connect_deadline{0};
static int64_t s_synth_started_us{0};
static std::atomic<int64_t> s_last_audio_us{0};
static std::atomic<size_t> s_received_frames{0};
static constexpr int64_t FIRST_AUDIO_TIMEOUT_US = 15000000LL;
static constexpr int64_t AUDIO_IDLE_TIMEOUT_US = 10000000LL;
static constexpr int64_t SYNTH_TOTAL_TIMEOUT_US = 90000000LL;

static constexpr size_t RX_BYTES = 49152;
static constexpr size_t TX_BYTES = 4096;
static constexpr size_t AUDIO_LIMIT = 4 * 1024 * 1024; // 4MB

static void append_pcm(const int16_t *samples, size_t count) {
    if (!count) return;
    size_t new_frames = s_frames + count;
    if (new_frames * sizeof(int16_t) > AUDIO_LIMIT) return;
    auto *next = static_cast<int16_t *>(heap_caps_realloc(s_pcm, new_frames * sizeof(int16_t), MALLOC_CAP_SPIRAM));
    if (!next) {
        s_error.store("memory");
        s_status.store(-1);
        return;
    }
    s_pcm = next;
    memcpy(s_pcm + s_frames, samples, count * sizeof(int16_t));
    s_frames = new_frames;
    const int64_t now = esp_timer_get_time();
    if (!s_received_frames.load()) {
        ESP_LOGI(TAG, "first audio received after %lld ms", (long long)((now - s_synth_started_us) / 1000));
    }
    s_last_audio_us.store(now);
    s_received_frames.store(new_frames);
}

static void receive_event(const char *json) {
    auto root = cJSON_Parse(json);
    if (!root) { s_status.store(-1); return; }
    const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(root, "type"));
    if (!type) { cJSON_Delete(root); s_status.store(-1); return; }

    if (!strcmp(type, "session.created")) {
        s_created.store(true);
    } else if (!strcmp(type, "session.updated")) {
        s_ready.store(true);
        if (s_status.load() == 1) s_status.store(2); // ready
    } else if (!strcmp(type, "response.audio.delta")) {
        const char *delta = cJSON_GetStringValue(cJSON_GetObjectItem(root, "delta"));
        if (delta && *delta) {
            size_t b64_len = strlen(delta);
            size_t max_pcm_bytes = (b64_len / 4 + 1) * 3;
            uint8_t *tmp = static_cast<uint8_t *>(heap_caps_malloc(max_pcm_bytes, MALLOC_CAP_SPIRAM));
            if (tmp) {
                size_t decoded_len = 0;
                int rc = mbedtls_base64_decode(tmp, max_pcm_bytes, &decoded_len,
                                               reinterpret_cast<const unsigned char *>(delta), b64_len);
                if (rc == 0 && decoded_len > 0 && decoded_len % 2 == 0) {
                    append_pcm(reinterpret_cast<int16_t *>(tmp), decoded_len / 2);
                }
                free(tmp);
            }
        }
    } else if (!strcmp(type, "response.audio.done") || !strcmp(type, "response.done")) {
        if (s_status.load() == 3) {
            ESP_LOGI(TAG, "synthesis complete: frames=%u elapsed_ms=%lld",
                     (unsigned)s_frames, (long long)((esp_timer_get_time() - s_synth_started_us) / 1000));
            s_status.store(4); // Synthesis completed
        }
    } else if (!strcmp(type, "error")) {
        auto *error = cJSON_GetObjectItem(root, "error");
        const char *code = cJSON_GetStringValue(cJSON_GetObjectItem(error, "code"));
        const char *category = muse_qwen_service_error(0, code);
        s_error.store(category);
        ESP_LOGW(TAG, "realtime tts service error: category=%s", category);
        s_status.store(-1);
    }
    cJSON_Delete(root);
}

static void websocket_event(void *arg, esp_event_base_t, int32_t event, void *payload) {
    auto gen = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
    if (!gen || s_generation.load() != gen || s_status.load() < 0) return;
    auto data = static_cast<esp_websocket_event_data_t *>(payload);
    if (event == WEBSOCKET_EVENT_ERROR || event == WEBSOCKET_EVENT_DISCONNECTED) {
        if (event == WEBSOCKET_EVENT_DISCONNECTED) s_error.store("transport");
        if (event == WEBSOCKET_EVENT_ERROR && data) {
            const auto &err = data->error_handle;
            const char *category = err.esp_tls_last_esp_err == ESP_ERR_ESP_TLS_CANNOT_RESOLVE_HOSTNAME ? "dns" :
                err.esp_tls_last_esp_err == ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT || err.esp_transport_sock_errno == ETIMEDOUT ? "timeout" :
                err.esp_ws_handshake_status_code >= 400 ? muse_qwen_service_error(err.esp_ws_handshake_status_code, nullptr) : "transport";
            s_error.store(category);
            ESP_LOGW(TAG, "realtime connection failed: category=%s", category);
        }
        s_status.store(-1);
    } else if (event == WEBSOCKET_EVENT_DATA && (data->op_code == 1 || data->op_code == 0)) {
        if (!data->payload_offset) {
            s_frame_read = 0;
            if (data->op_code == 1) {
                if (s_rx_active) { s_status.store(-1); return; }
                s_rx_active = true;
            } else if (!s_rx_active) { s_status.store(-1); return; }
        }
        if (data->data_len < 0 || data->payload_offset != s_frame_read ||
            data->data_len > data->payload_len - data->payload_offset ||
            s_rx_used + data->data_len >= RX_BYTES) {
            s_error.store("buffer_limit");
            s_status.store(-1);
            return;
        }
        memcpy(s_rx + s_rx_used, data->data_ptr, data->data_len);
        s_rx_used += data->data_len;
        s_frame_read += data->data_len;
        if (data->fin && s_frame_read == data->payload_len) {
            s_rx[s_rx_used] = 0;
            receive_event(s_rx);
            s_rx_used = 0;
            s_rx_active = false;
        }
    }
}

static bool send_json(const char *text, size_t len) {
    if (!s_client || s_status.load() < 0) return false;
    int sent = esp_websocket_client_send_text(s_client, text, len, pdMS_TO_TICKS(200));
    if (sent != static_cast<int>(len)) {
        s_status.store(-1);
        return false;
    }
    return true;
}

bool muse_qwen_tts_stream_begin(uint32_t gen) {
    if (!gen) return false;
    if (s_client && s_generation.load() == gen && s_status.load() >= 0) {
        return true;
    }
    muse_qwen_tts_stream_cancel();
    s_error.store("service");
    s_rx = static_cast<char *>(heap_caps_malloc(RX_BYTES, MALLOC_CAP_SPIRAM));
    s_tx = static_cast<char *>(heap_caps_malloc(TX_BYTES, MALLOC_CAP_SPIRAM));
    if (!s_rx || !s_tx) {
        s_error.store("memory");
        muse_qwen_tts_stream_cancel();
        return false;
    }
    char headers[256];
    int len = snprintf(headers, sizeof(headers), "Authorization: Bearer %s\r\n", CONFIG_HOMEHUB_QWEN_API_KEY);
    if (len <= 0 || len >= static_cast<int>(sizeof(headers))) {
        muse_qwen_tts_stream_cancel();
        return false;
    }
    esp_websocket_client_config_t cfg = {};
    cfg.uri = "wss://dashscope.aliyuncs.com/api-ws/v1/realtime?model=qwen3-tts-flash-realtime";
    cfg.headers = headers;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.disable_auto_reconnect = true;
    cfg.task_stack = 8192;
    cfg.task_name = "qwen_tts_ws";
    cfg.buffer_size = 4096;
    cfg.network_timeout_ms = 10000;
    s_client = esp_websocket_client_init(&cfg);
    memset(headers, 0, sizeof(headers));
    if (!s_client) {
        muse_qwen_tts_stream_cancel();
        return false;
    }
    s_generation.store(gen);
    s_status.store(1); // Connecting
    s_created.store(false);
    s_ready.store(false);
    s_update_sent = false;
    s_rx_used = 0;
    s_rx_active = false;
    s_frame_read = 0;
    s_event = 0;
    s_connect_deadline = esp_timer_get_time() + 8000000LL;
    if (esp_websocket_register_events(s_client, WEBSOCKET_EVENT_ANY, websocket_event,
            reinterpret_cast<void *>(static_cast<uintptr_t>(gen))) != ESP_OK ||
        esp_websocket_client_start(s_client) != ESP_OK) {
        muse_qwen_tts_stream_cancel();
        return false;
    }
    ESP_LOGI(TAG, "realtime tts session opening (gen=%lu)", (unsigned long)gen);
    return true;
}

bool muse_qwen_tts_stream_start(const char *text, uint32_t gen) {
    if (!text || !*text || !gen) return false;
    if (s_generation.load() != gen || !s_client || s_status.load() < 0) {
        if (!muse_qwen_tts_stream_begin(gen)) return false;
    }
    if (s_pcm) {
        free(s_pcm);
        s_pcm = nullptr;
        s_frames = 0;
    }

    // Wait until session is ready
    while (!s_ready.load() && s_status.load() >= 0) {
        if (esp_timer_get_time() >= s_connect_deadline) {
            s_error.store("timeout");
            s_status.store(-1);
            return false;
        }
        if (s_created.load() && !s_update_sent) {
            s_update_sent = true;
            const char *update = "{\"event_id\":\"config\",\"type\":\"session.update\",\"session\":{\"voice\":\"Cherry\",\"mode\":\"commit\",\"response_format\":\"pcm\",\"sample_rate\":24000}}";
            if (!send_json(update, strlen(update))) return false;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (s_status.load() < 0) return false;

    // Send input_text_buffer.append
    cJSON *root = cJSON_CreateObject();
    if (!root) { s_status.store(-1); return false; }
    char eid[32];
    snprintf(eid, sizeof(eid), "txt_%lu", static_cast<unsigned long>(++s_event));
    cJSON_AddStringToObject(root, "event_id", eid);
    cJSON_AddStringToObject(root, "type", "input_text_buffer.append");
    cJSON_AddStringToObject(root, "text", text);
    char *append_json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!append_json) { s_status.store(-1); return false; }

    bool ok = send_json(append_json, strlen(append_json));
    cJSON_free(append_json);
    if (!ok) return false;

    // Send input_text_buffer.commit
    const char *commit = "{\"event_id\":\"commit\",\"type\":\"input_text_buffer.commit\"}";
    // 提交前发布状态，避免快速返回的音频/完成事件被忽略。
    s_synth_started_us = esp_timer_get_time();
    s_last_audio_us.store(0);
    s_received_frames.store(0);
    s_status.store(3);
    if (!send_json(commit, strlen(commit))) return false;

    ESP_LOGI(TAG, "text dispatched to realtime TTS: bytes=%u (gen=%lu)",
             (unsigned)strlen(text), (unsigned long)gen);
    return true;
}

int muse_qwen_tts_stream_result(uint32_t gen, int16_t **pcm, size_t *frames) {
    if (s_generation.load() != gen) return -1;
    int st = s_status.load();
    if (st < 0) return -1;
    if (st == 4) {
        *pcm = s_pcm;
        *frames = s_frames;
        s_pcm = nullptr;
        s_frames = 0;
        s_status.store(2); // Ready for next segment
        return 1;
    }
    if (st == 3) {
        const int64_t now = esp_timer_get_time();
        const int64_t last_audio = s_last_audio_us.load();
        const char *stage = now - s_synth_started_us >= SYNTH_TOTAL_TIMEOUT_US ? "total" :
            !last_audio && now - s_synth_started_us >= FIRST_AUDIO_TIMEOUT_US ? "first_audio" :
            last_audio && now - last_audio >= AUDIO_IDLE_TIMEOUT_US ? "audio_idle" : nullptr;
        if (stage) {
            ESP_LOGW(TAG, "synthesis timeout: stage=%s elapsed_ms=%lld frames=%u", stage,
                     (long long)((now - s_synth_started_us) / 1000), (unsigned)s_received_frames.load());
            s_error.store("timeout");
            s_status.store(-1);
            return -1;
        }
    }
    return 0;
}

void muse_qwen_tts_stream_cancel(void) {
    s_generation.store(0);
    s_status.store(0);
    if (s_client) {
        auto client = s_client;
        s_client = nullptr;
        esp_websocket_client_stop(client);
        esp_websocket_client_destroy(client);
    }
    if (s_rx) { free(s_rx); s_rx = nullptr; }
    if (s_tx) { free(s_tx); s_tx = nullptr; }
    if (s_pcm) { free(s_pcm); s_pcm = nullptr; }
    s_frames = 0;
    s_rx_used = 0;
    s_rx_active = false;
    s_created.store(false);
    s_ready.store(false);
    s_update_sent = false;
}
