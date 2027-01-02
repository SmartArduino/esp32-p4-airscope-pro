/* The driver's receive task writes finished pcap data into a ring buffer in PSRAM, and the capture task
 * moves it to the card in blocks. The card may pause for a few hundred milliseconds now and then, which
 * the ring buffer bridges.
 *
 * Every file starts at a block boundary of the ring buffer, so positions in the file and in memory have
 * the same alignment. Whole sectors then go from PSRAM to the card by DMA without being copied. */
#include "capture.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include "aic8800.h"
#include "driver/gpio.h"
#include "esp_board_manager_includes.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "analyzer.h"
#include "pcap.h"

#define MOUNT_POINT  "/sdcard"
#define FOLDER       "airscope"
#define RING_SIZE    (4 * 1024 * 1024) /* power of two */
#define BLOCK        (16 * 1024)       /* the radio cannot use the SDMMC controller while a block is written */
#define SECTOR       512
#define FILE_LIMIT   (512 * 1024 * 1024)
#define RESERVE      (1024 * 1024) /* stays free on the card */
#define SYNC_US      2000000       /* a power cut loses at most this much */
#define PUBLISH_US   500000
#define MAX_DELAY_US 200000
#define FCS_SAMPLES  8
#define TASK_CORE    1 /* the Wi-Fi driver runs on core 0 */

static const char *TAG = "capture";

static void (*s_on_change)(void);
static SemaphoreHandle_t s_lock; /* protects s_state */
static capture_state_t s_state;

/* Set before the task starts */
static uint16_t s_freq;
static uint8_t s_channel;
static bool s_management_only;

static TaskHandle_t s_task;
static atomic_bool s_stop;
static atomic_bool s_full;

/* Ring buffer. The positions only ever increase and wrap around at 2^32. */
static uint8_t *s_ring;
static atomic_uint s_head; /* written by the receive task */
static atomic_uint s_tail; /* written by the capture task */
static uint32_t s_file_end;   /* valid while s_split is set: where the current file ends */
static uint32_t s_file_start; /* and where the next one begins */
static atomic_bool s_split;

/* Only used by the receive task while recording */
static uint64_t s_file_bytes;
static uint64_t s_total_bytes;
static uint64_t s_limit;
static int64_t s_clock_offset;
static uint32_t s_fcs_checked;
static uint32_t s_fcs_found;

static atomic_uint s_frames[4]; /* by frame type */
static atomic_uint s_lost;

/* Only used by the capture task */
static int s_fd = -1;
static uint32_t s_run;
static uint32_t s_files;
static uint64_t s_saved;

/* ---- Receive task ---- */

/* Chip time turned into wall clock time. The chip clock gives the exact distance between frames, the
 * system clock keeps it from drifting away. */
static uint64_t frame_time(uint64_t tsf_us)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    int64_t now = tv.tv_sec * 1000000LL + tv.tv_usec;
    int64_t t = tsf_us + s_clock_offset;

    if (t > now || now - t > MAX_DELAY_US) {
        s_clock_offset = now - tsf_us;
        t = now;
    }
    return t;
}

/* The vendor does not say whether a frame includes its checksum, so the first ones are checked */
static bool has_fcs(const aic8800_frame_t *f)
{
    if (s_fcs_checked >= FCS_SAMPLES && (s_fcs_found == 0 || s_fcs_found == s_fcs_checked)) {
        return s_fcs_found > 0;
    }
    if (f->len < 14) {
        return false;
    }
    const uint8_t *end = f->data + f->len - 4;
    uint32_t fcs = end[0] | end[1] << 8 | end[2] << 16 | (uint32_t)end[3] << 24;
    bool found = esp_rom_crc32_le(0, f->data, f->len - 4) == fcs;
    s_fcs_checked++;
    s_fcs_found += found;
    return found;
}

static void ring_put(uint32_t pos, const uint8_t *data, size_t len)
{
    size_t offset = pos % RING_SIZE;
    size_t first = len < RING_SIZE - offset ? len : RING_SIZE - offset;
    memcpy(s_ring + offset, data, first);
    memcpy(s_ring, data + first, len - first);
}

