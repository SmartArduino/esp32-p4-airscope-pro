// SPDX-License-Identifier: Apache-2.0
// ESP-IDF implementation of port/inc/plat_port.h (reference: vendor platform/hal/plat_port.c).
#include <stdarg.h>
#include <stdio.h>

#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "aic8800_idf.h"
#include "aic_log.h"
#include "plat_port.h"
#include "sdio_api.h"
#include "sdio_port.h"
#include "sys_api.h"
#include "userconfig.h"
#include "wifi_port_priv.h"

#define TAG "aic8800"

// The vendor values assume 32 priority levels; ESP-IDF has 25 and runs lwIP at 18.
// The offsets between the tasks are the vendor's.
#define PRIO_TCPIP CONFIG_LWIP_TCPIP_TASK_PRIO
#define PRIO_SDIO  (PRIO_TCPIP + 2)

uint32_t sdio_datrx_priority = PRIO_SDIO - 1;
uint32_t sdio_oobirq_priority = PRIO_SDIO;
uint32_t sdio_pwrclt_priority = PRIO_TCPIP - 3;
uint32_t fhost_cntrl_priority = PRIO_TCPIP + 1;
uint32_t fhost_wpa_priority = PRIO_TCPIP;
uint32_t fhost_tx_priority = PRIO_TCPIP - 1;
uint32_t fhost_rx_priority = PRIO_TCPIP + 1;
uint32_t fhost_tcpack_priority = PRIO_TCPIP;
uint32_t cli_cmd_priority = PRIO_TCPIP - 10;
uint32_t rwnx_timer_priority = PRIO_SDIO - 1;
uint32_t rwnx_wifi_priority = PRIO_SDIO;
uint32_t rwnx_apm_priority = PRIO_TCPIP - 1;
uint32_t tcpip_priority = PRIO_TCPIP;
uint32_t task_end_prio = configMAX_PRIORITIES;

// In 32-bit words; rtos_freertos.c converts to bytes
uint32_t sdio_datrx_stack_size = SDIO_DATRX_STACK_SIZE;
uint32_t sdio_oobirq_stack_size = SDIO_OOOBIRQ_STACK_SIZE;
uint32_t sdio_pwrctl_stack_size = SDIO_PWRCTL_STACK_SIZE;
uint32_t fhost_cntrl_stack_size = FHOST_CNTRL_STACK_SIZE;
uint32_t fhost_wpa_stack_size = FHOST_WPA_STACK_SIZE;
uint32_t fhost_tx_stack_size = FHOST_TX_STACK_SIZE;
uint32_t fhost_rx_stack_size = FHOST_RX_STACK_SIZE;
uint32_t fhost_tcpack_stack_size = FHOST_TCPACK_STACK_SIZE;
uint32_t cli_cmd_stack_size = CLI_CMD_STACK_SIZE;
uint32_t rwnx_timer_stack_size = RWNX_TIMER_STACK_SIZE;
uint32_t rwnx_wifi_stack_size = RWNX_WIFI_STACK_SIZE * 2; // runs the whole firmware download
uint32_t rwnx_apm_stack_size = RWNX_APM_STACK_SIZE;

int aicwifi_vrf_mode = VRF_DCDC_MODE;
int aicwifi_wpa_log_level = 3; // WPA_MSG_INFO

// ---- power and bus reset ----

void aicwf_platform_pwr_wifi_pin_init(void)
{
    const gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << CONFIG_AIC8800_PIN_PWR_EN,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_set_level(CONFIG_AIC8800_PIN_PWR_EN, 0);
    ESP_ERROR_CHECK(gpio_config(&cfg));
}

void aicwf_platform_pwr_wifi_pin_enable(void)
{
    gpio_set_level(CONFIG_AIC8800_PIN_PWR_EN, 1);
    vTaskDelay(pdMS_TO_TICKS(100)); // boot ROM start-up before the first SDIO command
}

