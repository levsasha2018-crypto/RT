#include "slave/slave.h"
#include "platform/platform.h"
#include <stdatomic.h>

static _Atomic uint8_t led_state;

static enum { SPI_COMMAND, SPI_DATA, SPI_DONE } spi_phase;
static uint8_t spi_register;
static bool spi_reading;
#ifdef CORE1_BLINK_DEMO
enum { BLINK_PERIOD_MS = 500 };
static uint32_t last_toggle_ms;
#endif

static uint8_t read_register(uint8_t reg)
{
    if (reg == SLAVE_REG_STATE)
    {
        return atomic_load_explicit(&led_state, memory_order_relaxed);
    }

    return 0xFF;
}

static void write_register(uint8_t reg, uint8_t value)
{
    if (reg == SLAVE_REG_CMD && (value == 'e' || value == 'd'))
    {
        atomic_store_explicit(&led_state, value == 'e', memory_order_relaxed);
    }
    else if (reg == SLAVE_REG_STATE && value <= 1)
    {
        atomic_store_explicit(&led_state, value, memory_order_relaxed);
    }
}

void slave_device_init(void)
{
    platform_slave_init(SLAVE_I2C_ADDRESS, read_register, write_register);
#ifdef CORE1_BLINK_DEMO
    last_toggle_ms = platform_time_ms();
#endif
}

static void handle_spi_byte(uint8_t byte)
{
    switch (spi_phase)
    {
    case SPI_COMMAND:
        spi_register = byte & 0x7F;
        spi_reading = (byte & 0x80) != 0;
        if (spi_reading)
        {
            platform_spi_slave_reply(read_register(spi_register));
        }
        else
        {
            platform_spi_slave_reply(0x00);
        }
        spi_phase = SPI_DATA;
        break;
    case SPI_DATA:
        if (!spi_reading)
        {
            write_register(spi_register, byte);
        }
        spi_phase = SPI_DONE;
        break;
    case SPI_DONE:
        break;
    }
}

void slave_device_handle(void)
{
    uint8_t byte;
    while (platform_spi_slave_receive(&byte)) {
        handle_spi_byte(byte);
    }

    if (spi_phase != SPI_COMMAND && !platform_spi_slave_selected()) {
        platform_spi_slave_reset();
        spi_phase = SPI_COMMAND;
    }

#ifdef CORE1_BLINK_DEMO
    uint32_t now = platform_time_ms();
    if (now - last_toggle_ms >= BLINK_PERIOD_MS) {
        last_toggle_ms = now;
        atomic_fetch_xor_explicit(&led_state, 1, memory_order_relaxed);
    }
#endif
    platform_led_set(atomic_load_explicit(&led_state, memory_order_relaxed) != 0);
}
