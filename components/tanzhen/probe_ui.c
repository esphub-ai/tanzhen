// SPDX-License-Identifier: MIT
#include "probe_ui.h"
#include "font8x8_basic.h"

#include <stdio.h>
#include <string.h>

#define W PROBE_CANVAS_W
#define H PROBE_CANVAS_H

/* Hardware instrument palette (dark slate + crisp telemetry accents). The canvas stores
 * these indices; boards map them to RGB565 with PROBE_PX_TO_RGB565(). */
enum {
    C_BG,
    C_BAR,
    C_CARD,
    C_BORDER,
    C_TEXT,
    C_MUTED,
    C_GREEN,
    C_GREEN_DK,
    C_CYAN,
    C_CYAN_DK,
    C_AMBER,
    C_AMBER_DK,
    C_RED,
    C_RED_DK,
    C_PURPLE,
};

const uint16_t probe_palette[PROBE_PALETTE_SIZE] = {
    [C_BG] = PROBE_RGB565(13, 17, 23),
    [C_BAR] = PROBE_RGB565(22, 27, 34),
    [C_CARD] = PROBE_RGB565(28, 34, 44),
    [C_BORDER] = PROBE_RGB565(56, 68, 84),
    [C_TEXT] = PROBE_RGB565(235, 240, 246),
    [C_MUTED] = PROBE_RGB565(139, 152, 168),
    [C_GREEN] = PROBE_RGB565(46, 213, 115),
    [C_GREEN_DK] = PROBE_RGB565(20, 66, 40),
    [C_CYAN] = PROBE_RGB565(56, 189, 248),
    [C_CYAN_DK] = PROBE_RGB565(18, 56, 78),
    [C_AMBER] = PROBE_RGB565(251, 191, 36),
    [C_AMBER_DK] = PROBE_RGB565(74, 54, 14),
    [C_RED] = PROBE_RGB565(248, 113, 113),
    [C_RED_DK] = PROBE_RGB565(78, 24, 28),
    [C_PURPLE] = PROBE_RGB565(167, 139, 250),
};

static inline void put_px(probe_px_t *fb, int x, int y, probe_px_t col)
{
    if ((unsigned)x < W && (unsigned)y < H) {
        fb[y * W + x] = col;
    }
}

static void fill_rect(probe_px_t *fb, int x, int y, int w, int h, probe_px_t col)
{
    if (w <= 0 || h <= 0) return;
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w > W ? W : x + w;
    int y1 = y + h > H ? H : y + h;
    for (int yy = y0; yy < y1; ++yy) {
        probe_px_t *row = fb + yy * W;
        for (int xx = x0; xx < x1; ++xx) {
            row[xx] = col;
        }
    }
}

static void draw_rect(probe_px_t *fb, int x, int y, int w, int h, probe_px_t col)
{
    fill_rect(fb, x, y, w, 1, col);
    fill_rect(fb, x, y + h - 1, w, 1, col);
    fill_rect(fb, x, y, 1, h, col);
    fill_rect(fb, x + w - 1, y, 1, h, col);
}

static void draw_char(probe_px_t *fb, int x, int y, char c, probe_px_t fg, int scale)
{
    unsigned char uc = (unsigned char)c;
    if (uc > 127) uc = '?';
    const uint8_t *glyph = font8x8_basic[uc];
    for (int row = 0; row < 8; ++row) {
        uint8_t bits = glyph[row];
        for (int col = 0; col < 8; ++col) {
            if (bits & (1U << col)) {
                if (scale == 1) {
                    put_px(fb, x + col, y + row, fg);
                } else {
                    fill_rect(fb, x + col * scale, y + row * scale, scale, scale, fg);
                }
            }
        }
    }
}

static void draw_text(probe_px_t *fb, int x, int y, const char *s, probe_px_t fg, int scale)
{
    if (!s) return;
    int adv = 8 * scale;
    while (*s && x < W) {
        draw_char(fb, x, y, *s++, fg, scale);
        x += adv;
    }
}

