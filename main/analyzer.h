/* Measures how busy each Wi-Fi channel is and who uses it. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MAX_CHANNELS    42
#define MAX_SHOWN       12
#define HISTORY_SECONDS 60

typedef enum {
    ANALYZER_STARTING,
    ANALYZER_SWEEPING,  /* measuring all channels one after the other */
    ANALYZER_LISTENING, /* staying on one channel and decoding its traffic */
    ANALYZER_FAILED,
} analyzer_status_t;

typedef struct {
    uint16_t freq;      /* MHz */
    uint8_t number;
    bool measured;
    uint8_t busy;       /* share of time the channel is occupied in %, averaged */
    uint8_t peak;       /* highest recent value in % */
    int8_t noise_dbm;   /* 0 if unknown */
    uint8_t networks;   /* access points seen on this channel */
} channel_info_t;

typedef struct {
    uint8_t mac[6];
    char ssid[33];      /* network the device belongs to, empty if unknown */
    bool is_ap;
    bool anonymous;     /* sum of ACK and CTS frames, which do not name their sender */
    uint16_t air;       /* share of time in 1/1000, last 5 s */
    int8_t rssi;
    uint8_t wifi_gen;   /* 4, 5 or 6; 0 for older or not yet known */
} device_info_t;

typedef struct {
    analyzer_status_t status;
    channel_info_t channels[MAX_CHANNELS];
    size_t channel_count;
    uint32_t sweeps;

    /* Only while listening */
    uint16_t listen_freq;
    uint32_t seconds;                 /* listened so far, 0 until the first result */
    uint16_t decoded;                 /* share of time of all decoded frames in 1/1000, last second */
    uint32_t frames;                  /* decoded in the last second */
    uint8_t history[HISTORY_SECONDS]; /* decoded share in %, newest last */
    device_info_t devices[MAX_SHOWN]; /* most air time first */
    size_t device_count;
    size_t device_total;
} analyzer_state_t;

/* on_change is called from the analyzer task after every new result. */
void analyzer_start(void (*on_change)(void));

/* Stays on one channel and lists its devices. 0 returns to measuring all channels. */
void analyzer_listen(uint16_t freq);

/* Leaves the radio to somebody else. Returns once it is free. */
void analyzer_pause(void);
void analyzer_resume(void);

void analyzer_snapshot(analyzer_state_t *out);
