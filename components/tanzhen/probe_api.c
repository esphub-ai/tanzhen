// SPDX-License-Identifier: MIT
#include "probe_api.h"
#include "probe_engine.h"
#include "probe_hal.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"

/* ---- Base64 / Hex helpers ---------------------------------------------------------- */
static int b64_val(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static uint8_t *b64_decode(const char *in, size_t *out_len)
{
    if (!in || !out_len) return NULL;
    size_t len = strlen(in);
    uint8_t *out = (uint8_t *)malloc((len * 3) / 4 + 4);
    if (!out) return NULL;
    size_t oi = 0;
    int val = 0, valb = -8;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)in[i];
        if (isspace(c)) continue;
        if (c == '=') break;
        int d = b64_val(c);
        if (d < 0) {
            free(out);
            return NULL;
        }
        val = (val << 6) + d;
        valb += 6;
        if (valb >= 0) {
            out[oi++] = (uint8_t)((val >> valb) & 0xFF);
            valb -= 8;
        }
    }
    *out_len = oi;
    return out;
}

static char *hex_encode(const uint8_t *data, size_t len)
{
    static const char kHex[] = "0123456789abcdef";
    char *out = (char *)malloc(len * 2 + 1);
    if (!out) return NULL;
    for (size_t i = 0; i < len; ++i) {
        out[i * 2]     = kHex[(data[i] >> 4) & 0x0F];
        out[i * 2 + 1] = kHex[data[i] & 0x0F];
    }
    out[len * 2] = '\0';
    return out;
}

/* Parse uint32 from JSON number or hex/dec string ("0xf000" or 61440). */
static bool json_get_u32(const cJSON *obj, const char *key, uint32_t *out)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!item) return false;
    if (cJSON_IsNumber(item) && item->valuedouble >= 0) {
        *out = (uint32_t)item->valuedouble;
        return true;
    }
    if (cJSON_IsString(item) && item->valuestring && item->valuestring[0]) {
        char *end = NULL;
        unsigned long v = strtoul(item->valuestring, &end, 0);
        if (end && *end == '\0') {
            *out = (uint32_t)v;
            return true;
        }
    }
    return false;
}

static int json_get_int(const cJSON *obj, const char *key, int def)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsNumber(item) ? item->valueint : def;
}

static bool json_get_bool(const cJSON *obj, const char *key, bool def)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsBool(item)) return cJSON_IsTrue(item);
    return def;
}

static void add_pins_json(cJSON *parent, const probe_pin_config_t *p)
{
    cJSON *o = cJSON_AddObjectToObject(parent, "pins");
    cJSON_AddNumberToObject(o, "tx", p->tx_pin);
    cJSON_AddNumberToObject(o, "rx", p->rx_pin);
    cJSON_AddNumberToObject(o, "rst", p->rst_pin);
    cJSON_AddNumberToObject(o, "boot", p->boot_pin);
    cJSON_AddNumberToObject(o, "pwr", p->pwr_pin);
    cJSON_AddNumberToObject(o, "console_baud", p->console_baud);
    cJSON_AddNumberToObject(o, "flash_baud", p->flash_baud);
    cJSON_AddBoolToObject(o, "rst_active_low", p->rst_active_low);
    cJSON_AddBoolToObject(o, "boot_active_low", p->boot_active_low);
    cJSON_AddBoolToObject(o, "pwr_active_high", p->pwr_active_high);
    cJSON_AddNumberToObject(o, "reset_hold_ms", p->reset_hold_ms);
    cJSON_AddNumberToObject(o, "boot_hold_ms", p->boot_hold_ms);
}

