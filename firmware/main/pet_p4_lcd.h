

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "pet_p4_lcd_profile.h"

typedef enum {
  PET_LCD_PANEL_UNKNOWN,
  PET_LCD_PANEL_ST7701,
  PET_LCD_PANEL_NV3049,
  PET_LCD_PANEL_ST7102,
} pet_lcd_panel_model_t;

pet_lcd_panel_model_t pet_p4_lcd_panel_model(void);
#if BSP_LCD_PANEL_AUTO
typedef enum {
  PET_LCD_PROFILE_AUTO = 0,
  PET_LCD_PROFILE_NV3049 = 1,
  PET_LCD_PROFILE_ST7102 = 2,
} pet_lcd_profile_t;
pet_lcd_profile_t pet_p4_lcd_configured_profile(void);
const char *pet_p4_lcd_selection(void);
const char *pet_p4_lcd_panel_name(void);
esp_err_t pet_p4_lcd_sleep_for_flash(void);
bool pet_p4_lcd_no_touch_profile(void);
unsigned pet_p4_lcd_nv3049_max_refresh_gap(void);
esp_err_t pet_p4_lcd_save_profile(pet_lcd_profile_t profile);
typedef esp_err_t (*pet_p4_lcd_nv3049_fill_fn)(uint8_t *dst_rgb888, size_t dst_bytes, void *ctx);
esp_err_t pet_p4_lcd_draw_nv3049_direct(pet_p4_lcd_nv3049_fill_fn fill, void *ctx);
#endif
esp_err_t pet_p4_lcd_prepare_boot(void);
esp_err_t pet_p4_lcd_init(void);
esp_err_t pet_p4_lcd_reveal(void);
esp_err_t pet_p4_lcd_backlight_status(void);
bool pet_p4_lcd_screen_off(void);
esp_err_t pet_p4_lcd_set_screen_off(bool off);
esp_err_t pet_p4_lcd_keep_awake(void);
esp_err_t pet_p4_lcd_draw_rgb565(int x, int y, int width, int height, const uint16_t *pixels);
#if PET_P4_RENDER_LCD_SPLIT_PROBE
/* Native renderer observation only; same single submit/fence/return behavior. */
esp_err_t pet_p4_lcd_draw_rgb565_observed(int x,int y,int width,int height,const uint16_t *pixels,pet_lcd_observation_t *out);
#endif
int pet_p4_lcd_scan_i2c(char *buffer, size_t buffer_size);

#if PET_P4_SYSTEM_WIFI
int pet_p4_lcd_brightness(void); /* -1 for fixed or unavailable backlights */
bool pet_p4_lcd_save_brightness(int value);
enum pet_lcd_phase {
  PET_LCD_BETWEEN_FRAMES, PET_LCD_COMPOSE, PET_LCD_ROTATE, PET_LCD_COMPARE, PET_LCD_SUBMIT
};
typedef struct {
  uint32_t count, last_tick, last_phase;
  bool video_worker;
} pet_lcd_underrun_t;

void pet_p4_lcd_render_phase(enum pet_lcd_phase phase);
void pet_p4_lcd_video_worker(bool active);
uint32_t pet_p4_lcd_underrun_count(void);
pet_lcd_underrun_t pet_p4_lcd_underrun(void);
#endif
