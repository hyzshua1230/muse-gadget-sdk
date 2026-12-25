"""Exercise the production page sender against a recording I2C bus."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class OledPages(unittest.TestCase):
    def test_page_transactions(self):
        source = (ROOT / "main/easyinput_oled.c").read_text()
        sender = source[source.index("static esp_err_t commands("):
                        source.index("static const char *network_short_label")]
        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

typedef int esp_err_t;
enum { ESP_OK, ESP_ERR_INVALID_SIZE, IO_ERROR };
static int s_device;
static uint8_t frame[1024], previous[1024];
static unsigned calls, pages, page;
static bool fail_data;

static int i2c_master_transmit(int device, const uint8_t *data, size_t size, int timeout) {
    assert(device == s_device && timeout == 100);
    if (calls++ % 2 == 0) {
        assert(size == 4 && data[0] == 0 && data[2] == 0 && data[3] == 0x10);
        page = data[1] - 0xb0;
        assert(page < 8 && !(pages & (1u << page)));
    } else {
        assert(size == 129 && data[0] == 0x40);
        assert(!memcmp(data + 1, frame + page * 128, 128));
        if (fail_data) return IO_ERROR;
        pages |= 1u << page;
    }
    return ESP_OK;
}
""" + sender + r"""
static void check(bool first, unsigned expected_pages, unsigned expected_calls) {
    calls = pages = 0;
    assert(display_frame(frame, previous, first) == ESP_OK);
    assert(pages == expected_pages && calls == expected_calls);
    assert(!memcmp(frame, previous, sizeof(frame)));
}

int main(void) {
    check(true, 0xff, 16);  // Blank first frame still initializes panel RAM.
    check(false, 0, 0);
    frame[3 * 128 - 1] = 42;
    check(false, 1u << 2, 2);
    check(false, 0, 0);
    memset(frame, 0xaa, sizeof(frame));
    check(false, 0xff, 16);

    calls = pages = 0;
    frame[1023] = 1;
    fail_data = true;
    assert(display_frame(frame, previous, false) == IO_ERROR);
    assert(previous[1023] == 0xaa);
    fail_data = false;
    check(false, 1u << 7, 2);
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / "pages"
            subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=c11",
                            "-Wall", "-Wextra", "-Werror", "-x", "c", "-", "-o", binary],
                           input=harness, text=True, check=True)
            subprocess.run([binary], check=True)