static void add_target_json(cJSON *parent, const probe_target_info_t *t)
{
    cJSON *o = cJSON_AddObjectToObject(parent, "target");
    cJSON_AddBoolToObject(o, "connected", t->connected);
    cJSON_AddBoolToObject(o, "stub", t->stub_active);
    cJSON_AddStringToObject(o, "chip", t->chip_name[0] ? t->chip_name : "none");
    cJSON_AddStringToObject(o, "mac", t->mac_str[0] ? t->mac_str : "");
    cJSON_AddNumberToObject(o, "flash_bytes", (double)t->flash_size_bytes);
    cJSON_AddNumberToObject(o, "baud", (double)t->baud_rate);
}

static cJSON *build_status_object(bool compact)
{
    probe_status_t st;
    probe_engine_get_status(&st);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "state", probe_state_name(st.state));
    cJSON_AddStringToObject(root, "last_op", st.last_op);
    if (st.last_error[0]) {
        cJSON_AddStringToObject(root, "last_error", st.last_error);
    }
    add_target_json(root, &st.target);

    cJSON *gpio = cJSON_AddObjectToObject(root, "gpio");
    cJSON_AddBoolToObject(gpio, "rst", st.rst_asserted);
    cJSON_AddBoolToObject(gpio, "boot", st.boot_asserted);
    cJSON_AddBoolToObject(gpio, "pwr", st.pwr_asserted);
    cJSON_AddBoolToObject(gpio, "ext_5v", st.net.ext_5v_enabled);

    cJSON *bat = cJSON_AddObjectToObject(root, "battery");
    cJSON_AddBoolToObject(bat, "valid", st.battery.valid);
    cJSON_AddNumberToObject(bat, "percent", st.battery.percent);
    cJSON_AddNumberToObject(bat, "vbat_mv", st.battery.vbat_mv);
    cJSON_AddNumberToObject(bat, "vin_mv", st.battery.vin_mv);
    cJSON_AddBoolToObject(bat, "charging", st.battery.charging);
    cJSON_AddBoolToObject(bat, "usb", st.battery.usb_powered);
    cJSON_AddBoolToObject(bat, "flash_allowed", st.battery.flash_allowed);
    cJSON_AddNumberToObject(bat, "min_flash_pct", PROBE_MIN_FLASH_BATTERY_PCT);

    cJSON *prog = cJSON_AddObjectToObject(root, "progress");
    cJSON_AddBoolToObject(prog, "active", st.progress.active);
    cJSON_AddStringToObject(prog, "phase", st.progress.phase);
    cJSON_AddNumberToObject(prog, "file_index", st.progress.file_index);
    cJSON_AddNumberToObject(prog, "file_count", st.progress.file_count);
    cJSON_AddNumberToObject(prog, "offset", (double)st.progress.offset);
    cJSON_AddNumberToObject(prog, "done", (double)st.progress.bytes_done);
    cJSON_AddNumberToObject(prog, "total", (double)st.progress.bytes_total);
    cJSON_AddNumberToObject(prog, "kbps", (double)st.progress.speed_kbps);
    if (st.progress.current_label[0]) {
        cJSON_AddStringToObject(prog, "label", st.progress.current_label);
    }

    cJSON_AddNumberToObject(root, "rx_bytes", (double)st.rx_bytes);
    cJSON_AddNumberToObject(root, "tx_bytes", (double)st.tx_bytes);
    cJSON_AddNumberToObject(root, "log_cursor", (double)st.log_cursor);

    if (!compact) {
        const probe_board_info_t *bd = probe_hal_board();
        cJSON *board = cJSON_AddObjectToObject(root, "board");
        cJSON_AddStringToObject(board, "id", bd->id);
        cJSON_AddStringToObject(board, "name", bd->name);
        cJSON_AddStringToObject(board, "pin_header", bd->pin_header);
        cJSON_AddStringToObject(board, "pin_hint", bd->pin_hint);
        cJSON_AddBoolToObject(board, "display", bd->has_display);
        cJSON_AddBoolToObject(board, "battery", bd->has_battery);
        cJSON_AddBoolToObject(board, "ext5v", bd->has_ext5v);
        add_pins_json(root, &st.pins);
        cJSON *net = cJSON_AddObjectToObject(root, "net");
        cJSON_AddBoolToObject(net, "wifi", st.net.wifi_connected);
        cJSON_AddBoolToObject(net, "hub", st.net.hub_connected);
        cJSON_AddBoolToObject(net, "tunnel", st.net.tunnel_active);
        cJSON_AddStringToObject(net, "ip", st.net.ip_addr);
        cJSON_AddStringToObject(net, "ssid", st.net.ssid);
    }
    probe_mem_stats_t mem;
    probe_hal_get_mem_stats(&mem);
    cJSON *m = cJSON_AddObjectToObject(root, "mem");
    cJSON_AddNumberToObject(m, "heap_free", mem.heap_free);
    cJSON_AddNumberToObject(m, "heap_min", mem.heap_min_free);
    cJSON_AddNumberToObject(m, "heap_largest", mem.heap_largest);
    cJSON_AddNumberToObject(m, "stack_min_mqtt", mem.stack_min_mqtt);
    cJSON_AddNumberToObject(m, "stack_min_web", mem.stack_min_web);
    return root;
}

