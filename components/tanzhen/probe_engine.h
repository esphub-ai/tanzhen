// SPDX-License-Identifier: MIT
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "probe_hal.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PROBE_LOG_RING_SIZE   (64 * 1024) /* in PSRAM; 16 KB in internal RAM on boards without PSRAM */
#define PROBE_MAX_PLAN_FILES  8

typedef enum {
    PROBE_STATE_IDLE = 0,
    PROBE_STATE_CONSOLE,
    PROBE_STATE_BOOT_MODE,
    PROBE_STATE_LOADER_READY,
    PROBE_STATE_FLASHING,
    PROBE_STATE_ERROR,
} probe_state_t;

typedef struct {
    bool connected;
    bool stub_active;
    int chip_id;
    char chip_name[24];
    uint8_t mac[6];
    char mac_str[18];
    uint32_t flash_size_bytes;
    uint32_t baud_rate;
} probe_target_info_t;

typedef struct {
    uint32_t offset;
    bool seq0_valid;
    bool seq1_valid;
    uint32_t seq0;
    uint32_t seq1;
    uint32_t state0;
    uint32_t state1;
    int active_slot;         /* -1=factory/none, 0=ota_0, 1=ota_1, 2=ota_2, ... */
    char active_name[24];    /* e.g. "ota_0 (launcher_a)", "ota_2 (app)", "factory" */
} probe_otadata_info_t;

typedef struct {
    bool active;
    uint8_t file_index;
    uint8_t file_count;
    uint32_t offset;
    uint32_t bytes_done;
    uint32_t bytes_total;
    uint32_t speed_kbps;
    char current_label[48];
    char phase[32];          /* "connect", "erase", "write", "verify", "done", "error" */
} probe_flash_progress_t;

typedef struct {
    uint32_t offset;
    char url[512];
    char auth_header[256];
    char expected_sha256[65]; /* optional 64-char hex */
    char label[48];
} probe_plan_file_t;

typedef struct {
    bool erase_all;
    bool reset_after;
    bool use_stub;
    uint32_t baud_rate;       /* 0 = use config flash_baud */
    int file_count;
    probe_plan_file_t files[PROBE_MAX_PLAN_FILES];
} probe_flash_plan_t;

typedef struct {
    probe_state_t state;
    probe_pin_config_t pins;
    probe_target_info_t target;
    probe_flash_progress_t progress;
    probe_net_info_t net;
    probe_battery_info_t battery;
    bool rst_asserted;
    bool boot_asserted;
    bool pwr_asserted;
    uint64_t rx_bytes;
    uint64_t tx_bytes;
    uint64_t log_cursor;
    char last_op[40];
    char last_error[128];
} probe_status_t;

/* Lifecycle */
int probe_engine_init(void);
void probe_engine_deinit(void);

/* Status & Pin Config */
void probe_engine_get_status(probe_status_t *out);
const char *probe_state_name(probe_state_t st);
int probe_engine_set_pins(const probe_pin_config_t *cfg, char *err, size_t err_len);

/* GPIO / Power controls */
int probe_engine_reset(void);
int probe_engine_enter_boot(void);
int probe_engine_power_press(uint32_t duration_ms);
int probe_engine_power_cycle(uint32_t off_ms);
int probe_engine_set_gpio(int rst, int boot, int pwr); /* -1=unchanged, 0=release, 1=assert */
int probe_engine_set_ext5v(bool enabled);

/* esp-serial-flasher ROM / Stub operations */
int probe_engine_connect(bool use_stub, bool enter_boot_first, uint32_t target_baud,
                         probe_target_info_t *out, char *err, size_t err_len);
int probe_engine_read_flash(uint32_t offset, uint32_t length, uint8_t *out_buf,
                            char *err, size_t err_len);
int probe_engine_read_otadata(uint32_t offset, probe_otadata_info_t *out,
                              char *err, size_t err_len);
int probe_engine_erase_flash(char *err, size_t err_len);
int probe_engine_erase_region(uint32_t offset, uint32_t size, char *err, size_t err_len);
int probe_engine_flash_buffer(uint32_t offset, const uint8_t *data, size_t len,
                              bool verify_md5, const char *expected_sha256,
                              const char *label, bool reset_after,
                              char *err, size_t err_len);
/* Streaming variant for boards without PSRAM: read_cb fills up to len bytes of the image and
 * returns how many it wrote (>0), or <=0 on error. The image is written as it arrives. */
typedef int (*probe_read_cb_t)(uint8_t *buf, size_t len, void *ctx);
int probe_engine_flash_reader(uint32_t offset, size_t len, probe_read_cb_t read_cb, void *read_ctx,
                              bool verify_md5, const char *label, bool reset_after,
                              char *err, size_t err_len);
int probe_engine_flash_url(const probe_plan_file_t *file, bool erase_all,
                           bool reset_after, bool use_stub, uint32_t baud_rate,
                           char *err, size_t err_len);
int probe_engine_flash_plan(const probe_flash_plan_t *plan, char *err, size_t err_len);

/* Target UART Console & EspHub Serial Protocol (EH-WIFI / Launcher CLI) */
void probe_engine_poll_uart(void);
int probe_engine_serial_write(const uint8_t *data, size_t len);
int probe_engine_serial_cmd(const char *line, const char *expect_prefix,
                            uint32_t timeout_ms, char *out_reply, size_t out_reply_len);
int probe_engine_eh_wifi(const char *json_payload, uint32_t timeout_ms,
                         char *out_json, size_t out_json_len);

/* Ring-buffered UART log reader (cursor-based, safe across wraparound). */
size_t probe_engine_logs_read(uint64_t after_cursor, char *out, size_t max_len,
                              uint64_t *out_next_cursor, bool *out_truncated);
void probe_engine_logs_clear(void);
/* Copy last N lines (for LCD serial monitor page). Returns number of lines written. */
int probe_engine_logs_tail_lines(char lines[][48], int max_lines);

#ifdef __cplusplus
}
#endif
