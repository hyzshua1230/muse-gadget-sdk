#include "muse_cyber_desk.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

#include "muse_audio.h"
#include "muse_board.h"
#include "muse_motion.h"
#include "muse_settings.h"
#include "muse_state.h"
#include "muse_vision_look.h"
#include "muse_wifi.h"
#if CONFIG_MUSE_LCKFB_CAMERA
#include "boards/lckfb_camera.h"
#endif

static const char *TAG = "cyber_desk";

static inline int focus_secs_cfg(void)
{
    int m = muse_settings_pomo_mins();
    if (m < 1) m = 25;
    if (m > 180) m = 180;
    return m * 60;
}
#define BREAK_SECS (5 * 60)

/* Pixel-art clock canvas dimensions (fits nicely in a 304x72 cyber card). */
#define CLK_W 236
#define CLK_H 42
#define CAT_W 48
#define CAT_H 48
#define CAT_PAWS_MAX 5
#define CAT_STRETCH_US 2400000LL
#define CAT_BLINK_STEP_US 250000LL
#define CAT_GREETING_US (3 * CAT_BLINK_STEP_US)

typedef enum {
    POMO_IDLE = 0,
    POMO_FOCUS,
    POMO_PAUSED,
    POMO_BREAK,
} pomo_state_t;

typedef enum {
    CAT_IDLE,
    CAT_RESTING,
    CAT_PAUSED,
    CAT_STRETCHING,
    CAT_ALERT,
    CAT_BLINKING,
} cat_pose_t;

static lv_obj_t *s_tile;
static lv_obj_t *s_date_lbl;
static lv_obj_t *s_weather_btn;
static lv_obj_t *s_weather_lbl;
static lv_obj_t *s_clk_img;
static lv_image_dsc_t s_clk_dsc;
static uint16_t *s_clk_buf;
static lv_obj_t *s_cat_img;
static lv_image_dsc_t s_cat_dsc;
static uint16_t *s_cat_buf;
static int64_t s_cat_stretch_until_us;
static bool s_break_stretched;
static int s_cat_frame = -1;
static int s_cat_paws = -1;
#if CONFIG_MUSE_LCKFB_CAMERA
static int s_color_target = LCKFB_COLOR_RED;
static const char *s_color_message = "点猫寻色 · 点时间";
static int64_t s_color_jump_until;
#endif

static lv_obj_t *s_pomo_card;
static lv_obj_t *s_pomo_title_lbl;
static lv_obj_t *s_pomo_time_lbl;
static lv_obj_t *s_pomo_sub_lbl;
static lv_obj_t *s_pomo_bar;
static lv_obj_t *s_btn_start;
static lv_obj_t *s_btn_start_lbl;
static lv_obj_t *s_btn_reset;
static lv_obj_t *s_btn_reset_lbl;

static muse_cyber_desk_font_fn_t s_font_for;
static volatile bool s_visible;
static bool s_sntp_started;
static int64_t s_last_tick_us;
static int s_drawn_sec = -1;
static int s_drawn_min = -1;
static int s_drawn_hour = -1;
static int s_drawn_colon = -1;

/* Pomodoro state (protected by critical section for cross-task access). */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static pomo_state_t s_pomo_state = POMO_IDLE;
static pomo_state_t s_paused_from = POMO_FOCUS;
static int s_pomo_total_s = 25 * 60;
static int s_pomo_rem_s = 25 * 60;
static int64_t s_pomo_deadline_us = 0;
static int s_pomo_completed = 0;
static uint32_t s_pomo_day;
static bool s_pomo_ui_dirty = true;
static bool s_pomo_demo;
static cat_pose_t s_cat_pose;
static int64_t s_cat_tap_us;
static int64_t s_cat_tap_deadline_us;

/* Weather state. */
static bool s_weather_fetching = false;
static bool s_weather_valid = false;
static bool s_weather_dirty = true;
static int64_t s_next_weather_us = 0;
static int64_t s_weather_updated_us;
static bool s_weather_stale_shown;
static char s_city[32] = "定位中";
static char s_cond[24] = "--";
static int s_temp_c = 0;
static uint32_t s_weather_color = 0x7BDFF2;

/* 5x7 chunky pixel font for '0'-'9', '-', ':' */
static const uint8_t PIXEL_DIGITS[12][7] = {
    { 0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E }, /* 0 */
    { 0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E }, /* 1 */
    { 0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F }, /* 2 */
    { 0x1F, 0x02, 0x04, 0x06, 0x01, 0x11, 0x0E }, /* 3 */
    { 0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02 }, /* 4 */
    { 0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E }, /* 5 */
    { 0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E }, /* 6 */
    { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 }, /* 7 */
    { 0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E }, /* 8 */
    { 0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C }, /* 9 */
    { 0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00 }, /* 10: '-' */
    { 0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00 }, /* 11: ':' */
};

