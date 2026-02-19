#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "rm690b0.h"
#include "ws_241_hal.h"
#include "ws_241_bsp.h"

static const char *TAG = "APP_MAIN";

void app_main(void)
{
    ESP_LOGI(TAG, "Starting Waveshare 2.41 Display Test");

    // Initialize BSP (HAL + LVGL)
    esp_err_t ret = ws_241_bsp_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "BSP Init Failed!");
        return;
    }
    
    ESP_LOGI(TAG, "System Initialized (HAL + LVGL).");

    // Create a simple label to prove LVGL works
    ws_241_bsp_lvgl_lock();
    lv_obj_t *label = lv_label_create(lv_screen_active());
    lv_label_set_text(label, "Hello, Waveshare 2.41!");
    lv_obj_align(label, LV_ALIGN_CENTER, 0, 0);
    ws_241_bsp_lvgl_unlock();

    ESP_LOGI(TAG, "LVGL UI Created.");

    // Sync LVGL canvas to the hardware rotation AFTER widgets exist so the
    // layout pass uses the correct display dimensions from the start.
    ws_241_bsp_sync_display();

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
