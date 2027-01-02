// SPDX-License-Identifier: Apache-2.0
// ESP-IDF implementation of port/inc/sdio_port.h for ESP32-P4 SDMMC slot 1.
// Register sequences follow the vendor reference platform/hal/sdio_port.c (D80N / SDIO v3 path).
#include <errno.h>
#include <string.h>

#include "driver/sdmmc_default_configs.h"
#include "driver/sdmmc_host.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_private/periph_ctrl.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "sdmmc_cmd.h"
#include "soc/hp_sys_clkrst_struct.h"

#include "aic8800.h"
#include "aic8800_idf.h"
#include "aic_log.h"
#include "plat_port.h"
#include "rtos_port.h"
#include "sdio_api.h"
#include "sdio_def.h"
#include "sdio_port.h"
#include "sys_api.h"

#define TAG "aic8800_sdio"

#define SLOT            SDMMC_HOST_SLOT_1
#define OTHER_SLOT      SDMMC_HOST_SLOT_0
#define FN1             1
#define BLOCK           SDIOWIFI_FUNC_BLOCKSIZE
#define DMA_ALIGN       CONFIG_CACHE_L2_CACHE_LINE_SIZE
#define BOUNCE_SIZE     4096
#define BYTE_MODE_MAX   512

#define CCCR_IO_ENABLE  0x02
#define CCCR_IO_READY   0x03
#define CCCR_INT_ENABLE 0x04
#define CCCR_CIS_PTR    0x09
#define FBR1_CIS_PTR    0x109
#define CIS_END         0xFF
#define CIS_MANFID      0x20
#define CCCR_BUS_SPEED  0x13
#define CCCR_SPEED_SHS  BIT(0)
#define CCCR_SPEED_EHS  BIT(1)

#define SAFE_KHZ        20000
#define FAST_PHASE      SDMMC_DELAY_PHASE_1
#define TEST_LEN        16

// Driver contract globals
uint16_t g_runtime_chipid = AICWF_CHIPID_UNMATCHED;
uint16_t g_runtime_vid;
uint16_t g_runtime_pid;
uint32_t SDIO_DEVICEID = 0xc18d;
uint8_t sdio_unexcept_test;
struct aic_sdio_dev sdio_dev;
uint8_t config_rxtask_insdio = CONFIG_RXTASK_INSDIO_DEFAULT;
uint8_t config_irq_sus = CONFIG_IRQ_SUS_DEFAULT;
unsigned char aicwifi_sdio_rxdata_mode = CONFIG_RX_POLLING_DEFAULT;
unsigned char aicwifi_sdio_rx_recheck; // the level check in sdmmc_io_wait_int() already covers lost edges

static sdmmc_card_t s_card;
static bool s_card_ready;
static int s_max_khz = CONFIG_AIC8800_SDIO_FREQ_KHZ;
static sdmmc_delay_phase_t s_phase = SDMMC_DELAY_PHASE_0;
static uint32_t s_cis_addr;
static uint8_t *s_bounce;
static uint8_t *s_rx_pool;
static uint8_t *s_tx_aggr;

static void (*s_irq_cb)(void);
static volatile bool s_irq_on;
static SemaphoreHandle_t s_irq_lock;   // held while the callback runs, so disabling waits for it
static SemaphoreHandle_t s_irq_served; // given after every RX FIFO read
static TaskHandle_t s_irq_task;

uint16_t aicwf_get_runtime_chipid(void)
{
    return g_runtime_chipid;
}

// ---- transfers ----

static void bus_lock(void)
{
    if (sdio_dev.bus_txrx) {
        aicwf_rtos_mutex_lock(sdio_dev.bus_txrx, -1);
    }
}

static void bus_unlock(void)
{
    if (sdio_dev.bus_txrx) {
        aicwf_rtos_mutex_unlock(sdio_dev.bus_txrx);
    }
}

void aic8800_bus_hold(void)
{
    bus_lock();
}

void aic8800_bus_release(void)
{
    sdmmc_host_set_input_delay(OTHER_SLOT, s_phase); // unmounting the card has cleared it, see set_phase()
    bus_unlock();
}