static inline uint16_t rgb565_le(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

/* 小黑猫沿用主形象的深色轮廓、青色眼睛和粉色耳朵。 */
static const char *const CAT_PIXELS[][14] = {
    [CAT_IDLE] = {
        "    #           #", "   ###         ###", "   #p##       ##p#", "   #pp#########pp#",
        "   ################", "   ################", "   ##gGg#####gGg##", "   ##gGg#####gGg##",
        "   ########p#######", "   ################", "    ##############", "      ##########",
        "        ######", "       ###  ###",
    },
    [CAT_RESTING] = {
        "", "", "", "", "", "",
        "       ##  ##", "      #p####p#     ##", "     ##########   #g#",
        "    ###############g#", "    ##gg###gg#######", "   ######p#########", "   ################",
        "    ##############",
    },
    [CAT_PAUSED] = {
        "    #           #", "   ###         ###", "   #p##       ##p#", "   #pp#########pp#",
        "   ################", "   ################", "   ##ggg#####ggg##", "   ################",
        "   ########p#######", "   ################", "    ##############", "      ##########",
        "        ######", "       ###  ###",
    },
    [CAT_STRETCHING] = {
        "               g", "       g      gGg", "      gGg      g", " #     g          #",
        " ##              ##", "  ##            ##", "   ##############", "   ##p########p##",
        "   ################", "   ##ggg#####ggg##", "    ##############", "     #######p####",
        "     #####   #####", "    #####     #####",
    },
};

static void render_focus_cat(cat_pose_t pose, int frame, int paws)
{
    if (!s_cat_buf || (s_cat_pose == pose && s_cat_frame == frame && s_cat_paws == paws)) return;

    const uint16_t bg = rgb565_le(10, 15, 28);
    for (int i = 0; i < CAT_W * CAT_H; i++) s_cat_buf[i] = bg;

    cat_pose_t sprite = pose == CAT_ALERT ? CAT_IDLE : pose == CAT_BLINKING ? CAT_PAUSED : pose;
    for (int row = 0; row < 14; row++) {
        const char *line = CAT_PIXELS[sprite][row];
        for (int col = 0; line[col]; col++) {
            char glyph = line[col];
            if (glyph == ' ') continue;
            uint16_t color = glyph == 'p' ? rgb565_le(230, 115, 155) :
                             glyph == 'G' ? rgb565_le(204, 255, 242) :
                             glyph == 'g' ? rgb565_le(60, 225, 202) : rgb565_le(53, 63, 91);
            int x = 3 + col * 2;
            int y = 4 + row * 2 + frame * 2;
            s_cat_buf[y * CAT_W + x] = color;
            s_cat_buf[y * CAT_W + x + 1] = color;
            s_cat_buf[(y + 1) * CAT_W + x] = color;
            s_cat_buf[(y + 1) * CAT_W + x + 1] = color;
        }
    }

    static const uint8_t paw_rows[] = {0x22, 0x55, 0x55, 0x1C, 0x3E, 0x1C};
    for (int i = 0; i < CAT_PAWS_MAX; i++) {
        uint16_t color = i < paws ? rgb565_le(255, 186, 85) : rgb565_le(36, 47, 69);
        for (int row = 0; row < (int)sizeof(paw_rows); row++) {
            for (int col = 0; col < 7; col++) {
                if (paw_rows[row] & (1u << col)) {
                    s_cat_buf[(39 + row) * CAT_W + 2 + 9 * i + col] = color;
                }
            }
        }
    }

    portENTER_CRITICAL(&s_lock);
    s_cat_pose = pose;
    s_cat_frame = frame;
    s_cat_paws = paws;
    portEXIT_CRITICAL(&s_lock);
    lv_obj_invalidate(s_cat_img);
}

static void draw_pixel_glyph(int gx, int gy, int idx, int scale, int fill,
                             uint16_t col_top, uint16_t col_bot, uint16_t col_off)
{
    if (!s_clk_buf || idx < 0 || idx > 11) return;
    for (int r = 0; r < 7; r++) {
        uint8_t bits = PIXEL_DIGITS[idx][r];
        uint16_t lit = (r < 3) ? col_top : col_bot;
        for (int c = 0; c < 5; c++) {
            bool on = (bits >> (4 - c)) & 1;
            uint16_t px = on ? lit : col_off;
            if (!on && idx == 11) continue; /* don't draw unlit matrix behind colon */
            int x0 = gx + c * scale;
            int y0 = gy + r * scale;
            for (int dy = 0; dy < fill; dy++) {
                int y = y0 + dy;
                if (y < 0 || y >= CLK_H) continue;
                uint16_t *row = s_clk_buf + y * CLK_W;
                for (int dx = 0; dx < fill; dx++) {
                    int x = x0 + dx;
                    if (x >= 0 && x < CLK_W) {
                        row[x] = px;
                    }
                }
            }
        }
    }
}

static void render_pixel_clock(int hour, int min, int sec, bool colon_on, bool focus_mode)
{
    if (!s_clk_buf) return;
    uint16_t bg = rgb565_le(10, 15, 28);
    for (int i = 0; i < CLK_W * CLK_H; i++) {
        s_clk_buf[i] = bg;
    }

    uint16_t top_c = focus_mode ? rgb565_le(0, 245, 212) : rgb565_le(92, 225, 230);
    uint16_t bot_c = focus_mode ? rgb565_le(0, 187, 249) : rgb565_le(56, 163, 255);
    uint16_t off_c = rgb565_le(18, 28, 48);
    uint16_t sec_top = rgb565_le(255, 209, 102);
    uint16_t sec_bot = rgb565_le(255, 159, 28);

    int d[6];
    if (hour < 0) {
        d[0] = d[1] = d[2] = d[3] = d[4] = d[5] = 10; /* '-' */
    } else {
        d[0] = (hour / 10) % 10;
        d[1] = hour % 10;
        d[2] = (min / 10) % 10;
        d[3] = min % 10;
        d[4] = (sec / 10) % 10;
        d[5] = sec % 10;
    }

    /* Big HH:MM (scale=5, fill=4 -> 25x35 px per digit) */
    int x = 6, y = 4;
    draw_pixel_glyph(x, y, d[0], 5, 4, top_c, bot_c, off_c); x += 30;
    draw_pixel_glyph(x, y, d[1], 5, 4, top_c, bot_c, off_c); x += 26;
    if (colon_on) {
        draw_pixel_glyph(x - 4, y, 11, 5, 4, sec_top, sec_bot, bg);
    }
    x += 18;
    draw_pixel_glyph(x, y, d[2], 5, 4, top_c, bot_c, off_c); x += 30;
    draw_pixel_glyph(x, y, d[3], 5, 4, top_c, bot_c, off_c); x += 34;

    /* Compact :SS at bottom-right (scale=3, fill=2 -> 15x21 px per digit) */
    int sy = 17;
    draw_pixel_glyph(x, sy, d[4], 3, 2, sec_top, sec_bot, off_c); x += 18;
    draw_pixel_glyph(x, sy, d[5], 3, 2, sec_top, sec_bot, off_c);

    if (s_clk_img) {
        lv_obj_invalidate(s_clk_img);
    }
}

typedef struct {
    const char *name;
    const char *code;
} city_code_t;

static const city_code_t CITY_CODES[] = {
    { "深圳", "101280601" }, { "广州", "101280101" }, { "东莞", "101281601" }, { "佛山", "101280800" },
    { "珠海", "101280701" }, { "北京", "101010100" }, { "天津", "101030100" }, { "上海", "101020100" },
    { "重庆", "101040100" }, { "杭州", "101210101" }, { "宁波", "101210401" }, { "温州", "101210701" },
    { "南京", "101190101" }, { "苏州", "101190401" }, { "无锡", "101190201" }, { "成都", "101270101" },
    { "武汉", "101200101" }, { "西安", "101110101" }, { "长沙", "101250101" }, { "郑州", "101180101" },
    { "济南", "101120101" }, { "青岛", "101120201" }, { "沈阳", "101070101" }, { "大连", "101070201" },
    { "哈尔滨", "101050101" }, { "长春", "101060101" }, { "石家庄", "101090101" }, { "河北", "101090101" },
    { "太原", "101100101" }, { "山西", "101100101" }, { "合肥", "101220101" }, { "安徽", "101220101" },
    { "福州", "101230101" }, { "厦门", "101230201" }, { "福建", "101230101" }, { "南昌", "101240101" },
    { "江西", "101240101" }, { "南宁", "101300101" }, { "广西", "101300101" }, { "昆明", "101290101" },
    { "云南", "101290101" }, { "贵阳", "101260101" }, { "贵州", "101260101" }, { "海口", "101310101" },
    { "海南", "101310101" }, { "兰州", "101160101" }, { "甘肃", "101160101" }, { "乌鲁木齐", "101130101" },
    { "新疆", "101130101" }, { "呼和浩特", "101080101" }, { "内蒙古", "101080101" }, { "银川", "101170101" },
    { "宁夏", "101170101" }, { "西宁", "101150101" }, { "青海", "101150101" }, { "拉萨", "101140101" },
    { "西藏", "101140101" }, { "广东", "101280101" }, { "浙江", "101210101" }, { "江苏", "101190101" },
    { "四川", "101270101" }, { "湖北", "101200101" }, { "湖南", "101250101" }, { "河南", "101180101" },
    { "山东", "101120101" }, { "陕西", "101110101" }, { "辽宁", "101070101" }, { "黑龙江", "101050101" },
    { "吉林", "101060101" }, { "香港", "101320101" }, { "澳门", "101330101" }, { "台北", "101340101" },
};

static const char *lookup_city_code(const char *prov, const char *city)
{
    for (size_t pass = 0; pass < 2; pass++) {
        const char *target = (pass == 0) ? city : prov;
        if (!target || !target[0]) continue;
        for (size_t i = 0; i < sizeof(CITY_CODES) / sizeof(CITY_CODES[0]); i++) {
            if (strstr(target, CITY_CODES[i].name)) {
                return CITY_CODES[i].code;
            }
        }
    }
    return NULL;
}

static uint32_t weather_color_for_type(const char *type)
{
    if (!type) return 0x7BDFF2;
    if (strstr(type, "雷")) return 0xFF6B6B;
    if (strstr(type, "雨")) return 0x4EA8DE;
    if (strstr(type, "雪")) return 0xE0FBFC;
    if (strstr(type, "晴")) return 0xFFD166;
    if (strstr(type, "雾") || strstr(type, "霾")) return 0xB8C0FF;
    return 0x7BDFF2;
}

/* Plain HTTP only (zero mbedTLS internal RAM footprint!). */
static int http_get_plain_json(const char *url, char *buf, size_t cap)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = 4000,
        .buffer_size = 1024,
        .user_agent = "curl/8.0",
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return -1;

    int used = 0;
    if (esp_http_client_open(client, 0) == ESP_OK) {
        esp_http_client_fetch_headers(client);
        if (esp_http_client_get_status_code(client) == 200) {
            while ((size_t)used + 1 < cap) {
                int r = esp_http_client_read(client, buf + used, (int)(cap - 1 - used));
                if (r <= 0) break;
                used += r;
            }
            buf[used] = '\0';
        }
    }
    esp_http_client_cleanup(client);
    return used;
}

