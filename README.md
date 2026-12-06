# Tanzhen 探针

**Tanzhen** (探针, "probe") turns an **M5Stack StickS3**, an **M5Stack Cardputer-Adv** or a **Seeed Studio XIAO ESP32-S3** into a dedicated, unattended **1-to-1 ESP32 flasher, out-of-band debugger, and EspHub serial console bridge** — replacing a Linux SBC for automated RST/BOOT/POWER control and UART flashing across ESP32, S2, S3, C2, C3, C5, C6, C61, H2, P4, and **ESP32-S31**.

## Supported Boards

| Board ID | Display & Buttons | Battery Telemetry & Flash Lock | Switchable `EXT_5V` | Status |
| --- | --- | --- | --- | --- |
| `m5stack/sticks3` | 240x135 LCD monitor, KEY1/KEY2 | Yes (M5PM1) | Yes (M5PM1 boost) | LCD pages |
| `m5stack/cardputer-adv` | 240x135 LCD monitor, keyboard (`Tab`) | Yes (battery ADC, no charge status) | No (`ext5v` returns an error) | LCD pages |
| `seeed-studio/xiao-esp32-s3` | Headless (Web Console / MQTT / CLI) | No (never blocks flashing) | No (`ext5v` returns an error) | User LED (GPIO21) |

All boards run the same probe engine, JSON API, Web Console, and EspHub Tunnel. StickS3 and XIAO use the same default GPIO numbers; the Cardputer-Adv uses its EXT header (below). The board layer is selected at build time by `boards/<vendor>/<board>/sdkconfig.defaults` (Kconfig `TANZHEN_BOARD`).

The Cardputer-Adv (Stamp-S3A, ESP32-S3FN8) has **no PSRAM**. The firmware adapts: the EspHub Tunnel uses its no-PSRAM profile (2 streams), the UART log ring is 16 KB instead of 64 KB, and `/api/flash/raw` writes the upload to the target as it arrives instead of buffering it first.

