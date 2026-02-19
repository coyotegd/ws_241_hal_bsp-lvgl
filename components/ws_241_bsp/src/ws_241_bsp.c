#include "ws_241_bsp.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "ws_241_hal.h"
#include "rm690b0.h"
#include "ft6336u.h"

static const char *TAG = "BSP_LVGL";

// --- Configuration ---
#define LVGL_TICK_PERIOD_MS    2
#define LVGL_TASK_STACK_SIZE   4096 * 2
#define LVGL_TASK_PRIORITY     5

// Allocate buffers in PSRAM
// Use 1/10th of screen or full screen?
// Full buffer (450 * 600 * 2) = 540KB. PSRAM is plenty.
// Let's use 2 full buffers for maximum smoothness if PSRAM is available.
// If not, we fall back to partial buffers.
#define DISP_BUF_SIZE          (RM690B0_WIDTH * RM690B0_HEIGHT) 

static lv_display_t *lv_disp = NULL;
static lv_indev_t *lv_touch = NULL;
static SemaphoreHandle_t lvgl_mux = NULL;
static TaskHandle_t lvgl_task_handle = NULL;

// Buffers
static lv_color_t *buf1 = NULL;
static lv_color_t *buf2 = NULL;

static void lvgl_rounder_cb(lv_event_t *e) {
    lv_area_t * area = lv_event_get_param(e);

    if (area->x1 & 1) area->x1--;
    if (!(area->x2 & 1)) area->x2++;
    if (area->y1 & 1) area->y1--;
    if (!(area->y2 & 1)) area->y2++;
}

// --- Rotation Callback ---
// Mirrors t4-s3 lvgl_rotation_cb: Hardware (MADCTL) does the physical rotation.
// LVGL only needs to know the new canvas dimensions. Never call lv_display_set_rotation().
static void ws_241_bsp_rotation_cb(uint8_t r) {
    if (!lv_disp) return;

    uint16_t w = rm690b0_get_width();
    uint16_t h = rm690b0_get_height();

    ESP_LOGI(TAG, "Rotation -> %d. Updating LVGL resolution to %dx%d", r, w, h);

    ws_241_bsp_lvgl_lock();
    lv_display_set_resolution(lv_disp, w, h);
    lv_obj_invalidate(lv_screen_active());
    ws_241_bsp_lvgl_unlock();
}

// --- Flush Callback ---
// This function moves data from LVGL buffer to the Display Driver
static void lvgl_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map) {
    
    // Convert area to x,y,w,h
    uint16_t x = area->x1;
    uint16_t y = area->y1;
    uint16_t w = area->x2 - area->x1 + 1;
    uint16_t h = area->y2 - area->y1 + 1;

    // RM690B0 driver usually expects a flat buffer.
    // Since we are using full double buffering (if enabled), px_map is likely the whole screen 
    // or a large chunk.
    
    // RM690B0 expects RGB565 big-endian payload.
    if (lv_display_get_color_format(disp) == LV_COLOR_FORMAT_RGB565) {
        lv_draw_sw_rgb565_swap(px_map, w * h);
    }

    // Call HAL to draw bitmap (Async)
    // Pass lv_display_flush_ready as callback. 
    // The driver task will execute the SPI transfer and then call lv_display_flush_ready(disp).
    rm690b0_draw_bitmap_async(x, y, w, h, (const uint16_t*)px_map, (rm690b0_done_cb_t)lv_display_flush_ready, disp);
}

// --- Input (Touch) Callback ---
static void lvgl_touch_cb(lv_indev_t *indev, lv_indev_data_t *data) {
    uint16_t x = 0, y = 0;
    bool pressed = false;

    // Check HAL for touch
    if (ft6336u_get_touch(&x, &y)) {
        pressed = true;
    }

    if (pressed) {
        data->state = LV_INDEV_STATE_PRESSED;
        data->point.x = x;
        data->point.y = y;
        // ESP_LOGD(TAG, "Touch: %d, %d", x, y);
    } else {
        data->state = LV_INDEV_STATE_RELEASED;
    }
}

// --- Tick Timer ---
static void lvgl_tick_task(void *arg) {
    (void) arg;
    lv_tick_inc(LVGL_TICK_PERIOD_MS);
}

// --- LVGL Task ---
static void lvgl_task(void *arg) {
    ESP_LOGI(TAG, "LVGL Task Started");
    while (1) {
        uint32_t time_until_next = 0;
        
        if (ws_241_bsp_lvgl_lock_timeout(pdMS_TO_TICKS(100))) {
            time_until_next = lv_timer_handler();
            ws_241_bsp_lvgl_unlock();
        } else {
             ESP_LOGW(TAG, "Failed to take LVGL Lock");
        }
        
        // Wait for next run time (capped at 50ms)
        if (time_until_next > 50) time_until_next = 50;
        if (time_until_next < 1) time_until_next = 1;
        
        vTaskDelay(pdMS_TO_TICKS(time_until_next));
    }
}

