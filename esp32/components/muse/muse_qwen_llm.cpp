#include "muse_qwen_llm.h"
#include "muse_qwen_error.h"
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include "cJSON.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "freertos/stream_buffer.h"
#include "sdkconfig.h"

static const char *TAG = "qwen_llm";

static std::atomic<uint32_t> s_generation{0};
static std::atomic<bool> s_done{false};
static std::atomic<bool> s_error{false};
static std::atomic<const char *> s_error_msg{"service"};
static StreamBufferHandle_t s_token_buf{nullptr};

struct dialogue_turn_t {
    char user[128];
    char assistant[256];
};

static constexpr size_t MAX_HISTORY = 4;
static dialogue_turn_t s_history[MAX_HISTORY];
static size_t s_history_count = 0;
static int64_t s_last_turn_us = 0;

void muse_qwen_llm_clear_history(void) {
    s_history_count = 0;
    s_last_turn_us = 0;
    ESP_LOGI(TAG, "Xiaozhi multi-turn dialogue history cleared");
}

struct llm_req_t {
    char *text;
    uint32_t gen;
};

const char *muse_qwen_llm_error(void) {
    return s_error_msg.load();
}

void muse_qwen_llm_cancel(void) {
    s_generation++;
    s_error.store(false);
    s_done.store(false);
    if (s_token_buf) {
        xStreamBufferReset(s_token_buf);
    }
}

static void llm_task(void *arg) {
    auto *req = static_cast<llm_req_t *>(arg);
    uint32_t gen = req->gen;

    if (s_generation.load() != gen) {
        free(req->text);
        free(req);
        vTaskDelete(nullptr);
        return;
    }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "model", "qwen-flash");
    cJSON_AddBoolToObject(root, "stream", true);
    cJSON *messages = cJSON_AddArrayToObject(root, "messages");

    cJSON *sys = cJSON_CreateObject();
    cJSON_AddStringToObject(sys, "role", "system");
    cJSON_AddStringToObject(sys, "content",
        "你是小智，一个机灵贴心、幽默温暖的桌面AI语音伙伴。你的回答会直接转为语音播报给用户听，请严格遵守以下规则：\n"
        "1. 纯口语表达：口吻亲切自然、有情绪起伏，像好朋友面对面聊天，多用口语叹词（如“好嘞”、“哎呀”、“哈哈”、“嗯呢”等）。绝对严禁出现“好的请稍候”、“为您查询到”等机械套话。\n"
        "2. 纯文本发音：严禁输出任何Markdown标记（禁止星号*、井号#、列表符号等），严禁输出Emoji表情或特殊符号，只输出能被朗读出来的纯文本和中文标点（，。！？）。\n"
        "3. 简短精炼：每次回答控制在30到60字以内，重点突出，适合语音流式播报。可在末尾自然带一句简短互动或反问。");
    cJSON_AddItemToArray(messages, sys);

    // 检查历史会话时效（超过90秒视为全新对话，自动重置上下文）
    int64_t now_ts = esp_timer_get_time();
    if (s_last_turn_us > 0 && now_ts - s_last_turn_us > 90000000LL) {
        s_history_count = 0;
    }

    // 载入多轮历史上下文
    for (size_t h = 0; h < s_history_count; ++h) {
        cJSON *u = cJSON_CreateObject();
        cJSON_AddStringToObject(u, "role", "user");
        cJSON_AddStringToObject(u, "content", s_history[h].user);
        cJSON_AddItemToArray(messages, u);

        cJSON *a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "role", "assistant");
        cJSON_AddStringToObject(a, "content", s_history[h].assistant);
        cJSON_AddItemToArray(messages, a);
    }

    // 载入当前用户发言
    cJSON *usr = cJSON_CreateObject();
    cJSON_AddStringToObject(usr, "role", "user");
    cJSON_AddStringToObject(usr, "content", req->text ?: "");
    cJSON_AddItemToArray(messages, usr);

    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    if (!body) {
        s_error_msg.store("memory");
        s_error.store(true);
        free(req->text);
        free(req);
        vTaskDelete(nullptr);
        return;
    }

    esp_http_client_config_t cfg = {};
    cfg.url = "https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions";
    cfg.method = HTTP_METHOD_POST;
    cfg.timeout_ms = 15000;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.disable_auto_redirect = true;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        s_error_msg.store("network");
        s_error.store(true);
        free(body);
        free(req->text);
        free(req);
        vTaskDelete(nullptr);
        return;
    }

    esp_http_client_set_header(client, "Content-Type", "application/json");
