// SPDX-License-Identifier: MIT
/* M5Stack Cardputer-Adv board layer: ST7789V2 LCD, TCA8418 keyboard, battery ADC, EXT 2.54-14P + Grove pins.
 *
 * Stamp-S3A (ESP32-S3FN8) has no PSRAM, so the LCD is fed in row bands from the 240x135 canvas
 * instead of a second full-frame DMA buffer.
 *
 * EXT 2.54-14P (silkscreen pin -> GPIO): 1=G3 3=G4 5=G6 7=G40 9=G14 11=G39 13=G5 (left),
 * 2=5VIN 4=GND 6=5VOUT 8=G8 10=G9 12=G13 14=G15 (right). G8/G9 are the internal I2C bus
 * (keyboard, codec, IMU) and G14/G39/G40 the microSD SPI bus, so they are not offered.
 * Grove HY2.0-4P: G2 (yellow), G1 (white). */
#include "probe_hal.h"

#include <string.h>
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/spi_master.h"
#include "driver/usb_serial_jtag.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "eh_agent_ext.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_rom_sys.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "probe_cardputer";

/* ST7789V2 1.14" 135x240 portrait panel, mounted landscape above the keyboard. */
#define LCD_GPIO_MOSI 35
#define LCD_GPIO_SCLK 36
#define LCD_GPIO_CS   37
#define LCD_GPIO_DC   34
#define LCD_GPIO_RST  33
#define LCD_GPIO_BL   38
#define LCD_NATIVE_W  135
#define LCD_NATIVE_H  240
#define LCD_GAP_X     52
#define LCD_GAP_Y     40
#define LCD_SPI_HZ    (40 * 1000 * 1000)
#define LCD_BAND_ROWS 16 /* native rows per DMA band: 135 x 16 x 2 B = 4320 B */

/* TCA8418 keyboard controller on the internal I2C bus (shared with ES8311 and BMI270). */
#define KB_I2C_SDA        8
#define KB_I2C_SCL        9
#define KB_INT_GPIO       11
#define KB_I2C_FREQ_HZ    400000
#define TCA8418_ADDR      0x34
#define TCA_REG_CFG       0x01
#define TCA_REG_INT_STAT  0x02
#define TCA_REG_KEY_EVENT 0x04
#define TCA_CFG_KE_IEN    0x01
#define TCA_CFG_OVR_IEN   0x08
#define TCA_INT_OVR_FLOW  0x08
#define TCA_INT_ALL       0x1F

/* TCA8418 event codes of the page keys (M5Cardputer 7x8 matrix wiring: code = row*10 + col + 1). */
#define KB_EVT_TAB   2
#define KB_EVT_ENTER 67
#define KB_EVT_SPACE 68

/* Battery: 1:2 divider into ADC1 channel 9 (GPIO10). */
#define BAT_ADC_UNIT    ADC_UNIT_1
#define BAT_ADC_CHANNEL ADC_CHANNEL_9
#define BAT_ADC_RATIO   2
#define BAT_ADC_SAMPLES 8

static i2c_master_bus_handle_t s_i2c_bus;
static i2c_master_dev_handle_t s_kb_dev;
static uint8_t s_page_keys_down; /* bit0 Tab, bit1 Enter, bit2 Space */
static bool s_page_key_tapped;   /* a page key went down since the last probe_hal_key1_pressed() */
static esp_lcd_panel_handle_t s_panel;
static probe_px_t *s_canvas;
static uint16_t *s_band[2];
static unsigned s_band_next;
static adc_oneshot_unit_handle_t s_adc;
static adc_cali_handle_t s_adc_cali;

static const probe_board_info_t s_board = {
    .id = "m5stack/cardputer-adv",
    .name = "M5Stack Cardputer-Adv",
    .pin_header = "EXT 2.54-14P + Grove",
    .pin_hint = "3=E1 4=E3 6=E5 13=E12 5=E13 15=E14 (EXT) 2,1 (Grove)",
    .has_display = true,
    .has_battery = true,
    .has_ext5v = false,
    .default_tx_pin = 13,  /* EXT 12 (UART_TX) */
    .default_rx_pin = 15,  /* EXT 14 (UART_RX) */
    .default_rst_pin = 5,  /* EXT 13 */
    .default_boot_pin = 4, /* EXT 3 */
    .default_pwr_pin = 6,  /* EXT 5 */
    .page_key = "TAB",
    .wiring_title = "EXT PINS",
    .wiring_caption = "Cardputer EXT -> Target",
    .gnd_label = "E4",
};