static void weather_worker(void *arg)
{
    (void)arg;
    const size_t BUF_CAP = 6144;
    char *buf = heap_caps_malloc(BUF_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        portENTER_CRITICAL(&s_lock);
        s_weather_fetching = false;
        s_next_weather_us = esp_timer_get_time() + 60000000LL;
        s_weather_dirty = true;
        portEXIT_CRITICAL(&s_lock);
        vTaskDeleteWithCaps(NULL);
        return;
    }

    const char *city_code = NULL;
    char detected_city[32] = "";

    int n = http_get_plain_json("http://myip.ipip.net/json", buf, BUF_CAP);
    if (n > 0) {
        cJSON *geo = cJSON_Parse(buf);
        cJSON *data = cJSON_GetObjectItem(geo, "data");
        cJSON *loc = cJSON_GetObjectItem(data, "location");
        if (cJSON_IsArray(loc) && cJSON_GetArraySize(loc) >= 3) {
            const char *prov = cJSON_GetStringValue(cJSON_GetArrayItem(loc, 1));
            const char *cty = cJSON_GetStringValue(cJSON_GetArrayItem(loc, 2));
            city_code = lookup_city_code(prov, cty);
            if (cty && cty[0]) strlcpy(detected_city, cty, sizeof(detected_city));
            else if (prov && prov[0]) strlcpy(detected_city, prov, sizeof(detected_city));
        }
        cJSON_Delete(geo);
    }

    char url[128];
    n = 0;
    if (city_code) {
        snprintf(url, sizeof(url), "http://t.weather.itboy.net/api/weather/city/%s", city_code);
        n = http_get_plain_json(url, buf, BUF_CAP);
    }

    bool ok = false;
    int temp_c = 0;
    char city[32] = "";
    char cond[24] = "--";
    uint32_t col = 0x7BDFF2;

    if (n > 0) {
        cJSON *w = cJSON_Parse(buf);
        cJSON *st = cJSON_GetObjectItem(w, "status");
        if (cJSON_IsNumber(st) && st->valueint == 200) {
            cJSON *cinfo = cJSON_GetObjectItem(w, "cityInfo");
            const char *cname = cJSON_GetStringValue(cJSON_GetObjectItem(cinfo, "city"));
            if (cname && cname[0]) {
                strlcpy(city, cname, sizeof(city));
                size_t clen = strlen(city);
                if (clen > 3 && !strcmp(city + clen - 3, "市")) {
                    city[clen - 3] = '\0';
                }
            } else if (detected_city[0]) {
                strlcpy(city, detected_city, sizeof(city));
            }
            cJSON *dobj = cJSON_GetObjectItem(w, "data");
            const char *wendu = cJSON_GetStringValue(cJSON_GetObjectItem(dobj, "wendu"));
            if (wendu && wendu[0]) {
                double tf = atof(wendu);
                temp_c = (int)(tf >= 0 ? tf + 0.5 : tf - 0.5);
                ok = true;
            }
            cJSON *fc = cJSON_GetObjectItem(dobj, "forecast");
            if (cJSON_IsArray(fc) && cJSON_GetArraySize(fc) > 0) {
                const char *tp = cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(fc, 0), "type"));
                if (tp && tp[0]) {
                    strlcpy(cond, tp, sizeof(cond));
                    col = weather_color_for_type(tp);
                }
            }
        }
        cJSON_Delete(w);
    }
    free(buf);

    int64_t next_us = esp_timer_get_time() + (ok ? 30LL * 60 * 1000000LL : 60LL * 1000000LL);
    portENTER_CRITICAL(&s_lock);
    if (ok) {
        strlcpy(s_city, city, sizeof(s_city));
        strlcpy(s_cond, cond, sizeof(s_cond));
        s_temp_c = temp_c;
        s_weather_color = col;
        s_weather_valid = true;
        s_weather_updated_us = esp_timer_get_time();
    }
    s_next_weather_us = next_us;
    s_weather_dirty = true;
    s_weather_fetching = false;
    portEXIT_CRITICAL(&s_lock);

    if (ok) {
        ESP_LOGI(TAG, "weather updated: %s %s %dC", city, cond, temp_c);
    } else {
        ESP_LOGW(TAG, "weather fetch failed; will retry in 60s");
    }

    vTaskDeleteWithCaps(NULL);
}

void muse_cyber_desk_refresh_weather(void)
{
    if (!muse_wifi_connected()) return;
    bool launch = false;
    portENTER_CRITICAL(&s_lock);
    if (!s_weather_fetching) {
        s_weather_fetching = true;
        s_weather_dirty = true;
        launch = true;
    }
    portEXIT_CRITICAL(&s_lock);

    if (launch) {
        if (xTaskCreateWithCaps(weather_worker, "desk_weather", 8192, NULL, 3, NULL,
                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            portENTER_CRITICAL(&s_lock);
            s_weather_fetching = false;
            s_next_weather_us = esp_timer_get_time() + 60000000LL;
            s_weather_dirty = true;
            portEXIT_CRITICAL(&s_lock);
        }
    }
}

/* 调用方持有 s_lock。暂停指令只作用于正在计时的阶段。 */
static void set_paused_locked(bool paused, int64_t now)
{
    if (paused && (s_pomo_state == POMO_FOCUS || s_pomo_state == POMO_BREAK)) {
        int64_t left = s_pomo_deadline_us - now;
        if (left <= 0) return;
        s_pomo_rem_s = (int)((left + 999999LL) / 1000000LL);
        s_paused_from = s_pomo_state;
        s_pomo_state = POMO_PAUSED;
    } else if (!paused && s_pomo_state == POMO_PAUSED) {
        s_pomo_state = s_paused_from;
        s_pomo_deadline_us = now + (int64_t)s_pomo_rem_s * 1000000LL;
    } else {
        return;
    }
    s_pomo_ui_dirty = true;
}

void muse_cyber_desk_pomo_set_paused(bool paused)
{
    portENTER_CRITICAL(&s_lock);
    set_paused_locked(paused, esp_timer_get_time());
    portEXIT_CRITICAL(&s_lock);
}

void muse_cyber_desk_pomo_start(void)
{
    int fsecs = focus_secs_cfg();
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_lock);
    if (s_pomo_state == POMO_PAUSED) {
        set_paused_locked(false, now);
    } else {
        s_pomo_state = POMO_FOCUS;
        s_pomo_demo = false;
        s_pomo_total_s = fsecs;
        s_pomo_rem_s = fsecs;
        s_pomo_deadline_us = now + (int64_t)fsecs * 1000000LL;
    }
    s_pomo_ui_dirty = true;
    int rem = s_pomo_rem_s;
    portEXIT_CRITICAL(&s_lock);
    ESP_LOGI(TAG, "pomodoro started (%d s)", rem);
}

