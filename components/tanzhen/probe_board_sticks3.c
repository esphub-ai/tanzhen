// SPDX-License-Identifier: MIT
/* M5Stack StickS3 board layer: M5PM1 PMIC (battery, EXT_5V), ST7789P3 LCD, KEY1/KEY2, Hat2 + Grove pins. */
#include "probe_hal.h"

#include <string.h>
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "eh_agent.h"
#include "eh_agent_ext.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "probe_sticks3";

/* StickS3 internal I2C & M5PM1 PMIC */
#define PIN_I2C_SDA             47
#define PIN_I2C_SCL             48
#define I2C_FREQ_HZ             100000
#define M5PM1_ADDR              0x6E
#define M5PM1_REG_DEVICE_ID     0x00
#define M5PM1_REG_PWR_SRC       0x04
#define M5PM1_REG_PWR_CFG       0x06
#define M5PM1_REG_HOLD_CFG      0x07
#define M5PM1_REG_I2C_CFG       0x09
#define M5PM1_REG_GPIO_MODE     0x10
#define M5PM1_REG_GPIO_OUT      0x11
#define M5PM1_REG_GPIO_IN       0x12
#define M5PM1_REG_GPIO_DRV      0x13
#define M5PM1_REG_GPIO_PUPD0    0x14
#define M5PM1_REG_GPIO_FUNC0    0x16
#define M5PM1_REG_VBAT_L        0x22
#define M5PM1_REG_VIN_L         0x24
#define M5PM1_PWR_CFG_LDO_EN    BIT(2)
#define M5PM1_PWR_CFG_BOOST_EN  BIT(3)
#define M5PM1_PWR_CFG_LED_CTRL  BIT(4)
#define M5PM1_HOLD_CFG_LDO_HOLD BIT(5)
#define M5PM1_HOLD_CFG_BST_HOLD BIT(6)
#define M5PM1_GPIO0_CHG_STAT    BIT(0)
#define M5PM1_GPIO2_L3B_EN      BIT(2)
#define M5PM1_GPIO_FUNC_MASK(p) (0x03U << ((p) * 2))
#define M5PM1_GPIO_FUNC_GPIO(p) (0x00U << ((p) * 2))
#define M5PM1_GPIO_PUPD_MASK(p) (0x03U << ((p) * 2))
#define M5PM1_GPIO_PUPD_UP(p)   (0x01U << ((p) * 2))

/* StickS3 ST7789P3 135x240 portrait panel */
#define LCD_GPIO_MOSI 39
#define LCD_GPIO_SCLK 40
#define LCD_GPIO_CS   41
#define LCD_GPIO_DC   45
#define LCD_GPIO_RST  21
#define LCD_GPIO_BL   38
#define LCD_NATIVE_W  135
#define LCD_NATIVE_H  240
#define LCD_GAP_X     52
#define LCD_GAP_Y     40
#define LCD_SPI_HZ    (40 * 1000 * 1000)

#define BOARD_KEY1_GPIO 11
#define BOARD_KEY2_GPIO 12

static i2c_master_bus_handle_t s_i2c_bus;
static i2c_master_dev_handle_t s_pmic_dev;
static esp_lcd_panel_handle_t s_panel;
static probe_px_t *s_canvas;
static uint16_t *s_fb;
static bool s_flipped = false;
static bool s_ext5v_on = false;

static const probe_board_info_t s_board = {
    .id = "m5stack/sticks3",
    .name = "M5Stack StickS3",
    .pin_header = "Hat2 + Grove",
    .pin_hint = "1,2,4,5,6,7,8,9,10,43,44 (Hat2 + Grove Port A)",
    .has_display = true,
    .has_battery = true,
    .has_ext5v = true,
    .default_tx_pin = 5,   /* Hat2 P2 */
    .default_rx_pin = 4,   /* Hat2 P4 */
    .default_rst_pin = 6,  /* Hat2 P6 */
    .default_boot_pin = 7, /* Hat2 P8 */
    .default_pwr_pin = 8,  /* Hat2 P9 */
    .page_key = "KEY1",
    .wiring_title = "HAT2 PINS",
    .wiring_caption = "StickS3 Hat2 -> Target",
    .gnd_label = "P1",
};

const probe_board_info_t *probe_hal_board(void)
{
    return &s_board;
}

static esp_err_t pm1_read(uint8_t reg, uint8_t *val)
{
    return i2c_master_transmit_receive(s_pmic_dev, &reg, 1, val, 1, 100);
}

