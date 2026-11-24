# LCKFB SZPI ESP32-S3

This profile targets `LCKFB-SZPI-ESP32-S3-VA` with an ESP32-S3-WROOM-1-N16R8,
16 MB of flash and 8 MB of octal PSRAM. It enables the Muse UI on the 320×240
ST7789 LCD, FT6336 touch, the ES8311 speaker, and the ES7210 microphone. Use the
screen microphone or BOOT for push-to-talk and follow the pairing prompt in the
Muse app. The audio link runs at 16 kHz and captures MIC1. The camera stays in
standby. This profile uses USB bench power.

The I²C bus on GPIO1/2 is shared by the display touch controller, codec control
interfaces and PCA9557. PCA9557 IO0 selects the LCD, IO1 enables the amplifier,
and IO2 is the camera's active-high power-down signal. The [vendor schematic
and examples](https://wiki.lckfb.com/zh-hans/szpi-esp32s3/open-source-hardware/)
and the [Xiaozhi board reference](https://github.com/78/xiaozhi-esp32/tree/main/main/boards/lckfb/szpi-esp32s3)
document the wiring.

## Build

Activate ESP-IDF v6.0.3 and run from `esp32/`. This profile has a dedicated
build directory. Use a dedicated checkout to keep its managed components and
dependency lock separate from other projects.

```powershell
$szpiBuild = 'build-muse-lckfb-szpi-esp32s3'
$szpiArgs = @(
    '-B', $szpiBuild,
    '-DIDF_TARGET=esp32s3',
    "-DSDKCONFIG=$szpiBuild/sdkconfig",
    '-DSDKCONFIG_DEFAULTS=sdkconfig.defaults;devices/sdkconfig.muse;devices/sdkconfig.muse-lckfb-szpi-esp32s3'
)
idf.py @szpiArgs build
```

On Linux or macOS, pass the same options to `idf.py` and quote the
semicolon-separated defaults argument.

## First boot

Use `python -m serial.tools.list_ports -v` to identify the UART bridge by
unplugging and reconnecting the SZPI board. Check that the module reports
ESP32-S3 and 16 MB flash with `python -m esptool --chip esp32s3 -p COMx flash-id`.
Have the matching factory image or save a full flash backup outside Git before
replacing factory firmware. In the ESP-IDF shell below, replace `COMx` with the
observed port or the equivalent `/dev/ttyUSB*` device.

```powershell
idf.py @szpiArgs -p COMx -b 115200 flash monitor
```

Confirm `LCKFB SZPI ESP32-S3` in the boot log. Check all four screen corners,
BOOT press/release, speaker volume and MIC1 pickup. Follow the SDK's
[provisioning steps](../README.md) to set a token and pair. Complete a voice
turn and repeat it after a reboot and a Wi-Fi interruption.