static void on_frame(const aic8800_frame_t *f, void *arg)
{
    if (f->len == 0 || atomic_load(&s_full)) {
        return;
    }
    uint8_t header[PCAP_RECORD_HEADER];
    size_t header_len = pcap_record_header(header, f, frame_time(f->tsf_us), has_fcs(f));
    size_t frame_len = f->len < PCAP_MAX_FRAME ? f->len : PCAP_MAX_FRAME;
    uint32_t size = header_len + frame_len;
    uint32_t head = atomic_load_explicit(&s_head, memory_order_relaxed);
    uint32_t pos = head;
    bool split = s_file_bytes + size > FILE_LIMIT && !atomic_load(&s_split);

    if (s_total_bytes + size + PCAP_FILE_HEADER > s_limit) {
        atomic_store(&s_full, true);
        xTaskNotifyGive(s_task);
        return;
    }
    if (split) {
        pos = (head + BLOCK - 1) / BLOCK * BLOCK + PCAP_FILE_HEADER;
    }
    if (pos + size - atomic_load(&s_tail) > RING_SIZE) {
        atomic_fetch_add(&s_lost, 1);
        return;
    }
    if (split) {
        uint8_t file_header[PCAP_FILE_HEADER];
        pcap_file_header(file_header);
        ring_put(pos - PCAP_FILE_HEADER, file_header, PCAP_FILE_HEADER);
        s_file_end = head;
        s_file_start = pos - PCAP_FILE_HEADER;
        atomic_store(&s_split, true);
        s_file_bytes = PCAP_FILE_HEADER;
        s_total_bytes += PCAP_FILE_HEADER;
    }
    ring_put(pos, header, header_len);
    ring_put(pos + header_len, f->data, frame_len);
    atomic_store(&s_head, pos + size);
    s_file_bytes += size;
    s_total_bytes += size;
    atomic_fetch_add(&s_frames[(f->data[0] >> 2) & 3], 1);
    if (head / BLOCK != (pos + size) / BLOCK) {
        xTaskNotifyGive(s_task);
    }
}

/* ---- Card ---- */

static bool card_inserted(void)
{
    dev_fs_fat_config_t *cfg = NULL;
    if (esp_board_device_get_config(ESP_BOARD_DEVICE_NAME_FS_SDCARD, (void **)&cfg) != ESP_OK ||
        cfg->sub_cfg.sdmmc.pins.cd < 0) {
        return true; /* unknown, mounting will tell */
    }
    gpio_num_t pin = cfg->sub_cfg.sdmmc.pins.cd;
    gpio_set_direction(pin, GPIO_MODE_INPUT);
    gpio_pullup_en(pin);
    vTaskDelay(pdMS_TO_TICKS(2));
    return gpio_get_level(pin) == 0;
}

static capture_result_t card_mount(void)
{
    if (!card_inserted()) {
        return CAPTURE_NO_CARD;
    }
    aic8800_bus_hold();
    esp_err_t err = esp_board_device_init(ESP_BOARD_DEVICE_NAME_FS_SDCARD);
    aic8800_bus_release();
    return err == ESP_OK ? CAPTURE_OK : CAPTURE_CARD_UNREADABLE;
}

static void card_unmount(void)
{
    aic8800_bus_hold();
    esp_err_t err = esp_board_device_deinit(ESP_BOARD_DEVICE_NAME_FS_SDCARD);
    aic8800_bus_release();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "unmount: %s", esp_err_to_name(err));
    }
}

/* Recordings are numbered, because the board has no clock that keeps the date */
static uint32_t next_run(void)
{
    uint32_t last = 0;
    DIR *dir = opendir(MOUNT_POINT "/" FOLDER);
    if (dir) {
        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL) {
            uint32_t n = strtoul(entry->d_name, NULL, 10);
            last = n > last ? n : last;
        }
        closedir(dir);
    }
    return last + 1;
}

static capture_result_t file_open(void)
{
    char name[sizeof(s_state.file)];
    char path[sizeof(MOUNT_POINT) + sizeof(name)];

    s_files++;
    if (s_files == 1) {
        snprintf(name, sizeof(name), FOLDER "/%04lu-ch%u.pcap", (unsigned long)s_run, s_channel);
    } else {
        snprintf(name, sizeof(name), FOLDER "/%04lu-ch%u-%lu.pcap", (unsigned long)s_run, s_channel,
                 (unsigned long)s_files);
    }
    snprintf(path, sizeof(path), MOUNT_POINT "/%s", name);
    s_fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (s_fd < 0) {
        ESP_LOGE(TAG, "cannot create %s", path);
        return CAPTURE_WRITE_FAILED;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_state.file, name, sizeof(s_state.file));
    s_state.files = s_files;
    xSemaphoreGive(s_lock);
    return CAPTURE_OK;
}

