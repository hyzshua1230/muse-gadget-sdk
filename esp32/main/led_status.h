/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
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
#include <stddef.h>
#include <stdint.h>

typedef enum {
    LED_STATE_BOOT,
    LED_STATE_SETUP_IDLE,
    LED_STATE_BLE_ADVERTISING,
    LED_STATE_BLE_CONNECTED,
    LED_STATE_PAIRING_CONFIRM_REQUIRED,
    LED_STATE_WIFI_CONNECTING,
    LED_STATE_WIFI_CONNECTED,
    LED_STATE_AUTH_OK,
    LED_STATE_VM_SWITCHING,
    LED_STATE_VM_OK,
    LED_STATE_WS_CONNECTED,
    LED_STATE_WS_DISCONNECTED,
    LED_STATE_UNPAIRED,
    LED_STATE_ERROR,
} led_state_t;

bool led_status_init(void);
void led_status_set_state(led_state_t state);
// Show a short title (the agent's name) on backends with a display; NULL or ""
// clears it. Other backends ignore it.
void led_status_set_title(const char *title);

// Display backends only: the screen size in pixels. Returns false without a
// display.
bool led_status_display_info(int *width, int *height);
// Bits per pixel the screen shows: 16 for the RGB565 colour LCDs, 4 for
// six-colour e-paper (the reTerminal E1002's Spectra 6), 1 for black and
// white e-paper, 0 without a display.
int led_status_display_bits(void);
// Draw w x h pixels at (x, y). `pixels` holds RGB565, 2 bytes each with the
// high byte first, left to right and top to bottom; at most 23 full rows'
// worth per call. The first call replaces the animation and title until
// led_status_show_animation(); the status bars and dot stay on top. E-paper
// dithers colour to its inks (black and white, or the E1002's six), and shows
// it only at led_status_draw_done().
bool led_status_draw_rect(int x, int y, int w, int h, const uint16_t *pixels);
// The image is complete: e-paper refreshes now, and returns once it has
// (a second or two in black and white, about 30 s in six colours). LCDs have
// shown each draw already.
void led_status_draw_done(void);
// Clear the image and bring back the animation and title.
void led_status_show_animation(void);

// What the voice chat is doing, shown on the LED ring in place of the
// connection status until it is back to idle. An error flashes red three
// times and then returns to idle by itself.
typedef enum {
    LED_VOICE_IDLE,
    LED_VOICE_LISTENING,     // blue level meter (led_status_set_level)
    LED_VOICE_TRANSCRIBING,  // amber comet
    LED_VOICE_THINKING,      // purple comet: waiting for the agent
    LED_VOICE_BUFFERING,     // green comet: the reply is being synthesised
    LED_VOICE_SPEAKING,      // green breathing
    LED_VOICE_ERROR,
    LED_VOICE_REPLAY_WAIT,   // EasyInput：两灯暖黄呼吸，等待完整缓存
    LED_VOICE_REPLAY_NOTICE, // EasyInput：暖黄闪烁两次
    LED_VOICE_END_CANDIDATE, // EasyInput：蓝色呼吸，仍在接收停顿后的语音
    LED_VOICE_FOLLOWUP,      // EasyInput：青蓝呼吸，免唤醒连续追问窗口
    LED_VOICE_GREETING,      // EasyInput：青绿柔光，唤醒应答播报中（麦克风未开启）
} led_voice_t;
#if CONFIG_HOMEHUB_EASYINPUT_OLED
// 只读取已发布状态；OLED任务不持有LED锁执行I2C。
void led_status_oled_snapshot(led_voice_t *voice, bool *radio_dark);
void led_status_oled_failure(const char **status, const char **hint);
void led_status_set_voice_failure(unsigned lights, const char *why);
#endif

void led_status_set_voice(led_voice_t voice);
// EasyInput：1灯为识别/录音，2灯为合成，3灯为播放，5灯为其他错误。
void led_status_set_voice_error(unsigned lights);
void led_status_replay_notice(unsigned lights);
// EasyInput：实际进入唤醒监听时柔和提示一次；停止监听时取消。
void led_status_set_wake_listening(bool listening);
void led_status_show_brightness(void);
#if CONFIG_HOMEHUB_LED_BACKEND_EASYINPUT_V2
void led_status_set_story(bool story);
#endif
#if CONFIG_HOMEHUB_RADIO
void led_status_radio_dark(bool dark);
#endif
// Microphone level for LED_VOICE_LISTENING, 0 to 1.
void led_status_set_level(float level);
// Show the speaker volume (0 to 100) on the ring for a moment, over whatever
// it shows.
void led_status_show_volume(int percent);
