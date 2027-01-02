/* Two ways of measuring share one radio, so they alternate:
 *  - Sweep: 120 ms per channel. The chip counts how long the channel was busy, no matter with what.
 *  - Listen: monitor mode on one 20 MHz channel. Every decoded frame is charged to its sender.
 * Listening decodes less than the sweep counts: wider transmissions, weak signals and
 * interference that is not Wi-Fi occupy the channel but cannot be decoded. */
#include "analyzer.h"

#include <stdlib.h>
#include <string.h>

#include "aic8800.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define MAX_NETWORKS     160
#define MAX_DEVICES      64
#define AIR_SECONDS      5
#define NETWORK_TIMEOUT  (60 * 1000000LL)
#define DEVICE_TIMEOUT_S 30
#define RESURVEY_SECONDS 15 /* how often listening pauses to measure the busy time again */
#define TASK_CORE        1  /* the Wi-Fi driver runs on core 0 */

static const char *TAG = "analyzer";

typedef struct {
    uint8_t bssid[6];
    char ssid[33];
    uint16_t freq;
    int64_t seen_us;
} network_t;

typedef struct {
    bool used;
    bool is_ap;
    bool anonymous;
    bool has_bssid;
    uint8_t mac[6];
    uint8_t bssid[6];
    int8_t rssi;
    uint8_t wifi_gen;
    uint8_t idle_s;
    uint32_t air_us[AIR_SECONDS]; /* index s_slot is being filled */
} device_t;

static SemaphoreHandle_t s_lock; /* protects everything below */
static EXT_RAM_BSS_ATTR analyzer_state_t s_state;
static EXT_RAM_BSS_ATTR network_t s_networks[MAX_NETWORKS];
static size_t s_network_count;
static device_t s_devices[MAX_DEVICES];
static int s_slot;
static uint32_t s_slot_us[AIR_SECONDS]; /* listening time in each slot */
static uint32_t s_air_us;
static uint32_t s_frames;

static TaskHandle_t s_task;
static volatile uint16_t s_wanted_freq;
static volatile bool s_paused;
static SemaphoreHandle_t s_parked; /* given while the task is paused */
static void (*s_on_change)(void);

static uint8_t channel_number(uint16_t freq)
{
    return freq == 2484 ? 14 : freq < 5000 ? (freq - 2407) / 5 : (freq - 5000) / 5;
}

/* ---- Networks ---- */

static network_t *network_find(const uint8_t *bssid)
{
    for (size_t i = 0; i < s_network_count; i++) {
        if (memcmp(s_networks[i].bssid, bssid, 6) == 0) {
            return &s_networks[i];
        }
    }
    return NULL;
}

static void network_update(const uint8_t *bssid, const char *ssid, uint16_t freq)
{
    network_t *n = network_find(bssid);
    if (!n) {
        if (s_network_count < MAX_NETWORKS) {
            n = &s_networks[s_network_count++];
        } else {
            n = s_networks;
            for (size_t i = 1; i < MAX_NETWORKS; i++) {
                if (s_networks[i].seen_us < n->seen_us) {
                    n = &s_networks[i];
                }
            }
        }
        memset(n, 0, sizeof(*n));
        memcpy(n->bssid, bssid, 6);
    }
    if (ssid[0]) {
        strlcpy(n->ssid, ssid, sizeof(n->ssid));
    }
    n->freq = freq;
    n->seen_us = esp_timer_get_time();
}

static uint8_t networks_on(uint16_t freq)
{
    int64_t now = esp_timer_get_time();
    int count = 0;
    for (size_t i = 0; i < s_network_count; i++) {
        count += s_networks[i].freq == freq && now - s_networks[i].seen_us < NETWORK_TIMEOUT;
    }
    return count > 255 ? 255 : count;
}

/* ---- Sweep ---- */

