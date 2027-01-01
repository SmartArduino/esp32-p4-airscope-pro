/* AirScope Pro: shows how busy every Wi-Fi channel is and who uses it, and records frames to the
 * TF card. For the ESPP4-A dev board. */
#include "esp_board_manager_includes.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"

#include "analyzer.h"
#include "capture.h"
#include "ui.h"

#define LCD_H_RES 480
#define LCD_V_RES 854

static const char *TAG = "airscope";

static void display_start(void)
{
    ESP_ERROR_CHECK(esp_board_device_init(ESP_BOARD_DEVICE_NAME_LCD_BRIGHTNESS));
    ESP_ERROR_CHECK(esp_board_device_init(ESP_BOARD_DEVICE_NAME_DISPLAY_LCD));
    ESP_ERROR_CHECK(esp_board_device_init(ESP_BOARD_DEVICE_NAME_LCD_TOUCH));

    dev_display_lcd_handles_t *lcd;
    dev_lcd_touch_handles_t *touch;
    periph_gpio_handle_t *backlight;
    ESP_ERROR_CHECK(esp_board_device_get_handle(ESP_BOARD_DEVICE_NAME_DISPLAY_LCD, (void **)&lcd));
    ESP_ERROR_CHECK(esp_board_device_get_handle(ESP_BOARD_DEVICE_NAME_LCD_TOUCH, (void **)&touch));
    ESP_ERROR_CHECK(esp_board_device_get_handle(ESP_BOARD_DEVICE_NAME_LCD_BRIGHTNESS, (void **)&backlight));
    ESP_ERROR_CHECK(gpio_set_level(backlight->gpio_num, 1));

    lvgl_port_cfg_t lvgl_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    lvgl_cfg.task_stack = 16384;
    lvgl_cfg.task_affinity = 1; /* core 0 belongs to the Wi-Fi driver */
    ESP_ERROR_CHECK(lvgl_port_init(&lvgl_cfg));

    lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = lcd->io_handle,
        .panel_handle = lcd->panel_handle,
        .buffer_size = LCD_H_RES * 50, /* internal RAM, which the Wi-Fi driver needs too */
        .double_buffer = true,
        .hres = LCD_H_RES,
        .vres = LCD_V_RES,
        .color_format = LV_COLOR_FORMAT_RGB565,
    };
    lvgl_port_display_dsi_cfg_t dsi_cfg = {0};
    lv_display_t *disp = lvgl_port_add_disp_dsi(&disp_cfg, &dsi_cfg);

    lvgl_port_touch_cfg_t touch_cfg = {
        .disp = disp,
        .handle = touch->touch_handle,
    };
    lvgl_port_add_touch(&touch_cfg);

    lvgl_port_lock(0);
    ui_create();
    lvgl_port_unlock();
}

void app_main(void)
{
    display_start();
    ESP_LOGI(TAG, "display ready, starting the radio");
    capture_init(ui_refresh);
    analyzer_start(ui_refresh);
}
