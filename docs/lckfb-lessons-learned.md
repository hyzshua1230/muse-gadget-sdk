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

---

## 2026-11-28 | QMI8658 姿态传感与中英文 Noto 字体

### 1. QMI8658 IMU 地址探测与共享 I2C1 共存
- 立创实战派 ESP32-S3 板载 QMI8658A 挂在 `I2C_NUM_1` 上，实测地址为 `0x6A`（`WHO_AM_I = 0x05`），驱动 `qmi8658_motion.c` 改为自动探测 `0x6A` / `0x6B` 避免硬件批次差异。
- 实测 `>motion`：`active=true`，`pose="face_up"`，抬手亮屏平均检测延迟约 `51 ms`。
- **避坑**：当摄像头初始化通过 SCCB 连续写寄存器占用 `I2C_NUM_1`（约 400 ms）时，`muse_motion.c` 原逻辑遇到单次 `ESP_ERR_TIMEOUT` 会永久关闭姿态传感。改为对 `ESP_ERR_TIMEOUT` 与 `ESP_ERR_NOT_FINISHED` 统一给予 `1000 ms` 宽限期，彻底消除共享总线误关闭。

### 2. 中英文双语界面与 Noto Sans SC 抗锯齿字体
- 在 `muse_lang.c` 中补齐完整简体中文菜单/设置/提示映射，并在 **系统设置 → 声音与显示** 增加运行时切换开关（NVS 键 `ui_lang`，切换后自动重启生效）。
- 将 CJK 字体从 1-bpp 点阵切换为 `CONFIG_MUSE_CJK_FONT_NOTO=y`（Noto Sans SC 16px 4-bpp 抗锯齿）：既明显改善清晰度，又因字库压缩反而节省约 **262 KB Flash**。

---

## 2026-11-28 | 板载 DVP 摄像头（GC2145）与实时取景预览

### 1. 硬件接线与依赖
- 复用立创实战派已初始化的 `I2C_NUM_1`（`pin_sccb_sda = -1, pin_sccb_scl = GPIO2, sccb_i2c_port = 1`，搭配 `esp32-camera ^2.1.7` 默认新 I2C 驱动 `sccb-ng`）。
- 电源控制由 PCA9557 IO2（`EXPANDER_CAMERA_PWDN`，低电平有效）管理；XCLK 使用 `LEDC_TIMER_2 / LEDC_CHANNEL_2`（避开背光使用的 `LEDC_TIMER_0`）。
- 实测板载传感器为 **GC2145**（`PID=0x2145`，SCCB 地址 `0x3C`）。

### 2. 四个关键运行时避坑点
1. **必须启用 ESP32-S3 PSRAM DMA（`esp_camera_set_psram_mode(true)`）**：
   - 运行态 Wi-Fi + 音频 + 唤醒词活跃时，内部连续 DMA 块仅剩约 `5~11 KB`，而 `esp32-camera` 默认尝试申请 `32 KB` 内部 DMA 缓冲会直接失败。
   - 调用 `esp_camera_set_psram_mode(true)` 让 LCD_CAM GDMA 直接写入 PSRAM 帧缓冲（168 KB），仅占用极小内部 DMA 描述符。
2. **XCLK 需降至 `8 MHz` 且拍完即 `esp_camera_deinit()` + 断电**：
   - `20 MHz` XCLK 下 GC2145 的 QVGA RGB565 像素速率叠加 Wi-Fi/LCD 访问会触发 `cam_hal: FB-SIZE: incomplete frame (PSRAM), dropped`。
   - 降至 `8 MHz` 后完全零丢帧：单张抓拍 `320×240 -> ~1.8~8.2 KB JPEG` 耗时约 `1.2 s`，全屏实时取景（直接复用 `muse_ui_image_draw` 的大端 RGB565 通路）稳定约 `5~6 FPS`；若在实时取景中直接按住说话，走零重启直交帧（Fast Handoff）仅需 **`152~162 ms`**；退出或拍完后立即 `deinit` + 断电，内存 100% 回落。
