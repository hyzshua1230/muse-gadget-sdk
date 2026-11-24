# EasyInput-V2 语音实时连续对话（Continuous Voice Follow-Up）设计方案（Rev 2）

## 1. 评审结论与分阶段推进策略

针对首版草案的 7 项工程评审意见（`[P1]×4, [P2]×3`）全部成立。对照现有代码实现（[`voice.c`](../../esp32/main/voice.c)、[`voice_wake.c`](../../esp32/main/voice_wake.c)、[`muse_chat_session.cpp`](../../esp32/components/muse/muse_chat_session.cpp)），我们将方案调整为**职责边界清晰、零新内存分配、不破坏既有按键与重播契约的三阶段演进方案**：

| 阶段 | 范围与边界 | 状态 |
| :--- | :--- | :--- |
| **第一阶段（Phase 1，当前实施范围）** | **普通问答后的 8 秒本地 VAD 免唤醒追问窗口**：<br>1. 严格以扬声器及 DMA 排空（`voice_player_wait()` 完成 + 尾音静默间隔）为开启边界；<br>2. 仅限非电台、普通问答（`EVT_PRESS`）正常播完后准入；<br>3. 复用 `s_read_pcm`（`vad_cache + 首帧人声`）与 `s_in`（20 秒流式积压缓冲）完成无损交接，不走唤醒词 `s_wait_gap` 吞尾音逻辑；<br>4. **保留现有 `2200 ms` 句尾静音门限**与 `S1/S2/S3/S4` 按键语义（追问期按 `S4` 退出追问且不清除上一轮 `S3` 重播缓存）。 | **待确认实施** |
| **第二阶段（Phase 2，后续专项）** | **流式首句提前 TTS 合成**：<br>改造 [`muse_chat_session.cpp`](../../esp32/components/muse/muse_chat_session.cpp) 中“仅在 `message_done()` 后才入队 `TTS_QUEUED`”的现有限制，设计未完成消息的已消费游标、`final_text` 差异对齐、取消代次隔离，并严格豁免 `S5` 简报（简报仍须全文校验日期与 `>=3` 来源后才可合成）。 | 暂不混入 Phase 1 |
| **第三阶段（Phase 3，后续实验）** | **句尾判停时延优化实验**：<br>基于 Phase 1 实测的误截断率、背景声误触发率与 P50/P95 延迟数据，独立评估更短静音门限（如 `1400 ms`）或语义轮次检测，不采用“已说时长 `<8s` 即按短句提前截断”的启发式规则。 | 暂不混入 Phase 1 |

---

## 2. 第一阶段（Phase 1）详细设计

### 2.1 准入条件与电台/多模式共存契约（解决评审 #4）

并非所有语音播放结束都进入 8 秒免唤醒追问窗口。**仅当以下条件全部满足时**，才在回复播放完成后进入追问窗口（`FOLLOW_UP`）：

1. **模式准入**：本轮必须是普通语音问答（`evt.kind == EVT_PRESS`），**不包括**：
   - `S5` AI 简报（`EVT_BRIEFING`）
   - `S8` 故事播放（`EVT_STORY`）
   - `S3` 缓存重播/续播（`EVT_REPLAY`）
   - 本地电台控制口令（如“打开电台”、“下一台”等由 `s_local_command` 拦截、未产生 TTS 语音回复的轮次）
2. **电台互斥**：`!radio_enabled()`。
   - 若电台处于开启态（例如用户在听电台时按住 `S1` 提问打断了电台），AI 回答完毕后**直接释放扬声器并恢复电台播放（`radio_pause(false)`）**，绝不开启免唤醒追问窗口，避免将恢复后的电台节目人声误判为用户追问。
3. **正常播完且未暂停/未取消/未静音**：
   - 本轮 `reply()` 正常播完并完成 `muse_hatch_replay_commit()`；
   - 未触发 `S4` 暂停（`!atomic_load(&s_paused)`）、未触发取消（`!cancelled()`）、未处于静音（`!easyinput_board_muted()`）；
   - 网络与会话依然就绪（`muse_hatch_ready()` 且 `esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_IDLE`）。