const probe_board_info_t *probe_hal_board(void)
{
    return &s_board;
}

/* ---- Boot-time recovery key ------------------------------------------------------------
 * Hold the top-left Esc ('`' / '~') key while powering on or pressing RST to return to the EspHub
 * Launcher (same behaviour as awesome-m5stack-cardputer). Runs before the board init, so it talks
 * to the TCA8418 with a minimal open-drain bit-bang I2C on G8/G9 and releases the pins afterwards;
 * the i2c_master driver claims them later in init_keyboard(). */

#define RK_I2C_SDA                  GPIO_NUM_8
#define RK_I2C_SCL                  GPIO_NUM_9
#define RK_TCA_ROW_STATUS           0x14
#define RK_TCA_COL_OUTPUT           0x18
#define RK_TCA_ROW_KEYPAD           0x1D
#define RK_TCA_COL_KEYPAD           0x1E
#define RK_TCA_ROW_DIRECTION        0x23
#define RK_TCA_COL_DIRECTION        0x24
#define RK_TCA_ROW_DEBOUNCE_DISABLE 0x29
#define RK_TCA_ROW_PULL_DISABLE     0x2C
#define RK_TCA_ESC_BIT              0x01 /* Esc = matrix (R0, C0) */

static void rk_delay(void)
{
    esp_rom_delay_us(5);
}

static void rk_start(void)
{
    gpio_set_level(RK_I2C_SDA, 1);
    gpio_set_level(RK_I2C_SCL, 1);
    rk_delay();
    gpio_set_level(RK_I2C_SDA, 0);
    rk_delay();
    gpio_set_level(RK_I2C_SCL, 0);
    rk_delay();
}

static void rk_stop(void)
{
    gpio_set_level(RK_I2C_SDA, 0);
    rk_delay();
    gpio_set_level(RK_I2C_SCL, 1);
    rk_delay();
    gpio_set_level(RK_I2C_SDA, 1);
    rk_delay();
}

static bool rk_write_byte(uint8_t byte)
{
    for (int i = 7; i >= 0; --i) {
        gpio_set_level(RK_I2C_SDA, (byte >> i) & 1);
        rk_delay();
        gpio_set_level(RK_I2C_SCL, 1);
        rk_delay();
        gpio_set_level(RK_I2C_SCL, 0);
        rk_delay();
    }
    gpio_set_level(RK_I2C_SDA, 1); /* release SDA for ACK */
    rk_delay();
    gpio_set_level(RK_I2C_SCL, 1);
    rk_delay();
    const bool ack = gpio_get_level(RK_I2C_SDA) == 0;
    gpio_set_level(RK_I2C_SCL, 0);
    rk_delay();
    return ack;
}

static uint8_t rk_read_byte(bool send_ack)
{
    uint8_t val = 0;
    gpio_set_level(RK_I2C_SDA, 1);
    for (int i = 7; i >= 0; --i) {
        rk_delay();
        gpio_set_level(RK_I2C_SCL, 1);
        rk_delay();
        if (gpio_get_level(RK_I2C_SDA)) val |= (uint8_t)(1U << i);
        gpio_set_level(RK_I2C_SCL, 0);
    }
    gpio_set_level(RK_I2C_SDA, send_ack ? 0 : 1);
    rk_delay();
    gpio_set_level(RK_I2C_SCL, 1);
    rk_delay();
    gpio_set_level(RK_I2C_SCL, 0);
    gpio_set_level(RK_I2C_SDA, 1);
    rk_delay();
    return val;
}

static bool rk_write_reg(uint8_t reg, uint8_t val)
{
    rk_start();
    const bool ok = rk_write_byte((uint8_t)(TCA8418_ADDR << 1)) && rk_write_byte(reg) && rk_write_byte(val);
    rk_stop();
    return ok;
}

static bool rk_read_reg(uint8_t reg, uint8_t *out)
{
    rk_start();
    bool ok = rk_write_byte((uint8_t)(TCA8418_ADDR << 1)) && rk_write_byte(reg);
    if (!ok) {
        rk_stop();
        return false;
    }
    rk_start();
    ok = rk_write_byte((uint8_t)((TCA8418_ADDR << 1) | 1));
    if (ok) *out = rk_read_byte(false);
    rk_stop();
    return ok;
}

