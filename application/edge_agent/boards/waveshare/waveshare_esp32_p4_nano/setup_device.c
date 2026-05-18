/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdlib.h>
#include <sys/cdefs.h>

#include "esp_log.h"
#include "driver/gpio.h"

static const char *TAG = "P4_NANO_SETUP_DEVICE";

#define BSP_SD_EN_PIN           (GPIO_NUM_46)

/*
 * Board early init: SD card power control
 * Called via __attribute__((constructor)) so it runs before app_main / board_manager.
 */
static void __attribute__((constructor)) p4_nano_board_early_init(void)
{
    esp_err_t ret;

    ESP_LOGI(TAG, "P4-NANO board early init");

    /* SD card enable pin (active low) */
    const gpio_config_t sdcard_io_config = {
        .pin_bit_mask = BIT64(BSP_SD_EN_PIN),
        .mode = GPIO_MODE_OUTPUT,
    };
    ret = gpio_config(&sdcard_io_config);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "SD card power GPIO%u config failed: %s — skipping",
                 (unsigned)BSP_SD_EN_PIN, esp_err_to_name(ret));
        return;
    }

    /* Enable SD card (active low, so set to 0) */
    ret = gpio_set_level(BSP_SD_EN_PIN, 0);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "SD card power GPIO%u set failed: %s",
                 (unsigned)BSP_SD_EN_PIN, esp_err_to_name(ret));
        return;
    }

    ESP_LOGI(TAG, "SD card power enabled (GPIO%u)", (unsigned)BSP_SD_EN_PIN);
}

#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_interface.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_commands.h"
#include "esp_lcd_types.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_sleep.h"

#define ST7796_MADCTL_BGR       (0x08)
#define ST7796_MADCTL_MV        (0x20)
#define ST7796_MADCTL_LANDSCAPE (ST7796_MADCTL_BGR | ST7796_MADCTL_MV)

typedef struct {
    int cmd;
    const void *data;
    size_t data_bytes;
    unsigned int delay_ms;
} st7796_lcd_init_cmd_t;

static const st7796_lcd_init_cmd_t vendor_specific_init[] = {
    {0x11, NULL, 0, 120},
    {0xF0, (uint8_t []){0xC3}, 1, 0},
    {0xF0, (uint8_t []){0x96}, 1, 0},
    {0x36, (uint8_t []){ST7796_MADCTL_LANDSCAPE}, 1, 0},
    {0x3A, (uint8_t []){0x55}, 1, 0},
    {0xB4, (uint8_t []){0x01}, 1, 0},
    {0xB6, (uint8_t []){0x80, 0x02, 0x3B}, 3, 0},
    {0xE8, (uint8_t []){0x40, 0x8A, 0x00, 0x00, 0x29, 0x19, 0xA5, 0x33}, 8, 0},
    {0xC1, (uint8_t []){0x06}, 1, 0},
    {0xC2, (uint8_t []){0xA7}, 1, 0},
    {0xC5, (uint8_t []){0x18}, 1, 0},
    {0xE0, (uint8_t []){0xF0, 0x09, 0x0B, 0x06, 0x04, 0x15, 0x2F, 0x54, 0x42, 0x3C, 0x17, 0x14, 0x18, 0x1B}, 14, 0},
    {0xE1, (uint8_t []){0xE0, 0x09, 0x0B, 0x06, 0x04, 0x03, 0x2B, 0x43, 0x42, 0x3B, 0x16, 0x14, 0x17, 0x1B}, 14, 0},
    {0xF0, (uint8_t []){0x3C}, 1, 0},
    {0xF0, (uint8_t []){0x69}, 1, 0},
    {0x21, NULL, 0, 0},
    {0x29, NULL, 0, 120},
};

typedef struct {
    esp_lcd_panel_t base;
    esp_lcd_panel_t *del_panel;
    esp_lcd_panel_io_handle_t io;
    uint8_t madctl_val;
    esp_err_t (*del)(esp_lcd_panel_t *panel);
    esp_err_t (*reset)(esp_lcd_panel_t *panel);
    esp_err_t (*init)(esp_lcd_panel_t *panel);
    esp_err_t (*draw_bitmap)(esp_lcd_panel_t *panel, int x_start, int y_start, int x_end, int y_end, const void *color_data);
    esp_err_t (*mirror)(esp_lcd_panel_t *panel, bool mirror_x, bool mirror_y);
    esp_err_t (*swap_xy)(esp_lcd_panel_t *panel, bool swap_axes);
    esp_err_t (*set_gap)(esp_lcd_panel_t *panel, int x_gap, int y_gap);
    esp_err_t (*invert_color)(esp_lcd_panel_t *panel, bool invert_color_data);
    esp_err_t (*disp_on_off)(esp_lcd_panel_t *panel, bool on_off);
    esp_err_t (*disp_sleep)(esp_lcd_panel_t *panel, bool sleep);
} st7796_panel_t;

static esp_err_t panel_st7796_del(esp_lcd_panel_t *panel)
{
    st7796_panel_t *st7796 = __containerof(panel, st7796_panel_t, base);
    esp_err_t ret = st7796->del(st7796->del_panel);
    free(st7796);
    return ret;
}

static esp_err_t panel_st7796_reset(esp_lcd_panel_t *panel)
{
    st7796_panel_t *st7796 = __containerof(panel, st7796_panel_t, base);

    return st7796->reset(st7796->del_panel);
}