---

### 2.2 播放结束物理边界与声学防自激（解决评审 #6）

1. **严禁在文本完成或 PCM 写入队列结束时开麦**：
   - 必须在 [`reply()`](../../esp32/main/voice.c) 执行完 `voice_player_end()`、且 `voice_player_wait(0)` 返回 `true`（确认播放任务已排空 I2S DMA 并调用 `voice_board_amp(false)` 关闭功放）之后，再经过 **`100 ms` 腔体尾音消散间隔**，才允许启动追问监听。
2. **超时退出不播扬声器提示音**：
   - 8 秒追问窗口超时无语音时，直接静默停止麦克风采集并恢复 `"你好小益"` 待机监听（OLED 与 LED 切回待机态），不播放额外喇叭提示音，彻底消除提示音尾音自触发与夜间扰民风险。
3. **VAD 触发边界客观说明**：
   - 追问窗口使用 ESP-SR 本地 `vadnet1_medium` 检测人声活动（`VAD_SPEECH`）。它是声学人声检测器而非说话人身份识别：安静环境下用户直接开口即可触发新一轮录音；若环境中有电视或他人大声说话，同样可能触发录音，随后由现有的空识别拦截（`DIDN'T CATCH THAT`）或用户按 `S4` 取消兜底。

---

### 2.3 本地 VAD 追问预缓冲与实时流无缝交接契约（解决评审 #2、#7）

#### 2.3.1 为什么追问不能照搬现有 `voice_wake_poll()`？
在现有 [`voice_wake.c`](../../esp32/main/voice_wake.c) 中：
- `voice_wake_poll()` 命中唤醒词 `"你好小益"` 后，会清空 `s_read_frames = s_read_position = 0` 并设置 `s_wait_gap = true`；
- 随后 `voice_wake_read()` 在 `s_wait_gap == true` 期间会**丢弃所有 `VAD_SPEECH` 音频帧**，直到用户停顿（等待唤醒词尾音结束）才开始保留后续语音。
- **而在免唤醒追问窗口中，用户没有说唤醒词，开口第一帧 `VAD_SPEECH` 就是问题正文！**若设置 `s_wait_gap = true`，会把用户的第一句话整句吞掉。

#### 2.3.2 追问模式的精确数据交接协议（零新增内存分配）
复用 `voice_wake.c` 现有的 `s_read_pcm`（容量 `fetch_frames + 4096` 样本 = `9,216` 字节 PSRAM）与 `muse_chat_session.cpp` 现有的 `s_in` 流缓冲（`IN_BYTES = 640,000` 字节 = `20 秒` 16kHz PCM PSRAM 缓冲，已覆盖 15 秒 ASR 连接超时）：

```mermaid
sequenceDiagram
    participant Mic as I2S0 麦克风 (feed_task)
    participant AFE as ESP-SR AFE (仅VAD, 禁WakeNet)
    participant ReadBuf as s_read_pcm (PSRAM 9.2KB)
    participant VoiceTask as voice_task / record()
    participant InBuf as s_in StreamBuffer (PSRAM 640KB)
    participant ASR as Qwen Realtime ASR (WSS)

    Note over Mic,AFE: 1. 追问等待期 (最长8秒)：关闭WakeNet，仅开VAD，未连云端ASR
    Mic->>AFE: 持续 feed 16kHz PCM
    AFE->>VoiceTask: voice_wake_poll_followup() 检测到首个 VAD_SPEECH
    Note over AFE,ReadBuf: 2. 触发瞬间原位锁定首包（不设 s_wait_gap！）
    AFE->>ReadBuf: 拷贝 res->vad_cache (开口前预缓存 <=8KB) + res->data (当前帧)\ns_read_position = 0, s_speech_started = true
    VoiceTask->>InBuf: 3. 调 muse_hatch_turn_begin() 启动ASR连接（异步）
    VoiceTask->>ReadBuf: 4. 首次 voice_wake_read() 立即取出 s_read_pcm 中的 (vad_cache + 首帧)
    ReadBuf->>InBuf: 5. 写入 s_in (640KB 缓冲吸收连接期间的全部实时语音)
    Mic->>AFE: 6. feed_task 持续采集后续帧 -> fetch -> s_read_pcm -> s_in
    InBuf->>ASR: 7. WSS 就绪后按序排空 s_in 并流式发送，无重、无漏、无覆盖
```

