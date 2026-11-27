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

/* LCKFB-SZPI-ESP32-S3-VA. Board wiring follows LCKFB's hardware/driver
 * documentation and the szpi-esp32s3 reference pin map in xiaozhi-esp32. */
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_codec_dev_defaults.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_touch_ft5x06.h"
#include "esp_lv_adapter.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "muse_audio.h"
#include "muse_board.h"
#include "muse_mem.h"
#if CONFIG_MUSE_MOTION_GESTURES
#include "qmi8658_motion.h"
#endif

static const char *TAG = "lckfb_szpi";

enum {
    LCD_WIDTH = 320,
    LCD_HEIGHT = 240,
    DRAW_LINES = 16,
    LCD_BACKLIGHT_GPIO = GPIO_NUM_42,
    EXPANDER_ADDR = 0x19,
    EXPANDER_OUTPUT = 0x01,
    EXPANDER_DIRECTION = 0x03,
    EXPANDER_LCD_CS = 1 << 0,
    EXPANDER_PA_EN = 1 << 1,
    EXPANDER_CAMERA_PWDN = 1 << 2,
    /* esp_codec_dev expects the 8-bit address and shifts it internally. */
    MIC_CODEC_ADDR = 0x82,
};

static i2c_master_bus_handle_t s_i2c;
static i2c_master_dev_handle_t s_expander;
static SemaphoreHandle_t s_expander_lock;
static uint8_t s_outputs = EXPANDER_LCD_CS | EXPANDER_CAMERA_PWDN;
static muse_gpio_button_t s_boot;

static esp_err_t expander_write(uint8_t reg, uint8_t value)
{
    const uint8_t data[] = {reg, value};
    return i2c_master_transmit(s_expander, data, sizeof(data), 100);
}

static esp_err_t expander_set(uint8_t mask, bool high)
{
    xSemaphoreTake(s_expander_lock, portMAX_DELAY);
    uint8_t next = high ? s_outputs | mask : s_outputs & ~mask;
    esp_err_t err = expander_write(EXPANDER_OUTPUT, next);
    if (err == ESP_OK) {
        s_outputs = next;
    }
    xSemaphoreGive(s_expander_lock);
    return err;
}

esp_err_t lckfb_szpi_set_camera_power(bool on)
{
    /* PCA9557 IO2 is active-low PWDN: 0 = camera powered on, 1 = sleep. */
    return expander_set(EXPANDER_CAMERA_PWDN, !on);
}

static esp_err_t init(void)
{
    const i2c_master_bus_config_t bus = {
        .i2c_port = I2C_NUM_1,
        .sda_io_num = GPIO_NUM_1,
        .scl_io_num = GPIO_NUM_2,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus, &s_i2c), TAG, "I2C bus");
    const i2c_device_config_t expander = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = EXPANDER_ADDR,
        .scl_speed_hz = 100000,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_i2c, &expander, &s_expander), TAG, "PCA9557");
    s_expander_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_expander_lock, ESP_ERR_NO_MEM, TAG, "PCA9557 lock");
    /* Set the output latch first: speaker muted, camera asleep, LCD deselected. */
    ESP_RETURN_ON_ERROR(expander_write(EXPANDER_OUTPUT, s_outputs), TAG, "PCA9557 latch");
    ESP_RETURN_ON_ERROR(expander_write(EXPANDER_DIRECTION, 0xf8), TAG, "PCA9557 direction");
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_boot, GPIO_NUM_0), TAG, "BOOT button");
    s_boot.pressed = gpio_get_level(GPIO_NUM_0) == 0;
    return ESP_OK;
}

static esp_err_t init_panel(esp_lcd_panel_io_handle_t *io, esp_lcd_panel_handle_t *panel)
{
    const ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_0, .freq_hz = 20000, .clk_cfg = LEDC_AUTO_CLK,
    };
    const ledc_channel_config_t backlight = {
        .gpio_num = LCD_BACKLIGHT_GPIO, .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0, .timer_sel = LEDC_TIMER_0,
    };
    ESP_RETURN_ON_ERROR(ledc_timer_config(&timer), TAG, "backlight timer");
    ESP_RETURN_ON_ERROR(ledc_channel_config(&backlight), TAG, "backlight output");
    ESP_RETURN_ON_ERROR(ledc_stop(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 1), TAG, "backlight off");

    const spi_bus_config_t bus = {
        .sclk_io_num = GPIO_NUM_41, .mosi_io_num = GPIO_NUM_40,
        .miso_io_num = GPIO_NUM_NC, .quadwp_io_num = GPIO_NUM_NC, .quadhd_io_num = GPIO_NUM_NC,
        .max_transfer_sz = LCD_WIDTH * DRAW_LINES * sizeof(uint16_t),
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH_AUTO), TAG, "LCD SPI");
    const esp_lcd_panel_io_spi_config_t spi = {
        .cs_gpio_num = GPIO_NUM_NC, .dc_gpio_num = GPIO_NUM_39, .spi_mode = 2,
        .pclk_hz = 80 * 1000 * 1000, .trans_queue_depth = 10,
        .lcd_cmd_bits = 8, .lcd_param_bits = 8,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi(SPI3_HOST, &spi, io), TAG, "LCD IO");
    const esp_lcd_panel_dev_config_t st7789 = {
        .reset_gpio_num = GPIO_NUM_NC, .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_st7789(*io, &st7789, panel), TAG, "ST7789");
    /* The vendor startup sequence keeps the panel deselected during reset. */
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(*panel), TAG, "LCD software reset");
    ESP_RETURN_ON_ERROR(expander_set(EXPANDER_LCD_CS, false), TAG, "LCD select");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(*panel), TAG, "LCD init");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_invert_color(*panel, true), TAG, "LCD colors");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_swap_xy(*panel, true), TAG, "LCD swap axes");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_mirror(*panel, true, false), TAG, "LCD mirror");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(*panel, true), TAG, "LCD on");
    return ledc_stop(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0);
}

