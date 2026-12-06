// SPDX-License-Identifier: MIT
/* Seeed Studio XIAO ESP32-S3 board layer: headless, user LED on GPIO21, control pins on D0-D10.
 *
 * XIAO silkscreen -> GPIO: D0=1 D1=2 D2=3 D3=4 D4=5 D5=6 D6=43(TX) D7=44(RX) D8=7 D9=8 D10=9.
 * There is no LCD, battery gauge, or switchable 5 V rail: the Web Console / MQTT / CLI are the UI,
 * and the user LED shows probe state. */
#include "probe_hal.h"

#include <string.h>
#include "driver/gpio.h"
#include "esp_log.h"

static const char *TAG = "probe_xiao";

#define XIAO_LED_GPIO GPIO_NUM_21 /* Orange user LED, active-low */

static const probe_board_info_t s_board = {
    .id = "seeed-studio/xiao-esp32-s3",
    .name = "Seeed Studio XIAO ESP32-S3",
    .pin_header = "D0-D10",
    .pin_hint = "1=D0 2=D1 3=D2 4=D3 5=D4 6=D5 43=D6 44=D7 7=D8 8=D9 9=D10",
    .has_display = false,
    .has_battery = false,
    .has_ext5v = false,
    .default_tx_pin = 5,   /* D4 */
    .default_rx_pin = 4,   /* D3 */
    .default_rst_pin = 6,  /* D5 */
    .default_boot_pin = 7, /* D8 */
    .default_pwr_pin = 8,  /* D9 */
    .page_key = NULL,
    .wiring_title = NULL,
    .wiring_caption = NULL,
    .gnd_label = "GND",
};

static bool s_led_ready = false;
static int s_led_level = -1;

const probe_board_info_t *probe_hal_board(void)
{
    return &s_board;
}

static void led_set(bool on)
{
    if (!s_led_ready) return;
    int level = on ? 0 : 1;
    if (level != s_led_level) {
        gpio_set_level(XIAO_LED_GPIO, level);
        s_led_level = level;
    }
}

void probe_hal_check_bootloader_key(void)
{
    /* No held-key recovery: BOOT is strapping pin GPIO0. Use EspHub bootloader_enter instead. */
}

int probe_hal_board_init(void)
{
    const gpio_config_t led_io = {
        .pin_bit_mask = 1ULL << XIAO_LED_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    if (gpio_config(&led_io) == ESP_OK) {
        s_led_ready = true;
        led_set(false);
    } else {
        ESP_LOGW(TAG, "user LED (GPIO %d) unavailable", (int)XIAO_LED_GPIO);
    }
    ESP_LOGI(TAG, "XIAO ESP32-S3: headless, control pins on %s", s_board.pin_header);
    return 0;
}

bool probe_hal_pin_allowed(int gpio)
{
    /* XIAO ESP32-S3 header D0-D10. GPIO0 (BOOT), GPIO21 (LED) and PSRAM/flash pins are excluded. */
    switch (gpio) {
    case 1: case 2: case 3: case 4: case 5: case 6:
    case 7: case 8: case 9: case 43: case 44:
        return true;
    default:
        return false;
    }
}

const char *probe_hal_pin_label(int gpio)
{
    switch (gpio) {
    case 1:  return "D0";
    case 2:  return "D1";
    case 3:  return "D2";
    case 4:  return "D3";
    case 5:  return "D4";
    case 6:  return "D5";
    case 43: return "D6";
    case 44: return "D7";
    case 7:  return "D8";
    case 8:  return "D9";
    case 9:  return "D10";
    default: return "";
    }
}

int probe_hal_set_ext5v(bool enabled)
{
    (void)enabled;
    return -1;
}

bool probe_hal_get_ext5v(void)
{
    return false;
}

probe_px_t *probe_hal_canvas(void)
{
    return NULL;
}

void probe_hal_present(void)
{
}

void probe_hal_toggle_flip(void)
{
}

bool probe_hal_key1_pressed(void) { return false; }
bool probe_hal_key2_pressed(void) { return false; }

void probe_hal_indicate(bool online, bool busy, bool error)
{
    const uint64_t t = probe_hal_millis();
    bool on;
    if (busy) {
        on = (t / 100U) % 2U == 0;          /* 5 Hz: flash / erase job running */
    } else if (error) {
        const uint64_t ph = t % 1500U;      /* Double blip: last operation failed */
        on = ph < 100U || (ph >= 250U && ph < 350U);
    } else if (online) {
        on = true;                           /* Solid: Wi-Fi + EspHub connected */
    } else {
        on = (t % 1000U) < 500U;             /* 1 Hz: waiting for Wi-Fi / EspHub */
    }
    led_set(on);
}

void probe_hal_get_battery(probe_battery_info_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->flash_allowed = true; /* No battery gauge on XIAO: never block flashing. */
}