static bool rk_esc_held(void)
{
    const gpio_config_t io = {
        .pin_bit_mask = (1ULL << RK_I2C_SDA) | (1ULL << RK_I2C_SCL),
        .mode = GPIO_MODE_INPUT_OUTPUT_OD,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    if (gpio_config(&io) != ESP_OK) return false;
    gpio_set_level(RK_I2C_SDA, 1);
    gpio_set_level(RK_I2C_SCL, 1);
    esp_rom_delay_us(20);

    /* Recover the bus in case RST hit mid-transaction while the TCA8418 held SDA low. */
    if (gpio_get_level(RK_I2C_SDA) == 0) {
        for (int i = 0; i < 9 && gpio_get_level(RK_I2C_SDA) == 0; ++i) {
            gpio_set_level(RK_I2C_SCL, 0);
            rk_delay();
            gpio_set_level(RK_I2C_SCL, 1);
            rk_delay();
        }
        rk_stop();
    }

    /* Drive only C0 low and read R0 with its pull-up enabled. With GPIO debounce enabled the
     * TCA8418's GPIO_DAT_STAT can return the default value until it sees an edge. */
    struct {
        uint8_t reg;
        uint8_t scan_value;
        uint8_t saved_value;
    } scan[] = {
        {RK_TCA_ROW_KEYPAD, 0, 0},
        {RK_TCA_COL_KEYPAD, 0, 0},
        {RK_TCA_ROW_DIRECTION, 0, 0},
        {RK_TCA_ROW_PULL_DISABLE, 0, 0},
        {RK_TCA_ROW_DEBOUNCE_DISABLE, RK_TCA_ESC_BIT, 0},
        {RK_TCA_COL_OUTPUT, 0, 0},
        {RK_TCA_COL_DIRECTION, RK_TCA_ESC_BIT, 0},
    };
    const unsigned count = sizeof(scan) / sizeof(scan[0]);
    unsigned restore_count = 0;
    bool ok = true;
    for (unsigned i = 0; i < count; ++i) {
        if (!rk_read_reg(scan[i].reg, &scan[i].saved_value)) {
            ok = false;
            break;
        }
        ++restore_count;
        if (!rk_write_reg(scan[i].reg, scan[i].scan_value)) {
            ok = false;
            break;
        }
    }

    uint8_t rows = 0xFF;
    bool held = false;
    if (ok) {
        esp_rom_delay_us(50);
        ok = rk_read_reg(RK_TCA_ROW_STATUS, &rows);
        held = ok && !(rows & RK_TCA_ESC_BIT);
    }
    /* Software debounce only when the key is already down, so normal boots are not delayed. */
    for (int i = 0; held && i < 5; ++i) {
        vTaskDelay(pdMS_TO_TICKS(10));
        ok = rk_read_reg(RK_TCA_ROW_STATUS, &rows);
        held = ok && !(rows & RK_TCA_ESC_BIT);
    }

    while (restore_count > 0) {
        --restore_count;
        if (!rk_write_reg(scan[restore_count].reg, scan[restore_count].saved_value)) ok = false;
    }
    gpio_reset_pin(RK_I2C_SDA);
    gpio_reset_pin(RK_I2C_SCL);
    if (!ok) ESP_LOGW(TAG, "TCA8418 Esc scan failed");
    return ok && held;
}

/* Boot the EspHub Launcher slot directly (launcher_a / launcher_b, preferring the recorded one). */
static esp_err_t rk_enter_launcher(void)
{
    char saved[17] = {0};
    const esp_err_t read = eh_nvs_get_str(EH_KEY_LSLOT, saved, sizeof(saved));
    const bool prefer_b = read == ESP_OK && strcmp(saved, "launcher_b") == 0;
    ESP_LOGI(TAG, "Launcher slot record: %s",
             read == ESP_OK && (prefer_b || strcmp(saved, "launcher_a") == 0)
                 ? saved
                 : esp_err_to_name(read == ESP_OK ? ESP_ERR_INVALID_STATE : read));

    esp_err_t err = eh_nvs_set_u8(EH_KEY_HOLD, 1);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot set launcher hold flag: %s", esp_err_to_name(err));
        return err;
    }
    for (unsigned i = 0; i < 2; ++i) {
        const bool use_b = (i == 0) == prefer_b;
        const char *label = use_b ? "launcher_b" : "launcher_a";
        const esp_partition_t *slot = esp_partition_find_first(
            ESP_PARTITION_TYPE_APP, use_b ? ESP_PARTITION_SUBTYPE_APP_OTA_1 : ESP_PARTITION_SUBTYPE_APP_OTA_0, label);
        if (!slot) {
            ESP_LOGW(TAG, "Launcher partition %s not found", label);
            err = ESP_ERR_NOT_FOUND;
            continue;
        }
        err = esp_ota_set_boot_partition(slot);
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "Selected %s at 0x%lx; restarting", label, (unsigned long)slot->address);
            vTaskDelay(pdMS_TO_TICKS(200));
            esp_restart();
        }
        ESP_LOGW(TAG, "Cannot boot %s: %s", label, esp_err_to_name(err));
        if (err != ESP_ERR_OTA_VALIDATE_FAILED) break;
    }
    const esp_err_t clear = eh_nvs_erase(EH_KEY_HOLD);
    if (clear != ESP_OK) ESP_LOGW(TAG, "Cannot clear launcher hold flag: %s", esp_err_to_name(clear));
    return err;
}