void muse_cyber_desk_pomo_pause_toggle(void)
{
    int fsecs = focus_secs_cfg();
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_lock);
    if (s_pomo_state != POMO_IDLE) {
        set_paused_locked(s_pomo_state != POMO_PAUSED, now);
    } else {
        s_pomo_state = POMO_FOCUS;
        s_pomo_demo = false;
        s_pomo_total_s = fsecs;
        s_pomo_rem_s = fsecs;
        s_pomo_deadline_us = now + (int64_t)fsecs * 1000000LL;
    }
    s_pomo_ui_dirty = true;
    portEXIT_CRITICAL(&s_lock);
}

void muse_cyber_desk_pomo_reset(void)
{
    int fsecs = focus_secs_cfg();
    portENTER_CRITICAL(&s_lock);
    s_pomo_state = POMO_IDLE;
    s_pomo_demo = false;
    s_pomo_total_s = fsecs;
    s_pomo_rem_s = fsecs;
    s_pomo_deadline_us = 0;
    s_pomo_ui_dirty = true;
    portEXIT_CRITICAL(&s_lock);
    ESP_LOGI(TAG, "pomodoro reset to %d min", fsecs / 60);
}

void muse_cyber_desk_pomo_set_minutes(int mins)
{
    if (mins < 1) mins = 1;
    if (mins > 180) mins = 180;
    muse_settings_set_pomo_mins(mins);
    int fsecs = mins * 60;
    portENTER_CRITICAL(&s_lock);
    if (s_pomo_state == POMO_IDLE || s_pomo_state == POMO_PAUSED) {
        s_pomo_state = POMO_IDLE;
        s_pomo_demo = false;
        s_pomo_total_s = fsecs;
        s_pomo_rem_s = fsecs;
        s_pomo_deadline_us = 0;
    }
    s_pomo_ui_dirty = true;
    portEXIT_CRITICAL(&s_lock);
    ESP_LOGI(TAG, "pomodoro default set to %d min", mins);
}

void muse_cyber_desk_pomo_cycle_preset(void)
{
    static const int PRESETS[] = { 5, 15, 25, 30, 45, 60 };
    int cur = muse_settings_pomo_mins();
    int next = PRESETS[0];
    for (size_t i = 0; i < sizeof(PRESETS) / sizeof(PRESETS[0]); i++) {
        if (PRESETS[i] > cur) {
            next = PRESETS[i];
            break;
        }
    }
    muse_cyber_desk_pomo_set_minutes(next);
}

void muse_cyber_desk_pomo_demo_seconds(int seconds)
{
    if (seconds < 1) seconds = 5;
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_lock);
    s_pomo_state = POMO_FOCUS;
    s_pomo_demo = true;
    s_pomo_total_s = seconds;
    s_pomo_rem_s = seconds;
    s_pomo_deadline_us = now + (int64_t)seconds * 1000000LL;
    s_pomo_ui_dirty = true;
    portEXIT_CRITICAL(&s_lock);
    ESP_LOGI(TAG, "pomodoro demo started (%d s)", seconds);
}

/* 串口诊断使用真机字体和 LVGL 坐标检查文字是否越界。 */
static bool pomo_layout_fits(void)
{
    if (!s_pomo_card || !muse_board->display_lock(100)) return false;
    lv_obj_update_layout(s_pomo_card);
    lv_area_t card, start, reset, bar;
    lv_obj_get_content_coords(s_pomo_card, &card);
    lv_obj_get_coords(s_btn_start, &start);
    lv_obj_get_coords(s_btn_reset, &reset);
    lv_obj_get_coords(s_pomo_bar, &bar);
    lv_area_t left = {card.x1, card.y1, start.x1 - 1, bar.y1 - 1};
    lv_area_t boxes[] = {left, left, left, start, reset};
    lv_obj_t *labels[] = {s_pomo_title_lbl, s_pomo_time_lbl, s_pomo_sub_lbl, s_btn_start_lbl, s_btn_reset_lbl};
    lv_area_t text[5];
    unsigned overflow = 0;
    for (size_t i = 0; i < sizeof(labels) / sizeof(labels[0]); i++) {
        lv_obj_t *label = labels[i];
        lv_area_t coords;
        lv_point_t size;
        lv_obj_get_content_coords(label, &coords);
        lv_text_get_size(&size, lv_label_get_text(label), lv_obj_get_style_text_font(label, LV_PART_MAIN),
                         lv_obj_get_style_text_letter_space(label, LV_PART_MAIN), 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        text[i] = (lv_area_t){coords.x1, coords.y1, coords.x1 + size.x - 1, coords.y1 + size.y - 1};
        if (text[i].x1 < boxes[i].x1 || text[i].y1 < boxes[i].y1 ||
            text[i].x2 > boxes[i].x2 || text[i].y2 > boxes[i].y2) {
            overflow |= 1u << i;
        }
        if (size.x > lv_area_get_width(&coords) || size.y > lv_area_get_height(&coords)) {
            overflow |= 1u << (i + 5);
        }
    }
    muse_board->display_unlock();
    bool overlap = text[0].y2 >= text[1].y1 || text[0].y2 >= text[2].y1 || text[1].x2 >= text[2].x1;
    if (overflow || overlap) {
        ESP_LOGW(TAG, "pomodoro layout: overflow=0x%x overlap=%d, rows=%ld/%ld/%ld",
                 overflow, overlap, (long)text[0].y2, (long)text[1].y1, (long)text[2].y1);
    }
    return !overflow && !overlap;
}

void muse_cyber_desk_status_json(char *out, size_t cap)
{
    static const char *const CAT_NAMES[] = {
        [CAT_IDLE] = "idle", [CAT_RESTING] = "resting", [CAT_PAUSED] = "paused",
        [CAT_STRETCHING] = "stretching", [CAT_ALERT] = "alert", [CAT_BLINKING] = "blinking",
    };
    char city[32], cond[24];
    portENTER_CRITICAL(&s_lock);
    const char *st = s_pomo_state == POMO_FOCUS ? "focus" :
                     s_pomo_state == POMO_BREAK ? "break" :
                     s_pomo_state == POMO_PAUSED ? "paused" : "idle";
    int rem = s_pomo_rem_s;
    int comp = s_pomo_completed;
    cat_pose_t cat_pose = s_cat_pose;
    int cat_paws = s_cat_paws;
    bool wok = s_weather_valid;
    int tc = s_temp_c;
    strlcpy(city, s_city, sizeof(city));
    strlcpy(cond, s_cond, sizeof(cond));
    portEXIT_CRITICAL(&s_lock);

    int fmin = muse_settings_pomo_mins();
    snprintf(out, cap,
             "{\"visible\":%s,\"pomo_state\":\"%s\",\"focus_min\":%d,\"rem_s\":%d,\"completed\":%d,"
             "\"weather_ok\":%s,\"city\":\"%s\",\"cond\":\"%s\",\"temp_c\":%d,\"pomo_layout_ok\":%s,"
             "\"cat_pose\":\"%s\",\"cat_paws\":%d}",
             s_visible ? "true" : "false", st, fmin, rem, comp,
             wok ? "true" : "false", city, cond, tc, pomo_layout_fits() ? "true" : "false",
             CAT_NAMES[cat_pose], cat_paws);
}

static void on_cat_tapped(lv_event_t *e)
{
    (void)e;
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_lock);
#if CONFIG_MUSE_LCKFB_CAMERA
    bool start_color = s_pomo_state == POMO_IDLE;
#endif
    if (s_pomo_state == POMO_FOCUS && now < s_pomo_deadline_us &&
        (s_cat_tap_deadline_us != s_pomo_deadline_us || now - s_cat_tap_us >= CAT_GREETING_US)) {
        s_cat_tap_us = now;
        s_cat_tap_deadline_us = s_pomo_deadline_us;
    } else if (s_pomo_state == POMO_BREAK && !s_break_stretched &&
               now >= s_cat_stretch_until_us && now < s_pomo_deadline_us) {
        s_break_stretched = true;
        s_cat_stretch_until_us = now + CAT_STRETCH_US;
        s_pomo_ui_dirty = true;
    }
    portEXIT_CRITICAL(&s_lock);
#if CONFIG_MUSE_LCKFB_CAMERA
    if (start_color) {
        s_color_message = lckfb_camera_color_start(s_color_target) ? "点猫寻色 · 点时间" : "相机忙 · 请重试";
        lv_label_set_text(s_pomo_title_lbl, s_color_message);
    }
#endif
    muse_state_poke();
}

