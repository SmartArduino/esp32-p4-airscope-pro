[中文](README.zh-CN.md) | English

# AirScope Pro

**See how busy each Wi-Fi channel really is, and who is using it.** A 2.4 / 5 GHz air-time analyzer for the ESP32-P4 with a touch screen.

<p align="center"><img src="docs/ui-preview.png" width="620" alt="Left: bars with the busy time of every 2.4 GHz and 5 GHz channel. Right: devices on channel 6, sorted by air time"></p>
<p align="center"><sub>Simulated data, drawn by the real UI code on a PC.</sub></p>

> **Status: not tested on a board yet.** It builds with ESP-IDF v5.5.3, and the UI and statistics were tested on a PC with a simulated radio. The radio driver port has never run on hardware. Please [report what you see](../../issues).

A normal Wi-Fi scan counts access points and shows their signal strength. That says little about congestion: two weak access points can fill a channel, and ten strong ones can leave it almost idle. AirScope Pro measures the time the channel is occupied instead.

Looking for a simpler scanner that also lists Bluetooth LE devices? See [AirScope](https://github.com/SmartArduino/esp32-p4-airscope).

## What it shows

- **Channel overview.** Measures every 2.4 GHz and 5 GHz channel in turn, about 120 ms each, without transmitting. Bars show the average busy time, the white mark the recent peak. The header suggests a channel for each band.
- **Who is using it?** Stays on one channel, decodes its traffic and lists the devices by air time, with network name, MAC address, access point or client, signal and Wi-Fi generation.

| Number | Source | Meaning |
| --- | --- | --- |
| **Busy** | Channel survey counters of the Wi-Fi chip | Share of time the channel is occupied, by any signal |
| **Decoded** | Frames received in monitor mode | Share of time taken by frames that could be decoded |

Decoded is normally lower than Busy. Monitor mode is 20 MHz wide, so 40 to 160 MHz data frames, weak signals and interference that is not Wi-Fi are not decoded. **The air time of each device is therefore a lower limit.**

Both measurements share one radio. The overview pauses while you look at one channel, and listening pauses briefly every 15 seconds to measure Busy again.

## Hardware

The [ESPP4-A dev board](https://github.com/SmartArduino/ESPP4-A) (ESP32-P4 DevKit v1.1) with its 4.96" touch screen, and a USB-C cable. The ESPP4-A module contains the ESP32-P4 and an AIC8800D40 dual-band Wi-Fi chip.

## Build and flash

You need ESP-IDF v5.5 (built here with v5.5.3) and Git.

```sh
git clone --recursive https://github.com/SmartArduino/esp32-p4-airscope-pro
cd esp32-p4-airscope-pro
idf.py build
idf.py -p /dev/ttyUSB0 flash monitor
```

One submodule, the Wi-Fi driver, comes from gitee.com. If you cloned without `--recursive`, run `git submodule update --init`.

Flashing replaces the program on the board. It does not touch the eFuses.

## The AIC8800 component

[`components/aic8800`](components/aic8800) runs the open AIC8800 RTOS driver on ESP-IDF and works in other projects too. The API is in [`include/aic8800.h`](components/aic8800/include/aic8800.h): initialization, channel survey and monitor mode.

| Path | Content |
| --- | --- |
| `vendor/` | The [AIC8800 RTOS driver](https://gitee.com/btd-405/aic8800_rtos_driver) as a submodule, unmodified, pinned to `c82bc45` |
| `esp-idf.patch` | Small changes to its platform layer. The build applies them to copies. |
| `esp_idf/` | SDIO, power control and the public API for the ESP32-P4 |

Do not add `p4_wireless` from the ESPP4-A package to the same firmware. Both drive the same chip.

## Limits

- No raw I/Q samples. Neither the driver nor the chip firmware offers them.
- No Bluetooth LE scan.
- Chinese network names use LVGL's built-in font with about 1000 characters. Others appear as boxes.

## First run on a board

Check these in order, and include the serial log in reports:

1. `SDIO xxxx:xxxx … 40000 kHz` appears, and the `sampling phases` line contains at least one 1.
2. `ready after … ms, … KB internal RAM left` appears, and the memory is not close to 0.
3. The sweep counter goes up about every 5 seconds, without constant `channel N: …` warnings.
4. On a 5 GHz channel, beacons are counted at 6 Mbit/s. The driver contains two different tables for the legacy rates, so this needs a check.
5. Run a speed test on a phone on the same channel. Its air time should rise clearly.

## License

The code in this repository is licensed under [Apache-2.0](LICENSE). The submodules are not part of it and come with their own license terms.

Not affiliated with AICSemi or Espressif. Only monitor networks you are allowed to monitor.
