# SPDX-License-Identifier: MIT
# Tanzhen (探针) — 1-to-1 GPIO/UART ESP32 flasher, EspHub serial console bridge, MQTT/CLI API,
# embedded Web Console over LAN + EspHub Tunnel, and (StickS3 / Cardputer-Adv) LCD monitor.
# The board layer is selected by Kconfig TANZHEN_BOARD (see boards/<vendor>/<board>/sdkconfig.defaults).

set(probe_srcs
    "probe_app.c"
    "probe_hal_esp32.c"
    "probe_engine.c"
    "probe_api.c"
    "probe_ui.c"
    "probe_web.c"
)
if(CONFIG_TANZHEN_BOARD_XIAO_ESP32S3)
    list(APPEND probe_srcs "probe_board_xiao_esp32s3.c")
elseif(CONFIG_TANZHEN_BOARD_CARDPUTER_ADV)
    list(APPEND probe_srcs "probe_board_cardputer_adv.c")
else()
    list(APPEND probe_srcs "probe_board_sticks3.c")
endif()
set(probe_includes ".")
set(esf_srcs)
set(esf_priv_includes)

if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    include(FetchContent)
    FetchContent_Declare(esp_serial_flasher_src
        URL https://codeload.github.com/espressif/esp-serial-flasher/tar.gz/0f001d25a81110ed73d4ca9c14a7ed7a4b608fc9
        URL_HASH SHA256=ce831ac24ea86c05fe97f1c1c2dcfa2755255d2bc5b7b9e28abb6205ff7f7626
    )
    FetchContent_GetProperties(esp_serial_flasher_src)
    if(NOT esp_serial_flasher_src_POPULATED)
        FetchContent_Populate(esp_serial_flasher_src)
    endif()

    set(esf "${esp_serial_flasher_src_SOURCE_DIR}")
    set(esf_srcs
        "${esf}/src/md5_hash.c"
        "${esf}/src/esp_loader.c"
        "${esf}/src/esp_targets.c"
        "${esf}/src/protocol_serial.c"
        "${esf}/src/protocol_uart.c"
        "${esf}/src/protocol_spi.c"
        "${esf}/src/protocol_sdio.c"
        "${esf}/src/slip.c"
        "${esf}/src/stubs/esp_stub_bundled.c"
        "${esf}/src/stubs/esp_stub_esp8266.c"
        "${esf}/src/stubs/esp_stub_esp32.c"
        "${esf}/src/stubs/esp_stub_esp32s2.c"
        "${esf}/src/stubs/esp_stub_esp32c3.c"
        "${esf}/src/stubs/esp_stub_esp32s3.c"
        "${esf}/src/stubs/esp_stub_esp32c2.c"
        "${esf}/src/stubs/esp_stub_esp32c5.c"
        "${esf}/src/stubs/esp_stub_esp32h2.c"
        "${esf}/src/stubs/esp_stub_esp32h21.c"
        "${esf}/src/stubs/esp_stub_esp32c6.c"
        "${esf}/src/stubs/esp_stub_esp32p4.c"
        "${esf}/src/stubs/esp_stub_esp32p4rev1.c"
        "${esf}/src/stubs/esp_stub_esp32c61.c"
        "${esf}/src/stubs/esp_stub_esp32s31.c"
        "${esf}/src/stubs/esp_stub_esp32h4.c"
    )
    list(APPEND probe_includes "${esf}/include" "${esf}/port")
    set(esf_priv_includes "${esf}/private_include" "${esf}/port/common")
endif()

idf_component_register(
    SRCS ${probe_srcs} ${esf_srcs}
    INCLUDE_DIRS ${probe_includes}
    PRIV_INCLUDE_DIRS ${esf_priv_includes}
    PRIV_REQUIRES
        eh_agent
        app_update
        driver
        esp_adc
        esp_driver_gpio
        esp_driver_i2c
        esp_driver_ledc
        esp_driver_spi
        esp_driver_uart
        esp_driver_usb_serial_jtag
        esp_http_client
        esp_http_server
        esp_lcd
        esp_netif
        esp_timer
        esp_wifi
        esp_hw_support
        json
        mbedtls
        nvs_flash
)

target_compile_definitions(${COMPONENT_LIB} PRIVATE
    SERIAL_FLASHER_LOG_LEVEL=2
    SERIAL_FLASHER_RESET_HOLD_TIME_MS=100
    SERIAL_FLASHER_BOOT_HOLD_TIME_MS=50
    SERIAL_FLASHER_WRITE_BLOCK_RETRIES=3
    SERIAL_FLASHER_RESET_INVERT=false
    SERIAL_FLASHER_BOOT_INVERT=false
)