static void draw_text_trunc(probe_px_t *fb, int x, int y, const char *s, int max_chars, probe_px_t fg)
{
    if (!s) return;
    for (int i = 0; i < max_chars && s[i] && x < W - 7; ++i) {
        draw_char(fb, x, y, s[i], fg, 1);
        x += 8;
    }
}

static void draw_pill(probe_px_t *fb, int x, int y, const char *label, probe_px_t bg, probe_px_t fg)
{
    int len = (int)strlen(label);
    int pw = len * 8 + 8;
    fill_rect(fb, x, y, pw, 12, bg);
    draw_rect(fb, x, y, pw, 12, fg);
    draw_text(fb, x + 4, y + 2, label, fg, 1);
}

static void draw_header(probe_px_t *fb, const char *title, const probe_status_t *st, probe_ui_page_t page)
{
    fill_rect(fb, 0, 0, W, 18, C_BAR);
    fill_rect(fb, 0, 18, W, 1, C_BORDER);
    draw_text(fb, 6, 5, title, C_TEXT, 1);

    if (st->battery.valid) {
        char btxt[8];
        snprintf(btxt, sizeof(btxt), "%u%%%s",
                 (unsigned)st->battery.percent,
                 st->battery.charging ? "+" : (!st->battery.flash_allowed ? "!" : ""));
        probe_px_t b_bg = C_GREEN_DK, b_fg = C_GREEN;
        if (!st->battery.flash_allowed) {
            b_bg = C_RED_DK; b_fg = C_RED;
        } else if (st->battery.percent < 50) {
            b_bg = C_AMBER_DK; b_fg = C_AMBER;
        }
        draw_pill(fb, 92, 3, btxt, b_bg, b_fg);
    }

    const char *badge = "CONS";
    probe_px_t b_bg = C_GREEN_DK, b_fg = C_GREEN;
    switch (st->state) {
    case PROBE_STATE_BOOT_MODE:
        badge = "BOOT"; b_bg = C_AMBER_DK; b_fg = C_AMBER; break;
    case PROBE_STATE_LOADER_READY:
        badge = "LOAD"; b_bg = C_CYAN_DK; b_fg = C_CYAN; break;
    case PROBE_STATE_FLASHING:
        badge = "FLSH"; b_bg = C_CYAN_DK; b_fg = C_CYAN; break;
    case PROBE_STATE_ERROR:
        badge = "ERR "; b_bg = C_RED_DK; b_fg = C_RED; break;
    default:
        badge = "CONS"; b_bg = C_GREEN_DK; b_fg = C_GREEN; break;
    }
    draw_pill(fb, 152, 3, badge, b_bg, b_fg);

    char pg[8];
    snprintf(pg, sizeof(pg), "%d/%d", (int)page + 1, (int)PROBE_UI_PAGE_COUNT);
    draw_text(fb, 208, 5, pg, C_MUTED, 1);
}

static void draw_footer(probe_px_t *fb, const probe_status_t *st)
{
    fill_rect(fb, 0, H - 15, W, 1, C_BORDER);
    fill_rect(fb, 0, H - 14, W, 14, C_BAR);

    const char *ip = st->net.ip_addr[0] ? st->net.ip_addr : "WiFi...";
    draw_text_trunc(fb, 6, H - 11, ip, 16, st->net.wifi_connected ? C_TEXT : C_MUTED);

    /* Right side compact status flags: HUB + WEB */
    fill_rect(fb, 156, H - 12, 36, 10, st->net.hub_connected ? C_GREEN_DK : C_CARD);
    draw_text(fb, 162, H - 11, "HUB", st->net.hub_connected ? C_GREEN : C_MUTED, 1);

    fill_rect(fb, 196, H - 12, 38, 10, st->net.tunnel_active ? C_CYAN_DK : C_CARD);
    draw_text(fb, 203, H - 11, "WEB", st->net.tunnel_active ? C_CYAN : C_MUTED, 1);
}