Install it from EspHub: **[esphub.ai/projects/847fb112-f69c-477e-be74-241b775988c9](https://esphub.ai/projects/847fb112-f69c-477e-be74-241b775988c9)**. Every merge to `main` builds each board and publishes a release there.

## Default Wiring (StickS3 Top Hat2-Bus 2.54 mm Header)

| StickS3 Hat2 Pin | GPIO | Direction | Target ESP32 Signal | Notes |
| --- | --- | --- | --- | --- |
| Pin 1 (`GND`) | — | Common | `GND` | Common ground required |
| Pin 2 | `G5` | Output (`UART1 TX`) | `RX0` | 3.3 V TTL |
| Pin 4 | `G4` | Input (`UART1 RX`) | `TX0` | 3.3 V TTL |
| Pin 6 | `G6` | Open-Drain | `RST / EN` | Pull low via open-drain / NPN / optocoupler |
| Pin 8 | `G7` | Open-Drain | `BOOT` (`GPIO0` / `GPIO9`) | Pull low via open-drain / NPN / optocoupler |
| Pin 9 | `G8` | Output | `POWER` key / load switch | Parallel optocoupler/relay for physical power key, or external VBUS MOSFET |
| Pin 3 (`EXT_5V`) | M5PM1 | Optional 5 V out | `5V` (optional) | **OFF by default** for safety; toggle via `ext5v` only if target has no external power |

## Default Wiring (Cardputer-Adv EXT 2.54-14P Header)

| EXT Pin | GPIO | Direction | Target ESP32 Signal | Notes |
| --- | --- | --- | --- | --- |
| Pin 4 (`GND`) | — | Common | `GND` | Common ground required |
| Pin 12 (`UART_TX`) | `G13` | Output (`UART1 TX`) | `RX0` | 3.3 V TTL |
| Pin 14 (`UART_RX`) | `G15` | Input (`UART1 RX`) | `TX0` | 3.3 V TTL |
| Pin 13 | `G5` | Open-Drain | `RST / EN` | Pull low via open-drain / NPN / optocoupler |
| Pin 3 | `G4` | Open-Drain | `BOOT` (`GPIO0` / `GPIO9`) | Pull low via open-drain / NPN / optocoupler |
| Pin 5 | `G6` | Output | `POWER` key / load switch | Parallel optocoupler/relay for physical power key, or external VBUS MOSFET |

**Finding the pins on the header (verified on hardware).** The EXT socket sits on the top edge, between the power switch/BtnG0 and the microSD/BtnRst. The back sticker shows it as two rows of seven. Its **bottom row** (`5VIN GND 5VOUT G8 G9 G13 G15`) is the socket row **nearer the keyboard (front)**, not the row nearer the back. In that row, `G15` is the first hole and `G13` the second from the microSD/BtnRst end, and `GND` is the second hole from the power-switch end. If sync times out with `rx_bytes` still 0, check this row first.

EXT pins 8/10 (`G8`/`G9`) are the internal I2C bus (keyboard, codec, IMU) and pins 7/9/11 (`G40`/`G14`/`G39`) are shared with the microSD slot, so they are not offered. EXT pin 6 (`5VOUT`) is not switchable from the ESP32-S3: power the target from its own supply and use the `PWR` pin with an external load switch for `power_cycle`.

## Default Wiring (XIAO ESP32-S3 D-Pins)

| XIAO Pin | GPIO | Direction | Target ESP32 Signal | Notes |
| --- | --- | --- | --- | --- |
| `GND` | — | Common | `GND` | Common ground required |
| `D4` | `5` | Output (`UART1 TX`) | `RX0` | 3.3 V TTL |
| `D3` | `4` | Input (`UART1 RX`) | `TX0` | 3.3 V TTL |
| `D5` | `6` | Open-Drain | `RST / EN` | Pull low via open-drain / NPN / optocoupler |
| `D8` | `7` | Open-Drain | `BOOT` (`GPIO0` / `GPIO9`) | Pull low via open-drain / NPN / optocoupler |
| `D9` | `8` | Output | `POWER` key / load switch | Parallel optocoupler/relay for physical power key, or external VBUS MOSFET |

The XIAO `D6`/`D7` (`TX`/`RX`) pins are UART0 and carry the XIAO's own ROM boot output, so the default target UART stays on `D4`/`D3`. The XIAO has no switchable 5 V rail: power the target from its own supply (or the XIAO `5V` pin, which is always on with USB) and use the `PWR` pin with an external load switch for `power_cycle`.

**User LED (GPIO21):** 1 Hz blink = waiting for Wi-Fi / EspHub, solid = online, fast blink = flash/erase job running, double blip = last operation failed.

All pins and baud rates can be reconfigured at runtime via `{"op":"pins",...}` (saved to NVS) within the board's safe exposed GPIOs:

- **StickS3:** `1, 2, 4, 5, 6, 7, 8, 9, 10, 43, 44` (Hat2 + Grove Port A `G9`/`G10`).
- **Cardputer-Adv:** `3, 4, 5, 6, 13, 15` (EXT pins 1, 3, 13, 5, 12, 14) + Grove `G2`/`G1`.
- **XIAO ESP32-S3:** `1, 2, 3, 4, 5, 6, 7, 8, 9, 43, 44` (`D0`–`D10`).

## Unified Control Surface (MQTT + CLI + HTTP Web Console)

- **Web Console & REST API**: `http://<probe-ip>/` on LAN and `https://<device-slug>.esphub.sh/` via EspHub Reverse Tunnel.
  - `GET /` — Embedded dark-mode Web Console (target controls, URL/plan/local `.bin` flasher, `EH-WIFI` panel, pin editor, live UART0 terminal).
  - `GET /api/status` — Full probe, board capabilities (`board`), target, GPIO, network, and flash progress state.
  - `GET /api/logs?after=<cursor>&limit=<n>` — Cursor-based UART0 ring buffer reader (64 KB in PSRAM; 16 KB on Cardputer-Adv).
  - `POST /api/cmd` — Unified JSON command endpoint (identical schema to MQTT).
  - `POST /api/flash/raw?offset=0x0&reset=1&label=app.bin` — Direct raw binary upload from browser or `curl`.
- **EspHub MQTT (`devices_send`)**: Send any `{"op":"..."}` JSON command directly to the probe device ID and receive a compact JSON reply (<= 1024 B) plus `probe_progress` / `probe_flash_done` telemetry events.
- **EspHub Remote CLI (`probe`)**: `probe status|reset|boot|id|otadata|erase|pwr [ms]|ext5v <0|1>|wifi <scan|status>|cmd <line>`.

### Supported JSON Operations (`op`)

| `op` | Example | Description |
| --- | --- | --- |
| `status` | `{"op":"status"}` | Probe, target chip/MAC, GPIO, progress, network, memory (`mem.heap_free`, `mem.heap_min`, lowest free stack of the MQTT worker and web server) |
| `pins` | `{"op":"pins","tx":5,"rx":4,"rst":6,"boot":7,"pwr":8}` | Read or update control pin mapping & baud rates |
| `enter_boot` | `{"op":"enter_boot"}` | Assert BOOT -> pulse RST -> release BOOT (ROM download mode) |
| `reset` | `{"op":"reset"}` | Hard reset target into normal console mode @ 115200 |
| `power_press` | `{"op":"power_press","duration_ms":8000}` | Press target POWER optocoupler (short click or 8 s force-off) |
| `power_cycle` | `{"op":"power_cycle","off_ms":800}` | Set UART Hi-Z (prevents back-powering), cut power, restore |
| `ext5v` | `{"op":"ext5v","enabled":true}` | Toggle StickS3 M5PM1 `EXT_5V` boost rail (error on Cardputer-Adv and XIAO) |
| `probe` | `{"op":"probe","stub":true,"baud":460800}` | Sync ROM, upload chip stub, read chip/MAC/flash size, raise baud |
| `read_otadata` | `{"op":"read_otadata","offset":"0xf000"}` | Read 8 KB `otadata`, verify CRC32, decode active OTA slot |
| `read_flash` | `{"op":"read_flash","offset":"0x8000","length":256}` | Read flash bytes as hex |
| `erase_flash` / `erase_region` | `{"op":"erase_flash"}` | Full chip or 4 KB-aligned region erase |
| `flash_url` | `{"op":"flash_url","offset":"0x20000","url":"...","sha256":"..."}` | Stream HTTP(S) binary directly into target flash with MD5 + SHA-256 verify |
| `flash_plan` | `{"op":"flash_plan","erase_all":true,"reset_after":true,"files":[...]}` | Execute multi-file EspHub `devices_create` plan (supports `Authorization` header for private `nvs.bin`) |
| `eh_wifi` | `{"op":"eh_wifi","wifi_op":"wifi.scan"}` | Send `EH-WIFI` JSON (`wifi.scan`, `wifi.join`, `wifi.status`) and return parsed reply |
| `serial_cmd` / `serial_send` | `{"op":"serial_cmd","line":"version"}` | Send Launcher/app serial command and capture reply |
| `logs` / `logs_clear` | `{"op":"logs","after":0,"limit":4096}` | Read or clear target UART0 log buffer |

## Battery Telemetry & Low-Battery Flash Lock (`< 30%` on battery only)

The lock only applies while the probe **runs on battery**. With USB power connected, or on boards without a battery gauge (XIAO), flashing is never blocked.

| Board | Battery reading | How "USB powered" is detected |
| --- | --- | --- |
| StickS3 | `VBAT`, `VIN` and charging status (`PM1_G0`) from the **M5PM1** PMIC | M5PM1 `VIN` ≥ 4.3 V or its power-source flag: any USB source, including chargers and power banks |
| Cardputer-Adv | Battery voltage through the `G10` ADC divider (no charge-status line, so `battery.charging` stays `false`) | USB Serial/JTAG SOF packets, i.e. a **USB host such as a computer**. The board has no VBUS-sense line, so a plain USB charger or power bank cannot be detected and the lock still applies below 30%. A reading below 2.5 V (power switch off) is reported as unavailable and does not block flashing. |
| XIAO ESP32-S3 | None | Not needed: never blocks flashing |

- Live battery percentage (`%`, voltage, charging / USB state) is shown in the **LCD top header**, **Web Console top bar**, and **`status` MQTT/HTTP JSON** (`battery.percent`, `battery.vbat_mv`, `battery.charging`, `battery.usb`, `battery.flash_allowed`).
- When the probe is on battery **below 30%**, all destructive flash/erase operations (`flash_url`, `flash_plan`, `flash_b64`, `/api/flash/raw`, `erase_flash`, `erase_region`) are blocked on-device (and disabled in the Web UI) to prevent bricking a target board mid-flash. Connecting USB power lifts the lock immediately. Non-destructive operations (`status`, `probe`, `read_otadata`, `reset`, `serial_cmd`, `eh_wifi`, `logs`) remain available.

## On-Device LCD & Buttons (StickS3, Cardputer-Adv)

- **Page 1 (Status)**: Target chip, stub badge, MAC, flash size, baud rate, GPIO pills (`RST`/`BOOT`/`PWR`/`5V`), IP/HUB/WEB badges.
- **Page 2 (Flash Job)**: Auto-displayed during flashing — file index, label & offset, progress bar, KB/s, MD5 & SHA-256 status.
- **Page 3 (UART0 Log)**: Live scrolling target console with color-coded `EH-WIFI`, `[probe]`, and error lines.
- **Page 4 (Pins)**: On-screen wiring cheat sheet for the configured pins (StickS3 Hat2 or Cardputer-Adv EXT labels).
- **StickS3:** **KEY1** cycles LCD pages. **KEY2 (short press)** flips the screen 180°. **KEY2 (hold at boot)** enters EspHub Bootloader.
- **Cardputer-Adv:** **Tab** (or **Enter** / **Space**) cycles LCD pages. **Esc (hold at boot)** enters EspHub Bootloader.

## Returning to EspHub Bootloader

- **StickS3:** hold **KEY2** while powering on, or use EspHub `bootloader_enter`.
- **Cardputer-Adv:** hold the top-left **Esc** key while powering on or pressing RST, or use EspHub `bootloader_enter`.
- **XIAO ESP32-S3:** use EspHub `bootloader_enter` while the probe is online. The XIAO has no held-key recovery: `BOOT` is the strapping pin `GPIO0` and starts ROM download mode instead.

## Build from Source

Tanzhen is a plain ESP-IDF project (ESP-IDF **v5.5.4**). The EspHub SDK version in `sdk.version` is fetched automatically.

```bash
# One board, by hand
idf.py -B build/xiao -D SDKCONFIG=build/xiao/sdkconfig \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;boards/seeed-studio/xiao-esp32-s3/sdkconfig.defaults" build

# What CI does: every board in project.json -> dist/<vendor>_<board>/{app.bin,build.json}
python3 scripts/build.py
python3 scripts/build.py m5stack/sticks3

npm run validate && npm test
```

## Repository Layout

| Path | Purpose |
| --- | --- |
| `project.json`, `images/` | EspHub project manifest (ID `847fb112-…`, boards, gallery) |
| `main/` | `app_main()`: bootloader-key check, EspHub agent, Wi-Fi, then `tanzhen_main()` |
| `components/tanzhen/` | Probe engine, JSON API, Web Console, LCD UI, and per-board layers (`probe_board_<board>.c`) |
| `boards/<vendor>/<board>/sdkconfig.defaults` | Board build config: target, flash, PSRAM, partition table, `CONFIG_TANZHEN_BOARD_*` |
| `partitions/` | EspHub A/B bootloader partition tables |
| `scripts/` | `build.py` (ESP-IDF builds), `validate.mjs`, `plan.mjs` (CI planning), `publish.mjs` (EspHub `/v1` publish) |

## Adding a Board

1. Add `config TANZHEN_BOARD_<NAME>` to `components/tanzhen/Kconfig` and select its `probe_board_<name>.c` in `components/tanzhen/CMakeLists.txt`.
2. Implement the board layer: `probe_hal_board()` (capabilities, default control pins, LCD labels), `probe_hal_board_init()`, `probe_hal_check_bootloader_key()`, `probe_hal_pin_allowed()` / `probe_hal_pin_label()`, display/keys/battery/EXT_5V hooks and `probe_hal_indicate()`.
3. Add `boards/<vendor>/<board>/sdkconfig.defaults` with `CONFIG_IDF_TARGET`, flash size, partition table, PSRAM (or the no-PSRAM mbedTLS/tunnel settings), and `CONFIG_TANZHEN_BOARD_<NAME>=y`.
4. Add the EspHub board ID to `project.json` `boards`. `npm run validate` checks that every board directory is declared, selects exactly one defined `TANZHEN_BOARD_*` symbol, and that boards without PSRAM enable `CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC` and `CONFIG_MBEDTLS_DYNAMIC_BUFFER`.

## History

Tanzhen started as **ESP Probe** in [`esphub-ai/awesome-m5stack-stick`](https://github.com/esphub-ai/awesome-m5stack-stick) (`projects/esp-probe`), where it gained XIAO ESP32-S3 ([#22](https://github.com/esphub-ai/awesome-m5stack-stick/pull/22)) and Cardputer-Adv ([#24](https://github.com/esphub-ai/awesome-m5stack-stick/pull/24)) support. It moved here as a standalone multi-board project. It is still the same EspHub project, so installed devices keep receiving updates. The NVS namespace `esp_probe` is unchanged, so saved pin configurations carry over.