static void count_result(esp_err_t err)
{
    if (err == ESP_OK) {
        sdio_dev.wr_fail = 0;
    } else if (err == ESP_ERR_INVALID_CRC && s_card.max_freq_khz > SAFE_KHZ) {
        // The position in the chip's FIFO is lost, and the chip may stop answering. Do not wait for more.
        aicwf_driver_unexcepted(0x04);
    } else if (++sdio_dev.wr_fail == 16) { // once; the restart clears the counter
        aicwf_driver_unexcepted(0x04);
    }
}

// FIFO registers sit at one address, so the address must not increment. Whole blocks go in one CMD53
// and the remainder in a second one, which is how the Linux SDIO core splits the same request.
static esp_err_t cmd53(bool write, uint32_t addr, uint8_t *buf, size_t len)
{
    size_t blocks = len / BLOCK * BLOCK;
    esp_err_t err = ESP_OK;

    addr |= SDMMC_IO_FIXED_ADDR;
    if (blocks) {
        err = write ? sdmmc_io_write_blocks(&s_card, FN1, addr, buf, blocks)
                    : sdmmc_io_read_blocks(&s_card, FN1, addr, buf, blocks);
    }
    if (err == ESP_OK && len > blocks) {
        err = write ? sdmmc_io_write_bytes(&s_card, FN1, addr, buf + blocks, len - blocks)
                    : sdmmc_io_read_bytes(&s_card, FN1, addr, buf + blocks, len - blocks);
    }
    return err;
}

static int fifo_transfer(bool write, uint32_t func_num, uint32_t addr, void *buf, int count)
{
    if (!wifi_chip_status_get() || func_num != FN1 || !buf || count <= 0) {
        return -1;
    }

    esp_err_t err;
    size_t len = (size_t)count;
    // Only whole blocks reach the DMA directly. Shorter transfers go through the card's own aligned
    // buffer, so they need no alignment. Flash is not reachable for the DMA.
    bool direct = len < BLOCK || ((uintptr_t)buf % DMA_ALIGN == 0 && (esp_ptr_dma_capable(buf) || esp_ptr_external_ram(buf)));

    bus_lock();
    if (direct) {
        err = cmd53(write, addr, buf, len);
    } else {
        uint8_t *tmp = len <= BOUNCE_SIZE ? s_bounce
                                          : heap_caps_aligned_alloc(DMA_ALIGN, (len + DMA_ALIGN - 1) / DMA_ALIGN * DMA_ALIGN,
                                                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!tmp) {
            err = ESP_ERR_NO_MEM;
        } else {
            if (write) {
                memcpy(tmp, buf, len);
            }
            err = cmd53(write, addr, tmp, len);
            if (!write && err == ESP_OK) {
                memcpy(buf, tmp, len);
            }
            if (tmp != s_bounce) {
                heap_caps_free(tmp);
            }
        }
    }
    bus_unlock();

    if (!write && s_irq_served) {
        xSemaphoreGive(s_irq_served);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "CMD53 %s %d bytes: %s", write ? "write" : "read", count, esp_err_to_name(err));
    }
    count_result(err);
    return err == ESP_OK ? 0 : -1;
}

int aicwf_sdio_readsb(uint32_t func_num, void *dst, unsigned int addr, int count)
{
    return fifo_transfer(false, func_num, addr, dst, count);
}

int aicwf_sdio_writesb(uint32_t func_num, unsigned int addr, void *src, int count)
{
    return fifo_transfer(true, func_num, addr, src, count);
}

int aicwf_sdio_writesb_msg(uint32_t func_num, unsigned int addr, void *src, int count)
{
    return fifo_transfer(true, func_num, addr, src, count);
}

static bool reg_read(uint32_t fn, uint32_t addr, uint8_t *data)
{
    if (!wifi_chip_status_get()) {
        return false;
    }
    bus_lock();
    esp_err_t err = sdmmc_io_read_byte(&s_card, fn, addr, data);
    bus_unlock();
    count_result(err);
    return err == ESP_OK;
}

static bool reg_write(uint32_t fn, uint32_t addr, uint8_t data)
{
    if (!wifi_chip_status_get()) {
        return false;
    }
    bus_lock();
    esp_err_t err = sdmmc_io_write_byte(&s_card, fn, addr, data, NULL);
    bus_unlock();
    count_result(err);
    return err == ESP_OK;
}