static void render_status_page(probe_px_t *fb, const probe_status_t *st)
{
    draw_header(fb, "TANZHEN", st, PROBE_UI_PAGE_STATUS);

    /* Target info card */
    fill_rect(fb, 6, 23, W - 12, 54, C_CARD);
    draw_rect(fb, 6, 23, W - 12, 54, C_BORDER);

    const char *chip = (st->target.chip_name[0] && strcmp(st->target.chip_name, "none") != 0)
                           ? st->target.chip_name
                           : "NO TARGET";
    probe_px_t chip_col = st->target.connected ? C_CYAN : (st->target.chip_name[0] ? C_TEXT : C_MUTED);
    draw_text(fb, 12, 29, chip, chip_col, 2);

    if (st->target.stub_active) {
        draw_pill(fb, 180, 30, "STUB", C_CYAN_DK, C_CYAN);
    }

    char line2[40];
    if (st->target.mac_str[0]) {
        snprintf(line2, sizeof(line2), "MAC %s", st->target.mac_str);
    } else {
        const char *page_key = probe_hal_board()->page_key;
        snprintf(line2, sizeof(line2), "%s:Page  WEB:Probe", page_key ? page_key : "KEY");
    }
    draw_text_trunc(fb, 12, 51, line2, 27, C_TEXT);

    char line3[80];
    if (st->target.flash_size_bytes > 0) {
        snprintf(line3, sizeof(line3), "FL:%uMB  %u bps  %s",
                 (unsigned)(st->target.flash_size_bytes / (1024U * 1024U)),
                 (unsigned)(st->target.baud_rate ? st->target.baud_rate : st->pins.console_baud),
                 st->target.connected ? "READY" : st->last_op);
    } else {
        snprintf(line3, sizeof(line3), "UART %u  OP:%s",
                 (unsigned)st->pins.console_baud, st->last_op);
    }
    draw_text_trunc(fb, 12, 64, line3, 27, C_MUTED);

    /* GPIO / Power indicators row */
    draw_pill(fb, 6,   83, "RST",  st->rst_asserted ? C_RED_DK : C_CARD,    st->rst_asserted ? C_RED : C_MUTED);
    draw_pill(fb, 46,  83, "BOOT", st->boot_asserted ? C_AMBER_DK : C_CARD, st->boot_asserted ? C_AMBER : C_MUTED);
    draw_pill(fb, 94,  83, "PWR",  st->pwr_asserted ? C_PURPLE : C_CARD,    st->pwr_asserted ? C_TEXT : C_MUTED);
    if (probe_hal_board()->has_ext5v) {
        draw_pill(fb, 134, 83, "5V", st->net.ext_5v_enabled ? C_AMBER_DK : C_CARD,
                                     st->net.ext_5v_enabled ? C_AMBER : C_MUTED);
    }

    char cnt[20];
    snprintf(cnt, sizeof(cnt), "RX:%uK", (unsigned)(st->rx_bytes / 1024U));
    draw_text(fb, 174, 85, cnt, C_MUTED, 1);

    /* Compact pin summary / low-battery lock / error line */
    if (st->battery.valid && !st->battery.flash_allowed) {
        char warn[36];
        snprintf(warn, sizeof(warn), "LOW BAT %u%% (<%u%%) LOCKED",
                 (unsigned)st->battery.percent, (unsigned)PROBE_MIN_FLASH_BATTERY_PCT);
        draw_text_trunc(fb, 6, 102, warn, 28, C_RED);
    } else if (st->last_error[0]) {
        draw_text_trunc(fb, 6, 102, st->last_error, 28, C_RED);
    } else {
        char pinstr[36];
        snprintf(pinstr, sizeof(pinstr), "TX:G%d RX:G%d R:G%d B:G%d P:G%d",
                 st->pins.tx_pin, st->pins.rx_pin, st->pins.rst_pin,
                 st->pins.boot_pin, st->pins.pwr_pin);
        draw_text_trunc(fb, 6, 102, pinstr, 28, C_MUTED);
    }

    draw_footer(fb, st);
}

