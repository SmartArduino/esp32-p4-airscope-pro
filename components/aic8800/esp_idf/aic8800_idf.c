// SPDX-License-Identifier: Apache-2.0
// Public API (include/aic8800.h) on top of the vendor driver.
#include "aic8800.h"

#include <string.h>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "aic8800_host_ext.h"
#include "aic8800_idf.h"
#include "netif_port.h"
#include "plat_port.h"
#include "sdio_api.h"
#include "sdio_port.h"
#include "sys_api.h"
#include "wifi_api.h"
#include "wifi_port_priv.h"

#define TAG "aic8800"
#define INIT_TIMEOUT_MS 20000

static SemaphoreHandle_t s_lock; // one driver request at a time
static bool s_ready;
static bool s_monitor;
static aic8800_frame_cb_t s_frame_cb;
static void *s_frame_arg;

// Vendor functions without a public declaration
void aic_platform_init(void);
void wifi_driver_init(void);
int aic_wifi_init_mac(void);

esp_err_t aic8800_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
        ESP_RETURN_ON_FALSE(s_lock, ESP_ERR_NO_MEM, TAG, "no memory");
    }

    aic_platform_init();
    aicwf_net_if_plat_init();
    aicwf_chip_reset();
    ESP_RETURN_ON_ERROR(aic8800_bus_probe(), TAG, "chip not usable");
    ESP_RETURN_ON_FALSE(aicwf_sdio_drv_register() == 0, ESP_FAIL, TAG, "SDIO register");

    aic_pwrctl_enable_set(0); // keep the bus awake; the sleep handshake only saves power in station mode
    wifi_driver_init();

    TickType_t start = xTaskGetTickCount();
    while (!GetWiFiInitStat()) {
        if (xTaskGetTickCount() - start > pdMS_TO_TICKS(INIT_TIMEOUT_MS)) {
            ESP_LOGE(TAG, "driver did not start within %d s", INIT_TIMEOUT_MS / 1000);
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    aic_wifi_init_mac();
    s_ready = true;
    ESP_LOGI(TAG, "ready after %lu ms, %u KB internal RAM left", (unsigned long)pdTICKS_TO_MS(xTaskGetTickCount() - start),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024));
    return ESP_OK;
}

size_t aic8800_channels(uint16_t *freqs, size_t max)
{
    return aic_ext_channels(freqs, max);
}

// ---- survey ----

esp_err_t aic8800_survey(uint16_t freq, aic8800_survey_t *out, aic8800_ap_t *aps, size_t *ap_count)
{
    ESP_RETURN_ON_FALSE(out && (!aps || ap_count), ESP_ERR_INVALID_ARG, TAG, "bad argument");
    ESP_RETURN_ON_FALSE(s_ready, ESP_ERR_INVALID_STATE, TAG, "not initialized");

    esp_err_t err = ESP_OK;
    aic_ext_survey_t s;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_monitor) {
        err = ESP_ERR_INVALID_STATE;
    } else {
        aic_ext_survey_clear(freq);
        if (aic_ext_passive_scan(freq)) {
            err = ESP_FAIL;
        } else if (aic_ext_survey_get(freq, &s)) {
            err = ESP_ERR_NOT_FOUND; // the firmware sent no survey for this channel
        }
    }

    if (aps) {
        size_t n = 0;
        for (size_t i = 0; err == ESP_OK && i < aic_ext_scan_count() && n < *ap_count; i++) {
            aic8800_ap_t *ap = &aps[n];
            if (aic_ext_scan_result(i, ap->bssid, ap->ssid, &ap->freq, &ap->rssi) == 0) {
                n++;
            }
        }
        *ap_count = n;
    }
    xSemaphoreGive(s_lock);

    if (err == ESP_OK) {
        out->freq = freq;
        out->time_ms = s.time_ms;
        out->busy_ms = s.busy_ms > s.time_ms ? s.time_ms : s.busy_ms;
        out->noise_dbm = s.noise_dbm;
    }
    return err;
}

// ---- monitor ----

// L-SIG rate codes as the MAC reports them: 0-3 DSSS/CCK, 8-15 OFDM
static const uint16_t s_legacy_rate[16] = { 10, 20, 55, 110, 0, 0, 0, 0, 480, 240, 120, 60, 540, 360, 180, 90 };
// Data bits per subcarrier and stream, times 12
static const uint8_t s_mcs_bits[12] = { 6, 12, 18, 24, 36, 48, 54, 60, 72, 80, 90, 100 };

