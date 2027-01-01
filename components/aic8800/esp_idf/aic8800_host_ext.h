// SPDX-License-Identifier: Apache-2.0
// Access to host driver internals that the vendor API does not expose.
// Implemented in aic8800_host_ext.c, which is built with the host library's headers.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t time_ms;
    uint32_t busy_ms;
    int8_t noise_dbm;
} aic_ext_survey_t;

typedef struct {
    uint64_t tsf;
    uint8_t format;   // 0/1 legacy, 2/3 HT, 4 VHT, 5..9 HE
    uint8_t bw;       // 0: 20, 1: 40, 2: 80 MHz
    uint8_t leg_rate; // L-SIG / SIGNAL rate code
    uint8_t mcs;
    uint8_t nss;      // number of streams
    bool new_ppdu;    // first (or only) frame of a transmission
    uint8_t gi;       // HT/VHT: 1 = short; HE: 0 = 0.8, 1 = 1.6, 2 = 3.2 us
    bool ldpc;
    bool stbc;
} aic_ext_rxinfo_t;

size_t aic_ext_channels(uint16_t *freqs, size_t max);
int aic_ext_passive_scan(uint16_t freq);
int aic_ext_survey_get(uint16_t freq, aic_ext_survey_t *out);
void aic_ext_survey_clear(uint16_t freq);
size_t aic_ext_scan_count(void);
int aic_ext_scan_result(size_t idx, uint8_t bssid[6], char ssid[33], uint16_t *freq, int8_t *rssi);
void aic_ext_rxinfo(const uint8_t *payload, aic_ext_rxinfo_t *out);