1. **启动追问监听（`voice_wake_start_followup()`）**：
   - 确保麦克风已启动，调用 `s_afe->reset_buffer(s_data)`、`s_afe->reset_vad(s_data)`、**`s_afe->disable_wakenet(s_data)`**。
   - 置 `s_read_frames = s_read_position = 0`，**`s_wait_gap = false`**，`s_speech_started = false`。
2. **轮询追问触发（`voice_wake_poll_followup()`）**：
   - 调用 `s_afe->fetch_with_delay(s_data, pdMS_TO_TICKS(FETCH_WAIT_MS))`。
   - 若 `res->vad_state != VAD_SPEECH` 或 `res->data_size <= 0`，返回 `false`（继续在本地等待，不发起任何网络请求）。
   - 一旦 `res->vad_state == VAD_SPEECH`：
     - 校验 `res->data` 与 `res->vad_cache`（`cache = res->vad_cache_size`，边界校验 `cache <= 8192` 且 `cache + bytes <= s_read_capacity * 2`）。
     - **当场将 `res->vad_cache`（用户开口前最多 256ms 的字头预缓存）+ `res->data`（当前命中帧）按序拷入 `s_read_pcm`**，设置 `s_read_frames = (cache + bytes) / 2`、`s_read_position = 0`、`s_read_speech = true`、`s_speech_started = true`、**`s_wait_gap = false`**，返回 `true`！
3. **进入 `record()` 持续采集与积压缓冲**：
   - `voice_task` 收到 `voice_wake_poll_followup() == true` 后，立即进入新一轮 `run_turn()`：
     - `muse_hatch_turn_begin()` 启动 Qwen ASR WebSocket 连接；
     - `record()` 第一次调用 `voice_wake_read()` 时，由于 `s_read_position < s_read_frames`，**直接从 `s_read_pcm` 读出刚刚锁定的 `vad_cache + 首帧`**（不会再次 `fetch` 覆盖，也不会重复拷贝 `vad_cache`，因为 `s_speech_started` 已为 `true`），立即送入 `muse_hatch_turn_write()` 写入 `640 KiB` 的 `s_in` 流缓冲；
     - 随后 `record()` 循环继续通过 `voice_wake_read()` 从 `s_afe->fetch` 读取后续实时音频帧写入 `s_in`。
     - 若网络极慢导致 `s_in`（20 秒容量）写满，`muse_hatch_turn_write()` 返回失败，沿用既有 `backlog_full` 错误处理安全中止。

---

### 2.4 本地唤醒应答与等待语音提示（防自激、零重播污染）

为提升语音交互的即时反馈感，同时不增加云端往返耗时、不污染录音与 `S3` 重播缓存，嵌入 3 段本机 `Microsoft Huihui Desktop` 生成的 `16kHz` 单声道 `16bit` PCM 语音（位于 `esp32/main/voice_assets/`）：