void probe_hal_check_bootloader_key(void)
{
    if (!rk_esc_held()) return;
    ESP_LOGW(TAG, "Bootloader key (Esc/'`') held at boot; entering EspHub Launcher");
    esp_err_t err = eh_nvs_init();
    if (err == ESP_OK) err = rk_enter_launcher();
    if (err != ESP_OK) ESP_LOGE(TAG, "Launcher switch failed: %s", esp_err_to_name(err));
}

/* ---- Keyboard ------------------------------------------------------------------------ */

static esp_err_t kb_write(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = {reg, val};
    return i2c_master_transmit(s_kb_dev, buf, sizeof(buf), 50);
}

static esp_err_t kb_read(uint8_t reg, uint8_t *val)
{
    return i2c_master_transmit_receive(s_kb_dev, &reg, 1, val, 1, 50);
}

static void kb_drain(void)
{
    uint8_t ev = 0;
    for (int i = 0; i < 10 && kb_read(TCA_REG_KEY_EVENT, &ev) == ESP_OK && ev; ++i) {
    }
}

static esp_err_t init_keyboard(void)
{
    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = KB_I2C_SDA,
        .scl_io_num = KB_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags = {.enable_internal_pullup = true},
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_cfg, &s_i2c_bus), TAG, "i2c bus");

    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = TCA8418_ADDR,
        .scl_speed_hz = KB_I2C_FREQ_HZ,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_i2c_bus, &dev_cfg, &s_kb_dev), TAG, "add tca8418");

    /* 7 rows x 8 columns keypad, GPIO inputs, debounce and pull-ups enabled (M5Cardputer layout). */
    static const uint8_t regs[][2] = {
        {TCA_REG_CFG, 0x00},
        {0x23, 0x00}, {0x24, 0x00}, {0x25, 0x00}, /* GPIO_DIR1..3 */
        {0x1D, 0x7F}, {0x1E, 0xFF}, {0x1F, 0x00}, /* KP_GPIO1..3: R0-R6, C0-C7 */
        {0x29, 0x00}, {0x2A, 0x00}, {0x2B, 0x00}, /* DEBOUNCE_DIS1..3 */
        {0x2C, 0x00}, {0x2D, 0x00}, {0x2E, 0x00}, /* GPIO_PULL1..3 */
    };
    for (size_t i = 0; i < sizeof(regs) / sizeof(regs[0]); ++i) {
        ESP_RETURN_ON_ERROR(kb_write(regs[i][0], regs[i][1]), TAG, "tca8418 reg 0x%02x", regs[i][0]);
    }
    kb_drain();
    ESP_RETURN_ON_ERROR(kb_write(TCA_REG_INT_STAT, TCA_INT_ALL), TAG, "tca8418 int clear");
    ESP_RETURN_ON_ERROR(kb_write(TCA_REG_CFG, TCA_CFG_KE_IEN | TCA_CFG_OVR_IEN), TAG, "tca8418 cfg");

    const gpio_config_t int_io = {
        .pin_bit_mask = 1ULL << KB_INT_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    return gpio_config(&int_io);
}