#ifdef CONFIG_HOMEHUB_QWEN_API_KEY
    char auth[256];
    snprintf(auth, sizeof(auth), "Bearer %s", CONFIG_HOMEHUB_QWEN_API_KEY);
    esp_http_client_set_header(client, "Authorization", auth);
#endif
    esp_http_client_set_header(client, "X-DashScope-SSE", "enable");

    int64_t t0 = esp_timer_get_time();
    esp_err_t err = esp_http_client_open(client, strlen(body));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_http_client_open failed: %d", err);
        s_error_msg.store("network");
        s_error.store(true);
        goto cleanup;
    }

    {
        int written = esp_http_client_write(client, body, strlen(body));
        if (written < 0) {
            ESP_LOGW(TAG, "esp_http_client_write failed: %d", written);
            s_error_msg.store("network");
            s_error.store(true);
            goto cleanup;
        }

        esp_http_client_fetch_headers(client);
        int status = esp_http_client_get_status_code(client);
        if (status != 200) {
            ESP_LOGW(TAG, "HTTP status %d", status);
            s_error_msg.store("service");
            s_error.store(true);
            goto cleanup;
        }

        char chunk[256];
        char line[1024];
        char assistant_acc[512] = {0};
        size_t assistant_acc_len = 0;
        size_t line_len = 0;
        bool first_token = true;

        while (s_generation.load() == gen) {
            int n = esp_http_client_read(client, chunk, sizeof(chunk));
            if (n < 0) {
                if (n == -ESP_ERR_HTTP_EAGAIN) {
                    vTaskDelay(pdMS_TO_TICKS(10));
                    continue;
                }
                ESP_LOGW(TAG, "read error: %d", n);
                s_error_msg.store("network");
                s_error.store(true);
                break;
            }
            if (n == 0) {
                s_done.store(true);
                break;
            }

            for (int i = 0; i < n; ++i) {
                char c = chunk[i];
                if (c == '\n') {
                    line[line_len] = '\0';
                    if (strncmp(line, "data:", 5) == 0) {
                        char *p = line + 5;
                        while (*p == ' ') p++;
                        if (strcmp(p, "[DONE]") == 0) {
                            int64_t elapsed_ms = (esp_timer_get_time() - t0) / 1000;
                            ESP_LOGI(TAG, "Qwen LLM finished [DONE] in %lld ms", elapsed_ms);

                            // 写入多轮对话记忆上下文
                            if (assistant_acc_len > 0 && req->text && req->text[0]) {
                                if (s_history_count < MAX_HISTORY) {
                                    strlcpy(s_history[s_history_count].user, req->text, sizeof(s_history[0].user));
                                    strlcpy(s_history[s_history_count].assistant, assistant_acc, sizeof(s_history[0].assistant));
                                    s_history_count++;
                                } else {
                                    for (size_t h = 0; h < MAX_HISTORY - 1; ++h) {
                                        s_history[h] = s_history[h + 1];
                                    }
                                    strlcpy(s_history[MAX_HISTORY - 1].user, req->text, sizeof(s_history[0].user));
                                    strlcpy(s_history[MAX_HISTORY - 1].assistant, assistant_acc, sizeof(s_history[0].assistant));
                                }
                                s_last_turn_us = esp_timer_get_time();
                                ESP_LOGI(TAG, "Committed Xiaozhi history round: user='%s', assistant='%s' (history_rounds=%u)",
                                         req->text, assistant_acc, (unsigned)s_history_count);
                            }

                            s_done.store(true);
                            goto cleanup;
                        }
                        cJSON *j = cJSON_Parse(p);
                        if (j) {
                            cJSON *choices = cJSON_GetObjectItem(j, "choices");
                            if (choices && cJSON_GetArraySize(choices) > 0) {
                                cJSON *c0 = cJSON_GetArrayItem(choices, 0);
                                cJSON *delta = cJSON_GetObjectItem(c0, "delta");
                                const char *content = cJSON_GetStringValue(cJSON_GetObjectItem(delta, "content"));
                                if (content && content[0]) {
                                    size_t clen = strlen(content);
                                    if (assistant_acc_len + clen < sizeof(assistant_acc) - 1) {
                                        memcpy(assistant_acc + assistant_acc_len, content, clen);
                                        assistant_acc_len += clen;
                                        assistant_acc[assistant_acc_len] = '\0';
                                    }
                                    if (first_token) {
                                        first_token = false;
                                        int64_t ftt_ms = (esp_timer_get_time() - t0) / 1000;
                                        ESP_LOGI(TAG, "First token in %lld ms: '%s'", ftt_ms, content);
                                    }
                                    if (s_token_buf) {
                                        xStreamBufferSend(s_token_buf, content, strlen(content), pdMS_TO_TICKS(100));
                                    }
                                }
                            }
                            cJSON_Delete(j);
                        }
                    }
                    line_len = 0;
                } else if (c != '\r') {
                    if (line_len < sizeof(line) - 1) {
                        line[line_len++] = c;
                    }
                }
            }
        }
    }