static uint16_t phy_rate(const aic_ext_rxinfo_t *r)
{
    static const uint16_t carriers[2][3] = { { 52, 108, 234 }, { 234, 468, 980 } };
    static const uint8_t he_symbol[4] = { 136, 144, 160, 160 }; // tenths of a microsecond

    if (r->format < 2) {
        return s_legacy_rate[r->leg_rate & 0x0F];
    }
    if (r->mcs >= sizeof(s_mcs_bits) || r->bw > 2) {
        return 0;
    }
    bool he = r->format >= 5;
    uint32_t symbol = he ? he_symbol[r->gi & 3] : (r->gi ? 36 : 40);
    return (uint32_t)carriers[he][r->bw] * r->nss * s_mcs_bits[r->mcs] * 100 / 12 / symbol;
}

static uint16_t guard_interval_ns(const aic_ext_rxinfo_t *r)
{
    static const uint16_t he[4] = { 800, 1600, 3200, 3200 };

    return r->format < 2 ? 0 : r->format >= 5 ? he[r->gi & 3] : r->gi ? 400 : 800;
}

static void monitor_rx(struct aic_monitor_frame *frame, void *arg)
{
    static const uint8_t he_format[4] = { 0, 2, 1, 3 }; // chip: single user, multi-user, extended range, trigger based
    (void)arg;
    aic8800_frame_cb_t cb = s_frame_cb;
    aic_ext_rxinfo_t rx;

    if (!cb || !frame->payload) {
        return;
    }
    aic_ext_rxinfo(frame->payload, &rx);

    const aic8800_frame_t f = {
        .data = frame->payload,
        .len = frame->length,
        .freq = frame->freq,
        .rssi = frame->rssi,
        .tsf_us = rx.tsf,
        .phy = rx.format >= 5 ? AIC8800_PHY_HE : rx.format == 4 ? AIC8800_PHY_VHT : rx.format >= 2 ? AIC8800_PHY_HT
                                                                                                  : AIC8800_PHY_LEGACY,
        .mcs = rx.mcs,
        .nss = rx.nss,
        .bw_mhz = 20 << (rx.bw > 2 ? 2 : rx.bw),
        .new_ppdu = rx.new_ppdu,
        .rate_100kbps = phy_rate(&rx),
        .gi_ns = guard_interval_ns(&rx),
        .ldpc = rx.ldpc,
        .stbc = rx.stbc,
        .he_format = rx.format >= 5 && rx.format <= 8 ? he_format[rx.format - 5] : 0,
    };
    cb(&f, s_frame_arg);
}

// Bits are described at aic_wifi_monitor_set_filter(). The vendor's default leaves out RTS, CTS, ACK,
// CF-End, the other control frames and block ACKs for somebody else.
#define FILTER_VENDOR_DEFAULT 0x3507A3DC
#define FILTER_CONTROL        0x00F81000
#define FILTER_MANAGEMENT     0x0000A3DC

esp_err_t aic8800_monitor_start(uint16_t freq, aic8800_filter_t filter, aic8800_frame_cb_t cb, void *arg)
{
    ESP_RETURN_ON_FALSE(cb, ESP_ERR_INVALID_ARG, TAG, "no callback");
    ESP_RETURN_ON_FALSE(s_ready, ESP_ERR_INVALID_STATE, TAG, "not initialized");

    esp_err_t err = ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_monitor) {
        s_frame_arg = arg;
        s_frame_cb = cb;
        // Not started yet, so this only stores the value
        aic_wifi_monitor_set_filter(filter == AIC8800_FILTER_MANAGEMENT ? FILTER_MANAGEMENT
                                                                        : FILTER_VENDOR_DEFAULT | FILTER_CONTROL);
        s_monitor = aic_wifi_monitor_start(freq, monitor_rx, NULL) == 0;
        err = s_monitor ? ESP_OK : ESP_FAIL;
    }
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t aic8800_monitor_set_channel(uint16_t freq)
{
    ESP_RETURN_ON_FALSE(s_ready, ESP_ERR_INVALID_STATE, TAG, "not initialized");
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = !s_monitor ? ESP_ERR_INVALID_STATE : aic_wifi_monitor_set_chan(freq) ? ESP_FAIL : ESP_OK;
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t aic8800_monitor_stop(void)
{
    ESP_RETURN_ON_FALSE(s_ready, ESP_ERR_INVALID_STATE, TAG, "not initialized");
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    if (s_monitor) {
        err = aic_wifi_monitor_stop() ? ESP_FAIL : ESP_OK;
        s_frame_cb = NULL;
        s_monitor = false;
    }
    xSemaphoreGive(s_lock);
    return err;
}
