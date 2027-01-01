中文 | [English](README.md)

# AirScope Pro

P4-A 开发板（ESPP4-A 模组）上的双频 Wi-Fi 空口分析仪：看每个信道有多忙，以及是谁在占用。

![界面预览（模拟数据）](docs/ui-preview.png)

> 图中是模拟数据，由真实的界面代码在电脑上渲染。

> **当前状态：还没有上板实测。** 固件用 ESP-IDF v5.5.3 编译通过，界面和统计代码在电脑上用模拟射频测过，
> 射频驱动移植从未在硬件上运行。首次上板要核对的内容见文末，欢迎[反馈结果](../../issues)。

## 功能

- **信道总览**：轮流测量 2.4 GHz 和 5 GHz 全部信道，每个约 120 ms，只听不发。
  柱子是平均占用率，白线是近期峰值，顶部给出两个频段的建议信道。
- **谁在用**：选中信道后点 *Who is using it?*，停在该信道解码，按空口时间从多到少列出设备。
  每台设备显示所属网络、MAC、是否为路由器、信号强度和 Wi-Fi 代数。

普通扫描只能看到有几个路由器、信号多强。两个弱信号路由器可能把信道占满，十个强信号路由器也可能几乎空闲，
只有占用时间能反映真实拥堵。

## 数字怎么理解

| 名称 | 来源 | 含义 |
|---|---|---|
| Busy | 芯片的信道测量计数 | 信道被占用的时间比例，不管是什么信号 |
| Decoded | 监听模式收到的每一帧 | 能解码的帧占用的时间比例 |

Decoded 通常小于 Busy。监听只有 20 MHz 带宽，40/80/160 MHz 的数据帧、太弱的信号和非 Wi-Fi 干扰都解不出来，
所以每台设备的占用时间是**下限**。

两种测量共用一个射频，不能同时进行：停在某个信道时，总览暂停更新；每 15 秒会短暂停止监听，重测一次 Busy。

## 编译和烧录

需要 ESP-IDF v5.5（这里用 v5.5.3 编译）和 Git。

```sh
git clone --recursive https://github.com/SmartArduino/esp32-p4-airscope-pro
cd esp32-p4-airscope-pro
idf.py build
idf.py -p COM3 flash monitor
```

其中 Wi-Fi 驱动子模块来自 gitee.com。克隆时没加 `--recursive` 的话，补一条 `git submodule update --init`。

烧录会覆盖板上现有程序，不涉及 eFuse。

## AIC8800 驱动组件

[`components/aic8800`](components/aic8800) 让开源 AIC8800 RTOS 驱动跑在 ESP-IDF 上，也可以用于其他工程。
接口见 [`include/aic8800.h`](components/aic8800/include/aic8800.h)：初始化、信道测量、监听。

| 路径 | 内容 |
|---|---|
| `vendor/` | [AIC8800 RTOS 驱动](https://gitee.com/btd-405/aic8800_rtos_driver)子模块，未改动，固定在 `c82bc45` |
| `esp-idf.patch` | 对驱动平台层的少量修改，编译时应用到副本上 |
| `esp_idf/` | ESP32-P4 的 SDIO、电源控制和对外接口 |

不能和 ESPP4-A 包里的 `p4_wireless` 放进同一个固件，两者驱动的是同一颗芯片。

## 已知限制

- 拿不到原始 IQ 数据，驱动和固件没有提供这个接口。
- 没有 BLE 扫描，需要时用 [AirScope](https://github.com/SmartArduino/esp32-p4-airscope)。
- 中文网络名用 LVGL 自带字库，只有约一千个常用字，其余显示为方框。

## 首次上板要核对

1. 串口出现 `SDIO xxxx:xxxx`，且频率为 40000 kHz；`sampling phases` 一行至少有一个 1。
2. 出现 `ready after … ms, … KB internal RAM left`，说明固件已加载、驱动已启动；剩余内存不应接近 0。
3. 总览每 5 秒左右完成一轮，没有持续出现 `channel N: …` 警告。
4. 速率表：停在 5 GHz 信道，信标应按 6 Mbps 计时。驱动代码里有两份不同的速率编号，需要实测确认用对了。
5. 用手机在同一信道跑流量，该手机的占用时间应明显上升。

## 许可

本仓库的代码采用 [Apache-2.0](LICENSE)。两个子模块不属于本仓库，各自适用自己的许可条款。

本项目与 AICSemi、乐鑫没有隶属关系。请只监听你有权监听的网络。