static void on_time_clicked(lv_event_t *e)
{
    (void)e;
    muse_state_poke();
    pomo_state_t st;
    portENTER_CRITICAL(&s_lock);
    st = s_pomo_state;
    portEXIT_CRITICAL(&s_lock);
    if (st == POMO_IDLE || st == POMO_PAUSED) {
        muse_cyber_desk_pomo_cycle_preset();
    }
}

static void on_start_clicked(lv_event_t *e)
{
    (void)e;
    muse_state_poke();
    muse_cyber_desk_pomo_pause_toggle();
}

static bool s_reset_long_fired = false;

static void on_reset_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        s_reset_long_fired = false;
    } else if (code == LV_EVENT_LONG_PRESSED) {
        s_reset_long_fired = true;
        muse_state_poke();
        muse_cyber_desk_pomo_demo_seconds(5);
    } else if (code == LV_EVENT_CLICKED && !s_reset_long_fired) {
        muse_state_poke();
        muse_cyber_desk_pomo_reset();
    }
}

static void on_weather_clicked(lv_event_t *e)
{
    (void)e;
    muse_state_poke();
    muse_cyber_desk_refresh_weather();
}

static void style_cyber_card(lv_obj_t *card, uint32_t bg_hex, uint32_t border_hex)
{
    lv_obj_remove_style_all(card);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(card, lv_color_hex(bg_hex), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(border_hex), 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, 10, 0);
}