static bool file_close(void)
{
    bool ok = s_fd < 0 || close(s_fd) == 0;
    s_fd = -1;
    return ok;
}

/* ---- Capture task ---- */

typedef enum {
    WRITE_BLOCKS,  /* only what fills a block */
    WRITE_SECTORS, /* everything but the last incomplete sector */
    WRITE_ALL,
} write_amount_t;

/* Writes one block at most, so that the caller can react to a stop even if the card cannot keep up.
 * *more is set if it makes sense to call again at once. */
static capture_result_t write_next(write_amount_t amount, bool *more)
{
    uint32_t tail = atomic_load_explicit(&s_tail, memory_order_relaxed);
    uint32_t head = atomic_load(&s_head);
    bool split = atomic_load(&s_split);
    /* Negative for a moment when the next file has begun but its first frame is not finished */
    int32_t available = (split ? s_file_end : head) - tail;

    *more = false;
    if (split && available == 0) {
        atomic_store(&s_tail, s_file_start);
        atomic_store(&s_split, false);
        *more = true;
        return file_close() ? file_open() : CAPTURE_WRITE_FAILED;
    }
    if (available <= 0) {
        return CAPTURE_OK;
    }
    uint32_t size = BLOCK - tail % BLOCK;
    if (size > (uint32_t)available) {
        size = split || amount == WRITE_ALL ? available
               : amount == WRITE_SECTORS    ? available / SECTOR * SECTOR
                                            : 0;
        if (size == 0) {
            return CAPTURE_OK;
        }
    }
    if (write(s_fd, s_ring + tail % RING_SIZE, size) != (ssize_t)size) {
        ESP_LOGE(TAG, "write failed after %llu bytes", (unsigned long long)s_saved);
        return CAPTURE_WRITE_FAILED;
    }
    s_saved += size;
    atomic_store(&s_tail, tail + size);
    *more = true;
    return CAPTURE_OK;
}

static void publish(int64_t start_us)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.seconds = (esp_timer_get_time() - start_us) / 1000000;
    s_state.management = atomic_load(&s_frames[0]);
    s_state.control = atomic_load(&s_frames[1]);
    s_state.data = atomic_load(&s_frames[2]);
    s_state.frames = s_state.management + s_state.control + s_state.data + atomic_load(&s_frames[3]);
    s_state.lost = atomic_load(&s_lost);
    s_state.bytes = s_saved;
    s_state.free_mb = (s_limit + RESERVE - s_saved) / (1024 * 1024);
    xSemaphoreGive(s_lock);
    s_on_change();
}

static void set_phase(capture_phase_t phase)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.phase = phase;
    xSemaphoreGive(s_lock);
    s_on_change();
}

static capture_result_t prepare(void)
{
    uint64_t total = 0, available = 0;
    if (esp_vfs_fat_info(MOUNT_POINT, &total, &available) != ESP_OK) {
        return CAPTURE_CARD_UNREADABLE;
    }
    if (available < 2 * RESERVE) {
        return CAPTURE_CARD_FULL;
    }
    s_limit = available - RESERVE;
    mkdir(MOUNT_POINT "/" FOLDER, 0777); /* fails if it exists, and opening the file shows any other problem */
    s_run = next_run();

    uint8_t header[PCAP_FILE_HEADER];
    pcap_file_header(header);
    ring_put(0, header, sizeof(header));
    atomic_store(&s_head, sizeof(header));
    s_file_bytes = sizeof(header);
    s_total_bytes = sizeof(header);
    return CAPTURE_OK;
}