static esp_err_t pm1_read16(uint8_t reg_l, uint16_t *val)
{
    uint8_t buf[2] = {0, 0};
    esp_err_t err = i2c_master_transmit_receive(s_pmic_dev, &reg_l, 1, buf, 2, 100);
    if (err == ESP_OK) {
        *val = (uint16_t)(((uint16_t)buf[1] << 8) | buf[0]);
    }
    return err;
}

static esp_err_t pm1_write(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = {reg, val};
    return i2c_master_transmit(s_pmic_dev, buf, sizeof(buf), 100);
}

static esp_err_t pm1_update(uint8_t reg, uint8_t clear_mask, uint8_t set_mask)
{
    uint8_t v = 0;
    ESP_RETURN_ON_ERROR(pm1_read(reg, &v), TAG, "pm1 read 0x%02x", reg);
    v = (uint8_t)((v & ~clear_mask) | set_mask);
    return pm1_write(reg, v);
}

static esp_err_t init_pmic(void)
{
    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_1,
        .sda_io_num = PIN_I2C_SDA,
        .scl_io_num = PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags = {.enable_internal_pullup = true},
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_cfg, &s_i2c_bus), TAG, "i2c bus");

    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = M5PM1_ADDR,
        .scl_speed_hz = I2C_FREQ_HZ,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_i2c_bus, &dev_cfg, &s_pmic_dev), TAG, "add pmic");

    uint8_t id = 0;
    ESP_RETURN_ON_ERROR(pm1_read(M5PM1_REG_DEVICE_ID, &id), TAG, "pmic id");
    ESP_LOGI(TAG, "M5PM1 id=0x%02x", id);

    /* Keep BOOST_EN (EXT_5V) OFF by default for target safety; enable LDO + LCD L3B. */
    uint8_t pwr = 0, hold = 0;
    ESP_RETURN_ON_ERROR(pm1_read(M5PM1_REG_PWR_CFG, &pwr), TAG, "read pwr");
    ESP_RETURN_ON_ERROR(pm1_read(M5PM1_REG_HOLD_CFG, &hold), TAG, "read hold");
    pwr = (uint8_t)((pwr | M5PM1_PWR_CFG_LDO_EN) & ~(M5PM1_PWR_CFG_BOOST_EN | M5PM1_PWR_CFG_LED_CTRL));
    hold = (uint8_t)((hold | M5PM1_HOLD_CFG_LDO_HOLD) & ~M5PM1_HOLD_CFG_BST_HOLD);
    ESP_ERROR_CHECK_WITHOUT_ABORT(pm1_write(M5PM1_REG_PWR_CFG, pwr));
    ESP_ERROR_CHECK_WITHOUT_ABORT(pm1_write(M5PM1_REG_HOLD_CFG, hold));
    s_ext5v_on = false;

    /* Configure PM1 GPIO0 (PYG0_CHG_STAT) as input with pull-up (active-low charging). */
    ESP_ERROR_CHECK_WITHOUT_ABORT(pm1_update(M5PM1_REG_GPIO_FUNC0, M5PM1_GPIO_FUNC_MASK(0), M5PM1_GPIO_FUNC_GPIO(0)));
    ESP_ERROR_CHECK_WITHOUT_ABORT(pm1_update(M5PM1_REG_GPIO_MODE, M5PM1_GPIO0_CHG_STAT, 0));
    ESP_ERROR_CHECK_WITHOUT_ABORT(pm1_update(M5PM1_REG_GPIO_PUPD0, M5PM1_GPIO_PUPD_MASK(0), M5PM1_GPIO_PUPD_UP(0)));

    ESP_ERROR_CHECK_WITHOUT_ABORT(pm1_update(M5PM1_REG_GPIO_FUNC0, M5PM1_GPIO_FUNC_MASK(2), M5PM1_GPIO_FUNC_GPIO(2)));
    ESP_ERROR_CHECK_WITHOUT_ABORT(pm1_update(M5PM1_REG_GPIO_MODE, 0, M5PM1_GPIO2_L3B_EN));
    ESP_ERROR_CHECK_WITHOUT_ABORT(pm1_update(M5PM1_REG_GPIO_DRV, M5PM1_GPIO2_L3B_EN, 0));
    ESP_ERROR_CHECK_WITHOUT_ABORT(pm1_update(M5PM1_REG_GPIO_OUT, 0, M5PM1_GPIO2_L3B_EN));
    ESP_ERROR_CHECK_WITHOUT_ABORT(pm1_write(M5PM1_REG_I2C_CFG, 0x00));
    return ESP_OK;
}