static void render_flash_page(probe_px_t *fb, const probe_status_t *st)
{
    draw_header(fb, "FLASH JOB", st, PROBE_UI_PAGE_FLASH);

    fill_rect(fb, 6, 23, W - 12, 92, C_CARD);
    draw_rect(fb, 6, 23, W - 12, 92, C_BORDER);

    char hdr[64];
    const char *chip = st->target.chip_name[0] ? st->target.chip_name : "TARGET";
    if (st->progress.file_count > 0) {
        snprintf(hdr, sizeof(hdr), "%s  FILE %u/%u",
                 chip, (unsigned)st->progress.file_index, (unsigned)st->progress.file_count);
    } else {
        snprintf(hdr, sizeof(hdr), "%s  IDLE", chip);
    }
    draw_text_trunc(fb, 12, 29, hdr, 27, C_CYAN);

    char fline[80];
    snprintf(fline, sizeof(fline), "%s @ 0x%x",
             st->progress.current_label[0] ? st->progress.current_label : "ready",
             (unsigned)st->progress.offset);
    draw_text_trunc(fb, 12, 43, fline, 27, C_TEXT);

    uint32_t pct = 0;
    if (st->progress.bytes_total > 0) {
        pct = (uint32_t)(((uint64_t)st->progress.bytes_done * 100ULL) / st->progress.bytes_total);
        if (pct > 100) pct = 100;
    } else if (strcmp(st->progress.phase, "done") == 0) {
        pct = 100;
    }

    /* Progress bar */
    int bx = 12, by = 58, bw = 176, bh = 16;
    fill_rect(fb, bx, by, bw, bh, C_BG);
    draw_rect(fb, bx, by, bw, bh, C_BORDER);
    int fill_w = (int)(((bw - 4) * pct) / 100U);
    probe_px_t bar_col = (strcmp(st->progress.phase, "error") == 0) ? C_RED :
                       (pct == 100 ? C_GREEN : C_CYAN);
    if (fill_w > 0) {
        fill_rect(fb, bx + 2, by + 2, fill_w, bh - 4, bar_col);
    }

    char pct_str[8];
    snprintf(pct_str, sizeof(pct_str), "%3u%%", (unsigned)pct);
    draw_text(fb, 194, 62, pct_str, C_TEXT, 1);

    char stats[36];
    snprintf(stats, sizeof(stats), "%u/%u KB  %u KB/s",
             (unsigned)(st->progress.bytes_done / 1024U),
             (unsigned)(st->progress.bytes_total / 1024U),
             (unsigned)st->progress.speed_kbps);
    draw_text_trunc(fb, 12, 81, stats, 27, C_MUTED);

    /* Phase + Verify pills (or low-battery interlock warning) */
    if (st->battery.valid && !st->battery.flash_allowed) {
        draw_pill(fb, 12, 97, "LOW BAT <30% LOCKED", C_RED_DK, C_RED);
    } else {
        const char *phase = st->progress.phase[0] ? st->progress.phase : "idle";
        probe_px_t pbg = strcmp(phase, "done") == 0 ? C_GREEN_DK :
                       (strcmp(phase, "error") == 0 ? C_RED_DK : C_CYAN_DK);
        probe_px_t pfg = strcmp(phase, "done") == 0 ? C_GREEN :
                       (strcmp(phase, "error") == 0 ? C_RED : C_CYAN);
        draw_pill(fb, 12, 97, phase, pbg, pfg);
        draw_pill(fb, 90, 97, "MD5", C_GREEN_DK, C_GREEN);
        draw_pill(fb, 130, 97, "SHA256", C_GREEN_DK, C_GREEN);
    }

    draw_footer(fb, st);
}