static capture_result_t record(void)
{
    capture_result_t err = prepare();
    if (err != CAPTURE_OK) {
        return err;
    }
    aic8800_filter_t filter = s_management_only ? AIC8800_FILTER_MANAGEMENT : AIC8800_FILTER_ALL;
    esp_err_t radio = aic8800_monitor_start(s_freq, filter, on_frame, NULL);
    if (radio != ESP_OK) {
        ESP_LOGE(TAG, "monitor: %s", esp_err_to_name(radio));
        return CAPTURE_RADIO_FAILED;
    }
    err = file_open(); /* only now, so that a radio problem leaves no empty file */
    set_phase(CAPTURE_RUNNING);

    int64_t start = esp_timer_get_time();
    int64_t last_sync = start;
    int64_t last_publish = start;
    bool more = false;
    while (err == CAPTURE_OK && !atomic_load(&s_stop) && !atomic_load(&s_full)) {
        if (!more) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(PUBLISH_US / 1000));
        }
        int64_t now = esp_timer_get_time();
        if (!aic8800_monitor_running()) {
            /* The radio is restarting and sets up the SD controller again, so leave the card alone until it is back */
            aic8800_monitor_start(s_freq, filter, on_frame, NULL);
            more = false;
        } else {
            bool sync = now - last_sync >= SYNC_US;
            err = write_next(sync ? WRITE_SECTORS : WRITE_BLOCKS, &more);
            if (sync && err == CAPTURE_OK) {
                if (fsync(s_fd) != 0) {
                    err = CAPTURE_WRITE_FAILED;
                }
                last_sync = now;
            }
        }
        if (now - last_publish >= PUBLISH_US) {
            publish(start);
            last_publish = now;
        }
    }

    set_phase(CAPTURE_STOPPING);
    radio = aic8800_monitor_stop();
    if (radio != ESP_OK) {
        ESP_LOGE(TAG, "monitor stop: %s", esp_err_to_name(radio));
    }
    more = true;
    while (err == CAPTURE_OK && more) {
        err = write_next(WRITE_ALL, &more);
    }
    if (!file_close() && err == CAPTURE_OK) {
        err = CAPTURE_WRITE_FAILED;
    }
    publish(start);
    return err == CAPTURE_OK && atomic_load(&s_full) ? CAPTURE_CARD_FULL : err;
}

static void capture_task(void *arg)
{
    capture_result_t result = CAPTURE_NO_MEMORY;

    s_task = xTaskGetCurrentTaskHandle();
    if (!s_ring) { /* kept for the next recording */
        s_ring = heap_caps_aligned_alloc(CONFIG_CACHE_L2_CACHE_LINE_SIZE, RING_SIZE, MALLOC_CAP_SPIRAM);
    }
    if (s_ring) {
        analyzer_pause();
        result = card_mount();
        if (result == CAPTURE_OK) {
            result = record();
            card_unmount();
        }
        analyzer_resume();
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.result = result;
    s_state.phase = CAPTURE_IDLE;
    ESP_LOGI(TAG, "%s: %lu frames, %llu bytes, %lu lost, result %d", s_state.file, (unsigned long)s_state.frames,
             (unsigned long long)s_state.bytes, (unsigned long)s_state.lost, result);
    xSemaphoreGive(s_lock);
    s_on_change();
    vTaskDelete(NULL);
}

void capture_init(void (*on_change)(void))
{
    s_on_change = on_change;
    s_lock = xSemaphoreCreateMutex();
    assert(s_lock);
}

void capture_start(uint16_t freq, uint8_t channel, bool management_only)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool idle = s_state.phase == CAPTURE_IDLE;
    if (idle) {
        memset(&s_state, 0, sizeof(s_state));
        s_state.phase = CAPTURE_STARTING;
    }
    xSemaphoreGive(s_lock);
    if (!idle) {
        return;
    }

    s_freq = freq;
    s_channel = channel;
    s_management_only = management_only;
    s_clock_offset = 0;
    s_fcs_checked = 0;
    s_fcs_found = 0;
    s_files = 0;
    s_saved = 0;
    atomic_store(&s_stop, false);
    atomic_store(&s_full, false);
    atomic_store(&s_split, false);
    atomic_store(&s_head, 0);
    atomic_store(&s_tail, 0);
    atomic_store(&s_lost, 0);
    for (int i = 0; i < 4; i++) {
        atomic_store(&s_frames[i], 0);
    }

    /* The task exists only while recording: internal RAM is scarce */
    if (xTaskCreatePinnedToCore(capture_task, "capture", 6144, NULL, 5, NULL, TASK_CORE) != pdPASS) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_state.phase = CAPTURE_IDLE;
        s_state.result = CAPTURE_NO_MEMORY;
        xSemaphoreGive(s_lock);
    }
}

void capture_stop(void)
{
    atomic_store(&s_stop, true); /* the capture task looks at it twice per second */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_state.phase == CAPTURE_RUNNING) {
        s_state.phase = CAPTURE_STOPPING;
    }
    xSemaphoreGive(s_lock);
}

void capture_snapshot(capture_state_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_state;
    xSemaphoreGive(s_lock);
}