| 场景 | 语音内容 | 触发条件与物理隔离边界 |
| :--- | :--- | :--- |
| **首轮离线唤醒应答** (`greet.pcm`, `0.64s`) | **“你好呀”** | 仅在待机命中 `"你好小益"`（`voice_wake_poll() == true`）时触发：先调用 `voice_wake_stop()` 停麦并发布独立应答态 `LED_VOICE_GREETING`（青绿柔光，OLED 显示 `AI: GREETING` / `WAIT TO SPEAK`） $\rightarrow$ 播放“你好呀”并等待 `voice_player_wait()` DMA 排空 + `60 ms` 尾音消散 $\rightarrow$ 调用 `voice_wake_start_followup()` 成功开麦后才发布 `LED_VOICE_LISTENING`（蓝灯，`MIC: RECORDING` / `KEEP TALKING`）。**明确不支持唤醒词与问题无停顿连说**（应等“你好呀”播完、蓝灯亮起后开口，此时 `s_wait_gap=false` 且 `vad_cache` 保障首字完整）；**8 秒连续追问窗口（麦克风已开）与 `S1` 手动录音不播放此应答**。 |
| **问答思考等待提示** (`thinking.pcm`, `1.51s`) | **“好的，请稍候”** | 普通问答收到 `MUSE_HATCH_EV_HEARD` 后，**仅当等待满 `800 ms`（`THINKING_CUE_DELAY_MS`）仍未完成且尚无真实回复音频可读（`!n && played == 0`）**时触发，避免慢放快回答；播报期间每 `20 ms` 轮询 `muse_hatch_turn_read()`，一旦首包真实 TTS 音频到达立即提前终止等待提示并无缝播放首包真实音频，**不计入 `S3` 重播缓存与暂停偏移**。 |
| **简报/故事提交提示** (`submitting.pcm`, `2.00s`) | **“已提交播报，请稍候”** | 按下 `S5`（每日简报）或 `S8`（儿童故事）向后台提交请求后在 `reply()` 开头播报，后台同时联网生成；期间若真实回复音频提前到达则立即中止提示音并切入正式播放，且支持 `S1`/`S4`/`S2` 随时打断取消。所有本地提示音均严格核验 `voice_player_write()`、`voice_player_wait(1000)` 与 `voice_player_error()`，失败走既有 `SPEAKER ...` 错误报告路径。 |

---

### 2.5 按键交互与状态机语义一致性（解决评审 #3、#5）

严格保持现有已验收的按键定义与 2200ms 句尾判停规则，消除任何语义冲突：

| 按键 / 事件 | 播放回复中 (`LED_VOICE_SPEAKING`) | 8 秒追问等待窗口 (`LED_VOICE_FOLLOWUP`) | 自动追问录音中 (`LED_VOICE_LISTENING` / `END_CANDIDATE`) |
| :--- | :--- | :--- | :--- |
| **S1 按住 (Hold)** | 立即打断当前播放，清除未完成重播，切换为**手动按住录音**（松开 S1 提交） | 立即退出追问等待，切换为**手动按住录音**（松开 S1 提交） | `manual_takeover`：接管当前自动录音为**手动按住录音**，旧半句不提交，等松开 S1 提交 |
| **S4 短按** | **暂停播放（Pause）**，保留 `S3` 续播位置；**不进入**追问窗口 | **退出追问窗口（Exit Follow-up）**，回到 `"你好小益"` 待机；**不清除上一轮已提交的 `S3` 重播缓存** | **取消本轮录音（Cancel）**，不提交 ASR/Muse，回到待机 |
| **S3 短按** | 忽略（正在播放中） | 退出追问窗口，立即**从头重播**上一轮已缓存的回复 | 忽略（正在录音中） |
| **S2 短按** | 切换软件静音（静音时暂停播放并退出） | 切换软件静音（静音时立即退出追问窗口并停止麦克风） | 切换软件静音（立即取消录音并停止麦克风） |
| **句尾判停** | — | 8 秒内未检测到 `VAD_SPEECH` 则静默退出追问窗口 | 保持已验收的 **`800 ms` 候选 + `2200 ms` 确认结束**（总上限 60 秒） |

---

### 2.5 状态流转与 OLED / LED 显示（严守 15 字符行宽）