static esp_err_t init_lcd(void)
{
    s_canvas = (probe_px_t *)heap_caps_malloc(PROBE_CANVAS_W * PROBE_CANVAS_H * sizeof(probe_px_t),
                                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_canvas) {
        s_canvas = (probe_px_t *)heap_caps_malloc(PROBE_CANVAS_W * PROBE_CANVAS_H * sizeof(probe_px_t),
                                                  MALLOC_CAP_8BIT);
    }
    s_fb = (uint16_t *)heap_caps_malloc(LCD_NATIVE_W * LCD_NATIVE_H * sizeof(uint16_t), MALLOC_CAP_DMA);
    ESP_RETURN_ON_FALSE(s_canvas && s_fb, ESP_ERR_NO_MEM, TAG, "fb alloc");
    memset(s_canvas, 0, PROBE_CANVAS_W * PROBE_CANVAS_H * sizeof(probe_px_t));
    memset(s_fb, 0, LCD_NATIVE_W * LCD_NATIVE_H * sizeof(uint16_t));

    const spi_bus_config_t bus_cfg = {
        .mosi_io_num = LCD_GPIO_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = LCD_GPIO_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LCD_NATIVE_W * LCD_NATIVE_H * sizeof(uint16_t),
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(SPI2_HOST, &bus_cfg, SPI_DMA_CH_AUTO), TAG, "spi init");

    const esp_lcd_panel_io_spi_config_t io_cfg = {
        .dc_gpio_num = LCD_GPIO_DC,
        .cs_gpio_num = LCD_GPIO_CS,
        .pclk_hz = LCD_SPI_HZ,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .spi_mode = 0,
        .trans_queue_depth = 4,
    };
    esp_lcd_panel_io_handle_t io = NULL;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI2_HOST, &io_cfg, &io), TAG, "panel io");

    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = LCD_GPIO_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_st7789(io, &panel_cfg, &s_panel), TAG, "st7789");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(s_panel), TAG, "lcd reset");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(s_panel), TAG, "lcd init");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_invert_color(s_panel, true), TAG, "lcd invert");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_set_gap(s_panel, LCD_GAP_X, LCD_GAP_Y), TAG, "lcd gap");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(s_panel, true), TAG, "lcd on");

    const ledc_timer_config_t tcfg = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_8_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 4000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_RETURN_ON_ERROR(ledc_timer_config(&tcfg), TAG, "ledc timer");
    const ledc_channel_config_t ccfg = {
        .gpio_num = LCD_GPIO_BL,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = LEDC_TIMER_0,
        .duty = 210,
        .hpoint = 0,
    };
    ESP_RETURN_ON_ERROR(ledc_channel_config(&ccfg), TAG, "ledc ch");
    return ESP_OK;
}

