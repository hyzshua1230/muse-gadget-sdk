"""通过可控HTTP、时钟和取消状态执行生产fetch，不发送真实请求。"""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class QwenTransportTest(unittest.TestCase):
    def test_realtime_audio_progress_timeout_and_completion(self):
        cxx = shlex.split(os.environ.get('CXX', 'c++'))
        if not cxx or not shutil.which(cxx[0]):
            self.skipTest('主机C++编译器不可用，实时TTS超时执行未验证')
        production = (ROOT / 'components/muse/muse_qwen_tts_stream.cpp').read_text(encoding='utf-8')
        state = production[production.index('static const char *TAG'):production.index('static void receive_event(')]
        result = production[production.index('int muse_qwen_tts_stream_result('):production.index('void muse_qwen_tts_stream_cancel(')]
        harness = r'''
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
using esp_websocket_client_handle_t = void *;
#define MALLOC_CAP_SPIRAM 1
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
static int64_t clock_us;
static int64_t esp_timer_get_time() { return clock_us; }
static void *heap_caps_realloc(void *p, size_t n, int) { return realloc(p, n); }
''' + state + result + r'''
static void prepare() {
    free(s_pcm); s_pcm = nullptr; s_frames = 0;
    s_generation.store(1); s_status.store(3);
    clock_us = s_synth_started_us = 1000000;
    s_last_audio_us.store(0); s_received_frames.store(0);
}
static int poll() {
    int16_t *pcm = nullptr; size_t frames = 0;
    int rc = muse_qwen_tts_stream_result(1, &pcm, &frames);
    free(pcm); return rc;
}
int main() {
    prepare(); clock_us += 14999999; assert(poll() == 0);
    ++clock_us; assert(poll() == -1);
    assert(!strcmp(muse_qwen_tts_stream_error(), "timeout"));
    // 持续接收音频时，超过原10秒限值仍应继续等待完成。
    prepare(); int16_t audio[16] = {};
    for (int i = 1; i <= 8; ++i) {
        clock_us = s_synth_started_us + i * 10000000LL;
        append_pcm(audio, 16); assert(poll() == 0);
    }
    clock_us = s_synth_started_us + 90000000LL;
    append_pcm(audio, 16); assert(poll() == -1);
    prepare(); ++clock_us; append_pcm(audio, 16);
    clock_us += 9999999; assert(poll() == 0);
    ++clock_us; assert(poll() == -1);
    prepare(); ++clock_us; append_pcm(audio, 16); s_status.store(4);
    int16_t *pcm = nullptr; size_t frames = 0;
    assert(muse_qwen_tts_stream_result(2, &pcm, &frames) == -1);
    assert(muse_qwen_tts_stream_result(1, &pcm, &frames) == 1);
    assert(pcm && frames == 16 && s_status.load() == 2); free(pcm);
    prepare(); s_status.store(-1); assert(poll() == -1);
    return 0;
}
'''
        directory = Path(tempfile.mkdtemp(prefix='tts-progress-', dir=ROOT / 'tmp/easyinput'))
        src, exe = directory / 'progress.cpp', directory / 'progress.exe'
        src.write_text(harness, encoding='utf-8')
        subprocess.run(cxx + ['-std=c++11', '-Wall', '-Werror', '-Wno-unused-function',
                             '-Wno-unused-variable', str(src), '-o', str(exe)],
                       check=True, capture_output=True, text=True)
        subprocess.run([str(exe)], check=True, timeout=10, capture_output=True)

    def test_muse_and_live_replies_use_their_own_tts_and_deliver_audio(self):
        cxx = shlex.split(os.environ.get('CXX', 'c++'))
        if not cxx or not shutil.which(cxx[0]):
            self.skipTest('主机C++编译器不可用，S1与实时播报路由未执行验证')
        production = (ROOT / 'components/muse/muse_chat_session.cpp').read_text(encoding='utf-8')
        start = production.index('static void decode(void)')
        decode = production[start:production.index('    if (s_turn.silent)', start)] + '}\n'
        harness = r'''
#include <cassert>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#define CONFIG_HOMEHUB_QWEN_TTS 1
#define CONFIG_HOMEHUB_LED_BACKEND_EASYINPUT_V2 0
#define ESP_LOGI(...) ((void)0)
#define MIC_RATE 16000
#define TEXT_MAX 4096
enum { TTS_ACTIVE, TTS_FINISHED };
struct msg_t {
    char id[80];
    size_t tts_offset;
    bool done;
    uint32_t pcm_start, pcm_frames;
    int tts;
};
struct resampler_t {};
struct turn_t {
    msg_t msgs[1];
    int tts_msg;
    char *texts;
    uint32_t gen, pcm_out;
    int64_t last_event_us;
    resampler_t down;
};
static turn_t s_turn;
static std::atomic<uint32_t> s_gen{1};
static bool s_qwen_requested;
static int16_t *s_qwen_pcm, s_pcm16[256];
static size_t s_qwen_frames, s_qwen_position;
static void *s_out;
static int legacy_starts, live_starts, legacy_results, live_results, outcome;
static size_t delivered;
static const char *failure;
static std::vector<std::string> segments;
static char reply[TEXT_MAX];
static int64_t now_us() { return 1000; }
static void qwen_turn_fail(const char *, const char *category) { failure = category; }
static bool muse_qwen_tts_start(const char *text, uint32_t) {
    ++legacy_starts; segments.emplace_back(text); return true;
}
static bool muse_qwen_tts_stream_start(const char *text, uint32_t) {
    ++live_starts; segments.emplace_back(text); return true;
}
static int result(int16_t **pcm, size_t *frames) {
    if (outcome < 0) return -1;
    *frames = 16;
    *pcm = static_cast<int16_t *>(calloc(*frames, sizeof(int16_t)));
    assert(*pcm);
    return 1;
}
static int muse_qwen_tts_result(uint32_t, int16_t **pcm, size_t *frames) {
    ++legacy_results; return result(pcm, frames);
}
static int muse_qwen_tts_stream_result(uint32_t, int16_t **pcm, size_t *frames) {
    ++live_results; return result(pcm, frames);
}
static const char *muse_qwen_tts_error() { return "legacy_error"; }
static const char *muse_qwen_tts_stream_error() { return "realtime_error"; }
static void resampler_init(resampler_t *, int, int) {}
static size_t resample(resampler_t *, const int16_t *pcm, size_t n, int16_t *out) {
    memcpy(out, pcm, n * sizeof(int16_t)); return n;
}
static size_t xStreamBufferSpacesAvailable(void *) { return 512; }
static size_t xStreamBufferSend(void *, const void *, size_t n, int) {
    delivered += n / sizeof(int16_t); return n;
}
''' + decode + r'''
static void prepare(const char *id, const std::string &text) {
    assert(!s_qwen_pcm && text.size() < sizeof(reply));
    s_turn = {};
    strcpy(s_turn.msgs[0].id, id);
    s_turn.msgs[0].done = true;
    s_turn.msgs[0].tts = TTS_ACTIVE;
    strcpy(reply, text.c_str());
    s_turn.texts = reply; s_turn.gen = 1;
    s_qwen_requested = false;
    s_qwen_frames = s_qwen_position = delivered = 0;
    legacy_starts = live_starts = legacy_results = live_results = 0;
    outcome = 1; failure = nullptr; segments.clear();
}
static void drain() {
    for (int i = 0; i < 20 && s_turn.tts_msg >= 0 && !failure; ++i) decode();
    assert(s_turn.tts_msg == -1 && delivered > 0 && !failure);
}
int main() {
    std::string twenty;
    for (int i = 0; i < 20; ++i) twenty += u8"\u4e00";
    // 无标点中文也必须完整进入S1原有合成接口，并向播放器交付音频。
    prepare("muse_reply", twenty); drain();
    assert(legacy_starts == 1 && legacy_results == 1 && !live_starts && !live_results);
    assert(segments.size() == 1 && segments[0] == twenty);
    std::string long_reply;
    for (int i = 0; i < 15; ++i) long_reply += twenty;
    prepare("muse_reply", long_reply); drain();
    assert(legacy_starts == 2 && !live_starts);
    assert(segments[0].size() == 600 && segments[0] + segments[1] == long_reply);
    prepare("qwen_live_1", u8"\u4f60\u597d\uff0c\u6b22\u8fce\u804a\u5929\u3002"); drain();
    assert(live_starts == 1 && live_results == 1 && !legacy_starts && !legacy_results);
    prepare("muse_reply", twenty); outcome = -1; decode(); decode();
    assert(failure && !strcmp(failure, "legacy_error") && !live_starts);
    prepare("qwen_live_1", "Hello, world."); outcome = -1; decode(); decode();
    assert(failure && !strcmp(failure, "realtime_error") && !legacy_starts);
    return 0;
}
'''
        directory = Path(tempfile.mkdtemp(prefix='tts-routing-', dir=ROOT / 'tmp/easyinput'))
        src, exe = directory / 'routing.cpp', directory / 'routing.exe'
        src.write_text(harness, encoding='utf-8')
        subprocess.run(cxx + ['-std=c++11', '-Wall', '-Werror', '-Wno-unused-function',
                             str(src), '-o', str(exe)], check=True, capture_output=True, text=True)
        subprocess.run([str(exe)], check=True, timeout=10, capture_output=True)

    def test_actual_fetch_cancel_timeout_errors_and_truncated_audio(self):
        cxx = shlex.split(os.environ.get('CXX', 'c++'))
        if not cxx or not shutil.which(cxx[0]):
            self.skipTest('主机C++编译器不可用，模拟HTTP执行未验证')
        production = (ROOT / 'components/muse/muse_qwen_tts.cpp').read_text(encoding='utf-8')
        fetch = production[production.index('static esp_err_t transport_event('):production.index('static bool synthesize(')]
        harness = r'''
#include <cassert>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <cerrno>
#include "muse_qwen_error.h"
using esp_err_t = int;
enum { ESP_OK=0, ESP_FAIL=-1, ESP_ERR_HTTP_EAGAIN=7, ESP_ERR_HTTP_READ_TIMEOUT=8,
       ESP_ERR_ESP_TLS_CANNOT_RESOLVE_HOSTNAME=9, ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT=10,
       ESP_ERR_INVALID_ARG=11, HTTP_EVENT_ON_CONNECTED=1, HTTP_METHOD_POST=2, MALLOC_CAP_SPIRAM=1 };
#define CONFIG_HOMEHUB_QWEN_API_KEY "test-only-not-a-credential"
#define CONFIG_HOMEHUB_LED_BACKEND_EASYINPUT_V2 0
#define pdMS_TO_TICKS(ms) (ms)
static int mode, calls, cleanups, offset, status;
static unsigned generation=1;
static int64_t now;
static char log_line[256];
static const char *payload, *error_code;
static bool complete;
static bool current(uint32_t gen) { return generation==gen; }
static std::atomic<const char *> s_error{"service"};
static int64_t esp_timer_get_time() { return now; }
static void vTaskDelay(int ms) { now+=int64_t(ms)*1000; }
struct esp_http_client_event_t { int event_id; void *client; };
struct esp_http_client_config_t {
    const char *url; bool is_async; int timeout_ms; void *crt_bundle_attach;
    bool disable_auto_redirect; int max_authorization_retries;
    esp_err_t (*event_handler)(esp_http_client_event_t *);
};
static void *esp_crt_bundle_attach;
static void *esp_http_client_init(const esp_http_client_config_t *cfg) {
    assert(cfg->is_async && cfg->disable_auto_redirect && cfg->max_authorization_retries==-1);
    return (void *)1;
}
static int esp_http_client_set_timeout_ms(void *,int n) { assert(n<=1000); return 0; }
static int esp_http_client_set_method(void *,int) { return 0; }
static int esp_http_client_set_header(void *,const char *,const char *) { return 0; }
static int esp_http_client_open(void *,int) { return mode==3 ? ESP_FAIL : ESP_OK; }
static int esp_http_client_write(void *,const char *,int n) { return n; }
static int64_t esp_http_client_fetch_headers(void *) {
    ++calls; now+=250000;
    if (mode==1) { generation=0; return -ESP_ERR_HTTP_EAGAIN; }
    if (mode==2) return -ESP_ERR_HTTP_EAGAIN;
    return int64_t(strlen(payload));
}
static int esp_http_client_get_status_code(void *) { return status; }
static int esp_http_client_read(void *,char *out,int n) {
    if (mode==4 && offset) return -1;
    if (offset>=int(strlen(payload))) { complete=true; return 0; }
    if (n>3) n=3;
    if (n>int(strlen(payload))-offset) n=int(strlen(payload))-offset;
    memcpy(out,payload+offset,n); offset+=n; return n;
}
static bool esp_http_client_is_complete_data_received(void *) { return complete; }
static int esp_http_client_get_and_clear_last_tls_error(void *,int *,int *) {
    return mode==3 ? ESP_ERR_ESP_TLS_CANNOT_RESOLVE_HOSTNAME : 0;
}
static int esp_http_client_get_errno(void *) { return 0; }
static int esp_http_client_cleanup(void *) { ++cleanups; return 0; }
static void *heap_caps_realloc(void *p,size_t n,int) { return realloc(p,n); }
struct cJSON {};
static cJSON object;
static cJSON *cJSON_Parse(const char *) { return &object; }
static cJSON *cJSON_GetObjectItem(cJSON *p,const char *) { return p; }
static const char *cJSON_GetStringValue(cJSON *) { return error_code; }
static void cJSON_Delete(cJSON *) {}
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(tag,format,...) snprintf(log_line,sizeof(log_line),format,__VA_ARGS__)
'''
        harness += fetch + r'''
static uint8_t *run(int scenario,int http,const char *code,size_t *size) {
    mode=scenario; status=http; error_code=code; calls=cleanups=offset=0;
    now=0; generation=1; complete=false; payload="test audio"; log_line[0]=0;
    auto *data=fetch("https://test.invalid/","test",16384,1,size,"synthesis");
    assert(cleanups==1);
    return data;
}
int main() {
    size_t size=0;
    assert(!run(1,200,nullptr,&size)); assert(now<1000000 && strstr(log_line,"category=cancelled"));
    assert(!run(2,200,nullptr,&size)); assert(now>=90000000 && now<91000000 && strstr(log_line,"category=timeout"));
    assert(!run(3,0,nullptr,&size)); assert(strstr(log_line,"category=dns"));
    assert(!run(0,401,nullptr,&size)); assert(strstr(log_line,"category=auth"));
    assert(!run(0,403,"AllocationQuota.FreeTierOnly",&size)); assert(strstr(log_line,"category=quota"));
    assert(!run(0,403,"Arrearage",&size)); assert(strstr(log_line,"category=quota"));
    assert(!run(0,403,"unknown",&size)); assert(strstr(log_line,"category=forbidden"));
    assert(!run(0,429,nullptr,&size)); assert(strstr(log_line,"category=rate_limit"));
    assert(!run(0,504,nullptr,&size)); assert(strstr(log_line,"category=timeout"));
    assert(!run(4,200,nullptr,&size)); assert(strstr(log_line,"category=transport"));
    auto *data=run(0,200,nullptr,&size);
    assert(data && size==strlen(payload) && !memcmp(data,payload,size)); free(data);
    assert(!strcmp(muse_qwen_service_error(0,"invalid_api_key"),"auth"));
    assert(!strcmp(muse_qwen_service_error(0,"Throttling.RateQuota"),"rate_limit"));
    return 0;
}
'''
        directory = Path(tempfile.mkdtemp(prefix='qwen-transport-test-', dir=ROOT / 'tmp/easyinput'))
        src, exe = directory / 'test.cpp', directory / 'test.exe'
        src.write_text(harness, encoding='utf-8')
        subprocess.run(cxx + ['-std=c++11', '-Wall', '-Werror', '-Wno-unused-function',
                             '-I', str(ROOT / 'components/muse'), str(src), '-o', str(exe)],
                       check=True, capture_output=True, text=True)
        subprocess.run([str(exe)], check=True, timeout=10, capture_output=True)

    def test_only_worker_owns_http_cleanup(self):
        source = (ROOT / 'components/muse/muse_qwen_tts.cpp').read_text(encoding='utf-8')
        cancel = source[source.index('void muse_qwen_tts_cancel(void)'):]
        self.assertNotIn('esp_http_client_', cancel)
        self.assertNotIn('vTaskDelete', cancel)
        self.assertIn('s_generation.store(0)', cancel)
        self.assertIn('if (s_status.load() != 1)', cancel)
        self.assertNotIn('esp_http_client_cancel_request', source)
        self.assertIn('cfg.is_async = true', source)
        self.assertIn('90000000', source)


if __name__ == '__main__':
    unittest.main()
