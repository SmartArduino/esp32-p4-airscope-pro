// SPDX-License-Identifier: Apache-2.0
// AIC8800D40N/D80N over SDIO for ESP32-P4: bring-up, channel survey and monitor mode.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Resets the chip, loads the firmware and starts the driver. Blocks for up to 40 s.
esp_err_t aic8800_init(void);

// Channels the driver may use, in MHz. Returns the number written to freqs.
size_t aic8800_channels(uint16_t *freqs, size_t max);

typedef struct {
    uint16_t freq;     // MHz
    uint32_t time_ms;  // how long the radio listened
    uint32_t busy_ms;  // how long the channel was sensed busy
    int8_t noise_dbm;  // 0 if the firmware did not report it
} aic8800_survey_t;

typedef struct {
    uint8_t bssid[6];
    char ssid[33];     // empty for a hidden network
    uint16_t freq;     // MHz
    int8_t rssi;       // dBm
} aic8800_ap_t;

// Listens on one channel without transmitting and returns the firmware's air time counters.
// Takes about 150 ms. Not possible while the monitor runs (ESP_ERR_INVALID_STATE).
// aps may be NULL; *ap_count is the array size on input and the number found on output.
esp_err_t aic8800_survey(uint16_t freq, aic8800_survey_t *out, aic8800_ap_t *aps, size_t *ap_count);

typedef enum {
    AIC8800_PHY_LEGACY, // 802.11b/a/g
    AIC8800_PHY_HT,     // Wi-Fi 4
    AIC8800_PHY_VHT,    // Wi-Fi 5
    AIC8800_PHY_HE,     // Wi-Fi 6
} aic8800_phy_t;

typedef struct {
    const uint8_t *data;   // 802.11 frame, valid only during the callback
    uint16_t len;
    uint16_t freq;         // MHz
    int8_t rssi;           // dBm
    uint64_t tsf_us;       // receive time in microseconds, chip clock
    aic8800_phy_t phy;
    uint8_t mcs;
    uint8_t nss;
    uint8_t bw_mhz;
    bool new_ppdu;         // false for the later frames of an aggregate, which share one preamble
    uint16_t rate_100kbps; // PHY rate in units of 100 kbit/s, 0 if unknown
    uint16_t gi_ns;        // guard interval, 0 for legacy frames
    bool ldpc;
    bool stbc;
    uint8_t he_format;     // only for Wi-Fi 6: 0 single user, 1 extended range, 2 multi-user, 3 trigger based
} aic8800_frame_t;

typedef enum {
    AIC8800_FILTER_ALL,        // management, control and data frames
    AIC8800_FILTER_MANAGEMENT,
} aic8800_filter_t;

// Runs in the driver's receive task: be quick and do not call the driver.
typedef void (*aic8800_frame_cb_t)(const aic8800_frame_t *frame, void *arg);

// After a serious error the driver restarts the chip, which takes some seconds and ends the monitor.
// Requests return ESP_ERR_INVALID_STATE in the meantime.
esp_err_t aic8800_monitor_start(uint16_t freq, aic8800_filter_t filter, aic8800_frame_cb_t cb, void *arg);
esp_err_t aic8800_monitor_set_channel(uint16_t freq);
bool aic8800_monitor_running(void);
esp_err_t aic8800_monitor_stop(void);

// Keeps the driver off the SDMMC controller until released. The TF card uses the other slot of the
// same controller. Mounting and unmounting it reconfigure the controller without regard to transfers
// that run on this slot. Reading and writing it is safe, except while the driver restarts the chip.
void aic8800_bus_hold(void);
void aic8800_bus_release(void);

#ifdef __cplusplus
}
#endif