lv_obj_t *muse_cyber_desk_build(lv_obj_t *tv, muse_cyber_desk_font_fn_t font_for)
{
    s_font_for = font_for;
    setenv("TZ", "CST-8", 1);
    tzset();

    s_tile = lv_tileview_add_tile(tv, 0, 0, LV_DIR_RIGHT);
    lv_obj_set_scrollbar_mode(s_tile, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(s_tile, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_tile, lv_color_hex(0x060911), 0);
    lv_obj_set_style_bg_opa(s_tile, LV_OPA_COVER, 0);

    const lv_font_t *cjk = s_font_for ? s_font_for("周日") : &lv_font_unscii_16;
    const lv_font_t *pomo_font = cjk;
#if CONFIG_MUSE_CJK_FONT
    if (cjk->fallback) {
        /* Use the CJK glyphs' own baseline and line height in the timer card. */
        static lv_font_t timer_cjk;
        timer_cjk = *cjk->fallback;
        timer_cjk.fallback = &lv_font_unscii_16;
        pomo_font = &timer_cjk;
    }
#endif

    /* 1. Top Header Bar (y=6..34): Date/Weekday on left, Live Weather pill on right */
    lv_obj_t *hdr = lv_obj_create(s_tile);
    style_cyber_card(hdr, 0x0B1221, 0x1A2F4C);
    lv_obj_set_size(hdr, 304, 28);
    lv_obj_align(hdr, LV_ALIGN_TOP_MID, 0, 6);

    s_date_lbl = lv_label_create(hdr);
    lv_obj_set_style_text_font(s_date_lbl, cjk, 0);
    lv_obj_set_style_text_color(s_date_lbl, lv_color_hex(0x5CE1E6), 0);
    lv_label_set_text(s_date_lbl, "--/-- 同步时间");
    lv_obj_align(s_date_lbl, LV_ALIGN_LEFT_MID, 10, 0);

    s_weather_btn = lv_obj_create(hdr);
    lv_obj_remove_style_all(s_weather_btn);
    lv_obj_set_size(s_weather_btn, 148, 26);
    lv_obj_align(s_weather_btn, LV_ALIGN_RIGHT_MID, -8, 0);
    lv_obj_add_flag(s_weather_btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_weather_btn, on_weather_clicked, LV_EVENT_CLICKED, NULL);

    s_weather_lbl = lv_label_create(s_weather_btn);
    static lv_font_t weather_font;
    weather_font = lv_font_montserrat_16;
    weather_font.fallback = cjk;
    lv_obj_set_style_text_font(s_weather_lbl, &weather_font, 0);
    lv_obj_set_style_text_color(s_weather_lbl, lv_color_hex(0x7BDFF2), 0);
    lv_obj_set_style_text_align(s_weather_lbl, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_text(s_weather_lbl, "天气更新中...");
    lv_obj_align(s_weather_lbl, LV_ALIGN_RIGHT_MID, 0, 0);

    /* 2. Hero Pixel Clock Card (y=39..113) */
    lv_obj_t *clk_card = lv_obj_create(s_tile);
    style_cyber_card(clk_card, 0x0A0F1C, 0x00B4D8);
    lv_obj_set_style_border_width(clk_card, 2, 0);
    lv_obj_set_size(clk_card, 304, 74);
    lv_obj_align(clk_card, LV_ALIGN_TOP_MID, 0, 39);

    s_clk_buf = heap_caps_calloc(CLK_W * CLK_H, sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_clk_buf) {
        s_clk_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
        s_clk_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
        s_clk_dsc.header.w = CLK_W;
        s_clk_dsc.header.h = CLK_H;
        s_clk_dsc.header.stride = CLK_W * sizeof(uint16_t);
        s_clk_dsc.data_size = CLK_W * CLK_H * sizeof(uint16_t);
        s_clk_dsc.data = (const uint8_t *)s_clk_buf;

        s_clk_img = lv_image_create(clk_card);
        lv_image_set_src(s_clk_img, &s_clk_dsc);
        lv_obj_align(s_clk_img, LV_ALIGN_LEFT_MID, 8, 0);
        render_pixel_clock(-1, -1, -1, true, false);
    }

    s_cat_buf = heap_caps_calloc(CAT_W * CAT_H, sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_cat_buf) {
        s_cat_dsc.header = (lv_image_header_t){
            .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565,
            .w = CAT_W, .h = CAT_H, .stride = CAT_W * sizeof(uint16_t),
        };
        s_cat_dsc.data_size = CAT_W * CAT_H * sizeof(uint16_t);
        s_cat_dsc.data = (const uint8_t *)s_cat_buf;
        s_cat_img = lv_image_create(clk_card);
        lv_image_set_src(s_cat_img, &s_cat_dsc);
        lv_obj_align(s_cat_img, LV_ALIGN_RIGHT_MID, -6, 0);
        lv_obj_add_flag(s_cat_img, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(s_cat_img, on_cat_tapped, LV_EVENT_SHORT_CLICKED, NULL);
        render_focus_cat(CAT_IDLE, 0, 0);
    }

    /* 3. Cyber Pomodoro Focus Card (y=119..210) */
    int init_secs = focus_secs_cfg();
    portENTER_CRITICAL(&s_lock);
    s_pomo_total_s = init_secs;
    s_pomo_rem_s = init_secs;
    s_pomo_ui_dirty = true;
    portEXIT_CRITICAL(&s_lock);

    s_pomo_card = lv_obj_create(s_tile);
    style_cyber_card(s_pomo_card, 0x0C1324, 0x264068);
    lv_obj_set_size(s_pomo_card, 304, 90);
    lv_obj_align(s_pomo_card, LV_ALIGN_TOP_MID, 0, 119);

    s_pomo_title_lbl = lv_label_create(s_pomo_card);
    lv_obj_set_width(s_pomo_title_lbl, 184);
    lv_label_set_long_mode(s_pomo_title_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(s_pomo_title_lbl, pomo_font, 0);
    lv_obj_set_style_text_color(s_pomo_title_lbl, lv_color_hex(0x00F5D4), 0);
    lv_label_set_text(s_pomo_title_lbl, "番茄钟 · 点时间调整");
    lv_obj_align(s_pomo_title_lbl, LV_ALIGN_TOP_LEFT, 10, 3);

    s_pomo_time_lbl = lv_label_create(s_pomo_card);
    lv_obj_set_style_text_font(s_pomo_time_lbl, &lv_font_unscii_16, 0);
    lv_obj_set_style_text_color(s_pomo_time_lbl, lv_color_hex(0xFFFFFF), 0);
    lv_label_set_text_fmt(s_pomo_time_lbl, "%02d:00", init_secs / 60);
    lv_obj_align(s_pomo_time_lbl, LV_ALIGN_TOP_LEFT, 10, 42);

    /* 时长切换的点击范围与倒计时对齐，避开完成次数和按钮。 */
    lv_obj_t *time_hit = lv_obj_create(s_pomo_card);
    lv_obj_remove_style_all(time_hit);
    lv_obj_set_size(time_hit, 104, 32);
    lv_obj_align(time_hit, LV_ALIGN_TOP_LEFT, 4, 36);
    lv_obj_add_flag(time_hit, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(time_hit, on_time_clicked, LV_EVENT_CLICKED, NULL);

    s_pomo_sub_lbl = lv_label_create(s_pomo_card);
    /* UNSCII-16 每字符 16 像素，180:00 占 96 像素。 */
    lv_obj_set_width(s_pomo_sub_lbl, 84);
    lv_label_set_long_mode(s_pomo_sub_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(s_pomo_sub_lbl, pomo_font, 0);
    lv_obj_set_style_text_color(s_pomo_sub_lbl, lv_color_hex(0x8CA2C0), 0);
    lv_label_set_text(s_pomo_sub_lbl, "今日0");
    lv_obj_align(s_pomo_sub_lbl, LV_ALIGN_TOP_LEFT, 112, 36);

    s_pomo_bar = lv_bar_create(s_pomo_card);
    lv_obj_set_size(s_pomo_bar, 184, 10);
    lv_obj_align(s_pomo_bar, LV_ALIGN_BOTTOM_LEFT, 10, -10);
    lv_bar_set_range(s_pomo_bar, 0, 1000);
    lv_bar_set_value(s_pomo_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_pomo_bar, lv_color_hex(0x1B2A44), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_pomo_bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_pomo_bar, lv_color_hex(0x00F5D4), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_pomo_bar, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_pomo_bar, 5, LV_PART_MAIN);
    lv_obj_set_style_radius(s_pomo_bar, 5, LV_PART_INDICATOR);

    /* Start / Pause button */
    s_btn_start = lv_btn_create(s_pomo_card);
    lv_obj_set_size(s_btn_start, 88, 36);
    lv_obj_align(s_btn_start, LV_ALIGN_TOP_RIGHT, -10, 7);
    lv_obj_set_style_pad_all(s_btn_start, 0, 0);
    lv_obj_set_style_bg_color(s_btn_start, lv_color_hex(0x00B4D8), 0);
    lv_obj_set_style_bg_opa(s_btn_start, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_btn_start, 8, 0);
    lv_obj_set_style_shadow_width(s_btn_start, 0, 0);
    lv_obj_add_event_cb(s_btn_start, on_start_clicked, LV_EVENT_CLICKED, NULL);

    s_btn_start_lbl = lv_label_create(s_btn_start);
    lv_obj_set_style_text_font(s_btn_start_lbl, pomo_font, 0);
    lv_obj_set_style_text_color(s_btn_start_lbl, lv_color_hex(0x04101E), 0);
    lv_label_set_text(s_btn_start_lbl, "开始专注");
    lv_obj_center(s_btn_start_lbl);

    /* Reset button (short tap = reset 25m, long press = 5s live demo!) */
    s_btn_reset = lv_btn_create(s_pomo_card);
    lv_obj_set_size(s_btn_reset, 88, 36);
    lv_obj_align(s_btn_reset, LV_ALIGN_BOTTOM_RIGHT, -10, -7);
    lv_obj_set_style_pad_all(s_btn_reset, 0, 0);
    lv_obj_set_style_bg_color(s_btn_reset, lv_color_hex(0x1B2A44), 0);
    lv_obj_set_style_bg_opa(s_btn_reset, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_btn_reset, lv_color_hex(0x334E7B), 0);
    lv_obj_set_style_border_width(s_btn_reset, 1, 0);
    lv_obj_set_style_radius(s_btn_reset, 8, 0);
    lv_obj_set_style_shadow_width(s_btn_reset, 0, 0);
    lv_obj_add_event_cb(s_btn_reset, on_reset_event, LV_EVENT_ALL, NULL);

    s_btn_reset_lbl = lv_label_create(s_btn_reset);
    lv_obj_set_style_text_font(s_btn_reset_lbl, pomo_font, 0);
    lv_obj_set_style_text_color(s_btn_reset_lbl, lv_color_hex(0xB8C7E0), 0);
    lv_label_set_text(s_btn_reset_lbl, "重置");
    lv_obj_center(s_btn_reset_lbl);

    return s_tile;
}

lv_obj_t *muse_cyber_desk_tile(void)
{
    return s_tile;
}

void muse_cyber_desk_set_visible(bool visible)
{
    if (s_visible != visible) {
        s_visible = visible;
        if (visible) {
            s_drawn_sec = -1;
            portENTER_CRITICAL(&s_lock);
            s_pomo_ui_dirty = true;
            s_weather_dirty = true;
            portEXIT_CRITICAL(&s_lock);
        }
    }
}

bool muse_cyber_desk_is_visible(void)
{
    return s_visible;
}

bool muse_cyber_desk_keep_awake(void)
{
    if (muse_state_on_battery()) {
        return false;
    }
    portENTER_CRITICAL(&s_lock);
    bool running = (s_pomo_state == POMO_FOCUS || s_pomo_state == POMO_BREAK);
    portEXIT_CRITICAL(&s_lock);
    return s_visible || running;
}

void muse_cyber_desk_tick(void)
{
    if (!s_tile) return;
    int64_t now = esp_timer_get_time();
    if (now - s_last_tick_us < 200000LL) {
        return; /* 5 Hz check is plenty for clock + Pomodoro */
    }
    s_last_tick_us = now;

    /* 1. Start SNTP + periodic weather once Wi-Fi is connected */
    if (muse_wifi_connected()) {
        if (!s_sntp_started) {
            s_sntp_started = true;
            esp_sntp_config_t sntp_cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("ntp.aliyun.com");
            esp_netif_sntp_init(&sntp_cfg);
            s_next_weather_us = now + 2000000LL;
            ESP_LOGI(TAG, "SNTP started (CST-8)");
        }
        bool need_weather = false;
        portENTER_CRITICAL(&s_lock);
        if (!s_weather_fetching && now >= s_next_weather_us) {
            need_weather = true;
        }
        portEXIT_CRITICAL(&s_lock);
        if (need_weather) {
            muse_cyber_desk_refresh_weather();
        }
    }

    /* 2. Advance Pomodoro timer EVEN when user is on the Face tile! */
    time_t sec_epoch = time(NULL);
    struct tm tm_info;
    localtime_r(&sec_epoch, &tm_info);
    bool time_valid = tm_info.tm_year >= 124;
    uint32_t day = time_valid ? (tm_info.tm_year + 1900) * 10000 +
                                (tm_info.tm_mon + 1) * 100 + tm_info.tm_mday : 0;
    if (day != s_pomo_day) {
        int completed = day ? muse_settings_pomo_completed(day) : 0;
        portENTER_CRITICAL(&s_lock);
        s_pomo_completed = completed;
        s_pomo_ui_dirty = true;
        portEXIT_CRITICAL(&s_lock);
        s_pomo_day = day;
    }
    bool fire_focus_done = false;
    bool fire_break_done = false;
    int finished_focus_s = 0;
    int cfg_fsecs = focus_secs_cfg();
    pomo_state_t pstate;
    int prem = 0, ptotal = cfg_fsecs, pcomp = 0;
    bool pdirty = false;
    bool demo;
    int64_t cat_tap_elapsed_us = CAT_GREETING_US;

    portENTER_CRITICAL(&s_lock);
    if (s_pomo_state == POMO_FOCUS || s_pomo_state == POMO_BREAK) {
        int64_t left_us = s_pomo_deadline_us - now;
        int rem = left_us > 0 ? (int)((left_us + 999999LL) / 1000000LL) : 0;
        if (rem != s_pomo_rem_s) {
            s_pomo_rem_s = rem;
            s_pomo_ui_dirty = true;
        }
        if (left_us <= 0) {
            if (s_pomo_state == POMO_FOCUS) {
                finished_focus_s = s_pomo_total_s;
                if (!s_pomo_demo) s_pomo_completed++;
                s_pomo_state = POMO_BREAK;
                s_break_stretched = false;
                s_cat_stretch_until_us = now + CAT_STRETCH_US;
                s_pomo_total_s = BREAK_SECS;
                s_pomo_rem_s = BREAK_SECS;
                s_pomo_deadline_us = now + (int64_t)BREAK_SECS * 1000000LL;
                s_pomo_ui_dirty = true;
                fire_focus_done = true;
            } else {
                s_pomo_state = POMO_IDLE;
                s_pomo_total_s = cfg_fsecs;
                s_pomo_rem_s = cfg_fsecs;
                s_pomo_deadline_us = 0;
                s_pomo_ui_dirty = true;
                fire_break_done = true;
            }
        }
    }
    pstate = s_pomo_state;
    bool stretching = pstate == POMO_BREAK && now < s_cat_stretch_until_us;
    bool stretch_done = s_break_stretched;
    if (pstate == POMO_FOCUS && s_cat_tap_deadline_us == s_pomo_deadline_us) {
        cat_tap_elapsed_us = now - s_cat_tap_us;
    } else {
        s_cat_tap_deadline_us = 0;
    }
    prem = s_pomo_rem_s;
    ptotal = s_pomo_total_s > 0 ? s_pomo_total_s : 1;
    pcomp = s_pomo_completed;
    demo = s_pomo_demo;
    pdirty = s_pomo_ui_dirty;
    if (s_visible) {
        s_pomo_ui_dirty = false;
    }
    portEXIT_CRITICAL(&s_lock);

    if (fire_focus_done) {
        if (day && !demo) muse_settings_save_pomo_completed(day, pcomp);
        ESP_LOGI(TAG, "Pomodoro focus finished! Completed=%d; waking Cyber Cat to remind user", pcomp);
        printf("@pomo event=\"focus_done\" completed=%d\n", pcomp);
        fflush(stdout);
        char alert_msg[160];
        int done_mins = finished_focus_s >= 60 ? (finished_focus_s / 60) : muse_settings_pomo_mins();
        snprintf(alert_msg, sizeof(alert_msg),
                 "喵~ %d分钟专注完成啦！快站起来伸个懒腰，喝口水休息五分钟吧！", done_mins);
        if (!demo) muse_vision_speak_request(alert_msg, true);
    } else if (fire_break_done) {
        ESP_LOGI(TAG, "Pomodoro break finished!");
        printf("@pomo event=\"break_done\" completed=%d\n", pcomp);
        fflush(stdout);
        if (!demo) muse_vision_speak_request("喵~ 五分钟休息结束啦，随时可以开始下一轮专注哦！", true);
    }

    if (!s_visible) {
        return; /* Skip LVGL widget updates when off-screen */
    }

    cat_pose_t pose = stretching ? CAT_STRETCHING : pstate == POMO_FOCUS ? CAT_RESTING :
                      pstate == POMO_PAUSED ? CAT_PAUSED : CAT_IDLE;
    if (cat_tap_elapsed_us >= 0 && cat_tap_elapsed_us < CAT_GREETING_US) {
        pose = cat_tap_elapsed_us / CAT_BLINK_STEP_US == 1 ? CAT_BLINKING : CAT_ALERT;
    }
    int frame = (pose == CAT_RESTING || stretching) ? (int)((now / 600000LL) & 1) : 0;
#if CONFIG_MUSE_LCKFB_CAMERA
    int found = lckfb_camera_color_result();
    if (found && pstate == POMO_IDLE) {
        bool hit = found == s_color_target;
        s_color_message = hit ? "找到了！再点猫" : "对准目标色再试";
        lv_label_set_text(s_pomo_title_lbl, s_color_message);
        if (hit) {
            s_color_target = s_color_target == LCKFB_COLOR_BLUE ? LCKFB_COLOR_RED : s_color_target + 1;
            s_color_jump_until = now + 750000LL;
        }
    }
    if (pstate == POMO_IDLE && now < s_color_jump_until) {
        pose = CAT_ALERT;
        frame = (now / 180000LL) & 1;
    }
#endif
    int paws = pcomp + (demo && pstate == POMO_BREAK);
    render_focus_cat(pose, frame, paws > CAT_PAWS_MAX ? CAT_PAWS_MAX : paws);

    /* 3. Update Clock & Date when visible */
    int colon = (int)((now / 500000LL) & 1);

    int h = time_valid ? tm_info.tm_hour : -1;
    int m = time_valid ? tm_info.tm_min : -1;
    int s = time_valid ? tm_info.tm_sec : -1;

    if (s != s_drawn_sec || colon != s_drawn_colon) {
        render_pixel_clock(h, m, s, colon != 0, pstate == POMO_FOCUS);
        s_drawn_sec = s;
        s_drawn_colon = colon;
    }
    if (m != s_drawn_min || h != s_drawn_hour) {
        static const char *const WEEKDAYS[7] = { "周日", "周一", "周二", "周三", "周四", "周五", "周六" };
        if (time_valid) {
            char dbuf[40];
            snprintf(dbuf, sizeof(dbuf), "%02d-%02d %s",
                     tm_info.tm_mon + 1, tm_info.tm_mday, WEEKDAYS[tm_info.tm_wday % 7]);
            lv_label_set_text(s_date_lbl, dbuf);
        } else {
            lv_label_set_text(s_date_lbl, muse_wifi_connected() ? "正在校时..." : "未连Wi-Fi");
        }
        s_drawn_min = m;
        s_drawn_hour = h;
    }

    /* 4. Update Weather pill when changed */
    bool wdirty = false;
    bool wvalid = false;
    bool wfetching = false;
    char wcity[32], wcond[24];
    int wtemp = 0;
    uint32_t wcol = 0x7BDFF2;

    portENTER_CRITICAL(&s_lock);
    bool stale = s_weather_valid && now - s_weather_updated_us >= 30LL * 60 * 1000000;
    if (s_weather_dirty || stale != s_weather_stale_shown) {
        wdirty = true;
        s_weather_stale_shown = stale;
        s_weather_dirty = false;
        wvalid = s_weather_valid;
        wfetching = s_weather_fetching;
        strlcpy(wcity, s_city, sizeof(wcity));
        strlcpy(wcond, s_cond, sizeof(wcond));
        wtemp = s_temp_c;
        wcol = s_weather_color;
    }
    portEXIT_CRITICAL(&s_lock);

    if (wdirty) {
        if (wvalid) {
            char wbuf[64];
            snprintf(wbuf, sizeof(wbuf), "%s %s %d°C", wcity, stale ? "上次" : wcond, wtemp);
            lv_obj_set_style_text_color(s_weather_lbl, lv_color_hex(wcol), 0);
            lv_label_set_text(s_weather_lbl, wbuf);
        } else {
            lv_obj_set_style_text_color(s_weather_lbl, lv_color_hex(0x7BDFF2), 0);
            lv_label_set_text(s_weather_lbl, wfetching ? "更新天气..." : "点此刷新天气");
        }
    }

    /* 5. Update Pomodoro widgets when changed */
    if (pdirty) {
        char tbuf[16];
        snprintf(tbuf, sizeof(tbuf), "%02d:%02d", prem / 60, prem % 60);
        lv_label_set_text(s_pomo_time_lbl, tbuf);

        char sbuf[32];
        if (pcomp >= 1000) {
            snprintf(sbuf, sizeof(sbuf), "999+");
        } else {
            snprintf(sbuf, sizeof(sbuf), "%s%d", time_valid ? "今日" : "本次", pcomp);
        }
        lv_label_set_text(s_pomo_sub_lbl, sbuf);

        int elapsed_permil = ((ptotal - prem) * 1000) / ptotal;
        if (elapsed_permil < 0) elapsed_permil = 0;
        if (elapsed_permil > 1000) elapsed_permil = 1000;
        lv_bar_set_value(s_pomo_bar, pstate == POMO_IDLE ? 0 : elapsed_permil, LV_ANIM_OFF);

        if (pstate == POMO_FOCUS) {
            lv_label_set_text(s_pomo_title_lbl, "专注进行中");
            lv_obj_set_style_text_color(s_pomo_title_lbl, lv_color_hex(0x00F5D4), 0);
            lv_obj_set_style_border_color(s_pomo_card, lv_color_hex(0x00F5D4), 0);
            lv_obj_set_style_bg_color(s_pomo_bar, lv_color_hex(0x00F5D4), LV_PART_INDICATOR);
            lv_obj_set_style_bg_color(s_btn_start, lv_color_hex(0xFFB703), 0);
            lv_label_set_text(s_btn_start_lbl, "暂停");
        } else if (pstate == POMO_BREAK) {
            lv_label_set_text(s_pomo_title_lbl, !s_cat_img ? "休息时间" : stretch_done ? "伸展完成" :
                              stretching ? "跟我伸个懒腰" : "点猫爪一起伸懒腰");
            lv_obj_set_style_text_color(s_pomo_title_lbl, lv_color_hex(0xFFD166), 0);
            lv_obj_set_style_border_color(s_pomo_card, lv_color_hex(0xFFD166), 0);
            lv_obj_set_style_bg_color(s_pomo_bar, lv_color_hex(0xFFD166), LV_PART_INDICATOR);
            lv_obj_set_style_bg_color(s_btn_start, lv_color_hex(0xFFB703), 0);
            lv_label_set_text(s_btn_start_lbl, "暂停");
        } else if (pstate == POMO_PAUSED) {
            lv_label_set_text(s_pomo_title_lbl, "已暂停");
            lv_obj_set_style_text_color(s_pomo_title_lbl, lv_color_hex(0xFF9F1C), 0);
            lv_obj_set_style_border_color(s_pomo_card, lv_color_hex(0xFF9F1C), 0);
            lv_obj_set_style_bg_color(s_btn_start, lv_color_hex(0x00F5D4), 0);
            lv_label_set_text(s_btn_start_lbl, "继续");
        } else {
#if CONFIG_MUSE_LCKFB_CAMERA
            lv_label_set_text(s_pomo_title_lbl, s_cat_img ? s_color_message : "番茄钟 · 点时间调整");
#else
            lv_label_set_text(s_pomo_title_lbl, "番茄钟 · 点时间调整");
#endif
            lv_obj_set_style_text_color(s_pomo_title_lbl, lv_color_hex(0x5CE1E6), 0);
            lv_obj_set_style_border_color(s_pomo_card, lv_color_hex(0x264068), 0);
            lv_obj_set_style_bg_color(s_pomo_bar, lv_color_hex(0x00F5D4), LV_PART_INDICATOR);
            lv_obj_set_style_bg_color(s_btn_start, lv_color_hex(0x00B4D8), 0);
            lv_label_set_text(s_btn_start_lbl, "开始专注");
        }
    }
}