```mermaid
stateDiagram-v2
    [*] --> IdleWake : 待机本地监听 ("你好小益")

    IdleWake --> AutoRecording : 唤醒词命中 (s_wait_gap=true 等尾音)
    IdleWake --> ManualRecording : S1按住 (松开提交)

    AutoRecording --> ThinkingAndReply : VAD静音满 2200ms 提交
    ManualRecording --> ThinkingAndReply : S1松开 (+250ms尾音) 提交

    ThinkingAndReply --> SpeakingReply : Qwen TTS 音频开始输出
    SpeakingReply --> Paused : S4短按暂停 (保留S3续播，不进追问)
    SpeakingReply --> ManualRecording : S1按住打断并开始手动录音
    SpeakingReply --> IdleWake : 电台开启态下播完 -> 恢复电台
    SpeakingReply --> FollowUpWindow : 普通问答正常播完 + DMA排空 + 100ms静默\n(保留上一轮S3重播缓存)

    state "8秒免唤醒追问窗口 (LED_VOICE_FOLLOWUP)" as FollowUpWindow {
        WaitSpeech : 仅开本地VAD (禁WakeNet, 零云端请求)\nOLED: AI: FOLLOW UP / SPEAK OR S4 END
    }

    FollowUpWindow --> AutoRecording : 8s内本地VAD命中人声\n(s_read_pcm 锁定 vad_cache+首帧, s_wait_gap=false)
    FollowUpWindow --> ManualRecording : S1按住
    FollowUpWindow --> IdleWake : 8s超时无语音 / S4短按退出 / S2静音\n(均保留上一轮S3重播缓存)
    FollowUpWindow --> Replaying : S3短按重播上一轮回复
```

#### OLED 各行字符数核验（右侧从 `x=36` 起严格 `<= 15` ASCII 字符）：
- **8 秒免唤醒追问等待态（`LED_VOICE_FOLLOWUP`）**：
  - 左侧 `32×32` 图标：`s_robot_listen`（竖耳倾听）
  - Page 0：`TinyPal`（7 chars）
  - Page 1：`NET: ONLINE`（11 chars）
  - Page 2（`status`）：`AI: FOLLOW UP`（**13 chars** `<= 15`）
  - Page 3（`hint`）：`SPEAK OR S4 END`（**15 chars** `<= 15`）
  - Page 7（`shortcut`）：`SPEAK NOW   S4 EXIT`（**19 chars** `<= 21`）

---

## 3. 资源预算与验收清单（解决评审 #7）

### 3.1 统一内存口径（Phase 1）
- **内部 SRAM 新增**：**`0` 字节**（复用现有 `voice_task`、`wake_feed` 任务与 `s_afe` 实例，不创建新任务或新 TLS 连接）。
- **PSRAM 新增**：**`0` 字节**（直接复用 [`voice_wake.c`](../../esp32/main/voice_wake.c) 已分配的 `s_read_pcm` `9,216` 字节缓冲承载 `vad_cache + 首帧`，以及 [`muse_chat_session.cpp`](../../esp32/components/muse/muse_chat_session.cpp) 已分配的 `s_in` `640,000` 字节流缓冲承载连接期间的实时音频积压）。

### 3.2 Phase 1 专项验收清单
1. **零空转云请求验证**：普通问答播完进入 8 秒追问窗口后保持安静直至超时退出，核对串口日志确认**零次** `muse_qwen_asr_begin` / WebSocket 连接请求。
2. **首字完整性与去重验证**：在 8 秒追问窗口内直接说出短句（如“一二三四五”），核对 `heard: "..."` 日志确认首字“一”未丢失、未重复，且未触发 `s_wait_gap` 吞字。
3. **播放尾音防自触发验证**：在正常音量（60%~80%）下播完回复进入追问窗口，确认扬声器尾音不会自触发追问录音。
4. **S1 / S2 / S3 / S4 按键语义验证**：
   - 播放中按 `S4` 暂停 → 不进入追问窗口，`S3` 可续播；
   - 追问等待中按 `S4` → 立即退回待机，随后按 `S3` 仍能完整重播上一轮回复；
   - 追问等待中按住 `S1` → 切换为手动按住录音，松开提交；
   - 追问等待中按 `S2` → 立即静音并退出追问。
5. **电台共存验证**：开启电台后按住 `S1` 提问，AI 回答播完后直接恢复电台播放，不进入 8 秒追问窗口。
6. **多轮内存与延迟观测**：连续 5~10 轮免唤醒追问对话，记录每轮内部 RAM / PSRAM 空闲块趋势及句尾到出声的 P50 / P95 耗时。
