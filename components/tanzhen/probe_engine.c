// SPDX-License-Identifier: MIT
#include "probe_engine.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_loader.h"
#include "esp_loader_io.h"

#define FLASH_BLOCK_SIZE 4096

/* ---- Internal state ---------------------------------------------------------------- */
typedef struct {
    esp_loader_port_t base;
    uint64_t timer_end_ms;
} probe_loader_port_t;

static probe_pin_config_t s_pins;
static probe_state_t s_state = PROBE_STATE_CONSOLE;
static probe_target_info_t s_target;
static probe_flash_progress_t s_progress;
static uint64_t s_rx_bytes = 0;
static uint64_t s_tx_bytes = 0;
static char s_last_op[40] = "boot";
static char s_last_error[128] = "";

static esp_loader_t s_loader;
static probe_loader_port_t s_loader_port;
static bool s_loader_inited = false;
static bool s_loader_connected = false;

static char *s_log_ring = NULL;
static size_t s_log_cap = PROBE_LOG_RING_SIZE;
static uint64_t s_log_total = 0; /* monotonic cursor */

uint8_t probe_battery_mv_to_pct(uint16_t mv)
{
    /* Standard 1S LiPo voltage-to-percentage piecewise linear curve (mV -> %). */
    static const struct { uint16_t mv; uint8_t pct; } kCurve[] = {
        {3300,   0},
        {3500,   5},
        {3650,  15},
        {3720,  30},
        {3800,  50},
        {3920,  75},
        {4080,  95},
        {4150, 100},
    };
    if (mv <= kCurve[0].mv) return 0;
    const size_t n = sizeof(kCurve) / sizeof(kCurve[0]);
    if (mv >= kCurve[n - 1].mv) return 100;
    for (size_t i = 1; i < n; ++i) {
        if (mv <= kCurve[i].mv) {
            uint32_t dm = (uint32_t)(kCurve[i].mv - kCurve[i - 1].mv);
            uint32_t dp = (uint32_t)(kCurve[i].pct - kCurve[i - 1].pct);
            uint32_t off = (uint32_t)(mv - kCurve[i - 1].mv);
            return (uint8_t)(kCurve[i - 1].pct + (off * dp + dm / 2U) / dm);
        }
    }
    return 100;
}

/* ---- Helpers ----------------------------------------------------------------------- */
static void set_last_op(const char *op)
{
    probe_hal_lock();
    snprintf(s_last_op, sizeof(s_last_op), "%s", op ? op : "");
    probe_hal_unlock();
}

static void set_error(char *err, size_t err_len, const char *fmt, ...)
{
    char buf[128];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    probe_hal_lock();
    snprintf(s_last_error, sizeof(s_last_error), "%s", buf);
    probe_hal_unlock();

    if (err && err_len > 0) {
        snprintf(err, err_len, "%s", buf);
    }
}

static void clear_error(void)
{
    probe_hal_lock();
    s_last_error[0] = '\0';
    probe_hal_unlock();
}

static void log_ring_append(const uint8_t *data, size_t len)
{
    if (!s_log_ring || !data || len == 0) return;
    probe_hal_lock();
    for (size_t i = 0; i < len; ++i) {
        s_log_ring[s_log_total % s_log_cap] = (char)data[i];
        s_log_total++;
    }
    probe_hal_unlock();
}

static void log_ring_printf(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0) {
        size_t len = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1;
        log_ring_append((const uint8_t *)buf, len);
    }
}

static int check_flash_battery_guard(char *err, size_t err_len)
{
    probe_battery_info_t bat;
    probe_hal_get_battery(&bat);
    if (!probe_battery_flash_allowed(&bat)) {
        set_error(err, err_len,
                  "on battery at %u%% (< %u%%); connect USB power to %s or charge it before flashing",
                  (unsigned)bat.percent, (unsigned)PROBE_MIN_FLASH_BATTERY_PCT, probe_hal_board()->name);
        log_ring_printf("[probe] Blocked flash/erase: on battery at %u%% (%u mV) < %u%%\n",
                        (unsigned)bat.percent, (unsigned)bat.vbat_mv,
                        (unsigned)PROBE_MIN_FLASH_BATTERY_PCT);
        return -1;
    }
    return 0;
}

static const char *chip_to_name(target_chip_t chip)
{
    switch (chip) {
    case ESP8266_CHIP:  return "ESP8266";
    case ESP32_CHIP:    return "ESP32";
    case ESP32S2_CHIP:  return "ESP32-S2";
    case ESP32C3_CHIP:  return "ESP32-C3";
    case ESP32S3_CHIP:  return "ESP32-S3";
    case ESP32C2_CHIP:  return "ESP32-C2";
    case ESP32C5_CHIP:  return "ESP32-C5";
    case ESP32H2_CHIP:  return "ESP32-H2";
    case ESP32C6_CHIP:  return "ESP32-C6";
    case ESP32P4_CHIP:  return "ESP32-P4";
    case ESP32C61_CHIP: return "ESP32-C61";
    case ESP32S31_CHIP: return "ESP32-S31";
    case ESP32H21_CHIP: return "ESP32-H21";
    case ESP32H4_CHIP:  return "ESP32-H4";
    default:            return "UNKNOWN";
    }
}

static const char *loader_err_str(esp_loader_error_t e)
{
    switch (e) {
    case ESP_LOADER_SUCCESS:                 return "ok";
    case ESP_LOADER_ERROR_FAIL:              return "fail";
    case ESP_LOADER_ERROR_TIMEOUT:           return "timeout";
    case ESP_LOADER_ERROR_IMAGE_SIZE:        return "image_size";
    case ESP_LOADER_ERROR_INVALID_MD5:       return "md5_mismatch";
    case ESP_LOADER_ERROR_INVALID_PARAM:     return "invalid_param";
    case ESP_LOADER_ERROR_INVALID_TARGET:    return "invalid_target";
    case ESP_LOADER_ERROR_UNSUPPORTED_CHIP:  return "unsupported_chip";
    case ESP_LOADER_ERROR_UNSUPPORTED_FUNC:  return "unsupported_func";
    case ESP_LOADER_ERROR_INVALID_RESPONSE:  return "invalid_response";
    default:                                 return "loader_error";
    }
}

static uint32_t crc32_le_esp(uint32_t crc, const uint8_t *buf, size_t len)
{
    /* Standard IEEE 802.3 CRC32 used by esp_rom_crc32_le(UINT32_MAX, ...). */
    crc = ~crc;
    for (size_t i = 0; i < len; ++i) {
        crc ^= buf[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 1U) ? ((crc >> 1) ^ 0xEDB88320U) : (crc >> 1);
        }
    }
    return ~crc;
}

static void sha256_to_hex(const uint8_t digest[32], char hex[65])
{
    static const char kHex[] = "0123456789abcdef";
    for (int i = 0; i < 32; ++i) {
        hex[i * 2]     = kHex[(digest[i] >> 4) & 0x0F];
        hex[i * 2 + 1] = kHex[digest[i] & 0x0F];
    }
    hex[64] = '\0';
}