bool aicwf_sdio_readb_cmd52(uint32_t addr, uint8_t *data)
{
    return reg_read(FN1, addr, data);
}

bool aicwf_sdio_writeb_cmd52(uint32_t addr, uint8_t data)
{
    return reg_write(FN1, addr, data);
}

// Function 2 exists only on DC/DW chips
bool aicwf_sdio_readb_cmd52_func2(uint32_t addr, uint8_t *data)
{
    return reg_read(2, addr, data);
}

bool aicwf_sdio_writeb_cmd52_func2(uint32_t addr, uint8_t data)
{
    return reg_write(2, addr, data);
}

void aicwf_sdio_claim_host(uint32_t func_num)
{
    (void)func_num;
}

void aicwf_sdio_release_host(uint32_t func_num)
{
    (void)func_num;
}

// ---- interrupt ----

static void irq_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (!s_irq_on) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        if (sdmmc_io_wait_int(&s_card, pdMS_TO_TICKS(100)) != ESP_OK) {
            continue;
        }

        // D1 also goes low while data is on the bus, so ask the chip before waking the RX task
        uint8_t pending = 0;
        bool served = false;
        xSemaphoreTake(s_irq_lock, portMAX_DELAY);
        if (s_irq_on && s_irq_cb && aicwf_sdio_rx_cnt_read(&pending) && pending) {
            xSemaphoreTake(s_irq_served, 0);
            s_irq_cb();
            served = true;
        }
        xSemaphoreGive(s_irq_lock);

        if (served) {
            // The line stays low until the RX task has read the FIFO
            xSemaphoreTake(s_irq_served, pdMS_TO_TICKS(5));
        } else {
            vTaskDelay(1);
        }
    }
}

static void rx_signal(void)
{
    aicwf_rtos_semaphore_signal(sdio_dev.sdio_rx_sema, false);
}

void aicwf_sdio_set_irq_handler(void (*cb)(void))
{
    if (s_irq_lock) {
        xSemaphoreTake(s_irq_lock, portMAX_DELAY);
    }
    s_irq_cb = cb;
    if (s_irq_lock) {
        xSemaphoreGive(s_irq_lock);
    }
}

void aicwf_sdio_isr(uint8_t en)
{
    if (!s_irq_task) {
        return;
    }
    xSemaphoreTake(s_irq_lock, portMAX_DELAY);
    s_irq_on = en;
    xSemaphoreGive(s_irq_lock);
    if (en) {
        xTaskNotifyGive(s_irq_task);
    }
}

bool aicwf_sdio_host_enable_isr(bool enable)
{
    aicwf_sdio_isr(enable);
    if (!enable && s_card_ready) {
        reg_write(0, CCCR_INT_ENABLE, 0);
    }
    return true;
}

int aicwf_sdio_interrupt_init(void)
{
    aicwf_sdio_set_irq_handler(rx_signal);
    return reg_write(0, CCCR_INT_ENABLE, BIT(0) | BIT(FN1)) ? 0 : -1;
}

int aicwf_sdio_enable_irq_after_fw_boot(void)
{
    if (!aicwf_sdio_writeb_cmd52(sdio_dev.sdio_reg.intr_config_reg, 0x07)) {
        ESP_LOGE(TAG, "chip interrupt enable failed after firmware boot");
        return -1;
    }
    return 0;
}

// ---- function setup ----

static bool set_block_size(uint32_t addr, uint16_t size)
{
    uint8_t lo = 0, hi = 0;

    return reg_write(0, addr, size & 0xFF) && reg_write(0, addr + 1, size >> 8) && reg_read(0, addr, &lo) &&
           reg_read(0, addr + 1, &hi) && (lo | hi << 8) == size;
}

