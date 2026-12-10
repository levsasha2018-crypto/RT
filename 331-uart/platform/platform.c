#include "platform/platform.h"
#include "hardware/adc.h"
#include "hardware/dma.h"
#include "hardware/irq.h"
#include "hardware/uart.h"
#include "pico/stdlib.h"

enum { BUTTON_PIN = 15, LINE_PIN = 22, LED_PIN = 25, ADC_PIN = 26, RX_BUFFER_SIZE = 128 };
enum { UART_CHARACTER_ERRORS = PLATFORM_UART_FE | PLATFORM_UART_PE | PLATFORM_UART_BE };
static volatile uint8_t rx_buffer[RX_BUFFER_SIZE];
static volatile size_t rx_count;
static volatile uint32_t rx_errors;
static bool rx_irq_enabled;
static uint32_t read_errors[2];

static int block_channel;
static uint16_t block_samples[PLATFORM_BLOCK_MAX];
static uint32_t block_start_us;
static volatile uint32_t block_end_us;
static volatile bool block_ready;
static volatile bool block_active;

static uart_inst_t *uart_of(platform_uart_t uart)
{
    return uart == PLATFORM_UART0 ? uart0 : uart1;
}

static void on_uart0_rx(void)
{
    while (uart_is_readable(uart0)) {
        uint32_t word = uart_get_hw(uart0)->dr;
        rx_errors |= (word >> 8) & UART_CHARACTER_ERRORS;
        if (rx_count < RX_BUFFER_SIZE) {
            rx_buffer[rx_count++] = (uint8_t)word;
        } else {
            rx_errors |= PLATFORM_UART_OE;
        }
    }
}

static void on_block_done(void)
{
    dma_channel_acknowledge_irq1(block_channel);
    block_end_us = time_us_32();
    adc_run(false);
    adc_fifo_drain();
    adc_fifo_setup(false, false, 0, false, false);
    block_ready = true;
    block_active = false;
}

void platform_init(void)
{
    stdio_init_all();
    gpio_init(LED_PIN);
    gpio_set_dir(LED_PIN, GPIO_OUT);
    gpio_init(BUTTON_PIN);
    gpio_set_dir(BUTTON_PIN, GPIO_IN);
    gpio_pull_up(BUTTON_PIN);
    gpio_init(LINE_PIN);
    platform_line_set(PLATFORM_LINE_PUSH_PULL, false);
    adc_init();
    adc_gpio_init(ADC_PIN);
    adc_select_input(0);

    uart_init(uart0, 115200);
    uart_init(uart1, 115200);
    gpio_set_function(8, GPIO_FUNC_UART);
    gpio_set_function(9, GPIO_FUNC_UART);
    gpio_pull_up(9);
    platform_uart_loop_set(false);
    irq_set_exclusive_handler(UART0_IRQ, on_uart0_rx);
    irq_set_enabled(UART0_IRQ, true);

    block_channel = dma_claim_unused_channel(true);
    dma_channel_set_irq1_enabled(block_channel, true);
    irq_set_exclusive_handler(DMA_IRQ_1, on_block_done);
    irq_set_enabled(DMA_IRQ_1, true);
}

void platform_led_set(bool on)
{
    gpio_put(LED_PIN, on);
}

bool platform_button_read(void)
{
    return !gpio_get(BUTTON_PIN);
}

void platform_line_set(platform_line_mode_t mode, bool high)
{
    if (mode == PLATFORM_LINE_PUSH_PULL) {
        gpio_disable_pulls(LINE_PIN);
        gpio_put(LINE_PIN, high);
        gpio_set_dir(LINE_PIN, GPIO_OUT);
        return;
    }
    gpio_put(LINE_PIN, false);
    gpio_pull_up(LINE_PIN);
    gpio_set_dir(LINE_PIN, high ? GPIO_IN : GPIO_OUT);
}

float platform_voltage_read(void)
{
    return adc_read() * (3.3f / 4096.0f);
}

void platform_uart_loop_set(bool internal)
{
    gpio_set_function(0, internal ? GPIO_FUNC_NULL : GPIO_FUNC_UART);
    gpio_set_function(1, internal ? GPIO_FUNC_NULL : GPIO_FUNC_UART);
    gpio_pull_up(1);
    if (internal) {
        hw_set_bits(&uart_get_hw(uart0)->cr, UART_UARTCR_LBE_BITS);
    } else {
        hw_clear_bits(&uart_get_hw(uart0)->cr, UART_UARTCR_LBE_BITS);
    }
}

