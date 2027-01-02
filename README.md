[中文](README.zh-CN.md) | English

# AirScope Pro

**See how busy each Wi-Fi channel really is, who is using it, and record its frames for Wireshark.** A 2.4 / 5 GHz air-time analyzer and packet sniffer for the ESP32-P4 with a touch screen.

<p align="center"><img src="docs/ui-preview.png" width="860" alt="Left: bars with the busy time of every 2.4 GHz and 5 GHz channel. Middle: devices on channel 6, sorted by air time. Right: recording channel 6 to the TF card"></p>
<p align="center"><sub>Simulated data, drawn by the real UI code on a PC.</sub></p>

> **Status: not tested on a board yet.** It builds with ESP-IDF v5.5.3, and the UI, the statistics and the recording were tested on a PC with a simulated radio and card. The radio driver port has never run on hardware. Please [report what you see](../../issues).

A normal Wi-Fi scan counts access points and shows their signal strength. That says little about congestion: two weak access points can fill a channel, and ten strong ones can leave it almost idle. AirScope Pro measures the time the channel is occupied instead.

Looking for a simpler scanner that also lists Bluetooth LE devices? See [AirScope](https://github.com/SmartArduino/esp32-p4-airscope).

## What it shows

- **Channel overview.** Measures every 2.4 GHz and 5 GHz channel in turn, about 120 ms each, without transmitting. Bars show the average busy time, the white mark the recent peak. The header suggests a channel for each band.
- **Who is using it?** Stays on one channel, decodes its traffic and lists the devices by air time, with network name, MAC address, access point or client, signal and Wi-Fi generation.
- **Record.** Writes the frames of one channel to the TF card. No PC or network is needed. See [below](#recording).

| Number | Source | Meaning |
| --- | --- | --- |
| **Busy** | Channel survey counters of the Wi-Fi chip | Share of time the channel is occupied, by any signal |
| **Decoded** | Frames received in monitor mode | Share of time taken by frames that could be decoded |

Decoded is normally lower than Busy. Monitor mode is 20 MHz wide, so 40 to 160 MHz data frames, weak signals and interference that is not Wi-Fi are not decoded. **The air time of each device is therefore a lower limit.**

Both measurements share one radio. The overview pauses while you look at one channel, and listening pauses briefly every 15 seconds to measure Busy again.

## Recording

1. Insert a TF card formatted with FAT32. Cards above 32 GB are usually sold with exFAT, which does not work.
2. Tap a channel, then **Record**. Choose all frames or management frames only, and press **Start**.
3. Press **Stop** before you remove the card. The files are in the `airscope` folder, for example `0003-ch36.pcap`. Open them with Wireshark.

Each frame is stored with its channel, signal, data rate or MCS, guard interval and the chip's receive time in microseconds (radiotap header).

- **Only 20 MHz wide transmissions are recorded.** On 5 GHz most data uses 80 MHz and is missing. Management frames and most control frames are 20 MHz wide.
- Data of protected networks stays encrypted.
- The board does not know the date, so the packet times start in 1970. The time between packets is right.
- A new file begins every 512 MB. If the power fails, about the last 2 seconds are lost.
- *Lost* counts frames dropped because the card was too slow. Frames the radio itself missed are not counted.
- Measuring the channels and connecting to a network are not possible while recording.

## Hardware

The [ESPP4-A dev board](https://github.com/SmartArduino/ESPP4-A) (ESP32-P4 DevKit v1.1) with its 4.96" touch screen, and a USB-C cable. A TF card for recording. The ESPP4-A module contains the ESP32-P4 and an AIC8800D40LN dual-band Wi-Fi chip.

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

It contains the firmware for the D80N family only: D40N, D40LN, D40WN, D80N, D80LN and D80WN (SDIO IDs `c8a1:9081` to `c8a1:9086`). Any other AIC8800 chip is refused, and the log shows its ID.

After a serious error the driver restarts the chip by itself, which takes some seconds. A recording continues in the same file. If the error was on the SDIO bus, the clock drops from 40 to 20 MHz.

The TF card and the Wi-Fi chip share one SDMMC controller. Call `aic8800_bus_hold()` before you mount or unmount the card and `aic8800_bus_release()` after it. Reading and writing files needs no such care, but pause it while the driver restarts the chip.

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

1. `SDIO c8a1:9085 … 40000 kHz` appears. With 20000 kHz it works too, but then the bus had a problem at 40 MHz.
2. `ready after … ms, … KB internal RAM left` appears, and the memory is not close to 0.
3. The sweep counter goes up about every 5 seconds, without constant `channel N: …` warnings, and `restarting the chip` does not appear.
4. On a 5 GHz channel, beacons are counted at 6 Mbit/s. The driver contains two different tables for the legacy rates, so this needs a check.
5. Run a speed test on a phone on the same channel. Its air time should rise clearly.
6. Record a busy channel for a minute and open the file in Wireshark. Beacons must show the network names, and there should be no malformed packets. Then return to the overview: the sweep must go on, which shows that unmounting the card did not disturb the radio.

## License

The code in this repository is licensed under [Apache-2.0](LICENSE). The submodules are not part of it and come with their own license terms.

Not affiliated with AICSemi or Espressif. Only monitor networks you are allowed to monitor.