static void kb_poll(void)
{
    if (!s_kb_dev || gpio_get_level(KB_INT_GPIO) != 0) return; /* INT is active-low */

    uint8_t stat = 0;
    if (kb_read(TCA_REG_INT_STAT, &stat) != ESP_OK) return;
    if (stat & TCA_INT_OVR_FLOW) {
        /* Events were lost: start over with no keys held. */
        kb_drain();
        s_page_keys_down = 0;
    } else {
        uint8_t ev = 0;
        for (int i = 0; i < 10 && kb_read(TCA_REG_KEY_EVENT, &ev) == ESP_OK && ev; ++i) {
            uint8_t bit = 0;
            switch (ev & 0x7F) {
            case KB_EVT_TAB:   bit = 0x01; break;
            case KB_EVT_ENTER: bit = 0x02; break;
            case KB_EVT_SPACE: bit = 0x04; break;
            default: break;
            }
            if (ev & 0x80) {
                s_page_keys_down |= bit;
                s_page_key_tapped |= (bit != 0);
            } else {
                s_page_keys_down &= (uint8_t)~bit;
            }
        }
    }
    (void)kb_write(TCA_REG_INT_STAT, TCA_INT_ALL);
}

/* ---- LCD ----------------------------------------------------------------------------- */

static esp_err_t init_lcd(void)
{
    /* The canvas is read by the UI and the band converter only, so plain internal RAM is fine. */
    s_canvas = (probe_px_t *)heap_caps_malloc(PROBE_CANVAS_W * PROBE_CANVAS_H * sizeof(probe_px_t), MALLOC_CAP_8BIT);
    const size_t band_bytes = LCD_NATIVE_W * LCD_BAND_ROWS * sizeof(uint16_t);
    s_band[0] = (uint16_t *)heap_caps_malloc(band_bytes, MALLOC_CAP_DMA);
    s_band[1] = (uint16_t *)heap_caps_malloc(band_bytes, MALLOC_CAP_DMA);
    ESP_RETURN_ON_FALSE(s_canvas && s_band[0] && s_band[1], ESP_ERR_NO_MEM, TAG, "fb alloc");
    memset(s_canvas, 0, PROBE_CANVAS_W * PROBE_CANVAS_H * sizeof(probe_px_t));

    const spi_bus_config_t bus_cfg = {
        .mosi_io_num = LCD_GPIO_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = LCD_GPIO_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = (int)band_bytes,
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

    /* G38 is the EN pin of the Stamp-S3A's backlight load switch (AW35122, as on StampS3), not an
     * LED. The switch soft-starts, so kHz PWM on EN leaves it half on and the panel visibly flickers.
     * Drive it fully on instead. */
    const gpio_config_t bl_io = {
        .pin_bit_mask = 1ULL << LCD_GPIO_BL,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&bl_io), TAG, "backlight gpio");
    ESP_RETURN_ON_ERROR(gpio_set_level(LCD_GPIO_BL, 1), TAG, "backlight on");
    return ESP_OK;
}

/* ---- Battery ------------------------------------------------------------------------- */

static void init_battery_adc(void)
{
    const adc_oneshot_unit_init_cfg_t unit_cfg = {.unit_id = BAT_ADC_UNIT};
    if (adc_oneshot_new_unit(&unit_cfg, &s_adc) != ESP_OK) {
        s_adc = NULL;
        ESP_LOGW(TAG, "battery ADC unavailable");
        return;
    }
    const adc_oneshot_chan_cfg_t chan_cfg = {.atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12};
    const adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id = BAT_ADC_UNIT,
        .chan = BAT_ADC_CHANNEL,
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_12,
    };
    if (adc_oneshot_config_channel(s_adc, BAT_ADC_CHANNEL, &chan_cfg) != ESP_OK ||
        adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_adc_cali) != ESP_OK) {
        ESP_LOGW(TAG, "battery ADC calibration unavailable");
        s_adc_cali = NULL;
    }
}

int probe_hal_board_init(void)
{
    if (init_keyboard() != ESP_OK) {
        /* The probe still works from the Web Console / MQTT without the page key. */
        ESP_LOGW(TAG, "TCA8418 keyboard init failed");
        s_kb_dev = NULL;
    }
    init_battery_adc();
    if (init_lcd() != ESP_OK) return -1;
    return 0;
}