void probe_hal_check_bootloader_key(void)
{
    /* Hold KEY2 (right-side button, GPIO 12, active-low) while powering on or resetting. */
    const gpio_config_t io = {
        .pin_bit_mask = 1ULL << BOARD_KEY2_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    if (gpio_config(&io) != ESP_OK) return;
    for (int i = 0; i < 5; ++i) {
        vTaskDelay(pdMS_TO_TICKS(10));
        if (gpio_get_level(BOARD_KEY2_GPIO) != 0) return;
    }
    ESP_LOGW(TAG, "KEY2 held at boot; entering EspHub bootloader");
    esp_err_t err = eh_nvs_init();
    if (err == ESP_OK) err = eh_enter_bootloader();
    if (err != ESP_OK) ESP_LOGE(TAG, "bootloader entry failed: %s", esp_err_to_name(err));
}

int probe_hal_board_init(void)
{
    if (init_pmic() != ESP_OK) return -1;
    vTaskDelay(pdMS_TO_TICKS(50));

    const gpio_config_t btn_io = {
        .pin_bit_mask = (1ULL << BOARD_KEY1_GPIO) | (1ULL << BOARD_KEY2_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    if (gpio_config(&btn_io) != ESP_OK) return -1;
    if (init_lcd() != ESP_OK) return -1;
    return 0;
}

bool probe_hal_pin_allowed(int gpio)
{
    /* StickS3 safe exposed non-strapping pins: Hat2-Bus (1,2,4,5,6,7,8,43,44) + Grove PORT.A (9,10). */
    switch (gpio) {
    case 1: case 2: case 4: case 5: case 6: case 7: case 8:
    case 9: case 10: case 43: case 44:
        return true;
    default:
        return false;
    }
}

const char *probe_hal_pin_label(int gpio)
{
    /* Hat2-Bus: P2=G5 P4=G4 P6=G6 P7=G1 P8=G7 P9=G8 P10=G43 P12=G44 P14=G2; PORT.A: G9/G10. */
    switch (gpio) {
    case 5:  return "P2";
    case 4:  return "P4";
    case 6:  return "P6";
    case 1:  return "P7";
    case 7:  return "P8";
    case 8:  return "P9";
    case 43: return "P10";
    case 44: return "P12";
    case 2:  return "P14";
    case 9:  case 10: return "GRV";
    default: return "";
    }
}

int probe_hal_set_ext5v(bool enabled)
{
    if (!s_pmic_dev) return -1;
    esp_err_t e1 = pm1_update(M5PM1_REG_PWR_CFG,
                              enabled ? 0 : M5PM1_PWR_CFG_BOOST_EN,
                              enabled ? M5PM1_PWR_CFG_BOOST_EN : 0);
    esp_err_t e2 = pm1_update(M5PM1_REG_HOLD_CFG,
                              enabled ? 0 : M5PM1_HOLD_CFG_BST_HOLD,
                              enabled ? M5PM1_HOLD_CFG_BST_HOLD : 0);
    if (e1 == ESP_OK && e2 == ESP_OK) {
        s_ext5v_on = enabled;
        return 0;
    }
    return -1;
}

bool probe_hal_get_ext5v(void)
{
    return s_ext5v_on;
}

probe_px_t *probe_hal_canvas(void)
{
    return s_canvas;
}

void probe_hal_present(void)
{
    if (!s_panel || !s_canvas || !s_fb) return;
    const probe_px_t *src = s_canvas;
    uint16_t *dst = s_fb;
    if (!s_flipped) {
        for (int y = 0; y < PROBE_CANVAS_H; ++y) {
            const probe_px_t *row = src + y * PROBE_CANVAS_W;
            int dst_x = PROBE_CANVAS_H - 1 - y;
            for (int x = 0; x < PROBE_CANVAS_W; ++x) {
                dst[x * LCD_NATIVE_W + dst_x] = PROBE_PX_TO_RGB565(row[x]);
            }
        }
    } else {
        for (int y = 0; y < PROBE_CANVAS_H; ++y) {
            const probe_px_t *row = src + y * PROBE_CANVAS_W;
            int dst_x = y;
            for (int x = 0; x < PROBE_CANVAS_W; ++x) {
                dst[(PROBE_CANVAS_W - 1 - x) * LCD_NATIVE_W + dst_x] = PROBE_PX_TO_RGB565(row[x]);
            }
        }
    }
    esp_lcd_panel_draw_bitmap(s_panel, 0, 0, LCD_NATIVE_W, LCD_NATIVE_H, s_fb);
}

void probe_hal_toggle_flip(void)
{
    s_flipped = !s_flipped;
    probe_hal_present();
}

bool probe_hal_key1_pressed(void) { return gpio_get_level(BOARD_KEY1_GPIO) == 0; }
bool probe_hal_key2_pressed(void) { return gpio_get_level(BOARD_KEY2_GPIO) == 0; }

void probe_hal_indicate(bool online, bool busy, bool error)
{
    /* StickS3 shows state on the LCD. */
    (void)online;
    (void)busy;
    (void)error;
}

void probe_hal_get_battery(probe_battery_info_t *out)
{
    if (!out) return;
    static probe_battery_info_t s_cached;
    static uint64_t s_last_ms = 0;

    uint64_t now = probe_hal_millis();
    if (s_last_ms != 0 && (now - s_last_ms) < 1000 && s_cached.valid) {
        *out = s_cached;
        return;
    }

    probe_battery_info_t info;
    memset(&info, 0, sizeof(info));
    if (s_pmic_dev) {
        uint16_t vbat = 0, vin = 0;
        uint8_t pwr_src = 0, gpio_in = 0xFF;
        if (pm1_read16(M5PM1_REG_VBAT_L, &vbat) == ESP_OK && vbat > 500 && vbat < 6000) {
            (void)pm1_read16(M5PM1_REG_VIN_L, &vin);
            (void)pm1_read(M5PM1_REG_PWR_SRC, &pwr_src);
            (void)pm1_read(M5PM1_REG_GPIO_IN, &gpio_in);

            info.valid = true;
            info.vbat_mv = vbat;
            info.vin_mv = vin;
            info.percent = probe_battery_mv_to_pct(vbat);
            info.charging = ((gpio_in & M5PM1_GPIO0_CHG_STAT) == 0);
            info.usb_powered = (vin >= 4300) || ((pwr_src & 0x01U) != 0);
            info.flash_allowed = probe_battery_flash_allowed(&info);
            s_cached = info;
            s_last_ms = now;
        }
    }
    if (!info.valid) {
        info.flash_allowed = true; /* fail-open only if PMIC ADC unavailable */
    }
    *out = info;
}