static esp_err_t panel_st7796_init(esp_lcd_panel_t *panel)
{
    st7796_panel_t *st7796 = __containerof(panel, st7796_panel_t, base);
    esp_err_t ret = st7796->init(st7796->del_panel);
    if (ret != ESP_OK) {
        return ret;
    }

    for (size_t i = 0; i < sizeof(vendor_specific_init) / sizeof(vendor_specific_init[0]); i++) {
        ret = esp_lcd_panel_io_tx_param(st7796->io, vendor_specific_init[i].cmd,
                                        vendor_specific_init[i].data,
                                        vendor_specific_init[i].data_bytes);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to send ST7796 init cmd 0x%02x: %s",
                     vendor_specific_init[i].cmd, esp_err_to_name(ret));
            return ret;
        }
        if (vendor_specific_init[i].delay_ms > 0) {
            vTaskDelay(pdMS_TO_TICKS(vendor_specific_init[i].delay_ms));
        }
    }

    return ESP_OK;
};

static esp_err_t panel_st7796_draw_bitmap(esp_lcd_panel_t *panel, int x_start, int y_start, int x_end, int y_end, const void *color_data)
{
    st7796_panel_t *st7796 = __containerof(panel, st7796_panel_t, base);

    return st7796->draw_bitmap(st7796->del_panel, x_start, y_start, x_end, y_end, color_data);
}

static esp_err_t panel_st7796_mirror(esp_lcd_panel_t *panel, bool mirror_x, bool mirror_y)
{
    st7796_panel_t *st7796 = __containerof(panel, st7796_panel_t, base);

    if (mirror_x) {
        st7796->madctl_val |= LCD_CMD_MX_BIT;
    } else {
        st7796->madctl_val &= ~LCD_CMD_MX_BIT;
    }
    if (mirror_y) {
        st7796->madctl_val |= LCD_CMD_MY_BIT;
    } else {
        st7796->madctl_val &= ~LCD_CMD_MY_BIT;
    }

    return esp_lcd_panel_io_tx_param(st7796->io, LCD_CMD_MADCTL, (uint8_t[]) {
        st7796->madctl_val,
    }, 1);
}

static esp_err_t panel_st7796_swap_xy(esp_lcd_panel_t *panel, bool swap_axes)
{
    st7796_panel_t *st7796 = __containerof(panel, st7796_panel_t, base);

    if (swap_axes) {
        st7796->madctl_val |= ST7796_MADCTL_MV;
    } else {
        st7796->madctl_val = (st7796->madctl_val & ~LCD_CMD_MV_BIT) | ST7796_MADCTL_MV;
    }

    return esp_lcd_panel_io_tx_param(st7796->io, LCD_CMD_MADCTL, (uint8_t[]) {
        st7796->madctl_val,
    }, 1);
}

static esp_err_t panel_st7796_set_gap(esp_lcd_panel_t *panel, int x_gap, int y_gap)
{
    st7796_panel_t *st7796 = __containerof(panel, st7796_panel_t, base);

    return st7796->set_gap(st7796->del_panel, x_gap, y_gap);
}

static esp_err_t panel_st7796_invert_color(esp_lcd_panel_t *panel, bool invert_color_data)
{
    st7796_panel_t *st7796 = __containerof(panel, st7796_panel_t, base);

    return st7796->invert_color(st7796->del_panel, invert_color_data);
}

static esp_err_t panel_st7796_disp_on_off(esp_lcd_panel_t *panel, bool on_off)
{
    st7796_panel_t *st7796 = __containerof(panel, st7796_panel_t, base);

    return st7796->disp_on_off(st7796->del_panel, on_off);
}

static esp_err_t panel_st7796_disp_sleep(esp_lcd_panel_t *panel, bool sleep)
{
    st7796_panel_t *st7796 = __containerof(panel, st7796_panel_t, base);

    return st7796->disp_sleep(st7796->del_panel, sleep);
}

esp_err_t lcd_panel_factory_entry_t(esp_lcd_panel_io_handle_t io, const esp_lcd_panel_dev_config_t *panel_dev_config, esp_lcd_panel_handle_t *ret_panel)
{
    esp_lcd_panel_handle_t st7789_panel = NULL;
    esp_err_t ret = esp_lcd_new_panel_st7789(io, panel_dev_config, &st7789_panel);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create ST7796-compatible panel: %s", esp_err_to_name(ret));
        return ret;
    }

    st7796_panel_t *st7796 = calloc(1, sizeof(st7796_panel_t));
    if (st7796 == NULL) {
        esp_lcd_panel_del(st7789_panel);
        return ESP_ERR_NO_MEM;
    }

    st7796->base = *st7789_panel;
    st7796->del_panel = st7789_panel;
    st7796->io = io;
    st7796->madctl_val = ST7796_MADCTL_LANDSCAPE;
    st7796->del = st7789_panel->del;
    st7796->reset = st7789_panel->reset;
    st7796->init = st7789_panel->init;
    st7796->draw_bitmap = st7789_panel->draw_bitmap;
    st7796->mirror = st7789_panel->mirror;
    st7796->swap_xy = st7789_panel->swap_xy;
    st7796->set_gap = st7789_panel->set_gap;
    st7796->invert_color = st7789_panel->invert_color;
    st7796->disp_on_off = st7789_panel->disp_on_off;
    st7796->disp_sleep = st7789_panel->disp_sleep;
    st7796->base.del = panel_st7796_del;
    st7796->base.reset = panel_st7796_reset;
    st7796->base.init = panel_st7796_init;
    st7796->base.draw_bitmap = panel_st7796_draw_bitmap;
    st7796->base.mirror = panel_st7796_mirror;
    st7796->base.swap_xy = panel_st7796_swap_xy;
    st7796->base.set_gap = panel_st7796_set_gap;
    st7796->base.invert_color = panel_st7796_invert_color;
    st7796->base.disp_on_off = panel_st7796_disp_on_off;
    st7796->base.disp_sleep = panel_st7796_disp_sleep;
    *ret_panel = &st7796->base;

    return ESP_OK;
}