esp_err_t ws_241_bsp_init(void) {
    esp_err_t ret = ESP_OK;

    // 1. Initialize HAL
    ret = ws_241_hal_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "HAL Init Failed");
        return ret;
    }

    // 2. Initialize LVGL
    lv_init();

    // 3. Create Mutex
    lvgl_mux = xSemaphoreCreateRecursiveMutex();
    if (!lvgl_mux) return ESP_ERR_NO_MEM;

    // 4. Allocate Draw Buffers (PSRAM Preferred)
    // Try to allocate 2 full frame buffers in SPIRAM
    uint32_t buf_px_count = DISP_BUF_SIZE;
    // Size in bytes = pixels * 2 (RGB565)
    size_t buf_size_bytes = buf_px_count * sizeof(lv_color_t);

    ESP_LOGI(TAG, "Allocating LVGL Buffers in PSRAM (%d KB each)...", buf_size_bytes / 1024);
    
    buf1 = (lv_color_t *)heap_caps_malloc(buf_size_bytes, MALLOC_CAP_SPIRAM);
    if (!buf1) {
        ESP_LOGE(TAG, "Failed to allocate primary LVGL buffer in PSRAM");
        return ESP_ERR_NO_MEM;
    }

    buf2 = (lv_color_t *)heap_caps_malloc(buf_size_bytes, MALLOC_CAP_SPIRAM);
    if (!buf2) {
        ESP_LOGW(TAG, "Second LVGL buffer allocation failed, using single-buffer mode");
    }



    // 5. Create Display
    // Create with the ACTUAL hardware dimensions after rm690b0_init (which sets Rotation 0 = 600x450 Landscape).
    // Do NOT use lv_display_set_rotation() - the hardware MADCTL handles physical rotation.
    // LVGL resolution is updated via lv_display_set_resolution() when rotation changes.
    uint16_t init_w = rm690b0_get_width();
    uint16_t init_h = rm690b0_get_height();
    ESP_LOGI(TAG, "Creating LVGL display at %dx%d", init_w, init_h);
    lv_disp = lv_display_create(init_w, init_h);
    
    // Set flush callback
    lv_display_set_flush_cb(lv_disp, lvgl_flush_cb);
    lv_display_add_event_cb(lv_disp, lvgl_rounder_cb, LV_EVENT_INVALIDATE_AREA, NULL);
    lv_display_set_color_format(lv_disp, LV_COLOR_FORMAT_RGB565);

    // Register HAL rotation callback
    ws_241_hal_register_rotation_callback(ws_241_bsp_rotation_cb);

    // Set buffers (Partial mode - matches t4-s3 pattern)
    lv_display_set_buffers(lv_disp, buf1, buf2, buf_size_bytes, LV_DISPLAY_RENDER_MODE_PARTIAL);


    

    // 6. Create Input Device (Touch)
    lv_touch = lv_indev_create();
    lv_indev_set_type(lv_touch, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(lv_touch, lvgl_touch_cb);
    lv_indev_set_display(lv_touch, lv_disp);

    // 7. Set Dark Theme
    // Fonts enabled: 18 (default), 22, 26, 30, 34
    lv_theme_t * theme = lv_theme_default_init(lv_disp, lv_palette_main(LV_PALETTE_BLUE), lv_palette_main(LV_PALETTE_RED), 
                                               true, &lv_font_montserrat_18);
    lv_display_set_theme(lv_disp, theme);

    // 8. Setup Tick Timer
    const esp_timer_create_args_t periodic_timer_args = {
        .callback = &lvgl_tick_task,
        .name = "lvgl_tick"
    };
    esp_timer_handle_t periodic_timer;
    ESP_ERROR_CHECK(esp_timer_create(&periodic_timer_args, &periodic_timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(periodic_timer, LVGL_TICK_PERIOD_MS * 1000));

    // 8. Start LVGL Handler Task
    xTaskCreatePinnedToCore(lvgl_task, "LVGL", LVGL_TASK_STACK_SIZE, NULL, LVGL_TASK_PRIORITY, &lvgl_task_handle, 1);

    ESP_LOGI(TAG, "BSP & LVGL Initialized");
    return ESP_OK;
}

void ws_241_bsp_sync_display(void) {
    if (!lv_disp) return;
    uint16_t w = rm690b0_get_width();
    uint16_t h = rm690b0_get_height();
    ESP_LOGI(TAG, "Syncing LVGL display to %dx%d", w, h);
    ws_241_bsp_lvgl_lock();
    lv_display_set_resolution(lv_disp, w, h);
    lv_obj_invalidate(lv_screen_active());
    ws_241_bsp_lvgl_unlock();
}

// --- Thread Safety ---
void ws_241_bsp_lvgl_lock(void);
bool ws_241_bsp_lvgl_lock_timeout(uint32_t timeout_ticks);
void ws_241_bsp_lvgl_unlock(void);

void ws_241_bsp_lvgl_lock(void) {
    if (lvgl_mux) xSemaphoreTakeRecursive(lvgl_mux, portMAX_DELAY);
}

bool ws_241_bsp_lvgl_lock_timeout(uint32_t timeout_ticks) {
    if (lvgl_mux) return (xSemaphoreTakeRecursive(lvgl_mux, timeout_ticks) == pdTRUE);
    return false;
}

void ws_241_bsp_lvgl_unlock(void) {
    if (lvgl_mux) xSemaphoreGiveRecursive(lvgl_mux);
}
