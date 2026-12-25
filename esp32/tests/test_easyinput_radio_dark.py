"""Run the EasyInput dark, brightness and mute branches with a fake strip."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class RadioDark(unittest.TestCase):
    def test_dark_entry_exit_and_retry(self):
        source = (ROOT / "main/led_status.c").read_text()
        start = source.index("#if CONFIG_HOMEHUB_RADIO", source.index("static bool voice_render("))
        end = source.index("#if CONFIG_HOMEHUB_VOICE", start)
        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdatomic.h>
#define CONFIG_HOMEHUB_RADIO 1
enum { ESP_OK, VOICE_FRAME_MS = 40, RING_LEDS = 5,
       LED_VOICE_IDLE, LED_VOICE_ERROR, LED_STATE_ERROR };
typedef struct { int r, g, b; } rgb_t;
static atomic_bool s_radio_dark;
static int s_strip = 1;
static int clears, waits, draws, brightness_until;
static bool fail, muted;
static int led_strip_clear(int strip) {
    assert(strip == s_strip);
    ++clears;
    return fail ? -1 : ESP_OK;
}
static void led_wait(int ms) { assert(ms == 40); ++waits; }
static bool easyinput_board_muted(void) { return muted; }
static int esp_timer_get_time(void) { return 0; }
static void ring_show(const rgb_t *px) { assert(px[0].r > 0); ++draws; }
static void ring_fill(rgb_t c) { ring_show(&c); }

static bool render(void) {
    int voice = LED_VOICE_IDLE, state = 0, network_light = 0;
""" + source[start:end] + r"""
    return false;  // Fall through to normal voice or connection rendering.
}

int main(void) {
    assert(!render() && clears == 0);
    atomic_store(&s_radio_dark, true);
    muted = true;
    for (int i = 0; i < 25; ++i) assert(render());
    assert(clears == 1 && draws == 0 && waits == 25);
    atomic_store(&s_radio_dark, false);
    assert(render() && draws == 1);
    muted = false;
    assert(!render());

    atomic_store(&s_radio_dark, true);
    fail = true;
    assert(render() && clears == 2);
    fail = false;
    assert(render() && clears == 3);
    brightness_until = 100;
    assert(render() && clears == 3 && draws == 1);
    atomic_store(&s_radio_dark, false);
    assert(render() && draws == 2);
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / "dark"
            subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=c11",
                            "-Wall", "-Wextra", "-Werror", "-x", "c", "-", "-o", binary],
                           input=harness, text=True, check=True)
            subprocess.run([binary], check=True)