bool probe_hal_pin_allowed(int gpio)
{
    /* EXT 2.54-14P free pins (G3, G4, G5, G6, G13, G15) + Grove (G1, G2). */
    switch (gpio) {
    case 1: case 2: case 3: case 4: case 5: case 6:
    case 13: case 15:
        return true;
    default:
        return false;
    }
}

const char *probe_hal_pin_label(int gpio)
{
    switch (gpio) {
    case 3:  return "E1";
    case 4:  return "E3";
    case 6:  return "E5";
    case 13: return "E12";
    case 5:  return "E13";
    case 15: return "E14";
    case 1:  case 2: return "GRV";
    default: return "";
    }
}

int probe_hal_set_ext5v(bool enabled)
{
    (void)enabled;
    return -1; /* EXT 5VOUT is not switchable from the ESP32-S3. */
}

bool probe_hal_get_ext5v(void)
{
    return false;
}

probe_px_t *probe_hal_canvas(void)
{
    return s_canvas;
}

void probe_hal_present(void)
{
    if (!s_panel || !s_canvas) return;
    /* Same transpose as the StickS3 layer: native row r = canvas column x, native column
     * c = 134 - canvas row y, which is the upright landscape view above the keyboard.
     * esp_lcd waits for the previous band's DMA before sending the next band's address
     * window, so alternating two buffers never overwrites one that is still in flight. */
    for (int r0 = 0; r0 < LCD_NATIVE_H; r0 += LCD_BAND_ROWS) {
        uint16_t *band = s_band[s_band_next];
        s_band_next ^= 1U;
        for (int r = 0; r < LCD_BAND_ROWS; ++r) {
            const probe_px_t *src = s_canvas + (r0 + r);
            uint16_t *dst = band + r * LCD_NATIVE_W;
            for (int c = 0; c < LCD_NATIVE_W; ++c) {
                dst[c] = PROBE_PX_TO_RGB565(src[(LCD_NATIVE_W - 1 - c) * PROBE_CANVAS_W]);
            }
        }
        esp_lcd_panel_draw_bitmap(s_panel, 0, r0, LCD_NATIVE_W, r0 + LCD_BAND_ROWS, band);
    }
}

void probe_hal_toggle_flip(void)
{
    /* Fixed orientation: the screen always sits above the keyboard. */
}

bool probe_hal_key1_pressed(void)
{
    /* Report a tap that was pressed and released between two polls as one press. */
    kb_poll();
    bool pressed = s_page_keys_down != 0 || s_page_key_tapped;
    s_page_key_tapped = false;
    return pressed;
}

bool probe_hal_key2_pressed(void)
{
    return false;
}

void probe_hal_indicate(bool online, bool busy, bool error)
{
    /* Cardputer-Adv shows state on the LCD. */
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
    if (s_adc && s_adc_cali) {
        int sum_mv = 0, n = 0;
        for (int i = 0; i < BAT_ADC_SAMPLES; ++i) {
            int raw = 0, mv = 0;
            if (adc_oneshot_read(s_adc, BAT_ADC_CHANNEL, &raw) == ESP_OK &&
                adc_cali_raw_to_voltage(s_adc_cali, raw, &mv) == ESP_OK) {
                sum_mv += mv;
                ++n;
            }
        }
        int vbat = n ? (sum_mv / n) * BAT_ADC_RATIO : 0;
        /* Below 2.5 V the board can only be running from USB (power switch off or cell absent). */
        if (vbat >= 2500 && vbat < 4600) {
            info.valid = true;
            info.vbat_mv = (uint16_t)vbat;
            info.percent = probe_battery_mv_to_pct((uint16_t)vbat);
            /* The board has no VBUS-sense or charger-status line. A USB host (computer) is detected
             * from USB Serial/JTAG SOF packets; a USB charger or power bank cannot be detected. */
            info.usb_powered = usb_serial_jtag_is_connected();
            info.flash_allowed = probe_battery_flash_allowed(&info);
            s_cached = info;
            s_last_ms = now;
        }
    }
    if (!info.valid) {
        info.flash_allowed = true; /* fail-open only if the battery cannot be measured */
    }
    *out = info;
}