static void render_serial_page(probe_px_t *fb, const probe_status_t *st)
{
    draw_header(fb, "UART0 LOG", st, PROBE_UI_PAGE_SERIAL);

    fill_rect(fb, 4, 21, W - 8, 96, C_BG);
    draw_rect(fb, 4, 21, W - 8, 96, C_BORDER);

    char lines[9][48];
    int n = probe_engine_logs_tail_lines(lines, 9);
    if (n == 0) {
        draw_text(fb, 10, 62, "Waiting for target UART...", C_MUTED, 1);
    } else {
        for (int i = 0; i < n; ++i) {
            probe_px_t col = C_GREEN;
            if (strncmp(lines[i], "EH-WIFI", 7) == 0) col = C_CYAN;
            else if (strncmp(lines[i], "[probe]", 7) == 0) col = C_AMBER;
            else if (strncmp(lines[i], "E (", 3) == 0 || strstr(lines[i], "ERR")) col = C_RED;
            draw_text_trunc(fb, 8, 25 + i * 10, lines[i], 28, col);
        }
    }

    draw_footer(fb, st);
}

static void render_wiring_page(probe_px_t *fb, const probe_status_t *st)
{
    const probe_board_info_t *board = probe_hal_board();
    draw_header(fb, board->wiring_title ? board->wiring_title : "PINS", st, PROBE_UI_PAGE_WIRING);

    fill_rect(fb, 6, 23, W - 12, 92, C_CARD);
    draw_rect(fb, 6, 23, W - 12, 92, C_BORDER);

    /* Each row: header label (e.g. "P2", "E12"), configured GPIO, target signal. */
    char row[36];
    draw_text(fb, 12, 28, board->wiring_caption ? board->wiring_caption : "Probe -> Target", C_CYAN, 1);
    snprintf(row, sizeof(row), "%-4sGND    -> GND", board->gnd_label ? board->gnd_label : "");
    draw_text(fb, 12, 41, row, C_MUTED, 1);

    snprintf(row, sizeof(row), "%-4sG%-2d TX -> RX0", probe_hal_pin_label(st->pins.tx_pin), st->pins.tx_pin);
    draw_text(fb, 12, 53, row, C_GREEN, 1);

    snprintf(row, sizeof(row), "%-4sG%-2d RX <- TX0", probe_hal_pin_label(st->pins.rx_pin), st->pins.rx_pin);
    draw_text(fb, 12, 65, row, C_GREEN, 1);

    snprintf(row, sizeof(row), "%-4sG%-2d    -> RST (OD)", probe_hal_pin_label(st->pins.rst_pin), st->pins.rst_pin);
    draw_text(fb, 12, 77, row, C_AMBER, 1);

    snprintf(row, sizeof(row), "%-4sG%-2d    -> BOOT(OD)", probe_hal_pin_label(st->pins.boot_pin), st->pins.boot_pin);
    draw_text(fb, 12, 89, row, C_AMBER, 1);

    if (st->pins.pwr_pin >= 0) {
        snprintf(row, sizeof(row), "%-4sG%-2d    -> PWR (OPTO)", probe_hal_pin_label(st->pins.pwr_pin), st->pins.pwr_pin);
    } else {
        snprintf(row, sizeof(row), "    --     -> PWR (OPTO)");
    }
    draw_text(fb, 12, 101, row, C_PURPLE, 1);

    draw_footer(fb, st);
}

void probe_ui_render(probe_px_t *canvas, const probe_status_t *st, probe_ui_page_t page)
{
    if (!canvas || !st) return;
    fill_rect(canvas, 0, 0, W, H, C_BG);
    switch (page) {
    case PROBE_UI_PAGE_FLASH:
        render_flash_page(canvas, st);
        break;
    case PROBE_UI_PAGE_SERIAL:
        render_serial_page(canvas, st);
        break;
    case PROBE_UI_PAGE_WIRING:
        render_wiring_page(canvas, st);
        break;
    case PROBE_UI_PAGE_STATUS:
    default:
        render_status_page(canvas, st);
        break;
    }
}