static bool enable_function1(void)
{
    uint8_t v = 0;

    if (!reg_read(0, CCCR_IO_ENABLE, &v) || !reg_write(0, CCCR_IO_ENABLE, v | BIT(FN1))) {
        return false;
    }
    for (int i = 0; i < 100; i++) {
        if (reg_read(0, CCCR_IO_READY, &v) && (v & BIT(FN1))) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    return false;
}

int aicwf_sdiov3_func_init(uint16_t chipid, struct aic_sdio_dev *sdiodev)
{
    (void)chipid;
    const struct aic_sdio_reg *reg = &sdiodev->sdio_reg;

    if (!s_card_ready) {
        return -ENODEV;
    }
    if (!enable_function1()) {
        ESP_LOGE(TAG, "function 1 not ready");
        return -EIO;
    }
    if (!set_block_size(reg->fun1_blk_size_reg, BLOCK)) {
        ESP_LOGE(TAG, "block size not accepted");
        return -EIO;
    }
    // 0xF2 is a vendor register of function 0. bytemode_enable = 1 means "block mode only".
    if (!reg_write(0, 0xF2, 0x7F) || !reg_write(FN1, reg->bytemode_enable_reg, 0x01) ||
        !reg_write(FN1, reg->intr_config_reg, 0x07)) {
        ESP_LOGE(TAG, "function 1 setup failed");
        return -EIO;
    }
    return 0;
}

int aicwf_sdio_func_init(uint16_t chipid, struct aic_sdio_dev *sdiodev)
{
    (void)sdiodev;
    ESP_LOGE(TAG, "chip id %u uses the older SDIO layout, which this port does not support", chipid);
    return -ENOTSUP;
}

void aicwf_sdio_release_func2(void)
{
}

void aicwf_sdio_oob_fw_config(void)
{
}

void aicwf_sdio_oob_enable(void)
{
}

void aicwf_sdio_oob_disable(void)
{
}

// ---- probe ----

static esp_err_t cis_find_ids(uint32_t ptr_reg, uint16_t *vid, uint16_t *pid)
{
    uint32_t addr = 0;

    for (int i = 0; i < 3; i++) {
        uint8_t b;
        ESP_RETURN_ON_ERROR(sdmmc_io_read_byte(&s_card, 0, ptr_reg + i, &b), TAG, "CIS pointer");
        addr |= (uint32_t)b << (8 * i);
    }
    if (addr < 0x1000 || addr > 0x17FFF) {
        return ESP_ERR_NOT_FOUND;
    }

    s_cis_addr = addr;
    for (uint32_t end = addr + 512; addr < end;) {
        uint8_t code, size, b[4];
        ESP_RETURN_ON_ERROR(sdmmc_io_read_byte(&s_card, 0, addr++, &code), TAG, "CIS");
        if (code == CIS_END) {
            break;
        }
        if (code == 0) {
            continue;
        }
        ESP_RETURN_ON_ERROR(sdmmc_io_read_byte(&s_card, 0, addr++, &size), TAG, "CIS");
        if (code == CIS_MANFID && size >= 4) {
            for (int i = 0; i < 4; i++) {
                ESP_RETURN_ON_ERROR(sdmmc_io_read_byte(&s_card, 0, addr + i, &b[i]), TAG, "CIS");
            }
            *vid = b[0] | b[1] << 8;
            *pid = b[2] | b[3] << 8;
            return ESP_OK;
        }
        addr += size;
    }
    return ESP_ERR_NOT_FOUND;
}

// Only the D80N family has its firmware built in. The ESPP4-A carries a D40LN.
static uint16_t match_chip(uint16_t vid, uint16_t pid)
{
    if (vid != SDIO_VENDOR_ID_AIC8800D80N) {
        return AICWF_CHIPID_UNMATCHED;
    }
    switch (pid) {
    case SDIO_DEVICE_ID_AIC8800D80N:
    case SDIO_DEVICE_ID_AIC8800D80LN:
    case SDIO_DEVICE_ID_AIC8800D80WN:
    case SDIO_DEVICE_ID_AIC8800D40N:
    case SDIO_DEVICE_ID_AIC8800D40LN:
    case SDIO_DEVICE_ID_AIC8800D40WN:
        return PRODUCT_ID_AIC8800D80N;
    default:
        return AICWF_CHIPID_UNMATCHED;
    }
}

static esp_err_t card_init(void)
{
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();

    host.slot = SLOT;
    host.max_freq_khz = SAFE_KHZ;
    host.flags = SDMMC_HOST_FLAG_4BIT | SDMMC_HOST_FLAG_ALLOC_ALIGNED_BUF;
    heap_caps_free(s_card.host.dma_aligned_buffer); // sdmmc_card_init() allocates a new one each time
    s_card.host.dma_aligned_buffer = NULL;
    return sdmmc_card_init(&host, &s_card);
}

// ESP-IDF writes the phase register but not the update bit that its own clock functions set after every
// other change of this register, so that is done here.
// When the two slots alternate, ESP-IDF sets that bit while the register still holds the phase of the
// other slot. The TF card (20 MHz, where a quarter of a cycle more does no harm) therefore gets the
// same phase, which makes the order irrelevant.
static esp_err_t set_phase(sdmmc_delay_phase_t phase)
{
    s_phase = phase;
    ESP_RETURN_ON_ERROR(sdmmc_host_set_input_delay(OTHER_SLOT, phase), TAG, "sampling phase");
    ESP_RETURN_ON_ERROR(sdmmc_host_set_input_delay(SLOT, phase), TAG, "sampling phase");
    PERIPH_RCC_ATOMIC() {
        (void)__DECLARE_RCC_ATOMIC_ENV;
        HP_SYS_CLKRST.peri_clk_ctrl02.reg_sdio_ls_clk_edge_cfg_update = 1;
        HP_SYS_CLKRST.peri_clk_ctrl02.reg_sdio_ls_clk_edge_cfg_update = 0;
    }
    return ESP_OK;
}

// The chip allows a single byte per data transfer on function 0. Each one carries its own checksum.
static bool test_read(const uint8_t *ref, int rounds)
{
    uint8_t b;

    for (int i = 0; i < rounds * TEST_LEN; i++) {
        uint32_t n = i % TEST_LEN;
        if (sdmmc_io_read_bytes(&s_card, 0, s_cis_addr + n, &b, 1) != ESP_OK || b != ref[n]) {
            return false;
        }
    }
    return true;
}

// Switches to high speed, or stays at the safe clock if the chip does not answer reliably there.
// The sampling phase is fixed: these short reads also pass with phase 0, which then fails in long
// transfers. Phase 1 has moved 10 MB at 40 MHz on an ESPP4-A without an error.
static void speed_up(int khz)
{
    uint8_t ref[TEST_LEN], speed = 0;

    if (khz <= SAFE_KHZ) {
        return;
    }
    for (int i = 0; i < TEST_LEN; i++) {
        if (sdmmc_io_read_byte(&s_card, 0, s_cis_addr + i, &ref[i]) != ESP_OK) {
            return;
        }
    }
    if (!test_read(ref, 1)) {
        ESP_LOGW(TAG, "data reads of the CIS do not work, staying at %d kHz", SAFE_KHZ);
        return;
    }
    if (sdmmc_io_read_byte(&s_card, 0, CCCR_BUS_SPEED, &speed) != ESP_OK || !(speed & CCCR_SPEED_SHS) ||
        sdmmc_io_write_byte(&s_card, 0, CCCR_BUS_SPEED, speed | CCCR_SPEED_EHS, NULL) != ESP_OK) {
        ESP_LOGW(TAG, "chip does not offer high speed");
        return;
    }
    if (sdmmc_host_set_card_clk(SLOT, khz) == ESP_OK && set_phase(FAST_PHASE) == ESP_OK && test_read(ref, 16)) {
        int real = khz;
        sdmmc_host_get_real_freq(SLOT, &real);
        s_card.real_freq_khz = real;
        s_card.max_freq_khz = khz;
        return;
    }

    ESP_LOGW(TAG, "%d kHz not reliable, staying at %d kHz", khz, SAFE_KHZ);
    sdmmc_host_set_card_clk(SLOT, SAFE_KHZ);
    set_phase(SDMMC_DELAY_PHASE_0);
    sdmmc_io_write_byte(&s_card, 0, CCCR_BUS_SPEED, speed & ~CCCR_SPEED_EHS, NULL);
}

void aic8800_bus_slow_down(void)
{
    s_max_khz = SAFE_KHZ;
}

static esp_err_t host_setup(void)
{
    static bool done;

    if (done) {
        return ESP_OK;
    }

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 4;
    slot.clk = CONFIG_AIC8800_PIN_CLK;
    slot.cmd = CONFIG_AIC8800_PIN_CMD;
    slot.d0 = CONFIG_AIC8800_PIN_D0;
    slot.d1 = CONFIG_AIC8800_PIN_D1;
    slot.d2 = CONFIG_AIC8800_PIN_D2;
    slot.d3 = CONFIG_AIC8800_PIN_D3;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    esp_err_t err = sdmmc_host_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) { // invalid state: the TF card already started the host
        return err;
    }
    ESP_RETURN_ON_ERROR(sdmmc_host_init_slot(SLOT, &slot), TAG, "slot init");

    s_bounce = heap_caps_aligned_alloc(DMA_ALIGN, BOUNCE_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    s_irq_lock = xSemaphoreCreateMutex();
    s_irq_served = xSemaphoreCreateBinary();
    if (!s_bounce || !s_irq_lock || !s_irq_served) {
        return ESP_ERR_NO_MEM;
    }
    // One level above the RX task, so a pending interrupt is always noticed first
    if (xTaskCreatePinnedToCore(irq_task, "aic_irq", 4096, NULL, sdio_datrx_priority + 1, &s_irq_task,
                                CONFIG_AIC8800_TASK_CORE) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    done = true;
    return ESP_OK;
}

esp_err_t aic8800_bus_probe(void)
{
    s_card_ready = false;
    ESP_RETURN_ON_ERROR(host_setup(), TAG, "SDMMC host");

    ESP_RETURN_ON_ERROR(set_phase(SDMMC_DELAY_PHASE_0), TAG, "SDMMC host");

    esp_err_t err = ESP_FAIL;
    for (int i = 0; i < 3 && err != ESP_OK; i++) {
        err = card_init();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "no answer (%s)", esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
    ESP_RETURN_ON_ERROR(err, TAG, "chip not found on SDIO");

    uint16_t vid = 0, pid = 0;
    if (cis_find_ids(FBR1_CIS_PTR, &vid, &pid) != ESP_OK) {
        ESP_RETURN_ON_ERROR(cis_find_ids(CCCR_CIS_PTR, &vid, &pid), TAG, "no SDIO IDs");
    }
    g_runtime_vid = vid;
    g_runtime_pid = pid;
    g_runtime_chipid = match_chip(vid, pid);
    speed_up(s_max_khz);
    ESP_LOGI(TAG, "SDIO %04x:%04x, %d functions, %d-bit, %d kHz", vid, pid, s_card.num_io_functions,
             1 << s_card.log_bus_width, s_card.real_freq_khz);
    if (g_runtime_chipid == AICWF_CHIPID_UNMATCHED) {
        ESP_LOGE(TAG, "no firmware built in for this chip, only for the AIC8800 D80N family (c8a1:9081 to 9086)");
        return ESP_ERR_NOT_SUPPORTED;
    }
    s_card_ready = true;
    return ESP_OK;
}

// PSRAM first: the SDMMC DMA reaches it, and the driver's task stacks need the internal RAM
static uint8_t *buffer_alloc(size_t size)
{
    uint8_t *buf = heap_caps_aligned_alloc(DMA_ALIGN, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    return buf ? buf : heap_caps_aligned_alloc(DMA_ALIGN, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
}

int aicwf_sdio_drv_register(void)
{
    const size_t rx_size = CONFIG_AIC8800_RX_BUF_COUNT * 2048 + DMA_ALIGN;
    const size_t tx_size = (MAX_AGGR_TXPKT_LEN + AGGR_TXPKT_ALIGN_SIZE + DMA_ALIGN - 1) / DMA_ALIGN * DMA_ALIGN;

    if (!s_card_ready) {
        return -ENODEV;
    }
    if (!s_rx_pool) {
        s_rx_pool = buffer_alloc(rx_size);
    }
    if (!s_tx_aggr) {
        s_tx_aggr = buffer_alloc(tx_size);
    }

    memset(&sdio_dev, 0, sizeof(sdio_dev));
    sdio_dev.rx_buf_count = CONFIG_AIC8800_RX_BUF_COUNT;
    sdio_dev.max_aggr_txpkt_cnt = MAX_AGGR_TXPKT_CNT;
    // A NULL pointer makes the driver allocate the buffer itself
    sdio_dev.rx_buf_pool_mem = s_rx_pool;
    sdio_dev.rx_buf_pool_size = s_rx_pool ? rx_size : 0;
    sdio_dev.tx_aggr_buf_mem = s_tx_aggr;
    sdio_dev.tx_aggr_buf_size = s_tx_aggr ? tx_size : 0;
    return 0;
}