cleanup:
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    free(body);
    free(req->text);
    free(req);
    vTaskDelete(nullptr);
}

bool muse_qwen_llm_start(const char *user_text, uint32_t generation) {
    if (!s_token_buf) {
        s_token_buf = xStreamBufferCreateWithCaps(4096, 1, MALLOC_CAP_SPIRAM);
        if (!s_token_buf) {
            s_token_buf = xStreamBufferCreate(4096, 1);
        }
    }
    if (s_token_buf) {
        xStreamBufferReset(s_token_buf);
    }

    s_generation.store(generation);
    s_done.store(false);
    s_error.store(false);

    auto *req = static_cast<llm_req_t *>(malloc(sizeof(llm_req_t)));
    if (!req) return false;
    req->text = user_text ? strdup(user_text) : nullptr;
    req->gen = generation;

    BaseType_t ret = xTaskCreateWithCaps(llm_task, "qwen_llm", 12288, req, 3, nullptr, MALLOC_CAP_SPIRAM);
    if (ret != pdPASS) {
        ret = xTaskCreate(llm_task, "qwen_llm", 8192, req, 3, nullptr);
    }
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "failed to create qwen_llm task");
        free(req->text);
        free(req);
        s_error_msg.store("memory");
        s_error.store(true);
        return false;
    }
    return true;
}

int muse_qwen_llm_read(uint32_t generation, char *out_buf, size_t out_buf_size, bool *done) {
    if (done) *done = false;
    if (s_generation.load() != generation) return -1;
    if (s_error.load()) return -1;

    size_t got = 0;
    if (s_token_buf && out_buf && out_buf_size > 1) {
        got = xStreamBufferReceive(s_token_buf, out_buf, out_buf_size - 1, 0);
    }

    if (got > 0) {
        out_buf[got] = '\0';
        if (done && s_done.load() && xStreamBufferBytesAvailable(s_token_buf) == 0) {
            *done = true;
        }
        return static_cast<int>(got);
    }

    if (s_done.load()) {
        if (done) *done = true;
        return 0;
    }

    return 0;
}
