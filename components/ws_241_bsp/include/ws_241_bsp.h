#ifndef WS_241_BSP_H
#define WS_241_BSP_H

#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

// --- API ---

esp_err_t ws_241_bsp_init(void);

void ws_241_bsp_lvgl_lock(void);
bool ws_241_bsp_lvgl_lock_timeout(uint32_t timeout_ticks);
void ws_241_bsp_lvgl_unlock(void);

/**
 * @brief Sync LVGL canvas size to the current hardware rotation.
 * Call this after creating your UI widgets so LVGL lays them out
 * against the correct display dimensions.
 */
void ws_241_bsp_sync_display(void);

// --- Definitions ---
// Screen
#define BSP_LCD_H_RES       450
#define BSP_LCD_V_RES       600

#ifdef __cplusplus
}
#endif

#endif // WS_241_BSP_H