static bool hex_equals_ci(const char *a, const char *b)
{
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

/* ---- esp-serial-flasher custom port vtable ----------------------------------------- */
static esp_loader_error_t port_init(esp_loader_port_t *port)
{
    (void)port;
    probe_hal_uart_set_hiz(false);
    probe_hal_uart_set_baud(115200);
    probe_hal_uart_flush_rx();
    return ESP_LOADER_SUCCESS;
}

static void port_deinit(esp_loader_port_t *port)
{
    (void)port;
}

static void port_enter_bootloader(esp_loader_port_t *port)
{
    (void)port;
    probe_hal_set_boot(true);
    probe_hal_delay_ms(20);
    probe_hal_set_rst(true);
    probe_hal_delay_ms(s_pins.reset_hold_ms ? s_pins.reset_hold_ms : 100);
    probe_hal_set_rst(false);
    probe_hal_delay_ms(s_pins.boot_hold_ms ? s_pins.boot_hold_ms : 60);
    probe_hal_set_boot(false);
    probe_hal_uart_flush_rx();
}

static void port_reset_target(esp_loader_port_t *port)
{
    (void)port;
    probe_hal_set_boot(false);
    probe_hal_set_rst(true);
    probe_hal_delay_ms(s_pins.reset_hold_ms ? s_pins.reset_hold_ms : 100);
    probe_hal_set_rst(false);
}

static void port_start_timer(esp_loader_port_t *port, uint32_t ms)
{
    probe_loader_port_t *p = (probe_loader_port_t *)port;
    p->timer_end_ms = probe_hal_millis() + (uint64_t)ms;
}

static uint32_t port_remaining_time(esp_loader_port_t *port)
{
    probe_loader_port_t *p = (probe_loader_port_t *)port;
    uint64_t now = probe_hal_millis();
    return (now < p->timer_end_ms) ? (uint32_t)(p->timer_end_ms - now) : 0;
}

static void port_delay_ms(esp_loader_port_t *port, uint32_t ms)
{
    (void)port;
    probe_hal_delay_ms(ms);
}

static void port_log(esp_loader_port_t *port, esp_loader_log_level_t level,
                     const char *fmt, va_list args)
{
    (void)port;
    if (level > ESP_LOADER_LOG_WARN) return;
    char buf[160];
    int n = vsnprintf(buf, sizeof(buf), fmt, args);
    if (n > 0) {
        log_ring_printf("[loader] %s\n", buf);
    }
}

static esp_loader_error_t port_change_baud(esp_loader_port_t *port, uint32_t rate)
{
    (void)port;
    return probe_hal_uart_set_baud(rate) == 0 ? ESP_LOADER_SUCCESS : ESP_LOADER_ERROR_FAIL;
}

static esp_loader_error_t port_write(esp_loader_port_t *port, const uint8_t *data,
                                     uint16_t size, uint32_t timeout)
{
    (void)port;
    int wr = probe_hal_uart_write(data, size, timeout);
    if (wr < 0) return ESP_LOADER_ERROR_FAIL;
    if ((uint16_t)wr < size) return ESP_LOADER_ERROR_TIMEOUT;
    probe_hal_lock();
    s_tx_bytes += (uint64_t)wr;
    probe_hal_unlock();
    return ESP_LOADER_SUCCESS;
}

static esp_loader_error_t port_read(esp_loader_port_t *port, uint8_t *data,
                                    uint16_t size, uint32_t timeout)
{
    (void)port;
    size_t got = 0;
    uint64_t deadline = probe_hal_millis() + (uint64_t)timeout;
    while (got < size) {
        uint64_t now = probe_hal_millis();
        uint32_t rem = (now < deadline) ? (uint32_t)(deadline - now) : 0;
        int rd = probe_hal_uart_read(data + got, size - got, rem > 0 ? rem : 1);
        if (rd > 0) {
            got += (size_t)rd;
        } else if (now >= deadline) {
            return ESP_LOADER_ERROR_TIMEOUT;
        }
    }
    probe_hal_lock();
    s_rx_bytes += (uint64_t)got;
    probe_hal_unlock();
    return ESP_LOADER_SUCCESS;
}

static const esp_loader_port_ops_t s_port_ops = {
    .init = port_init,
    .deinit = port_deinit,
    .enter_bootloader = port_enter_bootloader,
    .reset_target = port_reset_target,
    .start_timer = port_start_timer,
    .remaining_time = port_remaining_time,
    .delay_ms = port_delay_ms,
    .log = port_log,
    .log_hex = NULL,
    .change_transmission_rate = port_change_baud,
    .write = port_write,
    .read = port_read,
    .spi_set_cs = NULL,
    .sdio_write = NULL,
    .sdio_read = NULL,
    .sdio_card_init = NULL,
};

/* ---- Public API -------------------------------------------------------------------- */
const char *probe_state_name(probe_state_t st)
{
    switch (st) {
    case PROBE_STATE_IDLE:         return "idle";
    case PROBE_STATE_CONSOLE:      return "console";
    case PROBE_STATE_BOOT_MODE:    return "boot_mode";
    case PROBE_STATE_LOADER_READY: return "loader_ready";
    case PROBE_STATE_FLASHING:     return "flashing";
    case PROBE_STATE_ERROR:        return "error";
    default:                       return "unknown";
    }
}

static void set_default_pins(probe_pin_config_t *cfg)
{
    const probe_board_info_t *board = probe_hal_board();
    memset(cfg, 0, sizeof(*cfg));
    cfg->tx_pin = board->default_tx_pin;
    cfg->rx_pin = board->default_rx_pin;
    cfg->rst_pin = board->default_rst_pin;
    cfg->boot_pin = board->default_boot_pin;
    cfg->pwr_pin = board->default_pwr_pin;
    cfg->console_baud = PROBE_DEFAULT_BAUD;
    cfg->flash_baud = PROBE_DEFAULT_FLASH_BAUD;
    cfg->rst_active_low = true;
    cfg->boot_active_low = true;
    cfg->pwr_active_high = true;
    cfg->reset_hold_ms = 100;
    cfg->boot_hold_ms = 60;
}

static bool validate_pins(const probe_pin_config_t *cfg, char *err, size_t err_len)
{
    if (!cfg) {
        set_error(err, err_len, "null pin config");
        return false;
    }
    int pins[5] = {cfg->tx_pin, cfg->rx_pin, cfg->rst_pin, cfg->boot_pin, cfg->pwr_pin};
    const char *names[5] = {"tx_pin", "rx_pin", "rst_pin", "boot_pin", "pwr_pin"};
    for (int i = 0; i < 5; ++i) {
        if (i == 4 && pins[i] < 0) continue; /* pwr_pin is optional */
        if (!probe_hal_pin_allowed(pins[i])) {
            set_error(err, err_len, "disallowed GPIO %d for %s", pins[i], names[i]);
            return false;
        }
        for (int j = 0; j < i; ++j) {
            if (pins[j] >= 0 && pins[j] == pins[i]) {
                set_error(err, err_len, "duplicate GPIO %d (%s and %s)", pins[i], names[j], names[i]);
                return false;
            }
        }
    }
    if (cfg->console_baud < 9600 || cfg->console_baud > 2000000) {
        set_error(err, err_len, "invalid console_baud %u", (unsigned)cfg->console_baud);
        return false;
    }
    if (cfg->flash_baud < 115200 || cfg->flash_baud > 2000000) {
        set_error(err, err_len, "invalid flash_baud %u", (unsigned)cfg->flash_baud);
        return false;
    }
    return true;
}

int probe_engine_init(void)
{
    s_log_ring = (char *)probe_hal_alloc_large(s_log_cap);
    if (!s_log_ring) { /* No PSRAM: keep a smaller ring in internal RAM. */
        s_log_cap = 16 * 1024;
        s_log_ring = (char *)calloc(1, s_log_cap);
    }
    if (s_log_ring) {
        memset(s_log_ring, 0, s_log_cap);
    }
    s_log_total = 0;
    s_rx_bytes = 0;
    s_tx_bytes = 0;
    memset(&s_target, 0, sizeof(s_target));
    memset(&s_progress, 0, sizeof(s_progress));
    s_loader_port.base.ops = &s_port_ops;
    s_loader_inited = false;
    s_loader_connected = false;

    set_default_pins(&s_pins);
    probe_pin_config_t loaded = s_pins;
    char err[96];
    if (probe_hal_config_load(&loaded) == 0 && validate_pins(&loaded, err, sizeof(err))) {
        s_pins = loaded;
    }
    if (probe_hal_target_configure(&s_pins) != 0) {
        s_state = PROBE_STATE_ERROR;
        return -1;
    }
    s_state = PROBE_STATE_CONSOLE;
    clear_error();
    set_last_op("ready");
    log_ring_printf("[probe] Ready on TX=G%d RX=G%d RST=G%d BOOT=G%d PWR=G%d @ %u\n",
                    s_pins.tx_pin, s_pins.rx_pin, s_pins.rst_pin, s_pins.boot_pin,
                    s_pins.pwr_pin, (unsigned)s_pins.console_baud);
    return 0;
}

void probe_engine_deinit(void)
{
    if (s_loader_inited) {
        esp_loader_deinit(&s_loader);
        s_loader_inited = false;
        s_loader_connected = false;
    }
}

void probe_engine_get_status(probe_status_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    probe_hal_lock();
    out->state = s_state;
    out->pins = s_pins;
    out->target = s_target;
    out->progress = s_progress;
    out->rx_bytes = s_rx_bytes;
    out->tx_bytes = s_tx_bytes;
    out->log_cursor = s_log_total;
    snprintf(out->last_op, sizeof(out->last_op), "%s", s_last_op);
    snprintf(out->last_error, sizeof(out->last_error), "%s", s_last_error);
    probe_hal_unlock();
    out->rst_asserted = probe_hal_get_rst();
    out->boot_asserted = probe_hal_get_boot();
    out->pwr_asserted = probe_hal_get_pwr();
    probe_hal_get_net_info(&out->net);
    probe_hal_get_battery(&out->battery);
}

int probe_engine_set_pins(const probe_pin_config_t *cfg, char *err, size_t err_len)
{
    if (!validate_pins(cfg, err, err_len)) {
        return -1;
    }
    if (probe_hal_target_configure(cfg) != 0) {
        set_error(err, err_len, "failed to apply UART/GPIO pin configuration");
        return -1;
    }
    probe_hal_lock();
    s_pins = *cfg;
    s_loader_connected = false;
    probe_hal_unlock();
    (void)probe_hal_config_save(cfg);
    clear_error();
    set_last_op("set_pins");
    log_ring_printf("[probe] Pins updated: TX=G%d RX=G%d RST=G%d BOOT=G%d PWR=G%d\n",
                    cfg->tx_pin, cfg->rx_pin, cfg->rst_pin, cfg->boot_pin, cfg->pwr_pin);
    return 0;
}

int probe_engine_reset(void)
{
    clear_error();
    set_last_op("reset");
    s_loader_connected = false;
    probe_hal_uart_set_hiz(false);
    probe_hal_uart_set_baud(s_pins.console_baud);
    probe_hal_set_boot(false);
    probe_hal_set_rst(true);
    probe_hal_delay_ms(s_pins.reset_hold_ms ? s_pins.reset_hold_ms : 100);
    probe_hal_set_rst(false);
    probe_hal_lock();
    s_state = PROBE_STATE_CONSOLE;
    s_target.connected = false;
    s_target.stub_active = false;
    s_target.baud_rate = s_pins.console_baud;
    probe_hal_unlock();
    log_ring_printf("[probe] Target hard reset -> console @ %u\n", (unsigned)s_pins.console_baud);
    return 0;
}

int probe_engine_enter_boot(void)
{
    clear_error();
    set_last_op("enter_boot");
    s_loader_connected = false;
    probe_hal_uart_set_hiz(false);
    probe_hal_uart_set_baud(115200);
    port_enter_bootloader(&s_loader_port.base);
    probe_hal_lock();
    s_state = PROBE_STATE_BOOT_MODE;
    s_target.baud_rate = 115200;
    probe_hal_unlock();
    log_ring_printf("[probe] Target entered ROM download mode\n");
    return 0;
}

int probe_engine_power_press(uint32_t duration_ms)
{
    if (s_pins.pwr_pin < 0) return -1;
    if (duration_ms < 50) duration_ms = 50;
    if (duration_ms > 15000) duration_ms = 15000;
    clear_error();
    set_last_op("power_press");
    probe_hal_set_pwr(true);
    probe_hal_delay_ms(duration_ms);
    probe_hal_set_pwr(false);
    log_ring_printf("[probe] POWER key pressed for %u ms\n", (unsigned)duration_ms);
    return 0;
}

int probe_engine_power_cycle(uint32_t off_ms)
{
    if (off_ms < 100) off_ms = 100;
    if (off_ms > 10000) off_ms = 10000;
    clear_error();
    set_last_op("power_cycle");
    s_loader_connected = false;

    /* Put UART/control pins in Hi-Z before cutting power to prevent ESD back-powering. */
    bool had_ext5v = probe_hal_get_ext5v();
    probe_hal_set_boot(false);
    probe_hal_set_rst(false);
    probe_hal_uart_set_hiz(true);

    if (had_ext5v) {
        probe_hal_set_ext5v(false);
    }
    if (s_pins.pwr_pin >= 0) {
        probe_hal_set_pwr(false);
    }
    probe_hal_delay_ms(off_ms);

    if (had_ext5v) {
        probe_hal_set_ext5v(true);
    }
    if (s_pins.pwr_pin >= 0) {
        probe_hal_set_pwr(true);
    }
    probe_hal_delay_ms(80);
    probe_hal_uart_set_hiz(false);
    probe_hal_uart_set_baud(s_pins.console_baud);
    probe_hal_lock();
    s_state = PROBE_STATE_CONSOLE;
    probe_hal_unlock();
    log_ring_printf("[probe] Target power cycled (%u ms off, Hi-Z isolated)\n", (unsigned)off_ms);
    return 0;
}

int probe_engine_set_gpio(int rst, int boot, int pwr)
{
    clear_error();
    set_last_op("set_gpio");
    if (rst >= 0) probe_hal_set_rst(rst != 0);
    if (boot >= 0) probe_hal_set_boot(boot != 0);
    if (pwr >= 0 && s_pins.pwr_pin >= 0) probe_hal_set_pwr(pwr != 0);
    return 0;
}

int probe_engine_set_ext5v(bool enabled)
{
    clear_error();
    set_last_op(enabled ? "ext5v_on" : "ext5v_off");
    int rc = probe_hal_set_ext5v(enabled);
    if (rc == 0) {
        log_ring_printf("[probe] StickS3 EXT_5V output %s\n", enabled ? "ENABLED" : "DISABLED");
    }
    return rc;
}

int probe_engine_connect(bool use_stub, bool enter_boot_first, uint32_t target_baud,
                         probe_target_info_t *out, char *err, size_t err_len)
{
    clear_error();
    set_last_op("probe_connect");

    if (s_loader_inited) {
        esp_loader_deinit(&s_loader);
        s_loader_inited = false;
    }
    s_loader_connected = false;

    esp_loader_error_t rc = esp_loader_init_serial(&s_loader, &s_loader_port.base);
    if (rc != ESP_LOADER_SUCCESS) {
        set_error(err, err_len, "loader init failed: %s", loader_err_str(rc));
        s_state = PROBE_STATE_ERROR;
        return -1;
    }
    s_loader_inited = true;

    esp_loader_connect_args_t args = ESP_LOADER_CONNECT_DEFAULT();
    args.sync_timeout = 200;
    args.trials = enter_boot_first ? 5 : 3;

    if (!enter_boot_first) {
        /* Try syncing directly if target is already in download mode, else enter boot. */
        probe_hal_uart_set_baud(115200);
        probe_hal_uart_flush_rx();
    }

    if (use_stub) {
        rc = esp_loader_connect_with_stub(&s_loader, &args);
    } else {
        rc = esp_loader_connect(&s_loader, &args);
    }
    bool reattached = false;
    if (rc != ESP_LOADER_SUCCESS && use_stub && !enter_boot_first && target_baud > 115200) {
        /* Targets without a wired RST line (StopWatch) keep running the stub from an earlier
         * session, e.g. across a probe reboot. It answers SYNC at the baud it was left at, so
         * re-attach to it there instead of needing a manual re-entry into download mode. */
        probe_hal_uart_set_baud(target_baud);
        probe_hal_uart_flush_rx();
        rc = esp_loader_connect(&s_loader, &args);
        if (rc == ESP_LOADER_SUCCESS) {
            s_loader._stub_running = true; /* private field: no public API to adopt a running stub */
            reattached = true;
        } else {
            probe_hal_uart_set_baud(115200);
        }
    }
    if (rc != ESP_LOADER_SUCCESS) {
        set_error(err, err_len, "target sync failed: %s", loader_err_str(rc));
        probe_hal_lock();
        s_state = PROBE_STATE_ERROR;
        s_target.connected = false;
        probe_hal_unlock();
        return -1;
    }

    target_chip_t chip = esp_loader_get_target(&s_loader);
    uint8_t mac[6] = {0};
    bool has_mac = (esp_loader_read_mac(&s_loader, mac) == ESP_LOADER_SUCCESS);

    uint32_t flash_size = 0;
    if (esp_loader_flash_detect_size(&s_loader, &flash_size) != ESP_LOADER_SUCCESS) {
        flash_size = 0;
    }

    uint32_t active_baud = reattached ? target_baud : 115200;
    if (!reattached && target_baud > 115200 && chip != ESP8266_CHIP) {
        if (esp_loader_change_transmission_rate(&s_loader, target_baud) == ESP_LOADER_SUCCESS) {
            active_baud = target_baud;
        }
    }

    probe_target_info_t info;
    memset(&info, 0, sizeof(info));
    info.connected = true;
    info.stub_active = use_stub;
    info.chip_id = (int)chip;
    snprintf(info.chip_name, sizeof(info.chip_name), "%s", chip_to_name(chip));
    if (has_mac) {
        memcpy(info.mac, mac, 6);
        snprintf(info.mac_str, sizeof(info.mac_str), "%02x:%02x:%02x:%02x:%02x:%02x",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    } else {
        snprintf(info.mac_str, sizeof(info.mac_str), "unknown");
    }
    info.flash_size_bytes = flash_size;
    info.baud_rate = active_baud;

    probe_hal_lock();
    s_target = info;
    s_state = PROBE_STATE_LOADER_READY;
    s_loader_connected = true;
    probe_hal_unlock();

    if (out) *out = info;
    log_ring_printf("[probe] Connected %s MAC=%s flash=%uMB baud=%u%s%s\n",
                    info.chip_name, info.mac_str,
                    (unsigned)(info.flash_size_bytes / (1024U * 1024U)),
                    (unsigned)info.baud_rate,
                    info.stub_active ? " [stub]" : "",
                    reattached ? " (re-attached)" : "");
    return 0;
}

/* True when the current loader session still answers. Targets without a wired RST line
 * (e.g. M5Stack StopWatch) cannot be reset back to the ROM's 115200 sync once the stub
 * runs at a higher baud, so a live session must be reused rather than re-synced. */
static bool loader_session_alive(bool need_stub)
{
    if (!s_loader_connected || (need_stub && !s_target.stub_active)) {
        return false;
    }
    uint8_t mac[6];
    return esp_loader_read_mac(&s_loader, mac) == ESP_LOADER_SUCCESS;
}

static int ensure_loader_connected(bool need_stub, char *err, size_t err_len)
{
    if (s_loader_connected && (!need_stub || s_target.stub_active)) {
        return 0;
    }
    return probe_engine_connect(need_stub, true, s_pins.flash_baud, NULL, err, err_len);
}

int probe_engine_read_flash(uint32_t offset, uint32_t length, uint8_t *out_buf,
                            char *err, size_t err_len)
{
    if (!out_buf || length == 0 || length > 16384) {
        set_error(err, err_len, "read_flash length must be 1..16384");
        return -1;
    }
    clear_error();
    set_last_op("read_flash");
    if (ensure_loader_connected(true, err, err_len) != 0) {
        return -1;
    }
    esp_loader_error_t rc = esp_loader_flash_read(&s_loader, out_buf, offset, length);
    if (rc != ESP_LOADER_SUCCESS) {
        set_error(err, err_len, "flash_read @ 0x%x failed: %s", (unsigned)offset, loader_err_str(rc));
        return -1;
    }
    log_ring_printf("[probe] Read %u bytes @ 0x%x\n", (unsigned)length, (unsigned)offset);
    return 0;
}

static bool decode_ota_entry(const uint8_t sec[32], uint32_t *seq_out, uint32_t *state_out)
{
    uint32_t seq = (uint32_t)sec[0] | ((uint32_t)sec[1] << 8) |
                   ((uint32_t)sec[2] << 16) | ((uint32_t)sec[3] << 24);
    uint32_t state = (uint32_t)sec[24] | ((uint32_t)sec[25] << 8) |
                     ((uint32_t)sec[26] << 16) | ((uint32_t)sec[27] << 24);
    uint32_t stored_crc = (uint32_t)sec[28] | ((uint32_t)sec[29] << 8) |
                          ((uint32_t)sec[30] << 16) | ((uint32_t)sec[31] << 24);
    if (seq == 0xFFFFFFFFU || seq == 0U) {
        return false;
    }
    /* ESP-IDF otadata CRC32 covers the 4-byte ota_seq field initialized with UINT32_MAX. */
    uint32_t calc = crc32_le_esp(0xFFFFFFFFU, sec, 4);
    if (calc != stored_crc) {
        return false;
    }
    *seq_out = seq;
    *state_out = state;
    return true;
}

int probe_engine_read_otadata(uint32_t offset, probe_otadata_info_t *out,
                              char *err, size_t err_len)
{
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    out->offset = offset;
    out->active_slot = -1;
    snprintf(out->active_name, sizeof(out->active_name), "factory");

    uint8_t *buf = (uint8_t *)malloc(8192);
    if (!buf) {
        set_error(err, err_len, "out of memory");
        return -1;
    }
    int rc = probe_engine_read_flash(offset, 8192, buf, err, err_len);
    if (rc != 0) {
        free(buf);
        return -1;
    }
    out->seq0_valid = decode_ota_entry(buf, &out->seq0, &out->state0);
    out->seq1_valid = decode_ota_entry(buf + 4096, &out->seq1, &out->state1);

    uint32_t best_seq = 0;
    if (out->seq0_valid && (!out->seq1_valid || out->seq0 >= out->seq1)) {
        best_seq = out->seq0;
    } else if (out->seq1_valid) {
        best_seq = out->seq1;
    }

    if (best_seq > 0) {
        /* EspHub partition layout: ota_0=launcher_a, ota_1=launcher_b, ota_2=app (3 OTA slots). */
        int slot = (int)((best_seq - 1U) % 3U);
        out->active_slot = slot;
        const char *slot_names[3] = {"ota_0 (launcher_a)", "ota_1 (launcher_b)", "ota_2 (app)"};
        snprintf(out->active_name, sizeof(out->active_name), "%s", slot_names[slot]);
    }
    free(buf);
    set_last_op("read_otadata");
    log_ring_printf("[probe] otadata @ 0x%x -> %s (seq0=%u/%d seq1=%u/%d)\n",
                    (unsigned)offset, out->active_name,
                    (unsigned)out->seq0, out->seq0_valid ? 1 : 0,
                    (unsigned)out->seq1, out->seq1_valid ? 1 : 0);
    return 0;
}

int probe_engine_erase_flash(char *err, size_t err_len)
{
    clear_error();
    set_last_op("erase_flash");
    if (check_flash_battery_guard(err, err_len) != 0) {
        return -1;
    }
    if (ensure_loader_connected(true, err, err_len) != 0) {
        return -1;
    }
    probe_hal_lock();
    s_state = PROBE_STATE_FLASHING;
    s_progress.active = true;
    snprintf(s_progress.phase, sizeof(s_progress.phase), "erase");
    probe_hal_unlock();

    esp_loader_error_t rc = esp_loader_flash_erase(&s_loader);
    probe_hal_lock();
    s_progress.active = false;
    s_state = (rc == ESP_LOADER_SUCCESS) ? PROBE_STATE_LOADER_READY : PROBE_STATE_ERROR;
    probe_hal_unlock();

    if (rc != ESP_LOADER_SUCCESS) {
        set_error(err, err_len, "erase_flash failed: %s", loader_err_str(rc));
        return -1;
    }
    log_ring_printf("[probe] Full flash erased\n");
    return 0;
}

int probe_engine_erase_region(uint32_t offset, uint32_t size, char *err, size_t err_len)
{
    clear_error();
    set_last_op("erase_region");
    if (check_flash_battery_guard(err, err_len) != 0) {
        return -1;
    }
    if ((offset & 0xFFFU) != 0 || size == 0 || (size & 0xFFFU) != 0) {
        set_error(err, err_len, "offset and size must be 4096-byte aligned");
        return -1;
    }
    if (ensure_loader_connected(true, err, err_len) != 0) {
        return -1;
    }
    esp_loader_error_t rc = esp_loader_flash_erase_region(&s_loader, offset, size);
    if (rc != ESP_LOADER_SUCCESS) {
        set_error(err, err_len, "erase_region failed: %s", loader_err_str(rc));
        return -1;
    }
    log_ring_printf("[probe] Erased %u bytes @ 0x%x\n", (unsigned)size, (unsigned)offset);
    return 0;
}

/* Writes len bytes pulled from read_cb at offset (stub loader, 4-byte padded, optional MD5 verify). */
static int flash_from_reader(uint32_t offset, size_t len, probe_read_cb_t read_cb, void *read_ctx,
                             bool verify_md5, const char *label, bool reset_after,
                             char *err, size_t err_len)
{
    if (ensure_loader_connected(true, err, err_len) != 0) {
        return -1;
    }

    uint32_t padded_len = (uint32_t)((len + 3U) & ~3U);
    esp_loader_flash_cfg_t fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    fcfg.offset = offset;
    fcfg.image_size = padded_len;
    fcfg.block_size = FLASH_BLOCK_SIZE;
    fcfg.skip_verify = !verify_md5;

    uint64_t t0 = probe_hal_millis();
    probe_hal_lock();
    s_state = PROBE_STATE_FLASHING;
    s_progress.active = true;
    s_progress.offset = offset;
    s_progress.bytes_done = 0;
    s_progress.bytes_total = (uint32_t)len;
    s_progress.speed_kbps = 0;
    snprintf(s_progress.current_label, sizeof(s_progress.current_label), "%s",
             (label && label[0]) ? label : "image.bin");
    snprintf(s_progress.phase, sizeof(s_progress.phase), "write");
    probe_hal_unlock();

    uint8_t *blk = (uint8_t *)malloc(FLASH_BLOCK_SIZE); /* heap: 4 KB is too much for task stacks */
    esp_loader_error_t rc = blk ? esp_loader_flash_start(&s_loader, &fcfg) : ESP_LOADER_ERROR_FAIL;
    if (rc != ESP_LOADER_SUCCESS) {
        if (blk) {
            set_error(err, err_len, "flash_start @ 0x%x failed: %s", (unsigned)offset, loader_err_str(rc));
        } else {
            set_error(err, err_len, "out of memory for flash block");
        }
        free(blk);
        probe_hal_lock();
        s_progress.active = false;
        s_state = PROBE_STATE_ERROR;
        probe_hal_unlock();
        return -1;
    }

    size_t sent = 0;
    while (sent < len) {
        size_t chunk = len - sent;
        if (chunk > FLASH_BLOCK_SIZE) chunk = FLASH_BLOCK_SIZE;
        for (size_t got = 0; got < chunk;) {
            int r = read_cb(blk + got, chunk - got, read_ctx);
            if (r <= 0) {
                set_error(err, err_len, "image read failed @ 0x%x", (unsigned)(offset + sent + got));
                free(blk);
                probe_hal_lock();
                s_progress.active = false;
                s_state = PROBE_STATE_ERROR;
                probe_hal_unlock();
                return -1;
            }
            got += (size_t)r;
        }
        size_t write_sz = chunk;
        if (sent + chunk == len && (write_sz & 3U) != 0) {
            size_t aligned = (write_sz + 3U) & ~3U;
            memset(blk + write_sz, 0xFF, aligned - write_sz);
            write_sz = aligned;
        }
        rc = esp_loader_flash_write(&s_loader, &fcfg, blk, (uint32_t)write_sz);
        if (rc != ESP_LOADER_SUCCESS) {
            set_error(err, err_len, "flash_write @ 0x%x failed: %s",
                      (unsigned)(offset + sent), loader_err_str(rc));
            free(blk);
            probe_hal_lock();
            s_progress.active = false;
            s_state = PROBE_STATE_ERROR;
            probe_hal_unlock();
            return -1;
        }
        sent += chunk;
        uint64_t dt = probe_hal_millis() - t0;
        probe_hal_lock();
        s_progress.bytes_done = (uint32_t)sent;
        s_progress.speed_kbps = (dt > 0) ? (uint32_t)((sent * 1000ULL) / (dt * 1024ULL)) : 0;
        probe_hal_unlock();
    }
    free(blk);

    probe_hal_lock();
    snprintf(s_progress.phase, sizeof(s_progress.phase), "verify");
    probe_hal_unlock();

    rc = esp_loader_flash_finish(&s_loader, &fcfg);
    if (rc != ESP_LOADER_SUCCESS) {
        set_error(err, err_len, "flash_finish @ 0x%x failed: %s", (unsigned)offset, loader_err_str(rc));
        probe_hal_lock();
        s_progress.active = false;
        s_state = PROBE_STATE_ERROR;
        probe_hal_unlock();
        return -1;
    }

    probe_hal_lock();
    s_progress.active = false;
    snprintf(s_progress.phase, sizeof(s_progress.phase), "done");
    s_state = PROBE_STATE_LOADER_READY;
    probe_hal_unlock();

    log_ring_printf("[probe] Flashed %s (%u B @ 0x%x) OK\n",
                    (label && label[0]) ? label : "image.bin",
                    (unsigned)len, (unsigned)offset);

    if (reset_after) {
        probe_engine_reset();
    }
    return 0;
}

typedef struct {
    const uint8_t *data;
    size_t len;
    size_t pos;
} mem_reader_t;

static int mem_read_cb(uint8_t *buf, size_t len, void *vctx)
{
    mem_reader_t *m = (mem_reader_t *)vctx;
    size_t n = m->len - m->pos;
    if (n > len) n = len;
    memcpy(buf, m->data + m->pos, n);
    m->pos += n;
    return (int)n;
}

int probe_engine_flash_buffer(uint32_t offset, const uint8_t *data, size_t len,
                              bool verify_md5, const char *expected_sha256,
                              const char *label, bool reset_after,
                              char *err, size_t err_len)
{
    if (!data || len == 0) {
        set_error(err, err_len, "empty flash image");
        return -1;
    }
    if ((offset & 3U) != 0) {
        set_error(err, err_len, "offset 0x%x must be 4-byte aligned", (unsigned)offset);
        return -1;
    }
    clear_error();
    set_last_op("flash_buffer");
    if (check_flash_battery_guard(err, err_len) != 0) {
        return -1;
    }

    if (expected_sha256 && expected_sha256[0]) {
        probe_sha256_ctx_t sha;
        uint8_t digest[32];
        char got_hex[65];
        probe_hal_sha256_init(&sha);
        probe_hal_sha256_update(&sha, data, len);
        probe_hal_sha256_final(&sha, digest);
        sha256_to_hex(digest, got_hex);
        if (!hex_equals_ci(got_hex, expected_sha256)) {
            set_error(err, err_len, "sha256 mismatch (got %.12s)", got_hex);
            return -1;
        }
    }

    mem_reader_t reader = {.data = data, .len = len, .pos = 0};
    return flash_from_reader(offset, len, mem_read_cb, &reader, verify_md5, label, reset_after, err, err_len);
}

int probe_engine_flash_reader(uint32_t offset, size_t len, probe_read_cb_t read_cb, void *read_ctx,
                              bool verify_md5, const char *label, bool reset_after,
                              char *err, size_t err_len)
{
    if (!read_cb || len == 0) {
        set_error(err, err_len, "empty flash image");
        return -1;
    }
    if ((offset & 3U) != 0) {
        set_error(err, err_len, "offset 0x%x must be 4-byte aligned", (unsigned)offset);
        return -1;
    }
    clear_error();
    set_last_op("flash_buffer");
    if (check_flash_battery_guard(err, err_len) != 0) {
        return -1;
    }
    return flash_from_reader(offset, len, read_cb, read_ctx, verify_md5, label, reset_after, err, err_len);
}

/* ---- Streaming HTTP -> Flash ------------------------------------------------------- */
#define PROBE_HTTP_ATTEMPTS 4
typedef struct {
    uint32_t offset;
    esp_loader_flash_cfg_t fcfg;
    bool started;
    uint8_t acc[FLASH_BLOCK_SIZE];
    size_t acc_len;
    size_t total_written;
    size_t consumed; /* Body bytes hashed and queued for flashing (survives retries) */
    size_t declared_total;
    uint64_t t0_ms;
    uint64_t last_evt_ms;
    probe_sha256_ctx_t sha;
    bool compute_sha;
    char err[128];
} stream_flash_ctx_t;

static int stream_flash_chunk_cb(const uint8_t *data, size_t len, int total_len, void *vctx)
{
    stream_flash_ctx_t *ctx = (stream_flash_ctx_t *)vctx;
    if (!ctx->started) {
        if (total_len <= 0) {
            snprintf(ctx->err, sizeof(ctx->err), "server did not provide Content-Length");
            return -1;
        }
        ctx->declared_total = (size_t)total_len;
        uint32_t padded = (uint32_t)(((size_t)total_len + 3U) & ~3U);
        memset(&ctx->fcfg, 0, sizeof(ctx->fcfg));
        ctx->fcfg.offset = ctx->offset;
        ctx->fcfg.image_size = padded;
        ctx->fcfg.block_size = FLASH_BLOCK_SIZE;
        ctx->fcfg.skip_verify = false;

        probe_hal_lock();
        s_progress.bytes_total = (uint32_t)total_len;
        s_progress.bytes_done = 0;
        snprintf(s_progress.phase, sizeof(s_progress.phase), "write");
        probe_hal_unlock();

        esp_loader_error_t rc = esp_loader_flash_start(&s_loader, &ctx->fcfg);
        if (rc != ESP_LOADER_SUCCESS) {
            snprintf(ctx->err, sizeof(ctx->err), "flash_start failed: %s", loader_err_str(rc));
            return -1;
        }
        ctx->started = true;
    }

    if (ctx->compute_sha && len > 0) {
        probe_hal_sha256_update(&ctx->sha, data, len);
    }
    ctx->consumed += len;

    size_t off = 0;
    while (off < len) {
        size_t take = FLASH_BLOCK_SIZE - ctx->acc_len;
        if (take > len - off) take = len - off;
        memcpy(ctx->acc + ctx->acc_len, data + off, take);
        ctx->acc_len += take;
        off += take;

        if (ctx->acc_len == FLASH_BLOCK_SIZE) {
            esp_loader_error_t rc = esp_loader_flash_write(&s_loader, &ctx->fcfg, ctx->acc, FLASH_BLOCK_SIZE);
            if (rc != ESP_LOADER_SUCCESS) {
                snprintf(ctx->err, sizeof(ctx->err), "flash_write failed: %s", loader_err_str(rc));
                return -1;
            }
            ctx->total_written += FLASH_BLOCK_SIZE;
            ctx->acc_len = 0;

            uint64_t now = probe_hal_millis();
            uint64_t dt = now - ctx->t0_ms;
            probe_hal_lock();
            s_progress.bytes_done = (uint32_t)ctx->total_written;
            s_progress.speed_kbps = (dt > 0) ? (uint32_t)((ctx->total_written * 1000ULL) / (dt * 1024ULL)) : 0;
            probe_hal_unlock();

            if (now - ctx->last_evt_ms >= 1500) {
                ctx->last_evt_ms = now;
                char ev[160];
                snprintf(ev, sizeof(ev), "{\"offset\":%u,\"done\":%u,\"total\":%u}",
                         (unsigned)ctx->offset, (unsigned)ctx->total_written,
                         (unsigned)ctx->declared_total);
                probe_hal_emit_event("probe_progress", ev);
            }
        }
    }
    return 0;
}

static int flash_one_url_ctx(const probe_plan_file_t *file, uint8_t idx, uint8_t total_files,
                             stream_flash_ctx_t *ctx, char *err, size_t err_len)
{
    if (!file || !file->url[0]) {
        set_error(err, err_len, "missing file url");
        return -1;
    }
    if ((file->offset & 3U) != 0) {
        set_error(err, err_len, "offset 0x%x not 4-byte aligned", (unsigned)file->offset);
        return -1;
    }

    ctx->offset = file->offset;
    ctx->t0_ms = probe_hal_millis();
    ctx->last_evt_ms = ctx->t0_ms;
    ctx->compute_sha = (file->expected_sha256[0] != '\0');
    if (ctx->compute_sha) {
        probe_hal_sha256_init(&ctx->sha);
    }

    probe_hal_lock();
    s_state = PROBE_STATE_FLASHING;
    s_progress.active = true;
    s_progress.file_index = idx;
    s_progress.file_count = total_files;
    s_progress.offset = file->offset;
    s_progress.bytes_done = 0;
    s_progress.bytes_total = 0;
    snprintf(s_progress.current_label, sizeof(s_progress.current_label), "%s",
             file->label[0] ? file->label : "firmware.bin");
    snprintf(s_progress.phase, sizeof(s_progress.phase), "download");
    probe_hal_unlock();

    /* Slow or flaky links (a phone hotspot) stall long enough to time out the read. Keep the
     * flash session, SHA state and pending block, and continue from the bytes already consumed:
     * probe_hal_http_stream() resumes with a Range or skips ahead when the server ignores it. */
    int http_status = 0;
    size_t bytes_read = 0;
    int hrc = -1;
    for (int attempt = 1; attempt <= PROBE_HTTP_ATTEMPTS; ++attempt) {
        if (attempt > 1) {
            log_ring_printf("[probe] Download interrupted at %u/%u B, resuming (attempt %d/%d)\n",
                            (unsigned)ctx->consumed, (unsigned)ctx->declared_total,
                            attempt, PROBE_HTTP_ATTEMPTS);
            probe_hal_delay_ms(2000);
        }
        hrc = probe_hal_http_stream(file->url,
                                    file->auth_header[0] ? file->auth_header : NULL,
                                    ctx->consumed,
                                    stream_flash_chunk_cb, ctx,
                                    &http_status, &bytes_read);
        if (hrc == 0 && ctx->started && ctx->consumed >= ctx->declared_total) break;
        if (hrc == 0 && ctx->started) hrc = -1; /* clean EOF before the declared length */
        /* Flash errors from the callback and HTTP error statuses are final; connection
         * failures (status 0) and interrupted 2xx bodies are retried. */
        if (ctx->err[0] || http_status >= 300) break;
    }
    if (hrc != 0 || !ctx->started) {
        set_error(err, err_len, "%s",
                  ctx->err[0] ? ctx->err : (http_status ? "HTTP download error" : "HTTP stream failed"));
        probe_hal_lock();
        s_progress.active = false;
        snprintf(s_progress.phase, sizeof(s_progress.phase), "error");
        s_state = PROBE_STATE_ERROR;
        probe_hal_unlock();
        return -1;
    }

    if (ctx->acc_len > 0) {
        size_t write_sz = (ctx->acc_len + 3U) & ~3U;
        if (write_sz > ctx->acc_len) {
            memset(ctx->acc + ctx->acc_len, 0xFF, write_sz - ctx->acc_len);
        }
        esp_loader_error_t rc = esp_loader_flash_write(&s_loader, &ctx->fcfg, ctx->acc, (uint32_t)write_sz);
        if (rc != ESP_LOADER_SUCCESS) {
            set_error(err, err_len, "final flash_write failed: %s", loader_err_str(rc));
            probe_hal_lock();
            s_progress.active = false;
            s_state = PROBE_STATE_ERROR;
            probe_hal_unlock();
            return -1;
        }
        ctx->total_written += ctx->acc_len;
        probe_hal_lock();
        s_progress.bytes_done = (uint32_t)ctx->total_written;
        probe_hal_unlock();
    }

    if (ctx->compute_sha) {
        uint8_t digest[32];
        char got_hex[65];
        probe_hal_sha256_final(&ctx->sha, digest);
        sha256_to_hex(digest, got_hex);
        if (!hex_equals_ci(got_hex, file->expected_sha256)) {
            set_error(err, err_len, "sha256 mismatch on %s (got %.12s)",
                      file->label[0] ? file->label : "file", got_hex);
            probe_hal_lock();
            s_progress.active = false;
            s_state = PROBE_STATE_ERROR;
            probe_hal_unlock();
            return -1;
        }
    }

    probe_hal_lock();
    snprintf(s_progress.phase, sizeof(s_progress.phase), "verify");
    probe_hal_unlock();

    esp_loader_error_t rc = esp_loader_flash_finish(&s_loader, &ctx->fcfg);
    if (rc != ESP_LOADER_SUCCESS) {
        set_error(err, err_len, "flash_finish/MD5 failed: %s", loader_err_str(rc));
        probe_hal_lock();
        s_progress.active = false;
        s_state = PROBE_STATE_ERROR;
        probe_hal_unlock();
        return -1;
    }

    log_ring_printf("[probe] Streamed %s (%u B @ 0x%x) verified OK\n",
                    file->label[0] ? file->label : "file",
                    (unsigned)ctx->consumed, (unsigned)file->offset);
    return 0;
}

/* The stream context carries a 4 KB flash block: allocate it so the caller (MQTT worker or httpd
 * task, which also runs the HTTPS client) keeps its stack for TLS. */
static int flash_one_url_internal(const probe_plan_file_t *file, uint8_t idx, uint8_t total_files,
                                  char *err, size_t err_len)
{
    stream_flash_ctx_t *ctx = (stream_flash_ctx_t *)calloc(1, sizeof(*ctx));
    if (!ctx) {
        set_error(err, err_len, "out of memory for stream buffer");
        return -1;
    }
    const int rc = flash_one_url_ctx(file, idx, total_files, ctx, err, err_len);
    free(ctx);
    return rc;
}

/* Shared by flash_url and flash_plan. Takes the file array directly so a single flash_url
 * does not need a full probe_flash_plan_t (~7 KB) on the heap: without PSRAM that RAM is
 * what the download's TLS handshake needs. */
static int flash_files(const probe_plan_file_t *files, int file_count, bool erase_all,
                       bool reset_after, bool use_stub, uint32_t baud_rate,
                       char *err, size_t err_len)
{
    if (!files || file_count <= 0 || file_count > PROBE_MAX_PLAN_FILES) {
        set_error(err, err_len, "invalid flash plan file_count");
        return -1;
    }
    clear_error();
    set_last_op("flash_plan");
    if (check_flash_battery_guard(err, err_len) != 0) {
        return -1;
    }

    uint32_t baud = baud_rate ? baud_rate : s_pins.flash_baud;
    if (!loader_session_alive(use_stub) &&
        probe_engine_connect(use_stub, true, baud, NULL, err, err_len) != 0) {
        return -1;
    }
    if (erase_all) {
        if (probe_engine_erase_flash(err, err_len) != 0) {
            return -1;
        }
    }

    for (int i = 0; i < file_count; ++i) {
        if (flash_one_url_internal(&files[i], (uint8_t)(i + 1),
                                   (uint8_t)file_count, err, err_len) != 0) {
            return -1;
        }
    }

    probe_hal_lock();
    s_progress.active = false;
    snprintf(s_progress.phase, sizeof(s_progress.phase), "done");
    s_state = PROBE_STATE_LOADER_READY;
    probe_hal_unlock();

    probe_hal_emit_event("probe_flash_done", "{\"ok\":true}");

    if (reset_after) {
        probe_engine_reset();
    }
    return 0;
}

int probe_engine_flash_url(const probe_plan_file_t *file, bool erase_all,
                           bool reset_after, bool use_stub, uint32_t baud_rate,
                           char *err, size_t err_len)
{
    return flash_files(file, 1, erase_all, reset_after, use_stub, baud_rate, err, err_len);
}

int probe_engine_flash_plan(const probe_flash_plan_t *plan, char *err, size_t err_len)
{
    if (!plan) {
        set_error(err, err_len, "invalid flash plan file_count");
        return -1;
    }
    return flash_files(plan->files, plan->file_count, plan->erase_all, plan->reset_after,
                       plan->use_stub, plan->baud_rate, err, err_len);
}

/* ---- UART Console & EspHub Serial Protocol ----------------------------------------- */
void probe_engine_poll_uart(void)
{
    if (s_state == PROBE_STATE_FLASHING || s_state == PROBE_STATE_LOADER_READY) {
        return;
    }
    uint8_t buf[256];
    int n = probe_hal_uart_read(buf, sizeof(buf), 0);
    if (n > 0) {
        probe_hal_lock();
        s_rx_bytes += (uint64_t)n;
        probe_hal_unlock();
        log_ring_append(buf, (size_t)n);
    }
}

int probe_engine_serial_write(const uint8_t *data, size_t len)
{
    if (!data || len == 0) return 0;
    if (s_loader_connected) {
        s_loader_connected = false;
        probe_hal_uart_set_baud(s_pins.console_baud);
        probe_hal_lock();
        s_state = PROBE_STATE_CONSOLE;
        probe_hal_unlock();
    }
    int wr = probe_hal_uart_write(data, len, 500);
    if (wr > 0) {
        probe_hal_lock();
        s_tx_bytes += (uint64_t)wr;
        probe_hal_unlock();
    }
    return wr;
}

int probe_engine_serial_cmd(const char *line, const char *expect_prefix,
                            uint32_t timeout_ms, char *out_reply, size_t out_reply_len)
{
    if (!line) return -1;
    clear_error();
    set_last_op("serial_cmd");

    if (s_loader_connected) {
        s_loader_connected = false;
        probe_hal_uart_set_baud(s_pins.console_baud);
        probe_hal_lock();
        s_state = PROBE_STATE_CONSOLE;
        probe_hal_unlock();
    }

    /* Drain stale RX before sending command. */
    probe_engine_poll_uart();

    size_t line_len = strlen(line);
    if (line_len > 0) {
        if (probe_engine_serial_write((const uint8_t *)line, line_len) < 0) return -1;
    }
    if (line_len == 0 || line[line_len - 1] != '\n') {
        const uint8_t nl = '\n';
        if (probe_engine_serial_write(&nl, 1) < 0) return -1;
    }

    if (!out_reply || out_reply_len == 0) return 0;
    out_reply[0] = '\0';

    if (timeout_ms == 0) timeout_ms = 1500;
    uint64_t deadline = probe_hal_millis() + (uint64_t)timeout_ms;
    size_t prefix_len = expect_prefix ? strlen(expect_prefix) : 0;

    /* Heap, not stack: this runs on the MQTT worker and httpd tasks (see probe_hal_note_task_stack). */
    const size_t cur_cap = 640;
    char *cur_line = (char *)malloc(cur_cap);
    if (!cur_line) {
        set_error(NULL, 0, "serial_cmd: out of memory");
        return -1;
    }
    size_t cur_len = 0;
    size_t all_len = 0;
    int rc = -2; /* -2: still waiting */

    while (rc == -2 && probe_hal_millis() < deadline) {
        uint8_t rx[128];
        int n = probe_hal_uart_read(rx, sizeof(rx), 25);
        if (n <= 0) continue;

        probe_hal_lock();
        s_rx_bytes += (uint64_t)n;
        probe_hal_unlock();
        log_ring_append(rx, (size_t)n);

        for (int i = 0; i < n; ++i) {
            char c = (char)rx[i];
            if (c == '\r') continue;
            if (c == '\n') {
                cur_line[cur_len] = '\0';
                if (prefix_len > 0) {
                    if (strncmp(cur_line, expect_prefix, prefix_len) == 0) {
                        snprintf(out_reply, out_reply_len, "%s", cur_line);
                        rc = 0;
                        break;
                    }
                } else if (cur_len > 0) {
                    if (all_len + cur_len + 2 < out_reply_len) {
                        if (all_len > 0) out_reply[all_len++] = '\n';
                        memcpy(out_reply + all_len, cur_line, cur_len);
                        all_len += cur_len;
                        out_reply[all_len] = '\0';
                    }
                    /* Short idle settle after receiving non-prefixed CLI output. */
                    uint64_t settle = probe_hal_millis() + 180;
                    if (settle < deadline) deadline = settle;
                }
                cur_len = 0;
            } else if (cur_len < cur_cap - 1) {
                cur_line[cur_len++] = c;
            }
        }
    }
    free(cur_line);

    if (rc == 0) return 0;
    if (prefix_len > 0) {
        set_error(NULL, 0, "serial_cmd timed out waiting for '%s'", expect_prefix);
        return -1;
    }
    return 0;
}

int probe_engine_eh_wifi(const char *json_payload, uint32_t timeout_ms,
                         char *out_json, size_t out_json_len)
{
    if (!json_payload || !out_json || out_json_len == 0) return -1;
    const size_t cap = 640;
    char *cmd = (char *)malloc(cap * 2); /* cmd + reply, heap to keep the caller's stack small */
    if (!cmd) return -1;
    char *reply = cmd + cap;
    snprintf(cmd, cap, "EH-WIFI %s", json_payload);
    if (timeout_ms == 0) timeout_ms = 6000;
    int rc = probe_engine_serial_cmd(cmd, "EH-WIFI ", timeout_ms, reply, cap);
    if (rc == 0) {
        snprintf(out_json, out_json_len, "%s", reply + 8); /* strip "EH-WIFI " */
        set_last_op("eh_wifi");
    }
    free(cmd);
    return rc == 0 ? 0 : -1;
}

size_t probe_engine_logs_read(uint64_t after_cursor, char *out, size_t max_len,
                              uint64_t *out_next_cursor, bool *out_truncated)
{
    if (!out || max_len == 0) return 0;
    probe_hal_lock();
    uint64_t total = s_log_total;
    uint64_t oldest = (total > s_log_cap) ? (total - s_log_cap) : 0;
    bool trunc = false;
    uint64_t start = after_cursor;
    if (start < oldest) {
        start = oldest;
        trunc = true;
    }
    if (start > total) {
        start = total;
    }
    size_t avail = (size_t)(total - start);
    size_t take = avail < (max_len - 1) ? avail : (max_len - 1);
    for (size_t i = 0; i < take; ++i) {
        out[i] = s_log_ring[(start + i) % s_log_cap];
    }
    out[take] = '\0';
    uint64_t next = start + take;
    probe_hal_unlock();

    if (out_next_cursor) *out_next_cursor = next;
    if (out_truncated) *out_truncated = trunc;
    return take;
}

void probe_engine_logs_clear(void)
{
    probe_hal_lock();
    if (s_log_ring) memset(s_log_ring, 0, s_log_cap);
    s_log_total = 0;
    probe_hal_unlock();
}

int probe_engine_logs_tail_lines(char lines[][48], int max_lines)
{
    if (!lines || max_lines <= 0) return 0;
    char tail[1024];
    probe_hal_lock();
    uint64_t total = s_log_total;
    size_t want = (total < sizeof(tail) - 1) ? (size_t)total : (sizeof(tail) - 1);
    uint64_t start = total - want;
    for (size_t i = 0; i < want; ++i) {
        tail[i] = s_log_ring[(start + i) % s_log_cap];
    }
    tail[want] = '\0';
    probe_hal_unlock();

    /* Split tail into lines and keep the last max_lines non-empty lines. */
    char tmp[32][48];
    char cur[48];
    int count = 0;
    size_t col = 0;
    for (size_t i = 0; i <= want; ++i) {
        char c = tail[i];
        if (c == '\r') continue;
        if (c == '\n' || c == '\0') {
            if (col > 0) {
                cur[col] = '\0';
                if (count < 32) {
                    memcpy(tmp[count++], cur, col + 1);
                } else {
                    memmove(tmp[0], tmp[1], sizeof(tmp[0]) * 31);
                    memcpy(tmp[31], cur, col + 1);
                }
                col = 0;
            }
        } else if (col < 47 && (unsigned char)c >= 0x20 && (unsigned char)c < 0x7F) {
            cur[col++] = c;
        }
    }

    int start_idx = (count > max_lines) ? (count - max_lines) : 0;
    int out_n = count - start_idx;
    for (int i = 0; i < out_n; ++i) {
        memcpy(lines[i], tmp[start_idx + i], 48);
    }
    return out_n;
}
