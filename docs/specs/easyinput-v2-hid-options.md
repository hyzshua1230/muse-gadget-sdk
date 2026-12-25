# EasyInput V2 键盘 HID 方案评估

基线为 codex/easyinput-v2-port 的 11c5831。本次仅评估。建议优先评估 **单连接 BLE HID，配网和键盘分时使用**，条件是电脑允许蓝牙且能接受配网时键盘暂时不可用。若必须有线或要求低抖动，则优先验证 USB HID + CDC 的控制台迁移与恢复流程。默认关闭，两种方案都需要先确认使用场景和键位授权。

## 接口取舍

| 项目 | USB HID + CDC | BLE HID over GATT（HOGP） |
|---|---|---|
| 板级资源 | S3 内部 USB PHY 切给 OTG，应用运行时失去同一 PHY 上的硬件 Serial/JTAG | 维持原 USB 调试和 OLED 接线 |
| 主机体验 | 有线枚举，延迟受端点轮询和主机调度影响，CDC 端口可能重新编号 | 需绑定、重连及主机订阅，延迟受连接间隔、射频共存和主机省电影响 |
| 主要风险 | 启动日志、下载恢复、USB 身份与 OLED 编译约束 | 配网连接竞争、内存、耗电及音频与 Wi-Fi 共存 |
| 依赖 | 需核实与 IDF v6.0.1 兼容的 TinyUSB 组件及许可，新增依赖须另行确认 | 可用现有 NimBLE 自定义 GATT 服务，需实现并验证 HOGP 规范 |

## USB 路径

1. `docs/specs/easyinput-v2-muse-port.md:59,195–200` 记录 D−/D+ 为 GPIO19/20。USB Serial/JTAG 控制器与 USB-OTG 共用内部 PHY，应用使用 OTG 时无法在这对线上同时保留硬件 JTAG。CDC 只承载串口数据。外置 PHY 需要额外硬件及引脚，本方案排除。保持现有接线，禁止写 eFuse。[Espressif USB Device](https://docs.espressif.com/projects/esp-idf/en/v6.0.1/esp32s3/api-reference/peripherals/usb_device.html)
2. `esp32/devices/sdkconfig.easyinput-v2:35` 选择 CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG。`esp32/main/easyinput_oled.c:24–26` 对此有编译检查，还禁止辅助 UART。J4 的 GPIO43/44 已用作 OLED SDA/SCL，直接切回 UART0 存在总线争用风险。未来单独增加实验 overlay，禁用原生 Serial/JTAG 控制台及辅助 UART，核实启动阶段控制台和日志去向。应用由同一 TinyUSB 栈提供 CDC 和 HID，避免 ROM USB CDC 控制台与 TinyUSB 同时占用 OTG。同步调整 OLED 编译检查及 Kconfig 帮助，仅允许已验证且避开 UART0 的配置。
3. 在 `esp32/main/idf_component.yml` 评估 espressif/esp_tinyusb，`main/CMakeLists.txt` 按开关引入 USB 后端。拟新增 easyinput_hid_usb.c，描述设备、配置、字符串、CDC 接口、键盘报告及中断 IN 端点，核实 VID/PID 授权、接口编号及主机缓存。先确认普通键盘需求，再决定 Boot Protocol、指示灯输出和独立媒体报告。主机键盘布局决定字符解释，中文文本输入需要另行定义。
4. 用 `main/main.c` 安排初始化，避免等待 CDC 打开阻塞无电脑启动。实测断线、挂起恢复、枚举失败、冷启动、应用 CDC 日志和 ROM 下载模式恢复。必须在验证原接线能刷回基线后再推广。确认是否需要保留早期日志及在线 JTAG。

## BLE 路径

1. `esp32/sdkconfig.defaults:109–114` 已启用 NimBLE，最大连接数为 1。板级配置关闭 MUSE_ENABLED。配网完成后 `main/app.c:659–701` 的正常和任务创建失败路径均会关闭 BLE，已配网冷启动也会跳过 Muse 专用预启动（2713–2733）。需在这三条路径分别处理 HID 生命周期，优先完成配网和断开手机，再启用键盘广播。重新配网时先释放键盘连接。保留单连接，双主机并发需另行评估。
2. 复用 `main/ble_server.h:48–60` 的 companion 服务扩展点，先确认唯一注册槽空闲，在 ble_server_start 前注册。核对 `main/ble_server.c:810–899,956–984` 的 GAP 分发、订阅句柄和广播条件。已配网时限制配网服务访问，电脑订阅不得触发手机配网或工厂测试流程。审查现有断连回调副作用。为传统广播和扫描响应分别核算 31 字节预算，安排键盘 Appearance、HID UUID 和设备名。
3. 拟新增 easyinput_hid_ble.c，提供 HID Service 0x1812、Report Map、HID Information、Control Point、带 Report Reference 和 CCCD 的输入报告，按目标规范补齐电池、设备信息、输出和可选 Boot 模式。独立跟踪加密状态、绑定身份、通知订阅与连接代次。核对 NimBLE SMP、安全连接、NVS 绑定持久化和存储容量配置，明确用户可见配对窗口、确认方式、删除绑定和恢复设置策略。手机配网认证与电脑蓝牙绑定分别管理。
4. 评估常驻蓝牙对内部 RAM 最大连续块、DMA 余量、TLS 建连和音频欠载的影响。PSRAM 不能替代全部控制器内存。对照 `sdkconfig.defaults:58–61,158` 与 `main/app.c:2725–2731` 的内存约束。测试电脑睡眠、断链重连、未订阅、手机重新配网和 Wi-Fi 高负载下的耗电与漏键。

## 共用逻辑与验收

- 在 `esp32/main/Kconfig.projbuild` 设计 EasyInput 专用、默认关闭的互斥选择，构建清单按选项纳入后端。现有 `button.c:56–130` 将八键与旋钮用于本机功能，S1 语音、S8 配对与恢复有专门语义。需先确认哪些已消抖事件允许发送、是否与本地功能互斥。当前没有授权键位，不默认转发任何事件。
- 若获准，新增独立报告状态模块。扫描任务只投递已确认的边沿，发送任务维护修饰键和按键集合。按压与释放有序排队，不能把短按两端合并。处理端点忙、队列溢出、USB 空闲重发要求及重连状态同步，保证松键可达，避免重复执行上次连接的动作。仅向已授权就绪的主机发送。
- 当前主机验证限于源码与配置交叉检查。没有 HID 后端可执行，本地缺 ESP-IDF v6.0.1。未来主机测试覆盖描述符解析、短按、组合键、释放、背压、断链及旧连接事件隔离。板上以目标操作系统实测枚举或绑定、休眠恢复、长按无粘键、S1/S8 隔离、音频稳定性及电流。分别测 GPIO 到消抖确认、确认到主机收报两段延迟。
- 决策前请确认目标电脑系统、有线是否必需、是否必须保留在线 JTAG、是否接受配网期间暂停键盘，以及允许发送的键和本地功能优先级。
