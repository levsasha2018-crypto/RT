#include "api/api.h"
#include "platform/platform.h"
#include <stddef.h>
#include "slave/slave.h"

static void slave_core(void)
{
    slave_device_init();
    while (1) {
        slave_device_handle();
    }
}

int main(void)
{
    platform_master_init();
    platform_start_core1(slave_core);
    stdio_text_protocol_init();
    while (1) {
        const command_t *command = stdio_text_protocol_handle();
        if (command != NULL) {
            api_handle(command);
        }
    }
}