static void measure(size_t index)
{
    static EXT_RAM_BSS_ATTR aic8800_ap_t aps[48];
    size_t ap_count = sizeof(aps) / sizeof(aps[0]);
    aic8800_survey_t survey;
    channel_info_t *ch = &s_state.channels[index];

    esp_err_t err = aic8800_survey(ch->freq, &survey, aps, &ap_count);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (size_t i = 0; i < ap_count; i++) {
        network_update(aps[i].bssid, aps[i].ssid, aps[i].freq);
    }
    if (err == ESP_OK && survey.time_ms > 0) {
        int busy = (survey.busy_ms * 100 + survey.time_ms / 2) / survey.time_ms;
        int peak = ch->peak * 9 / 10;
        ch->busy = ch->measured ? (ch->busy * 3 + busy * 2 + 2) / 5 : busy;
        ch->peak = busy > peak ? busy : peak;
        ch->peak = ch->busy > ch->peak ? ch->busy : ch->peak;
        ch->noise_dbm = survey.noise_dbm;
        ch->measured = true;
    }
    ch->networks = networks_on(ch->freq);
    xSemaphoreGive(s_lock);

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "channel %u: %s", ch->number, esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

/* ---- Listen ---- */

static uint32_t frame_air_us(const aic8800_frame_t *f)
{
    /* Preamble length depends on the format. Frames of one aggregate share it. */
    uint32_t preamble = f->phy == AIC8800_PHY_HE ? 44 : f->phy == AIC8800_PHY_VHT ? 40 : f->phy == AIC8800_PHY_HT ? 36 : 20;
    if (f->phy == AIC8800_PHY_LEGACY &&
        (f->rate_100kbps == 10 || f->rate_100kbps == 20 || f->rate_100kbps == 55 || f->rate_100kbps == 110)) {
        preamble = 192;
    }
    uint32_t payload = f->rate_100kbps ? f->len * 80U / f->rate_100kbps : 0;
    return payload + (f->new_ppdu ? preamble : 0);
}

/* Reads the network name and the Wi-Fi generation from a beacon or probe response */
static void parse_beacon(const uint8_t *d, size_t len, char ssid[33], uint8_t *gen)
{
    for (size_t i = 36; i + 2 <= len && i + 2 + d[i + 1] <= len; i += 2 + d[i + 1]) {
        const uint8_t *body = &d[i + 2];
        uint8_t size = d[i + 1];
        if (d[i] == 0 && size > 0 && size <= 32 && body[0]) {
            memcpy(ssid, body, size);
            ssid[size] = '\0';
        } else if (d[i] == 45 && *gen < 4) {
            *gen = 4;
        } else if (d[i] == 191 && *gen < 5) {
            *gen = 5;
        } else if (d[i] == 255 && size > 0 && body[0] == 35) {
            *gen = 6;
        }
    }
}

static device_t *device_get(const uint8_t *mac, bool anonymous)
{
    device_t *slot = NULL;
    for (int i = 0; i < MAX_DEVICES; i++) {
        device_t *d = &s_devices[i];
        if (d->used && d->anonymous == anonymous && (anonymous || memcmp(d->mac, mac, 6) == 0)) {
            return d;
        }
        if (!slot || (slot->used && (!d->used || d->idle_s > slot->idle_s))) {
            slot = d;
        }
    }
    memset(slot, 0, sizeof(*slot));
    slot->used = true;
    slot->anonymous = anonymous;
    if (!anonymous) {
        memcpy(slot->mac, mac, 6);
    }
    return slot;
}

/* Runs in the driver's receive task */
static void on_frame(const aic8800_frame_t *f, void *arg)
{
    const uint8_t *d = f->data;
    if (f->len < 10) {
        return;
    }
    uint8_t type = (d[0] >> 2) & 3;
    uint8_t subtype = d[0] >> 4;
    uint8_t ds = d[1] & 3; /* 1: to the access point, 2: from it */

    /* CTS and ACK carry no sender address, nor does a frame that was cut short */
    bool anonymous = f->len < 16 || (type == 1 && subtype >= 12 && subtype <= 13);
    bool beacon = type == 0 && (subtype == 8 || subtype == 5) && f->len > 36;
    const uint8_t *bssid = NULL;
    bool is_ap = beacon;
    if ((type == 0 || type == 2) && f->len >= 24) {
        bssid = ds == 1 ? &d[4] : ds == 2 ? &d[10] : ds == 0 ? &d[16] : NULL;
        is_ap |= ds == 2 && type == 2;
    }
    uint8_t mac[6] = { 0 };
    if (!anonymous) {
        memcpy(mac, &d[10], 6);
        mac[0] &= 0xFE; /* set in some RTS frames to signal the bandwidth */
    }

    uint8_t gen = f->phy == AIC8800_PHY_HE ? 6 : f->phy == AIC8800_PHY_VHT ? 5 : f->phy == AIC8800_PHY_HT ? 4 : 0;
    char ssid[33] = "";
    if (beacon) {
        parse_beacon(d, f->len, ssid, &gen);
    }
    uint32_t air = frame_air_us(f);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (beacon) {
        network_update(bssid, ssid, f->freq);
    }
    device_t *dev = device_get(mac, anonymous);
    dev->air_us[s_slot] += air;
    dev->rssi = dev->rssi ? (dev->rssi * 3 + f->rssi) / 4 : f->rssi;
    dev->idle_s = 0;
    dev->is_ap |= is_ap;
    if (gen > dev->wifi_gen) {
        dev->wifi_gen = gen;
    }
    if (bssid && !(bssid[0] & 1)) { /* probe requests go to the broadcast BSSID */
        memcpy(dev->bssid, bssid, 6);
        dev->has_bssid = true;
    }
    s_air_us += air;
    s_frames++;
    xSemaphoreGive(s_lock);
}

static int by_air(const void *a, const void *b)
{
    return (int)((const device_info_t *)b)->air - (int)((const device_info_t *)a)->air;
}

/* Turns the last second into the published result and starts the next one. Call with the lock held. */
static void finish_slot(uint32_t elapsed_us)
{
    static EXT_RAM_BSS_ATTR device_info_t list[MAX_DEVICES];

    s_slot_us[s_slot] = elapsed_us;
    uint64_t window = 0;
    for (int i = 0; i < AIR_SECONDS; i++) {
        window += s_slot_us[i];
    }

    size_t n = 0;
    for (int i = 0; i < MAX_DEVICES; i++) {
        device_t *d = &s_devices[i];
        if (!d->used) {
            continue;
        }
        uint64_t air = 0;
        for (int s = 0; s < AIR_SECONDS; s++) {
            air += d->air_us[s];
        }
        device_info_t *out = &list[n++];
        memset(out, 0, sizeof(*out));
        memcpy(out->mac, d->mac, 6);
        out->is_ap = d->is_ap;
        out->anonymous = d->anonymous;
        out->rssi = d->rssi;
        out->wifi_gen = d->wifi_gen;
        out->air = window ? air * 1000 / window : 0;
        const network_t *net = d->has_bssid ? network_find(d->bssid) : NULL;
        if (net) {
            strlcpy(out->ssid, net->ssid, sizeof(out->ssid));
        }
        if (++d->idle_s > DEVICE_TIMEOUT_S) {
            d->used = false;
        }
    }
    qsort(list, n, sizeof(list[0]), by_air);
    s_state.device_total = n;
    s_state.device_count = n < MAX_SHOWN ? n : MAX_SHOWN;
    memcpy(s_state.devices, list, s_state.device_count * sizeof(list[0]));

    uint64_t decoded = elapsed_us ? (uint64_t)s_air_us * 1000 / elapsed_us : 0;
    s_state.decoded = decoded > 1000 ? 1000 : decoded;
    s_state.frames = s_frames;
    s_state.seconds++;
    memmove(s_state.history, s_state.history + 1, HISTORY_SECONDS - 1);
    s_state.history[HISTORY_SECONDS - 1] = (s_state.decoded + 5) / 10;

    s_slot = (s_slot + 1) % AIR_SECONDS;
    for (int i = 0; i < MAX_DEVICES; i++) {
        s_devices[i].air_us[s_slot] = 0;
    }
    s_slot_us[s_slot] = 0;
    s_air_us = 0;
    s_frames = 0;
}

static void listen_reset(uint16_t freq)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memset(s_devices, 0, sizeof(s_devices));
    memset(s_slot_us, 0, sizeof(s_slot_us));
    memset(s_state.history, 0, sizeof(s_state.history));
    s_air_us = 0;
    s_frames = 0;
    s_state.decoded = 0;
    s_state.frames = 0;
    s_state.seconds = 0;
    s_state.device_count = 0;
    s_state.device_total = 0;
    s_state.listen_freq = freq;
    s_state.status = ANALYZER_LISTENING;
    xSemaphoreGive(s_lock);
    s_on_change();
}

