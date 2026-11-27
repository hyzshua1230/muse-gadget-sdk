# LCKFB SZPI ESP32-S3 开发与排障经验记录

## 2026-11-27 | IN A CALL 偶发无回复（`hatch.voice.input_suppressed`）排查与提示音优化

### 1. 问题现象
- 设备短按或通过 “Hey Muse” 进入 `IN A CALL` 后，对着麦克风说话，屏幕始终停留在 `IN A CALL`，无字幕变化、无语音回复、也没有报错或断开。
- 对比发现手机端 Muse App 的 `IN A CALL` 功能正常，容易误判为设备没把音频发到服务器或网络中断。

### 2. 排查过程与根因
1. **排除网络与麦克风上行问题**：
   - 抓取 `COM10` 日志确认 `POST /voice/realtime` 仅 `600~800 ms` 即返回 `HTTP 200`，通话 `1.0~1.8 s` 接通。
   - 上行音频稳定以 `25 包/秒` 发往服务端（零发送失败），说话时 `mic_peak = 3000~7800`，且云端实时转写准确（如完整识别 `"请用中文从一数到十。"`）。
2. **定位直接根因（`hatch.voice.input_suppressed`）**：
   - 打印云端非音频 JSON 原始事件后发现，无回复的轮次均经历了：`input_audio_buffer.speech_started` → 若干 `transcription.delta` → `speech_stopped` → **`hatch.voice.input_suppressed`**。
   - 根据 `muse_voice_call_core.h`，`hatch.voice.input_suppressed` 表示云端将该段语音判定为 **side speech（旁白/背景人声，no turn）** 并主动抑制丢弃，后续只继续下发 25 Hz 静音占位帧。
   - 原因：ESP32 建链时上报 `"device":"mcu-wearable"`，云端 `server_vad`（`silence_duration_ms: 500`）叠加针对免提穿戴设备的旁白过滤，简短测试词（如“喂”“测试”）或句中停顿超过 `500 ms` 容易触发抑制；而连贯完整发问在说完后 `0.68~0.96 s` 即正常回复。

### 3. 解决方案与实现要点
- **事件透传**：在 `muse_voice_call.h` / `muse_voice_call.cpp` 新增 `MUSE_VOICE_CALL_EV_SUPPRESSED`，收到 `MUSE_VC_EV_INPUT_SUPPRESSED` 时通知语音任务。
- **声音与界面反馈**：在 `muse_voice.c` 的 `run_call()` 中收到该事件后，非阻塞播放柔和下降双音（`523 Hz → 392 Hz`，`180 ms`，带 `10 ms` 淡入淡出包络），同时屏幕提示 `"DIDN'T CATCH THAT - TRY AGAIN"`。
- **关键避坑点**：
  1. **不要用 `n == 0` 判断云端是否空闲**：实时通话流在空闲期会以 25 Hz 持续下发全零静音帧（`muse_voice_call_read()` 返回 `n > 0`）。必须检测当前帧是否真正有声（`|sample| > 64`），仅在有真实回复音频时才取消提示音。
  2. **提示音必须走回声门控与冷却节流**：通过 `muse_vc_gate_playout()` 同步门控麦克风防止提示音回传服务器，并增加 `2.5 s` 冷却时间防止环境杂音连续误响。

## 2026-11-27 | “Hi Muse” 唤醒灵敏度实测与平衡点调优

### 1. 问题现象
- 喊 “Hey Muse” 较容易唤醒，但喊 “Hi Muse” 经常需要喊多次才响应。

### 2. 实测数据（ExecuTorch `hey_muse` 模型，`int8` 输出量化步进 `1/256 ≈ 0.0039`）
- 安静待机底噪（连续 12 秒）：`peak < 0.005`，`m5 = 0.000`。
- 开机自检瞬态杂音：`peak = 0.039`，`m5 = 0.000 ~ 0.009`（5 帧滑窗有效滤除）。
- 未触发的 “Hi Muse”：`peak = 0.023`，`m5 = 0.023`（低于原阈值 `0.05`）。
- 正常触发的 “Hey Muse”：`peak = 0.184`，`m5 = 0.063`。

### 3. 调优结论
- 保持 `WW_DETECTOR_WINDOW = 5`（`150 ms` 滑窗）以维持对突发拍手/键盘声的抑制能力。
- 在 `esp32/components/muse_wakeword/ww_detector.c` 为立创板重新标定三档阈值：`LOW = 0.06f`（嘈杂环境）、`DEFAULT = 0.025f`（日常自适应平衡点，约底噪/毛刺均值的 3 倍）、`HIGH = 0.018f`（安静/远场）。