void aicwf_platform_pwr_wifi_pin_disable(void)
{
    gpio_set_level(CONFIG_AIC8800_PIN_PWR_EN, 0);
}

void aicwf_bus_predeinit(void)
{
    aic8800_going_down();
    aic_sdio_host_predeinit();
}

void aicwf_chip_reset(void)
{
    aicwf_platform_pwr_wifi_pin_disable();
    vTaskDelay(pdMS_TO_TICKS(20));
    aicwf_platform_pwr_wifi_pin_enable();
}

static volatile bool s_failed;

bool aic8800_failed(void)
{
    return s_failed;
}

int aicwf_bus_reset(void)
{
    s_failed = false; // what went wrong before or during the shutdown does not matter any more
    return aic8800_bus_probe() == ESP_OK ? aicwf_sdio_drv_register() : -1;
}

// ---- not used on this board ----

void aicwf_plat_gpio_trigger(uint8_t id, uint8_t value)
{
    (void)id;
    (void)value;
}

bool aicwf_platform_oob_gpio_reg(void (*cb)(void))
{
    (void)cb;
    return false; // the in-band SDIO interrupt on D1 is used
}

void aicwf_platform_oob_gpio_unreg(void)
{
}

uint32_t aicwf_hal_IsInProduction_Mode(void)
{
    return 0;
}

void aicwf_hal_switchPP(uint8_t lvl)
{
    (void)lvl;
}

// ---- errors ----

void aicwf_driver_unexcepted(unsigned int evt)
{
    switch (evt) {
    case 0x04: // bus errors; the vendor code halts here, a restart at a lower clock can recover
    case 0x01:
    case 0x02:
    case 0x40:
    case 0x80:
    case 0x100:
        if (aicwf_wifi_dev.wifi_drive_op) {
            s_failed = true; // the driver task is busy with a start and takes no request; aic8800_idf.c tries again
            break;
        }
        ESP_LOGE(TAG, "driver error 0x%x, restarting the chip", evt);
        if (evt == 0x04) {
            aic8800_bus_slow_down();
        }
        wifi_driver_action(AIC_DRIVER_REBOOT_RESET);
        break;
    case 0x20:
        ESP_LOGE(TAG, "driver error 0x%x", evt);
        abort();
    default:
        break;
    }
}

// ---- log ----

static struct debug_env_tag s_dbg = {
    .filter_module = DBG_MOD_DEFAULT,
#if CONFIG_AIC8800_LOG_INFO
    .filter_severity = DBG_SEV_IDX_INF,
#else
    .filter_severity = DBG_SEV_IDX_WRN,
#endif
};

void aic8800_log_level(int severity)
{
    s_dbg.filter_severity = severity;
}

int platform_test_module_severity(unsigned int mod_idx, unsigned int sev_idx)
{
    return mod_idx < DBG_MOD_IDX_MAX && (s_dbg.filter_module & BIT(mod_idx)) && s_dbg.filter_severity >= sev_idx;
}

int aicwf_log_printf(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    int n = vprintf(fmt, ap);
    va_end(ap);
    return n;
}

uint32_t aicwf_dbg_sprintf(char *buffer, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    int n = vsprintf(buffer, fmt, ap);
    va_end(ap);
    return n;
}

uint32_t aicwf_dbg_snprintf(char *buffer, uint32_t size, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    int n = vsnprintf(buffer, size, fmt, ap);
    va_end(ap);
    return n;
}

void aicwf_dump_buffer(char *tag, uint8_t *data, uint32_t len)
{
    ESP_LOG_BUFFER_HEX_LEVEL(tag, data, len, ESP_LOG_DEBUG);
}

void aicwf_ATRESP(int handle, int type, int level, char *buf)
{
    (void)handle;
    (void)type;
    (void)level;
    if (buf) {
        DBG_APP_INF("%s\n", buf);
    }
}