3. **`esp32-camera` PSRAM DMA 缓存行未对齐踩踏堆头（`StoreProhibited`）**：
   - `cam_hal.c` 原逻辑使用 `heap_caps_aligned_alloc(16, ...)` 后再加 `16` 字节偏移，破坏了 ESP32-S3 的 32/64 字节 DCache 缓存行对齐，导致 GDMA / cache sync 踩坏相邻的 LVGL PSRAM TLSF 堆头。
   - 在 `scripts/build-lckfb.ps1` 中自动幂等修补为 **64 字节对齐 + 64 字节尾部保护垫（`fb_offset = 0`，实测 `Frame[0]: Offset: 0, Addr: 0x3C6A16C0`）**，连续压测零崩溃。
4. **`link.register` 内部 DMA 预留门限适配**：
   - `noise_tunnel_internal.h` 默认要求 `NOISE_TX_DMA_RESERVE_BYTES = 16 KB` 空闲内部 DMA 才发送 `link.register`，而立创板开机建连期空闲内部 DMA 约 `12~14.6 KB`（大量协议缓冲已放入 8 MB PSRAM）。将该门限下调为 `6 KB` 后，开机 `6.6 s` 即完成 `link.register acked` 与 `tunnel stream open (stream 2)`（稳态 `dma=10K/4K`），设备端 `commands_v2`（`camera.capture`、`camera.preview_open/close`、`display.draw_url`）正常向云端注册。

### 3. 双形象（赛博小黑猫 / 经典 Muse）零重启热切换与内部 RAM 优化
- 通过受版本控制的 `muse_pixel_mux.c` + `muse_pixel_cybercat.c` 替代原先被 `.gitignore` 忽略的 `avatar/muse_pixel.c`，支持在 **设置 → 声音与显示**、语音口令（“切换成小黑猫 / 切换成经典形象”）及串口 `>skin=0/1` 实时热切换并持久化至 NVS（`av_skin`）。
- 将 `muse_pixel_cybercat.c` 中的静态渲染缓冲标记为 `EXT_RAM_BSS_ATTR` 移入 PSRAM，额外释放约 **8.6 KB** 内部 SRAM。

---

## 2026-11-29 | 免按键「看一眼就回答」与赛博桌面副屏（时钟 + 天气 + 番茄钟）

### 1. 纯语音免按键「看一眼就回答」（`muse_vision_look.cpp` + `muse_hatch_photo_turn`）
- 在 `muse_voice_call.cpp` 中识别视觉提问意图（如“看一眼 / 看看 / 面前 / 眼前 / 手里 / 桌上 / 这是什么 / 拍张照看看”），并在整句转写完成（`USER_TEXT` / `RESPONSE_CREATED` / `INPUT_SUPPRESSED`）后再安全收尾实时通话，保证完整保留用户问题。
- 抓拍 320×240 JPEG（若实时预览已开启自动走 160 ms Fast Handoff，冷启动约 1.6 s 并回显快照 2 s），优先走已配对的 **Muse VM 原生多模态会话（`muse_hatch_photo_turn` + Qwen TTS 播报）**，当 Muse 云端不可达时自动尝试百炼 `qwen-vl-plus` 兜底；支持串口 `>look=<问题>` 调试。

### 2. 赛博桌面副屏（右滑像素时钟 + 实时天气 + 25 分钟番茄钟，`muse_cyber_desk.c`）
- 在主界面 Tileview 左侧挂载 `(0, 0)` 副屏页（手指**右滑**进入副屏，左滑回主界面，再左滑进设置，底部三枚页码点同步高亮；USB 供电下处于副屏或番茄钟运行中保持常亮）。
- **避坑**：
  1. 天气拉取采用 **国内纯 HTTP 接口**（`myip.ipip.net` 自动定位城市 + `t.weather.itboy.net` 实时天气），实现 **0 字节 mbedTLS 内部 RAM 占用**，避免与 `link.noise_ctrl` / `muse_chat_session` 双路长连 TLS 争抢内部堆。
  2. ESP-IDF 的 `portENTER_CRITICAL` 自旋锁内严禁调用 `ESP_LOG*` / `printf`（会触发 `flockfile` 递归互斥锁断言 `abort()`），日志输出必须置于 `portEXIT_CRITICAL` 之后。
- **25 分钟番茄专注倒计时**：到点自动累加今日番茄数、切入 5 分钟休息倒计时，并自动滑回**赛博小黑猫**主界面，播放提示音与 Qwen TTS 口型同步语音提醒休息（长按“重置”键或串口 `>pomo=demo=5` 可触发 5 秒实拍演示）。
