"""检查播放所有权边界，并用模拟时钟执行实际电台状态函数。"""
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def block(source, marker):
    start = source.index(marker)
    begin = source.index("{", start)
    depth, end = 1, begin + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


class RadioOwnership(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.voice = (ROOT / "main/voice.c").read_text(encoding="utf-8")
        cls.radio = (ROOT / "main/radio.c").read_text(encoding="utf-8")

    def test_failed_radio_pause_releases_claim_without_starting_ai(self):
        # 通知也会申请电台输出锁；此测试只约束原AI语音主流程。
        task = self.voice[self.voice.index("static void voice_task("):]
        failed = block(task, "if (!radio_pause(true))")
        self.assertIn("radio_pause(false);", failed)
        self.assertIn("voice_wake_stop()", failed)
        self.assertIn("continue;", failed)
        self.assertNotIn("run_turn()", failed)

    def test_player_timeout_defers_release_until_idle(self):
        pending = block(self.voice, "if (radio_release_pending)")
        waiting = block(pending, "if (!voice_player_wait(0))")
        self.assertIn("continue;", waiting)
        self.assertNotIn("radio_pause(false)", waiting)
        self.assertLess(pending.index("voice_player_wait(0)"), pending.index("radio_pause(false)"))
        self.assertIn("radio_release_pending = true;", self.voice)
        task = self.voice[self.voice.index("static void voice_task("):]
        self.assertLess(task.index("if (radio_release_pending)"), task.index("xQueueReceive(s_events"))

    def test_wakeup_checks_radio_before_claiming_recording(self):
        claim = self.voice[self.voice.index("if (!voice_wake_poll())"):]
        claim = claim[:claim.index("s_auto_record = true;")]
        self.assertLess(claim.index("radio_enabled()"), claim.index("atomic_compare_exchange_strong"))

    def test_buffered_mp3_is_not_blocked_by_network_refill(self):
        refill = block(self.radio, "if (used < 4096)")
        self.assertRegex(refill, r"xStreamBufferReceive\([^;]+,0\)")
        self.assertNotIn("pdMS_TO_TICKS", refill)

    def test_asr_buffer_covers_connection_with_headroom(self):
        header = (ROOT / "components/muse/muse_qwen_asr.h").read_text(encoding="utf-8")
        session = (ROOT / "components/muse/muse_chat_session.cpp").read_text(encoding="utf-8")
        asr = (ROOT / "components/muse/muse_qwen_asr.cpp").read_text(encoding="utf-8")
        timeout = int(re.search(r"#define MUSE_QWEN_ASR_CONNECT_TIMEOUT_MS (\d+)", header)[1])
        capacity = re.search(r"#define IN_BYTES \(MIC_RATE \* 2 \* \(MUSE_QWEN_ASR_CONNECT_TIMEOUT_MS / 1000 \+ (\d+)\)\)", session)
        self.assertIsNotNone(capacity)
        seconds = timeout // 1000 + int(capacity[1])
        # 15秒慢连接仍不丢音；截止之后还需能容纳至少一个100ms音频块。
        self.assertGreaterEqual(seconds * 16000 * 2, (timeout / 1000 + 0.1) * 16000 * 2)
        self.assertIn("MUSE_QWEN_ASR_CONNECT_TIMEOUT_MS * 1000LL", asr)

    def test_station_flash_write_is_polled_from_internal_stack(self):
        dial = block(self.voice, 'static void dial_task(')
        self.assertIn('radio_poll_storage();', dial)
        self.assertNotIn('radio_poll_storage();', block(self.radio, 'static void worker('))
        preview = block(self.radio, 'bool radio_select_steps(')
        self.assertNotIn('save_at', preview)
        self.assertNotIn('config_set_str', preview)
        init = block(self.radio, 'esp_err_t radio_init(')
        self.assertIn('load_station()', init)
        self.assertNotIn('set_enabled(true)', init)

    def test_followup_window_admission_and_radio_coexistence(self):
        reply_fn = self.voice[self.voice.index('static bool reply('):self.voice.index('static bool run_story(')]
        self.assertIn('s_followup_ready = true;', reply_fn)
        self.assertIn('played > 0 && !cancelled()', reply_fn)
        turn_fn = self.voice[self.voice.index('static bool run_turn('):self.voice.index('static bool on_press(')]
        self.assertIn('s_followup_ready = false;', turn_fn)
        task = self.voice[self.voice.index('static void voice_task('):]
        followup = block(task, 'if (talk && s_followup_ready')
        self.assertIn('!radio_enabled()', followup)
        self.assertIn('!easyinput_board_muted()', followup)
        self.assertIn('!atomic_load(&s_paused)', followup)
        self.assertIn('voice_player_wait(0)', followup)
        self.assertIn('vTaskDelay(pdMS_TO_TICKS(FOLLOWUP_SETTLE_MS))', followup)
        self.assertIn('LED_VOICE_FOLLOWUP', followup)
        self.assertIn('s_wake_greet = !followup_active;', task)
        self.assertIn('unsigned listen_epoch = followup_active ? followup_epoch : atomic_load(&s_cancel_epoch);', task)
        self.assertIn('atomic_load(&s_cancel_epoch) != listen_epoch', task)
        self.assertIn('(followup_active && esp_timer_get_time() >= listen_deadline)', task)
        self.assertIn('evt = (voice_event_t){.kind = EVT_PRESS, .cancel_epoch = listen_epoch};', task)
        self.assertLess(turn_fn.index('voice_wake_stop()'), turn_fn.index('led_status_set_voice(LED_VOICE_GREETING)'))
        self.assertLess(turn_fn.index('led_status_set_voice(LED_VOICE_GREETING)'), turn_fn.index('play_local_cue(voice_greet_start'))
        self.assertLess(turn_fn.index('play_local_cue(voice_greet_start'), turn_fn.index('voice_wake_start_followup()'))
        self.assertLess(turn_fn.index('voice_wake_start_followup()'), turn_fn.index('led_status_set_voice(LED_VOICE_LISTENING)'))
        self.assertLess(turn_fn.index('voice_wake_start_followup()'), turn_fn.index('muse_hatch_turn_begin()'))
        self.assertIn('if (heard && !done && !cue_played && played == 0 && !voice_player_started() && !n &&', reply_fn)
        self.assertIn('THINKING_CUE_DELAY_MS', reply_fn)
        self.assertIn('play_local_cue(voice_thinking_start, voice_thinking_end, pcm, &pending_n)', reply_fn)
        self.assertIn('play_local_cue(voice_submitting_start, voice_submitting_end, pcm, &pending_n)', reply_fn)

    def test_followup_vad_cache_handoff_and_exit_commands(self):
        cc = shlex.split(os.environ.get('CC', 'cc'))
        if not cc or shutil.which(cc[0]) is None:
            self.skipTest('主机C编译器不可用，追问音频交接测试未验证')
        wake_src = (ROOT / 'main/voice_wake.c').read_text(encoding='utf-8')
        poll_followup = block(wake_src, 'bool voice_wake_poll_followup(')
        read_fn = block(wake_src, 'size_t voice_wake_read(')
        cmd_fn = block(self.radio, 'bool radio_voice_command(')
        fail_cue_fn = block(self.voice, 'static bool fail_local_cue(')
        play_cue_fn = block(self.voice, 'static int play_local_cue(')
        claim_slice = self.voice[
            self.voice.index('unsigned listen_epoch = followup_active'):
            self.voice.index('evt = (voice_event_t){.kind = EVT_PRESS, .cancel_epoch = listen_epoch};') +
            len('evt = (voice_event_t){.kind = EVT_PRESS, .cancel_epoch = listen_epoch};')
        ]
        harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdatomic.h>
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_ERR_INVALID_SIZE -1
#define FETCH_WAIT_MS 100
#define VAD_SILENCE 0
#define VAD_SPEECH 1
#define REPLY_CHUNK 320
#define CONFIG_HOMEHUB_RADIO 1
#define pdMS_TO_TICKS(ms) (ms)
#define ESP_LOGI(...) ((void)0)
#define VOICE_DIAG_STAGE(x) ((void)0)
#define portENTER_CRITICAL(lock) ((void)0)
#define portEXIT_CRITICAL(lock) ((void)0)
#define STATION_COUNT 12
enum {
    CUE_OK = 0,
    CUE_INTERRUPTED = 1,
    CUE_CANCELLED = -1,
    CUE_ERR_QUEUE = -2,
    CUE_ERR_STOP_TIMEOUT = -3,
    CUE_ERR_OUTPUT = -4,
};
typedef enum { EVT_PRESS, EVT_RELEASE } voice_evt_t;
typedef struct { voice_evt_t kind; unsigned cancel_epoch; } voice_event_t;
typedef enum { LED_VOICE_IDLE } led_voice_t;
static int64_t now;
static int64_t esp_timer_get_time(void) { return now; }
typedef struct {
    int ret_value;
    int vad_state;
    int vad_cache_size;
    int data_size;
    int16_t *vad_cache;
    int16_t *data;
} afe_fetch_result_t;
typedef struct esp_afe_sr_data_t esp_afe_sr_data_t;
typedef struct {
    afe_fetch_result_t *(*fetch_with_delay)(esp_afe_sr_data_t *, unsigned);
} esp_afe_sr_iface_t;
static afe_fetch_result_t fake_res;
static bool cancel_during_fetch;
static int64_t advance_during_fetch;
static atomic_uint s_cancel_epoch;
static afe_fetch_result_t *fake_fetch(esp_afe_sr_data_t *d, unsigned t) {
    (void)d; (void)t;
    if (cancel_during_fetch) atomic_fetch_add(&s_cancel_epoch, 1);
    now += advance_during_fetch;
    return &fake_res;
}
static const esp_afe_sr_iface_t fake_afe = {.fetch_with_delay = fake_fetch};
static const esp_afe_sr_iface_t *s_afe = &fake_afe;
static esp_afe_sr_data_t *s_data = (esp_afe_sr_data_t *)1;
static int16_t pcm_buf[4096 + 512];
static int16_t *s_read_pcm = pcm_buf;
static int s_read_capacity = 4096 + 512;
static size_t s_read_frames, s_read_position;
static bool s_read_speech, s_active, s_followup, s_wait_gap, s_speech_started;
static atomic_int s_error, s_voice_diag_error;
static atomic_bool s_paused, s_busy;
static bool s_auto_record, s_wake_greet;
static void *s_events;
static unsigned fake_queued;
static bool fake_muted, fake_ready = true;
static esp_err_t voice_wake_error(void) { return atomic_load(&s_error); }
static struct { bool ready, enabled; int station; } s = {.ready = true};
static void set_enabled(bool en) { s.enabled = en; }
static void radio_next(void) { s.station = (s.station + 1) % STATION_COUNT; }
static void select_station_locked(int st) { s.station = st; }
static bool radio_enabled(void) { return s.enabled; }
static bool easyinput_board_muted(void) { return fake_muted; }
static bool muse_hatch_ready(void) { return fake_ready; }
static unsigned uxQueueMessagesWaiting(void *q) { (void)q; return fake_queued; }
static void vTaskSuspend(void *t) { (void)t; }
static int wake_stops, idle_sets;
static esp_err_t voice_wake_start(void) { s_active = true; s_followup = false; return ESP_OK; }
static esp_err_t voice_wake_start_followup(void) { s_active = true; s_followup = true; return ESP_OK; }
static esp_err_t voice_wake_stop(void) { ++wake_stops; s_active = false; s_followup = false; return ESP_OK; }
static bool voice_wake_poll(void) { return false; }
static void voice_live_exit(void) {}
static void led_status_set_voice(led_voice_t v) { if (v == LED_VOICE_IDLE) ++idle_sets; }
static const char *last_fail;
static bool fail(const char *why) { last_fail = why; return false; }
static bool fake_cancelled, fake_pressed;
static bool cancelled(void) { return fake_cancelled; }
static bool pressed_again(unsigned w) { (void)w; return fake_pressed; }
static int player_begins, player_stops, player_ends, wait_calls;
static esp_err_t fake_write_err, fake_out_err;
static bool fake_wait_timeout;
static size_t fake_reply_avail, fake_reply_on_wait;
static void voice_player_begin(void) { ++player_begins; }
static void voice_player_stop(void) { ++player_stops; }
static void voice_player_end(void) { ++player_ends; }
static esp_err_t voice_player_write(const int16_t *p, size_t n) { (void)p; (void)n; return fake_write_err; }
static esp_err_t voice_player_error(void) { return fake_out_err; }
static bool voice_player_wait(int ms) {
    if (ms == 1000) return !fake_wait_timeout;
    ++wait_calls;
    if (fake_reply_on_wait && wait_calls == 1) {
        fake_reply_avail = fake_reply_on_wait;
        return false;
    }
    return wait_calls >= 2;
}
static size_t muse_hatch_turn_read(int16_t *pcm, size_t cap, int wait_ms) {
    (void)cap; (void)wait_ms;
    if (!fake_reply_avail) return 0;
    size_t n = fake_reply_avail;
    fake_reply_avail = 0;
    for (size_t i = 0; i < n; ++i) pcm[i] = (int16_t)(1000 + i);
    return n;
}
'''
        harness += poll_followup + '\n' + read_fn + '\n' + cmd_fn + '\n' + fail_cue_fn + '\n' + play_cue_fn + '\n'
        harness += 'static bool run_claim_step(bool followup_active, unsigned followup_epoch, int64_t *followup_until_ptr, voice_event_t *evt_out) {\n'
        harness += '    int64_t followup_until = *followup_until_ptr;\n    voice_event_t evt = {0};\n    for (int iter = 0; iter < 1; ++iter) {\n'
        harness += claim_slice + '\n        *followup_until_ptr = followup_until; *evt_out = evt; return true;\n    }\n'
        harness += '    *followup_until_ptr = followup_until; return false;\n}\n'
        harness += r'''
int main(void) {
    int16_t cache_samples[4] = {10, 20, 30, 40};
    int16_t first_chunk[3] = {50, 60, 70};
    int16_t second_chunk[2] = {80, 90};
    s_active = true; s_followup = true; s_wait_gap = true; s_speech_started = false;
    fake_res = (afe_fetch_result_t){.ret_value = ESP_OK, .vad_state = VAD_SILENCE, .data_size = 6, .data = first_chunk};
    assert(!voice_wake_poll_followup());
    fake_res = (afe_fetch_result_t){
        .ret_value = ESP_OK, .vad_state = VAD_SPEECH,
        .vad_cache_size = sizeof(cache_samples), .vad_cache = cache_samples,
        .data_size = sizeof(first_chunk), .data = first_chunk,
    };
    assert(voice_wake_poll_followup());
    assert(!s_wait_gap && s_speech_started && s_read_frames == 7 && s_read_position == 0);
    int16_t out[16] = {0};
    bool speech = false; int peak = 0;
    // 第一次读取消费预缓存+首帧前5个采样，不触发新的AFE fetch。
    assert(voice_wake_read(out, 5, &speech, &peak) == 5);
    assert(speech && peak == 50);
    for (int i = 0; i < 5; ++i) assert(out[i] == (i + 1) * 10);
    // 第二次读取消费剩余2个采样。
    assert(voice_wake_read(out, 5, &speech, &peak) == 2);
    assert(speech && out[0] == 60 && out[1] == 70);
    // 第三次读取无缝衔接后续实时帧，且不再重复拼接vad_cache。
    fake_res = (afe_fetch_result_t){
        .ret_value = ESP_OK, .vad_state = VAD_SPEECH,
        .vad_cache_size = sizeof(cache_samples), .vad_cache = cache_samples,
        .data_size = sizeof(second_chunk), .data = second_chunk,
    };
    assert(voice_wake_read(out, 5, &speech, &peak) == 2);
    assert(speech && out[0] == 80 && out[1] == 90 && peak == 90);

    // 唤醒问候结束后开启voice_wake_start_followup()：用户看到蓝灯后直接开口，首字由vad_cache完整保留。
    s_active = true; s_followup = true; s_wait_gap = false; s_speech_started = false;
    s_read_frames = s_read_position = 0;
    fake_res = (afe_fetch_result_t){
        .ret_value = ESP_OK, .vad_state = VAD_SPEECH,
        .vad_cache_size = sizeof(cache_samples), .vad_cache = cache_samples,
        .data_size = sizeof(first_chunk), .data = first_chunk,
    };
    assert(voice_wake_read(out, 7, &speech, &peak) == 7);
    assert(speech && s_speech_started);
    for (int i = 0; i < 7; ++i) assert(out[i] == (i + 1) * 10);

    // [P1] 阻塞读取期间按 S4 (s_cancel_epoch 变化) 不得启动 ASR 或抢占 s_busy。
    atomic_store(&s_cancel_epoch, 10);
    atomic_store(&s_busy, false);
    now = 1000;
    int64_t until = 9000;
    voice_event_t evt = {0};
    cancel_during_fetch = true;
    advance_during_fetch = 50;
    wake_stops = idle_sets = 0;
    assert(!run_claim_step(true, 10, &until, &evt));
    assert(!atomic_load(&s_busy) && until == 0 && wake_stops == 1 && idle_sets == 1);

    // [P1] 阻塞读取期间追问窗口恰好到期，不得启动 ASR。
    cancel_during_fetch = false;
    advance_during_fetch = 100;
    now = 8950;
    until = 9000;
    unsigned ep = atomic_load(&s_cancel_epoch);
    wake_stops = idle_sets = 0;
    assert(!run_claim_step(true, ep, &until, &evt));
    assert(!atomic_load(&s_busy) && until == 0 && wake_stops == 1 && idle_sets == 1);

    // 正常未过期且未取消：成功接管，且 evt.cancel_epoch 沿用原窗口代次。
    now = 2000;
    until = 9000;
    advance_during_fetch = 50;
    assert(run_claim_step(true, ep, &until, &evt));
    assert(atomic_load(&s_busy) && s_auto_record && !s_wake_greet && evt.cancel_epoch == ep);
    atomic_store(&s_busy, false);

    // [P2] 本地提示音写入失败、停止超时、输出错误均返回明确负错误码并进入 fail_local_cue。
    int16_t cue_pcm[4] = {1000, -1000, 1000, -1000};
    const uint8_t *cs = (const uint8_t *)cue_pcm, *ce = (const uint8_t *)(cue_pcm + 4);
    int16_t first_pcm[REPLY_CHUNK] = {0};
    size_t first_n = 0;
    fake_write_err = -1;
    int rc = play_local_cue(cs, ce, NULL, NULL);
    assert(rc == CUE_ERR_QUEUE);
    fail_local_cue(rc); assert(!strcmp(last_fail, "SPEAKER QUEUE FAILED"));
    fake_wait_timeout = true;
    rc = play_local_cue(cs, ce, NULL, NULL);
    assert(rc == CUE_ERR_STOP_TIMEOUT);
    fail_local_cue(rc); assert(!strcmp(last_fail, "SPEAKER STOP TIMEOUT"));
    fake_wait_timeout = false; fake_write_err = ESP_OK; fake_out_err = -1;
    wait_calls = 0;
    rc = play_local_cue(cs, ce, NULL, NULL);
    assert(rc == CUE_ERR_OUTPUT);
    fail_local_cue(rc); assert(!strcmp(last_fail, "SPEAKER OUTPUT FAILED"));
    fake_out_err = ESP_OK;

    // [P2] 真实回复音频已可读时不启动提示音播放器；播报途中到达时立即提前停止提示音并保留首包音频。
    player_begins = player_stops = wait_calls = 0;
    fake_reply_avail = 6;
    rc = play_local_cue(cs, ce, first_pcm, &first_n);
    assert(rc == CUE_OK && first_n == 6 && player_begins == 0 && first_pcm[0] == 1000 && first_pcm[5] == 1005);

    player_begins = player_stops = wait_calls = 0;
    fake_reply_on_wait = 4;
    rc = play_local_cue(cs, ce, first_pcm, &first_n);
    assert(rc == CUE_OK && first_n == 4 && player_begins == 1 && player_stops == 1 && first_pcm[0] == 1000 && first_pcm[3] == 1003);
    fake_reply_on_wait = 0;

    // 本地退出追问口令不得开启或改变电台状态。
    assert(radio_voice_command("再见。") && !s.enabled);
    assert(radio_voice_command("不用了！") && !s.enabled);
    assert(radio_voice_command("退下") && !s.enabled);
    assert(radio_voice_command("没事了，") && !s.enabled);
    assert(radio_voice_command("结束对话") && !s.enabled);
    assert(!radio_voice_command("再见面的时间是几点") && !s.enabled);
    return 0;
}
'''
        out = Path(tempfile.mkdtemp(prefix='followup-handoff-', dir=ROOT / 'tmp/easyinput'))
        cfile, exe = out / 'followup.c', out / 'followup.exe'
        cfile.write_text(harness, encoding='utf-8')
        subprocess.run(cc + ['-std=c11', '-Wall', '-Werror', str(cfile), '-o', str(exe)],
                       check=True, capture_output=True, text=True)
        subprocess.run([str(exe)], check=True, capture_output=True, timeout=10)


class RadioState(unittest.TestCase):
    def test_station_prompt_assets_cover_all_stations(self):
        source = (ROOT / 'main/radio.c').read_text(encoding='utf-8')
        count = int(re.search(r'urls\[(\d+)\]\[2\]', source)[1])
        header = (ROOT / 'main/radio_assets/stations.h').read_text(encoding='utf-8')
        offsets = [int(x) for x in re.findall(r'\d+', header.split('{', 1)[1])]
        pcm = (ROOT / 'main/radio_assets/stations.pcm').read_bytes()
        rate = int(re.search(r'#define RADIO_PROMPT_RATE (\d+)', header)[1])
        self.assertEqual(rate, 8000)
        self.assertEqual(len(offsets), count + 1)
        self.assertEqual(offsets[0], 0)
        self.assertEqual(offsets[-1] * 2, len(pcm))
        for start, end in zip(offsets, offsets[1:]):
            self.assertGreater(end, start)
            self.assertLessEqual((end - start) / rate, 4.2)
            self.assertNotEqual(set(pcm[start * 2:end * 2]), {0})

    def test_preview_uses_candidate_and_cancels_expired_prompt(self):
        cc = shlex.split(os.environ.get('CC', 'cc'))
        if not cc or shutil.which(cc[0]) is None:
            self.skipTest('主机C编译器不可用，台名预览执行测试未验证')
        source = (ROOT / 'main/radio.c').read_text(encoding='utf-8')
        state = source[source.index('typedef struct {'):source.index('static portMUX_TYPE')]
        harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "radio_assets/stations.h"
#include <limits.h>
#define PROMPT_REPEAT (48000 / RADIO_PROMPT_RATE)
#define portENTER_CRITICAL(lock) ((void)0)
#define portEXIT_CRITICAL(lock) ((void)0)
static int64_t now;
static int64_t esp_timer_get_time(void) { return now; }
static uint8_t stations_start[2103360];
typedef struct {
    unsigned preview;
    const int16_t *prompt;
    size_t prompt_pos, prompt_samples;
    int32_t out[192*2];
    float duck;
} audio_t;
typedef int esp_err_t;
static int32_t observed[192*2];
static esp_err_t voice_board_speaker_write(const int32_t *frames, size_t count) {
    for (size_t i = 0; i < count * 2; ++i) observed[i] = frames[i];
    return 0;
}
'''
        harness += state + block(source, 'static state_t snapshot(') + block(source, 'static void preview_update(') + block(source, 'static esp_err_t output(')
        harness += r'''
int main(void) {
    audio_t audio = {0};
    s.selecting = true; s.preview = 1; s.preview_at = 800000; s.select_until = 5000000;
    now = 799999; preview_update(&audio); assert(!audio.prompt);
    now = 800000;
    for (int i = 0; i < 12; ++i) {
        s.candidate = i; ++s.preview; preview_update(&audio);
        assert(audio.prompt == (const int16_t *)stations_start + radio_prompt_offsets[i]);
        assert(audio.prompt_samples == radio_prompt_offsets[i+1] - radio_prompt_offsets[i]);
        assert(audio.prompt_pos == 0);
    }
    audio.prompt_pos = 42; preview_update(&audio); assert(audio.prompt_pos == 42);
    ++s.preview; s.preview_at = now + 800000; preview_update(&audio); assert(!audio.prompt);
    now = s.select_until; preview_update(&audio); assert(!audio.prompt && !s.selecting);
    const int16_t tiny[] = {100, -100};
    audio.prompt = tiny; audio.prompt_samples = 2; audio.prompt_pos = 0;
    assert(PROMPT_REPEAT == 6);
    assert(output(&audio, 12, 1, true) == 0);
    for (int i = 0; i < 24; ++i) assert(observed[i] == (i < 12 ? 6553600 : -6553600));
    assert(audio.prompt_pos == 12);
    assert(s.vu_level == 0);
    for (int i = 0; i < 24; ++i) audio.out[i] = 18000 * 65536;
    audio.duck = 1.0f;
    assert(output(&audio, 12, 1, false) == 0);
    assert(s.vu_level == 10);
    for (int i = 0; i < 24; ++i) audio.out[i] = 0;
    now += 39999; assert(output(&audio, 12, 1, false) == 0); assert(s.vu_level == 10);
    now += 1; assert(output(&audio, 12, 1, false) == 0); assert(s.vu_level == 9);
    return 0;
}
'''
        out = Path(tempfile.mkdtemp(prefix='radio-preview-', dir=ROOT / 'tmp/easyinput'))
        cfile, exe = out / 'preview.c', out / 'preview.exe'
        cfile.write_text(harness, encoding='utf-8')
        subprocess.run(cc + ['-std=c11', '-Wall', '-Werror', '-I', str(ROOT / 'main'),
                            str(cfile), '-o', str(exe)], check=True, capture_output=True, text=True)
        subprocess.run([str(exe)], check=True, capture_output=True, timeout=10)

    def test_station_persistence_and_debounce(self):
        cc = shlex.split(os.environ.get('CC', 'cc'))
        if not cc or shutil.which(cc[0]) is None:
            self.skipTest('主机C编译器不可用，频道持久化执行测试未验证')
        source = (ROOT / 'main/radio.c').read_text(encoding='utf-8')
        state = source[source.index('typedef struct {'):source.index('static portMUX_TYPE')]
        harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define STATION_COUNT 12
#define portENTER_CRITICAL(lock) ((void)0)
#define portEXIT_CRITICAL(lock) ((void)0)
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
static int64_t now;
static int64_t esp_timer_get_time(void) { return now; }
static char stored[16];
static int writes;
static bool missing, fail_write, change_during_write;
static bool config_get_str(const char *key, char *value, size_t cap) {
    assert(!strcmp(key, "radio_station"));
    if (missing || strlen(stored) >= cap) return false;
    strcpy(value, stored); return true;
}
void radio_next(void);
static bool config_set_str(const char *key, const char *value) {
    assert(!strcmp(key, "radio_station")); ++writes;
    if (fail_write) return false;
    strcpy(stored, value);
    if (change_during_write) { change_during_write = false; radio_next(); }
    return true;
}
'''
        harness += state + '\n'.join(block(source, name) for name in (
            'static state_t snapshot(', 'static void select_station_locked(',
            'static int load_station(', 'void radio_poll_storage(',
            'void radio_next(', 'void radio_select_mode(', 'bool radio_select_steps(',
            'bool radio_select_confirm(',
        ))
        harness += r'''
int main(void) {
    missing = true; assert(load_station() == 0); missing = false;
    const char *bad[] = {"", "-1", "12", "999", "1x", "123456789"};
    for (unsigned i = 0; i < sizeof(bad)/sizeof(bad[0]); ++i) {
        strcpy(stored, bad[i]); assert(load_station() == 0);
    }
    for (int i = 0; i < 12; ++i) {
        snprintf(stored, sizeof(stored), "%d", i); assert(load_station() == i);
    }
    s = (state_t){.ready = true};
    radio_next(); now = 1999999; radio_poll_storage(); assert(writes == 0);
    now = 2000000; radio_poll_storage(); assert(writes == 1 && !strcmp(stored, "1"));
    radio_next(); now = 3000000; radio_next();
    now = 4999999; radio_poll_storage(); assert(writes == 1);
    now = 5000000; radio_poll_storage(); assert(writes == 2 && !strcmp(stored, "3"));
    radio_select_mode(); radio_select_steps(4);
    now += 5000001; assert(!radio_select_confirm());
    radio_poll_storage(); assert(writes == 2 && s.station == 3);
    radio_select_mode(); radio_select_steps(4); assert(radio_select_confirm());
    now += 2000000; radio_poll_storage(); assert(writes == 3 && !strcmp(stored, "7"));
    radio_next(); radio_select_mode(); radio_select_steps(-1); radio_select_confirm();
    now += 2000000; radio_poll_storage(); assert(writes == 3);
    fail_write = true; radio_next(); now += 2000000; radio_poll_storage();
    assert(writes == 4 && !strcmp(stored, "7") && s.saved_station == 7);
    fail_write = false; radio_next(); now += 2000000; radio_poll_storage();
    assert(writes == 5 && !strcmp(stored, "9"));
    change_during_write = true; radio_next(); now += 2000000; radio_poll_storage();
    assert(!strcmp(stored, "10") && s.station == 11 && s.save_at > now);
    now += 2000000; radio_poll_storage(); assert(!strcmp(stored, "11"));
    assert(!s.enabled);
    return 0;
}
'''
        out = Path(tempfile.mkdtemp(prefix='radio-storage-', dir=ROOT / 'tmp/easyinput'))
        cfile, exe = out / 'storage.c', out / 'storage.exe'
        cfile.write_text(harness, encoding='utf-8')
        subprocess.run(cc + ['-std=c11', '-Wall', '-Werror', str(cfile), '-o', str(exe)],
                       check=True, capture_output=True, text=True)
        subprocess.run([str(exe)], check=True, capture_output=True, timeout=10)

    def test_actual_state_functions_with_fake_clock(self):
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            self.skipTest("主机C编译器不可用，状态执行测试未验证")
        source = (ROOT / "main/radio.c").read_text(encoding="utf-8")
        state = source[source.index("typedef struct {"):source.index("static portMUX_TYPE")]
        header = (ROOT / "main/radio.h").read_text(encoding="utf-8")
        telemetry_type = block(header, "typedef struct {") + " radio_telemetry_t;\n"
        functions = "\n".join(block(source, name) for name in (
            "static state_t snapshot(", "bool radio_enabled(", "void radio_get_telemetry(",
            "static void select_station_locked(", "static void set_enabled(",
            "void radio_toggle(", "void radio_next(", "void radio_select_mode(",
            "bool radio_select_steps(", "bool radio_select_confirm(", "bool radio_pause(",
            "void radio_timer_mode(", "static bool timer_editing(", "int radio_timer_candidate(",
            "bool radio_timer_steps(", "bool radio_timer_confirm(", "static void start_timer_after_output(",
            "static bool current(unsigned epoch) {",
        ))
        harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#define portENTER_CRITICAL(lock) ((void)0)
#define portEXIT_CRITICAL(lock) ((void)0)
#define pdMS_TO_TICKS(ms) (ms)
#define STATION_COUNT 12
#define MINUTE_US 60000000LL
#define TIMER_EDIT_US 8000000LL
static int64_t now;
static bool release_output;
static int64_t esp_timer_get_time(void) { return now; }
static void vTaskDelay(unsigned ms);
'''
        harness += telemetry_type + state + functions
        harness += r'''
static void vTaskDelay(unsigned ms) {
    now += ms * 1000LL;
    if (release_output) s.output = false;
}
int main(void) {
    s.ready = true;
    radio_toggle();
    assert(radio_enabled() && current(s.epoch));
    s.deadline = now + 3600000000LL;
    int64_t deadline = s.deadline;
    radio_next();
    assert(s.station == 1 && s.deadline == deadline);
    unsigned old_epoch = s.epoch;
    s.output = true;
    release_output = true;
    assert(radio_pause(true));
    assert(s.blocked && !current(old_epoch));
    assert(radio_pause(false) && s.deadline == deadline);
    assert(current(s.epoch));
    s.output = true;
    release_output = false;
    assert(!radio_pause(true));
    assert(s.blocked);
    assert(radio_pause(false));
    assert(!s.blocked && s.deadline == deadline);
    s.output = false;
    s.bitrate_kbps = 128; s.vu_level = 7; s.output = true;
    radio_telemetry_t tel = {0};
    radio_get_telemetry(&tel);
    assert(tel.active && tel.playing && !tel.selecting && tel.station_index == 1 &&
           tel.station_count == 12 && tel.bitrate_kbps == 128 && tel.vu_level == 7 && tel.remain_min == 60);
    s.output = false;
    radio_select_mode();
    assert(radio_select_steps(11) && s.candidate == 0);
    radio_get_telemetry(&tel);
    assert(tel.active && !tel.playing && tel.selecting && tel.station_index == 0 && tel.vu_level == 0);
    assert(radio_select_confirm() && s.station == 0);
    assert(s.deadline == deadline);
    radio_select_mode();
    radio_select_steps(1);
    now += 5000001;
    assert(!radio_select_confirm() && s.station == 0);
    now = deadline;
    assert(!current(s.epoch));
    radio_toggle();
    assert(!radio_enabled());
    radio_toggle();
    assert(s.deadline == 0 && current(s.epoch));
    radio_timer_mode();
    assert(radio_timer_candidate() == 60);
    assert(radio_timer_steps(100) && radio_timer_candidate() == 90);
    assert(radio_timer_confirm() && s.deadline == 0);
    start_timer_after_output(s.epoch - 1);
    assert(s.deadline == 0);
    start_timer_after_output(s.epoch);
    assert(s.deadline == now + 90 * MINUTE_US);
    radio_get_telemetry(&tel);
    assert(tel.remain_min == 90);
    radio_timer_mode();
    assert(radio_timer_steps(-100) && radio_timer_candidate() == 5);
    deadline = s.deadline;
    now += TIMER_EDIT_US;
    assert(!radio_timer_confirm() && s.deadline == deadline);
    radio_timer_mode();
    assert(radio_timer_steps(-100) && radio_timer_confirm());
    assert(s.deadline == now + 5 * MINUTE_US);
    radio_timer_mode();
    assert(radio_pause(true) && radio_timer_candidate() == 0);
    assert(!radio_timer_confirm());
    assert(radio_pause(false));
    now = s.deadline;
    radio_timer_mode();
    assert(radio_timer_candidate() == 0 && !current(s.epoch));
    radio_toggle();
    radio_toggle();
    radio_timer_mode();
    assert(radio_timer_candidate() == 60);
    return 0;
}
'''
        # 产物保留在工作区，避免使用用户目录或自动清理其他路径。
        out = Path(tempfile.mkdtemp(prefix="radio-lifecycle-", dir=ROOT / "tmp/easyinput"))
        cfile, exe = out / "state.c", out / "state.exe"
        cfile.write_text(harness, encoding="utf-8")
        subprocess.run(cc + ["-std=c11", "-Wall", "-Werror", "-Wno-unused-function",
                             str(cfile), "-o", str(exe)], check=True, capture_output=True, text=True)
        subprocess.run([str(exe)], check=True, capture_output=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