static lv_indev_t *register_touch(lv_display_t *display)
{
    esp_lcd_panel_io_i2c_config_t i2c = ESP_LCD_TOUCH_IO_I2C_FT5x06_CONFIG();
    i2c.scl_speed_hz = 400000;
    esp_lcd_panel_io_handle_t io;
    if (esp_lcd_new_panel_io_i2c(s_i2c, &i2c, &io) != ESP_OK) {
        return NULL;
    }
    const esp_lcd_touch_config_t config = {
        .x_max = LCD_HEIGHT, .y_max = LCD_WIDTH,
        .rst_gpio_num = GPIO_NUM_NC, .int_gpio_num = GPIO_NUM_NC,
        .flags = { .swap_xy = true, .mirror_x = true },
    };
    esp_lcd_touch_handle_t controller;
    if (esp_lcd_touch_new_i2c_ft5x06(io, &config, &controller) != ESP_OK) {
        esp_lcd_panel_io_del(io);
        return NULL;
    }
    const esp_lv_adapter_touch_config_t touch = ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(display, controller);
    lv_indev_t *input = esp_lv_adapter_register_touch(&touch);
    if (!input) {
        esp_lcd_touch_del(controller);
        esp_lcd_panel_io_del(io);
    }
    return input;
}

static lv_display_t *display_start(lv_indev_t **touch)
{
    esp_lcd_panel_io_handle_t io;
    esp_lcd_panel_handle_t panel;
    if (init_panel(&io, &panel) != ESP_OK) {
        return NULL;
    }
    esp_lv_adapter_config_t adapter = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    adapter.task_core_id = MUSE_UI_CORE;
    adapter.task_priority = MUSE_UI_PRIORITY;
    if (esp_lv_adapter_init(&adapter) != ESP_OK) {
        return NULL;
    }
    const esp_lv_adapter_display_config_t config = {
        .panel = panel, .panel_io = io,
        .profile = {
            .interface = ESP_LV_ADAPTER_PANEL_IF_OTHER, .rotation = ESP_LV_ADAPTER_ROTATE_0,
            .hor_res = LCD_WIDTH, .ver_res = LCD_HEIGHT, .buffer_height = DRAW_LINES,
            .require_double_buffer = true,
        },
        .tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE,
    };
    lv_display_t *display = esp_lv_adapter_register_display(&config);
    if (!display) {
        return NULL;
    }
    *touch = register_touch(display);
    if (!*touch) {
        ESP_LOGW(TAG, "FT6336 unavailable; use BOOT for pairing and talk");
    }
    return esp_lv_adapter_start() == ESP_OK ? display : NULL;
}

static bool display_lock(int timeout_ms)
{
    return esp_lv_adapter_lock(timeout_ms) == ESP_OK;
}

static void set_brightness(int pct)
{
    esp_err_t err;
    if (pct <= 0 || pct >= 100) {
        /* The panel backlight is active low. Hold each endpoint at a steady level. */
        err = ledc_stop(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, pct <= 0);
    } else {
        uint32_t duty = (uint32_t)(100 - pct) * 1024 / 100;
        err = ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty);
        if (err == ESP_OK) {
            err = ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
        }
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "backlight %d%%: %s", pct, esp_err_to_name(err));
    }
}

static int pa_setup(int16_t pin, audio_gpio_dir_t direction, audio_gpio_mode_t mode)
{
    (void)mode;
    return pin == EXPANDER_PA_EN && direction == AUDIO_GPIO_DIR_OUT
           ? ESP_CODEC_DEV_OK : ESP_CODEC_DEV_INVALID_ARG;
}