/* Measures the busy time, then listens until another channel is wanted or the measurement gets old */
static void listen(size_t index, uint16_t freq)
{
    measure(index);
    s_on_change();
    if (s_wanted_freq != freq || s_paused) {
        return;
    }
    esp_err_t err = aic8800_monitor_start(freq, AIC8800_FILTER_ALL, on_frame, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "monitor: %s", esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(500));
        return;
    }
    int64_t start = esp_timer_get_time();
    for (int i = 0; i < RESURVEY_SECONDS && s_wanted_freq == freq && !s_paused; i++) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
        int64_t now = esp_timer_get_time();
        if (s_wanted_freq != freq || s_paused || !aic8800_monitor_running()) {
            break;
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        finish_slot(now - start);
        xSemaphoreGive(s_lock);
        start = now;
        s_on_change();
    }
    err = aic8800_monitor_stop();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "monitor stop: %s", esp_err_to_name(err));
    }
}

/* ---- Task ---- */

static void analyzer_task(void *arg)
{
    esp_err_t err = aic8800_init();
    uint16_t freqs[MAX_CHANNELS];
    size_t count = err == ESP_OK ? aic8800_channels(freqs, MAX_CHANNELS) : 0;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (size_t i = 0; i < count; i++) {
        s_state.channels[i].freq = freqs[i];
        s_state.channels[i].number = channel_number(freqs[i]);
    }
    s_state.channel_count = count;
    s_state.status = count ? ANALYZER_SWEEPING : ANALYZER_FAILED;
    xSemaphoreGive(s_lock);
    s_on_change();
    if (!count) {
        ESP_LOGE(TAG, "no radio: %s", esp_err_to_name(err));
        vTaskDelete(NULL);
    }
    ESP_LOGI(TAG, "%u channels", (unsigned)count);

    size_t next = 0;
    uint16_t current = 0;
    while (true) {
        while (s_paused) {
            xSemaphoreGive(s_parked);
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        }
        uint16_t wanted = s_wanted_freq;
        size_t index = 0;
        while (wanted && index < count && freqs[index] != wanted) {
            index++;
        }
        if (wanted && index < count) {
            if (wanted != current) {
                listen_reset(wanted);
            }
            current = wanted;
            listen(index, wanted);
            continue;
        }
        if (current) {
            current = 0;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_state.status = ANALYZER_SWEEPING;
            xSemaphoreGive(s_lock);
        }
        measure(next);
        next = (next + 1) % count;
        if (next == 0) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_state.sweeps++;
            xSemaphoreGive(s_lock);
        }
        s_on_change();
    }
}

void analyzer_start(void (*on_change)(void))
{
    s_on_change = on_change;
    s_lock = xSemaphoreCreateMutex();
    s_parked = xSemaphoreCreateBinary();
    assert(s_lock && s_parked);
    BaseType_t ok = xTaskCreatePinnedToCore(analyzer_task, "analyzer", 8192, NULL, 3, &s_task, TASK_CORE);
    assert(ok == pdPASS);
}

void analyzer_listen(uint16_t freq)
{
    s_wanted_freq = freq;
    xTaskNotifyGive(s_task);
}

void analyzer_pause(void)
{
    xSemaphoreTake(s_parked, 0); /* may be left over from the last pause */
    s_paused = true;
    xTaskNotifyGive(s_task);
    xSemaphoreTake(s_parked, portMAX_DELAY);
}

void analyzer_resume(void)
{
    s_paused = false;
    xTaskNotifyGive(s_task);
}

void analyzer_snapshot(analyzer_state_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_state;
    xSemaphoreGive(s_lock);
}
