// SPDX-License-Identifier: MIT
#include "eh_agent.h"
#include "probe_hal.h"

extern "C" void tanzhen_main(void);

extern "C" void app_main(void)
{
    probe_hal_check_bootloader_key();
    ESP_ERROR_CHECK(eh_agent_start());
    ESP_ERROR_CHECK(eh_manage_wifi());
    tanzhen_main();
}