static int pa_set(int16_t pin, bool on)
{
    if (pin != EXPANDER_PA_EN) {
        return ESP_CODEC_DEV_INVALID_ARG;
    }
    esp_err_t err = expander_set(EXPANDER_PA_EN, on);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PA enable=%d: %s", on, esp_err_to_name(err));
        return ESP_CODEC_DEV_WRITE_FAIL;
    }
    return ESP_CODEC_DEV_OK;
}

static esp_err_t audio_init(esp_codec_dev_handle_t *speaker, esp_codec_dev_handle_t *mic)
{
    i2s_chan_handle_t tx, rx;
    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    channel.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&channel, &tx, &rx), TAG, "duplex I2S");
    const i2s_std_config_t config = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MUSE_AUDIO_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = GPIO_NUM_38, .ws = GPIO_NUM_13, .bclk = GPIO_NUM_14,
            .din = GPIO_NUM_12, .dout = GPIO_NUM_45,
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(tx, &config), TAG, "I2S TX");
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(rx, &config), TAG, "I2S RX");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(tx), TAG, "enable I2S TX");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(rx), TAG, "enable I2S RX");

    audio_codec_i2s_cfg_t i2s = { .port = I2S_NUM_0, .rx_handle = rx, .tx_handle = tx };
    const audio_codec_data_if_t *data = audio_codec_new_i2s_data(&i2s);
    audio_codec_i2c_cfg_t i2c = { .port = I2C_NUM_1, .addr = ES8311_CODEC_DEFAULT_ADDR, .bus_handle = s_i2c };
    const audio_codec_ctrl_if_t *speaker_ctrl = audio_codec_new_i2c_ctrl(&i2c);
    i2c.addr = MIC_CODEC_ADDR;
    const audio_codec_ctrl_if_t *mic_ctrl = audio_codec_new_i2c_ctrl(&i2c);
    ESP_RETURN_ON_FALSE(data && speaker_ctrl && mic_ctrl, ESP_ERR_NO_MEM, TAG, "codec interfaces");

    /* The codec's open/close sequence controls the amp, including the first open.
     * Negative pa_gain compensates for the quiet NS4150B/speaker path by adding
     * +12 dB on ES8311 DAC_REG32 (70% -> +0.6 dB, 100% -> +15.6 dB; max +32 dB). */
    static const audio_codec_gpio_if_t pa = { .setup = pa_setup, .set = pa_set };
    es8311_codec_cfg_t dac = {
        .ctrl_if = speaker_ctrl, .gpio_if = &pa, .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
        .pa_pin = EXPANDER_PA_EN, .use_mclk = true,
        .hw_gain = { .pa_voltage = 5.0f, .codec_dac_voltage = 3.3f, .pa_gain = -12.0f },
    };
    /* With two Philips slots, route only MIC1. MIC3 is the PA loopback. */
    es7210_codec_cfg_t adc = { .ctrl_if = mic_ctrl, .mic_selected = ES7210_SEL_MIC1 };
    const audio_codec_if_t *speaker_codec = es8311_codec_new(&dac);
    const audio_codec_if_t *mic_codec = es7210_codec_new(&adc);
    ESP_RETURN_ON_FALSE(speaker_codec && mic_codec, ESP_FAIL, TAG, "ES8311/ES7210 init");

    esp_codec_dev_cfg_t speaker_dev = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT, .codec_if = speaker_codec, .data_if = data,
    };
    esp_codec_dev_cfg_t mic_dev = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN, .codec_if = mic_codec, .data_if = data,
    };
    *speaker = esp_codec_dev_new(&speaker_dev);
    *mic = esp_codec_dev_new(&mic_dev);
    return *speaker && *mic ? ESP_OK : ESP_ERR_NO_MEM;
}

static unsigned poll_buttons(void)
{
    return muse_gpio_button_poll(&s_boot);
}

#if CONFIG_MUSE_MOTION_GESTURES
static esp_err_t motion_enable(bool enable)
{
    return muse_qmi8658_enable(s_i2c, enable);
}
#endif

static const muse_board_t s_board = {
    .name = "LCKFB SZPI ESP32-S3",
    .width = LCD_WIDTH,
    .height = LCD_HEIGHT,
    .diagonal_in = 2.0f,
    .touch = true,
    .touch_talk = true,
    .talk_button = "boot",
    .talk_hint = { LV_ALIGN_TOP_LEFT, 8, 8 },
    .frame_ms = 40,
    .init = init,
    .display_start = display_start,
    .display_lock = display_lock,
    .display_unlock = esp_lv_adapter_unlock,
    .set_brightness = set_brightness,
    .audio_init = audio_init,
    .mic_slot = 0,
    .poll_buttons = poll_buttons,
#if CONFIG_MUSE_MOTION_GESTURES
    .motion_enable = motion_enable,
    .motion_read = muse_qmi8658_read,
#endif
};

const muse_board_t *muse_board_get(void)
{
    return &s_board;
}