char *probe_api_status_json(void)
{
    cJSON *obj = build_status_object(false);
    char *s = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    return s;
}

static char *finish_json(cJSON *obj, bool compact_mqtt)
{
    char *s = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (compact_mqtt && s && strlen(s) > 1000) {
        free(s);
        s = strdup("{\"ok\":true,\"truncated\":true,\"hint\":\"use HTTP API for full response\"}");
    }
    return s;
}

static char *error_json(const char *op, const char *msg)
{
    cJSON *res = cJSON_CreateObject();
    cJSON_AddBoolToObject(res, "ok", false);
    if (op) cJSON_AddStringToObject(res, "op", op);
    cJSON_AddStringToObject(res, "error", msg ? msg : "error");
    return finish_json(res, false);
}

static char *api_dispatch_impl(const char *json_in, bool compact_mqtt);

char *probe_api_dispatch(const char *json_in, bool compact_mqtt)
{
    char *res = api_dispatch_impl(json_in, compact_mqtt);
    probe_hal_note_task_stack();
    return res;
}

static char *api_dispatch_impl(const char *json_in, bool compact_mqtt)
{
    if (!json_in || !json_in[0]) {
        return error_json(NULL, "empty request");
    }
    cJSON *req = cJSON_Parse(json_in);
    if (!cJSON_IsObject(req)) {
        cJSON_Delete(req);
        return error_json(NULL, "invalid JSON object");
    }

    const char *op_raw = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(req, "op"));
    if (!op_raw || !op_raw[0]) {
        cJSON_Delete(req);
        return error_json(NULL, "missing op");
    }
    char op[32];
    snprintf(op, sizeof(op), "%s", op_raw);

    char err[128] = "";
    cJSON *res = NULL;

    if (strcmp(op, "status") == 0 || strcmp(op, "info") == 0) {
        res = build_status_object(compact_mqtt);
        cJSON_AddStringToObject(res, "op", op);
    } else if (strcmp(op, "pins") == 0) {
        probe_status_t st;
        probe_engine_get_status(&st);
        probe_pin_config_t cfg = st.pins;
        bool modifying = false;
        const char *keys[] = {"tx", "rx", "rst", "boot", "pwr", "console_baud", "flash_baud",
                              "rst_active_low", "boot_active_low", "pwr_active_high",
                              "reset_hold_ms", "boot_hold_ms"};
        for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
            if (cJSON_GetObjectItemCaseSensitive(req, keys[i])) {
                modifying = true;
                break;
            }
        }
        if (modifying) {
            cfg.tx_pin = json_get_int(req, "tx", cfg.tx_pin);
            cfg.rx_pin = json_get_int(req, "rx", cfg.rx_pin);
            cfg.rst_pin = json_get_int(req, "rst", cfg.rst_pin);
            cfg.boot_pin = json_get_int(req, "boot", cfg.boot_pin);
            cfg.pwr_pin = json_get_int(req, "pwr", cfg.pwr_pin);
            uint32_t v = 0;
            if (json_get_u32(req, "console_baud", &v)) cfg.console_baud = v;
            if (json_get_u32(req, "flash_baud", &v)) cfg.flash_baud = v;
            cfg.rst_active_low = json_get_bool(req, "rst_active_low", cfg.rst_active_low);
            cfg.boot_active_low = json_get_bool(req, "boot_active_low", cfg.boot_active_low);
            cfg.pwr_active_high = json_get_bool(req, "pwr_active_high", cfg.pwr_active_high);
            cfg.reset_hold_ms = (uint16_t)json_get_int(req, "reset_hold_ms", cfg.reset_hold_ms);
            cfg.boot_hold_ms = (uint16_t)json_get_int(req, "boot_hold_ms", cfg.boot_hold_ms);
            if (probe_engine_set_pins(&cfg, err, sizeof(err)) != 0) {
                cJSON_Delete(req);
                return error_json(op, err);
            }
        }
        probe_engine_get_status(&st);
        res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "ok", true);
        cJSON_AddStringToObject(res, "op", op);
        add_pins_json(res, &st.pins);
    } else if (strcmp(op, "reset") == 0) {
        probe_engine_reset();
        res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "ok", true);
        cJSON_AddStringToObject(res, "op", op);
        cJSON_AddStringToObject(res, "state", "console");
    } else if (strcmp(op, "enter_boot") == 0) {
        probe_engine_enter_boot();
        res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "ok", true);
        cJSON_AddStringToObject(res, "op", op);
        cJSON_AddStringToObject(res, "state", "boot_mode");
    } else if (strcmp(op, "power_press") == 0) {
        uint32_t ms = 300;
        json_get_u32(req, "duration_ms", &ms);
        if (probe_engine_power_press(ms) != 0) {
            cJSON_Delete(req);
            return error_json(op, "pwr_pin is disabled");
        }
        res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "ok", true);
        cJSON_AddStringToObject(res, "op", op);
        cJSON_AddNumberToObject(res, "duration_ms", (double)ms);
    } else if (strcmp(op, "power_cycle") == 0) {
        uint32_t ms = 800;
        json_get_u32(req, "off_ms", &ms);
        probe_engine_power_cycle(ms);
        res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "ok", true);
        cJSON_AddStringToObject(res, "op", op);
        cJSON_AddNumberToObject(res, "off_ms", (double)ms);
    } else if (strcmp(op, "gpio") == 0) {
        int rst = -1, boot = -1, pwr = -1;
        const cJSON *jr = cJSON_GetObjectItemCaseSensitive(req, "rst");
        const cJSON *jb = cJSON_GetObjectItemCaseSensitive(req, "boot");
        const cJSON *jp = cJSON_GetObjectItemCaseSensitive(req, "pwr");
        if (cJSON_IsBool(jr)) rst = cJSON_IsTrue(jr) ? 1 : 0;
        else if (cJSON_IsNumber(jr)) rst = jr->valueint ? 1 : 0;
        if (cJSON_IsBool(jb)) boot = cJSON_IsTrue(jb) ? 1 : 0;
        else if (cJSON_IsNumber(jb)) boot = jb->valueint ? 1 : 0;
        if (cJSON_IsBool(jp)) pwr = cJSON_IsTrue(jp) ? 1 : 0;
        else if (cJSON_IsNumber(jp)) pwr = jp->valueint ? 1 : 0;
        probe_engine_set_gpio(rst, boot, pwr);
        res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "ok", true);
        cJSON_AddStringToObject(res, "op", op);
        cJSON_AddBoolToObject(res, "rst", probe_hal_get_rst());
        cJSON_AddBoolToObject(res, "boot", probe_hal_get_boot());
        cJSON_AddBoolToObject(res, "pwr", probe_hal_get_pwr());
    } else if (strcmp(op, "ext5v") == 0) {
        if (!probe_hal_board()->has_ext5v) {
            cJSON_Delete(req);
            return error_json(op, "EXT_5V rail not available on this board");
        }
        bool en = json_get_bool(req, "enabled", false);
        if (probe_engine_set_ext5v(en) != 0) {
            cJSON_Delete(req);
            return error_json(op, "failed to toggle EXT_5V");
        }
        res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "ok", true);
        cJSON_AddStringToObject(res, "op", op);
        cJSON_AddBoolToObject(res, "enabled", probe_hal_get_ext5v());
    } else if (strcmp(op, "probe") == 0) {
        bool use_stub = json_get_bool(req, "stub", true);
        bool enter_boot = json_get_bool(req, "enter_boot", true);
        uint32_t baud = 0;
        json_get_u32(req, "baud", &baud);
        if (baud == 0) {
            probe_status_t st;
            probe_engine_get_status(&st);
            baud = st.pins.flash_baud;
        }
        probe_target_info_t info;
        if (probe_engine_connect(use_stub, enter_boot, baud, &info, err, sizeof(err)) != 0) {
            cJSON_Delete(req);
            return error_json(op, err);
        }
        res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "ok", true);
        cJSON_AddStringToObject(res, "op", op);
        add_target_json(res, &info);
    } else if (strcmp(op, "read_otadata") == 0) {
        uint32_t offset = 0xf000;
        json_get_u32(req, "offset", &offset);
        probe_otadata_info_t ota;
        if (probe_engine_read_otadata(offset, &ota, err, sizeof(err)) != 0) {
            cJSON_Delete(req);
            return error_json(op, err);
        }
        res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "ok", true);
        cJSON_AddStringToObject(res, "op", op);
        cJSON_AddNumberToObject(res, "offset", (double)ota.offset);
        cJSON_AddBoolToObject(res, "seq0_valid", ota.seq0_valid);
        cJSON_AddNumberToObject(res, "seq0", (double)ota.seq0);
        cJSON_AddNumberToObject(res, "state0", (double)ota.state0);
        cJSON_AddBoolToObject(res, "seq1_valid", ota.seq1_valid);
        cJSON_AddNumberToObject(res, "seq1", (double)ota.seq1);
        cJSON_AddNumberToObject(res, "state1", (double)ota.state1);
        cJSON_AddNumberToObject(res, "active_slot", ota.active_slot);
        cJSON_AddStringToObject(res, "active_name", ota.active_name);
    } else if (strcmp(op, "read_flash") == 0) {
        uint32_t offset = 0, length = 64;
        if (!json_get_u32(req, "offset", &offset) || !json_get_u32(req, "length", &length)) {
            cJSON_Delete(req);
            return error_json(op, "offset and length required");
        }
        uint32_t max_len = compact_mqtt ? 256 : 4096;
        if (length == 0 || length > max_len) {
            snprintf(err, sizeof(err), "length must be 1..%u", (unsigned)max_len);
            cJSON_Delete(req);
            return error_json(op, err);
        }
        uint8_t *buf = (uint8_t *)malloc(length);
        if (!buf) {
            cJSON_Delete(req);
            return error_json(op, "out of memory");
        }
        if (probe_engine_read_flash(offset, length, buf, err, sizeof(err)) != 0) {
            free(buf);
            cJSON_Delete(req);
            return error_json(op, err);
        }
        char *hex = hex_encode(buf, length);
        free(buf);
        res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "ok", true);
        cJSON_AddStringToObject(res, "op", op);
        cJSON_AddNumberToObject(res, "offset", (double)offset);
        cJSON_AddNumberToObject(res, "length", (double)length);
        cJSON_AddStringToObject(res, "hex", hex ? hex : "");
        free(hex);
    } else if (strcmp(op, "erase_flash") == 0) {
        if (probe_engine_erase_flash(err, sizeof(err)) != 0) {
            cJSON_Delete(req);
            return error_json(op, err);
        }
        res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "ok", true);
        cJSON_AddStringToObject(res, "op", op);
    } else if (strcmp(op, "erase_region") == 0) {
        uint32_t offset = 0, size = 0;
        if (!json_get_u32(req, "offset", &offset) || !json_get_u32(req, "size", &size)) {
            cJSON_Delete(req);
            return error_json(op, "offset and size required");
        }
        if (probe_engine_erase_region(offset, size, err, sizeof(err)) != 0) {
            cJSON_Delete(req);
            return error_json(op, err);
        }
        res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "ok", true);
        cJSON_AddStringToObject(res, "op", op);
        cJSON_AddNumberToObject(res, "offset", (double)offset);
        cJSON_AddNumberToObject(res, "size", (double)size);
    } else if (strcmp(op, "flash_b64") == 0) {
        uint32_t offset = 0;
        const char *b64 = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(req, "data_b64"));
        if (!json_get_u32(req, "offset", &offset) || !b64) {
            cJSON_Delete(req);
            return error_json(op, "offset and data_b64 required");
        }
        size_t len = 0;
        uint8_t *raw = b64_decode(b64, &len);
        if (!raw || len == 0) {
            free(raw);
            cJSON_Delete(req);
            return error_json(op, "invalid base64 payload");
        }
        const char *sha = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(req, "sha256"));
        const char *label = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(req, "label"));
        bool reset_after = json_get_bool(req, "reset_after", false);
        bool verify = json_get_bool(req, "verify", true);
        int rc = probe_engine_flash_buffer(offset, raw, len, verify, sha, label, reset_after, err, sizeof(err));
        free(raw);
        if (rc != 0) {
            cJSON_Delete(req);
            return error_json(op, err);
        }
        res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "ok", true);
        cJSON_AddStringToObject(res, "op", op);
        cJSON_AddNumberToObject(res, "offset", (double)offset);
        cJSON_AddNumberToObject(res, "bytes", (double)len);
    } else if (strcmp(op, "flash_url") == 0) {
        /* Plan entries are ~0.9 KB each: keep them off the MQTT/httpd task stacks. */
        probe_plan_file_t *f = (probe_plan_file_t *)calloc(1, sizeof(*f));
        if (!f) {
            cJSON_Delete(req);
            return error_json(op, "out of memory");
        }
        const char *url = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(req, "url"));
        if (!json_get_u32(req, "offset", &f->offset) || !url || !url[0]) {
            free(f);
            cJSON_Delete(req);
            return error_json(op, "offset and url required");
        }
        snprintf(f->url, sizeof(f->url), "%s", url);
        const char *auth = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(req, "auth"));
        if (auth) snprintf(f->auth_header, sizeof(f->auth_header), "%s", auth);
        const char *sha = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(req, "sha256"));
        if (sha) snprintf(f->expected_sha256, sizeof(f->expected_sha256), "%s", sha);
        const char *label = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(req, "label"));
        snprintf(f->label, sizeof(f->label), "%s", label ? label : "image.bin");

        bool erase_all = json_get_bool(req, "erase_all", false);
        bool reset_after = json_get_bool(req, "reset_after", true);
        bool use_stub = json_get_bool(req, "stub", true);
        uint32_t baud = 0;
        json_get_u32(req, "baud", &baud);

        const uint32_t f_offset = f->offset;
        const int frc = probe_engine_flash_url(f, erase_all, reset_after, use_stub, baud, err, sizeof(err));
        free(f);
        if (frc != 0) {
            cJSON_Delete(req);
            return error_json(op, err);
        }
        res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "ok", true);
        cJSON_AddStringToObject(res, "op", op);
        cJSON_AddNumberToObject(res, "offset", (double)f_offset);
    } else if (strcmp(op, "flash_plan") == 0) {
        const cJSON *files = cJSON_GetObjectItemCaseSensitive(req, "files");
        if (!cJSON_IsArray(files)) {
            cJSON_Delete(req);
            return error_json(op, "files array required");
        }
        /* ~7 KB: must not live on the MQTT/httpd task stack (it overflowed probe_mqtt). */
        probe_flash_plan_t *plan = (probe_flash_plan_t *)calloc(1, sizeof(*plan));
        if (!plan) {
            cJSON_Delete(req);
            return error_json(op, "out of memory");
        }
        plan->erase_all = json_get_bool(req, "erase_all", false);
        plan->reset_after = json_get_bool(req, "reset_after", true);
        plan->use_stub = json_get_bool(req, "stub", true);
        json_get_u32(req, "baud", &plan->baud_rate);

        int n = cJSON_GetArraySize(files);
        if (n <= 0 || n > PROBE_MAX_PLAN_FILES) {
            free(plan);
            cJSON_Delete(req);
            return error_json(op, "files array must have 1..8 entries");
        }
        for (int i = 0; i < n; ++i) {
            const cJSON *item = cJSON_GetArrayItem(files, i);
            probe_plan_file_t *pf = &plan->files[i];
            const char *url = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "url"));
            if (!cJSON_IsObject(item) || !json_get_u32(item, "offset", &pf->offset) || !url || !url[0]) {
                free(plan);
                cJSON_Delete(req);
                return error_json(op, "each file needs offset and url");
            }
            snprintf(pf->url, sizeof(pf->url), "%s", url);
            const char *auth = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "auth"));
            if (!auth) {
                const cJSON *hdrs = cJSON_GetObjectItemCaseSensitive(item, "headers");
                if (cJSON_IsObject(hdrs)) {
                    auth = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(hdrs, "Authorization"));
                }
            }
            if (auth) snprintf(pf->auth_header, sizeof(pf->auth_header), "%s", auth);
            const char *sha = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "sha256"));
            if (sha) snprintf(pf->expected_sha256, sizeof(pf->expected_sha256), "%s", sha);
            const char *lbl = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "name"));
            if (!lbl) lbl = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "label"));
            snprintf(pf->label, sizeof(pf->label), "%s", lbl ? lbl : "part.bin");
        }
        plan->file_count = n;
        const bool plan_reset_after = plan->reset_after;
        const int prc = probe_engine_flash_plan(plan, err, sizeof(err));
        free(plan);
        if (prc != 0) {
            cJSON_Delete(req);
            return error_json(op, err);
        }
        res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "ok", true);
        cJSON_AddStringToObject(res, "op", op);
        cJSON_AddNumberToObject(res, "files_flashed", n);
        cJSON_AddBoolToObject(res, "reset_after", plan_reset_after);
    } else if (strcmp(op, "serial_send") == 0) {
        const char *text = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(req, "text"));
        if (!text) {
            cJSON_Delete(req);
            return error_json(op, "text required");
        }
        int wr = probe_engine_serial_write((const uint8_t *)text, strlen(text));
        if (json_get_bool(req, "newline", true)) {
            const uint8_t nl = '\n';
            probe_engine_serial_write(&nl, 1);
        }
        res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "ok", wr >= 0);
        cJSON_AddStringToObject(res, "op", op);
        cJSON_AddNumberToObject(res, "written", wr);
    } else if (strcmp(op, "serial_cmd") == 0) {
        const char *line = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(req, "line"));
        if (!line) {
            cJSON_Delete(req);
            return error_json(op, "line required");
        }
        const char *expect = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(req, "expect"));
        uint32_t timeout_ms = 2000;
        json_get_u32(req, "timeout_ms", &timeout_ms);
        char *reply = (char *)malloc(768);
        if (!reply) {
            cJSON_Delete(req);
            return error_json(op, "out of memory");
        }
        if (probe_engine_serial_cmd(line, expect, timeout_ms, reply, 768) != 0) {
            free(reply);
            cJSON_Delete(req);
            return error_json(op, "serial_cmd timeout");
        }
        res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "ok", true);
        cJSON_AddStringToObject(res, "op", op);
        cJSON_AddStringToObject(res, "reply", reply);
        free(reply);
    } else if (strcmp(op, "eh_wifi") == 0) {
        const cJSON *payload = cJSON_GetObjectItemCaseSensitive(req, "request");
        cJSON *built = NULL;
        if (!cJSON_IsObject(payload)) {
            const char *wop = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(req, "wifi_op"));
            if (!wop) {
                cJSON_Delete(req);
                return error_json(op, "request object or wifi_op required");
            }
            built = cJSON_CreateObject();
            cJSON_AddStringToObject(built, "op", wop);
            const char *ssid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(req, "ssid"));
            const char *pass = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(req, "password"));
            if (ssid) cJSON_AddStringToObject(built, "ssid", ssid);
            if (pass) cJSON_AddStringToObject(built, "password", pass);
            if (cJSON_GetObjectItemCaseSensitive(req, "hidden")) {
                cJSON_AddBoolToObject(built, "hidden", json_get_bool(req, "hidden", false));
            }
            payload = built;
        }
        char *req_str = cJSON_PrintUnformatted(payload);
        if (built) cJSON_Delete(built);
        if (!req_str) {
            cJSON_Delete(req);
            return error_json(op, "out of memory");
        }
        uint32_t timeout_ms = 6000;
        json_get_u32(req, "timeout_ms", &timeout_ms);
        char *reply_json = (char *)malloc(768);
        int rc = reply_json ? probe_engine_eh_wifi(req_str, timeout_ms, reply_json, 768) : -1;
        free(req_str);
        if (rc != 0) {
            const char *msg = reply_json ? "EH-WIFI command timed out" : "out of memory";
            free(reply_json);
            cJSON_Delete(req);
            return error_json(op, msg);
        }
        res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "ok", true);
        cJSON_AddStringToObject(res, "op", op);
        cJSON *parsed = cJSON_Parse(reply_json);
        if (parsed) {
            cJSON_AddItemToObject(res, "response", parsed);
        } else {
            cJSON_AddStringToObject(res, "response", reply_json);
        }
        free(reply_json);
    } else if (strcmp(op, "logs") == 0) {
        uint64_t after = 0;
        const cJSON *ja = cJSON_GetObjectItemCaseSensitive(req, "after");
        if (cJSON_IsNumber(ja) && ja->valuedouble >= 0) {
            after = (uint64_t)ja->valuedouble;
        }
        uint32_t limit = compact_mqtt ? 600 : 4096;
        json_get_u32(req, "limit", &limit);
        if (compact_mqtt && limit > 650) limit = 650;
        if (limit > 8192) limit = 8192;

        char *buf = (char *)malloc(limit + 1);
        if (!buf) {
            cJSON_Delete(req);
            return error_json(op, "out of memory");
        }
        uint64_t next = 0;
        bool trunc = false;
        probe_engine_poll_uart();
        probe_engine_logs_read(after, buf, limit + 1, &next, &trunc);

        res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "ok", true);
        cJSON_AddStringToObject(res, "op", op);
        cJSON_AddNumberToObject(res, "cursor", (double)next);
        cJSON_AddBoolToObject(res, "truncated", trunc);
        cJSON_AddStringToObject(res, "data", buf);
        free(buf);
    } else if (strcmp(op, "logs_clear") == 0) {
        probe_engine_logs_clear();
        res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "ok", true);
        cJSON_AddStringToObject(res, "op", op);
    } else {
        snprintf(err, sizeof(err), "unknown op: %s", op);
        cJSON_Delete(req);
        return error_json(op, err);
    }

    cJSON_Delete(req);
    return finish_json(res, compact_mqtt);
}