void platform_uart_clear(platform_uart_t uart)
{
    uart_inst_t *port = uart_of(uart);
    if (uart == PLATFORM_UART0) uart_set_irqs_enabled(uart0, false, false);
    while (uart_is_readable(port)) {
        (void)uart_get_hw(port)->dr;
    }
    uart_get_hw(port)->rsr = 0;
    uart_get_hw(port)->icr = UART_UARTICR_OEIC_BITS;
    read_errors[uart] = 0;
    if (uart == PLATFORM_UART0) {
        rx_count = 0;
        rx_errors = 0;
        uart_set_irqs_enabled(uart0, rx_irq_enabled, false);
    }
}

bool platform_uart_put(platform_uart_t uart, uint8_t byte)
{
    uart_inst_t *port = uart_of(uart);
    if (!uart_is_writable(port)) return false;
    uart_get_hw(port)->dr = byte;
    return true;
}

bool platform_uart_busy(platform_uart_t uart)
{
    return (uart_get_hw(uart_of(uart))->fr & UART_UARTFR_BUSY_BITS) != 0;
}

size_t platform_uart_read(platform_uart_t uart, uint8_t *data, size_t size)
{
    uart_inst_t *port = uart_of(uart);
    size_t count = 0;
    if (uart == PLATFORM_UART0) {
        uart_set_irqs_enabled(uart0, false, false);
        while (count < size && count < rx_count) {
            data[count] = rx_buffer[count];
            ++count;
        }
        read_errors[uart] |= rx_errors;
        if (rx_count > count) read_errors[uart] |= PLATFORM_UART_OE;
        rx_count = 0;
        rx_errors = 0;
    }
    while (count < size && uart_is_readable(port)) {
        uint32_t word = uart_get_hw(port)->dr;
        data[count++] = (uint8_t)word;
        read_errors[uart] |= (word >> 8) & UART_CHARACTER_ERRORS;
    }
    if (uart == PLATFORM_UART0) uart_set_irqs_enabled(uart0, rx_irq_enabled, false);
    return count;
}

uint32_t platform_uart_errors(platform_uart_t uart)
{
    uart_hw_t *hw = uart_get_hw(uart_of(uart));
    uint32_t errors = read_errors[uart] | (hw->rsr & UART_CHARACTER_ERRORS);
    // PL011 может пометить первый байт следующего блока старым OE.
    // Сброшенный перед приёмом флаг прерывания показывает новое переполнение FIFO.
    if (hw->ris & UART_UARTRIS_OERIS_BITS) {
        errors |= PLATFORM_UART_OE;
    }
    return errors;
}

uint32_t platform_uart_baud_set(platform_uart_t uart, uint32_t baud)
{
    return uart_set_baudrate(uart_of(uart), baud);
}

void platform_uart_parity_set(platform_uart_t uart, platform_parity_t parity)
{
    const uart_parity_t formats[] = {UART_PARITY_NONE, UART_PARITY_EVEN, UART_PARITY_ODD};
    uart_set_format(uart_of(uart), 8, 1, formats[parity]);
}

void platform_uart_rx_irq_set(bool on)
{
    rx_irq_enabled = on;
    uart_set_irqs_enabled(uart0, on, false);
}

bool platform_block_start(uint32_t count)
{
    if (block_active || count == 0 || count > PLATFORM_BLOCK_MAX) return false;
    adc_select_input(0);
    adc_fifo_drain();
    adc_fifo_setup(true, true, 1, false, false);
    adc_set_clkdiv(0);

    dma_channel_config cfg = dma_channel_get_default_config(block_channel);
    channel_config_set_transfer_data_size(&cfg, DMA_SIZE_16);
    channel_config_set_read_increment(&cfg, false);
    channel_config_set_write_increment(&cfg, true);
    channel_config_set_dreq(&cfg, DREQ_ADC);
    block_ready = false;
    block_active = true;
    dma_channel_configure(block_channel, &cfg, block_samples, &adc_hw->fifo, count, true);
    block_start_us = time_us_32();
    adc_run(true);
    return true;
}

bool platform_block_done(void) { return block_ready; }
const uint16_t *platform_block_samples(void) { return block_samples; }
uint32_t platform_block_time_us(void) { return block_end_us - block_start_us; }
