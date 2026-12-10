#include "api/api-commands.h"
#include "block-task/block-task.h"
#include "button-task/button-task.h"
#include "device/device.h"
#include "edge-task/edge-task.h"
#include "firmware.h"
#include "led-task/led-task.h"
#include "pi-task/pi-task.h"
#include "profiling/profiling.h"
#include "systime/systime.h"
#include "uart-task/uart-task.h"
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { TEXT_MAX = 32, SCOPE_TEXT_MAX = 4, SCOPE_BAUD_MIN = 9600 };
static bool scope_active, scope_tx_done, scope_dma_done;
static uint32_t scope_baud, scope_count, scope_errors;
static const uint16_t *scope_samples;
static uint8_t scope_rx[SCOPE_TEXT_MAX];
static size_t scope_rx_len;
static uint8_t block_data[UART_TASK_MAX];
static bool block_irq;

static void print_info(const command_t *command)
{
    (void)command;
    device_info_t info;
    device_get_info(&info);
    printf("name: %s\nversion: %s\nproject: %s\nrepo: %s\nboard: %s\nserial: %s\n",
           FIRMWARE_NAME, FIRMWARE_VERSION, FIRMWARE_PROJECT, FIRMWARE_REPO,
           info.board, info.serial);
    printf("chip: manufacturer 0x%03x, part 0x%04x, revision %u\npico-sdk: %s\n",
           (unsigned)info.manufacturer, (unsigned)info.part,
           (unsigned)info.revision, info.sdk_version);
}

static void print_uptime(const command_t *command)
{
    (void)command;
    printf("uptime: %llu ms\n", (unsigned long long)systime_ms());
}

static bool parse_u32(const char *text, uint32_t *value)
{
    if (text == NULL || *text == '\0') {
        return false;
    }
    for (const char *p = text; *p != '\0'; p++) {
        if (*p < '0' || *p > '9') {
            return false;
        }
    }
    errno = 0;
    char *end;
    const unsigned long number = strtoul(text, &end, 10);
    if (errno == ERANGE || *end != '\0' || number > UINT32_MAX) {
        return false;
    }
    *value = (uint32_t)number;
    return true;
}

static void print_led(void)
{
    const char *name = "off";
    switch (led_task_get_state()) {
    case LED_STATE_OFF: break;
    case LED_STATE_ON: name = "on"; break;
    case LED_STATE_BLINK: name = "blink"; break;
    }
    printf("led: %s, period %u ms\n", name, (unsigned)led_task_get_period_ms());
}

static void cmd_led_enable(const command_t *command)
{
    (void)command;
    led_task_set_state(LED_STATE_ON);
    print_led();
}

static void cmd_led_disable(const command_t *command)
{
    (void)command;
    led_task_set_state(LED_STATE_OFF);
    print_led();
}

static void cmd_led_blink(const command_t *command)
{
    (void)command;
    led_task_set_state(LED_STATE_BLINK);
    print_led();
}

static void cmd_led_period(const command_t *command)
{
    uint32_t period_ms;
    if (command->argc != 1 || !parse_u32(command->argv[0], &period_ms)) {
        printf("error: usage led_period <period_ms>\n");
        return;
    }
    if (!led_task_set_period_ms(period_ms)) {
        printf("error: period_ms must be greater than 0\n");
        return;
    }
    print_led();
}

static void cmd_button(const command_t *command)
{
    (void)command;
    printf("button: %s, presses %u\n",
           button_task_is_pressed() ? "pressed" : "released",
           (unsigned)button_task_get_press_count());
}

static void cmd_pi_start(const command_t *command)
{
    uint32_t terms = 1000000;
    if (command->argc > 1 ||
        (command->argc == 1 && !parse_u32(command->argv[0], &terms))) {
        printf("error: usage pi_start [<terms>]\n");
        return;
    }
    if (terms == 0) {
        printf("error: terms must be greater than 0\n");
        return;
    }
    if (!pi_task_start(terms)) {
        printf("error: pi is busy\n");
        return;
    }
    printf("pi: started, %u terms\n", (unsigned)terms);
}

static void cmd_pi(const command_t *command)
{
    (void)command;
    double value;
    uint64_t elapsed_ms;
    switch (pi_task_get_result(&value, &elapsed_ms)) {
    case PI_STATE_NOT_STARTED:
        printf("pi: not started\n");
        break;
    case PI_STATE_RUNNING:
        printf("pi: running\n");
        break;
    case PI_STATE_READY:
        printf("pi: %.9f in %llu ms\n", value, (unsigned long long)elapsed_ms);
        break;
    }
}

static void cmd_profiling(const command_t *command)
{
    (void)command;
#if PROFILING_ENABLED
    profiling_result_t result;
    for (uint32_t id = 0; id < PROFILING_STOPWATCH_COUNT; id++) {
        if (profiling_get(id, &result)) {
            printf("%-10s count %-10u mean %.2f us  max %u us\n",
                   result.name, (unsigned)result.count,
                   (double)result.mean_us, (unsigned)result.max_us);
        }
    }
#else
    printf("profiling is disabled in this build\n");
#endif
}

static void cmd_profiling_reset(const command_t *command)
{
    (void)command;
    profiling_reset();
    printf("profiling reset\n");
}

static void print_bytes(const uint8_t *data, size_t count)
{
    for (size_t i = 0; i < count; ++i)
        putchar(isprint(data[i]) ? data[i] : '.');
}

static void print_errors(uint32_t errors)
{
    static const char *const names[] = {"FE", "PE", "BE", "OE"};
    printf("err:");
    if (!errors) printf(" none");
    for (unsigned i = 0; i < 4; ++i) {
        if (errors & (1u << i)) printf(" %s", names[i]);
    }
    puts("");
}

static void print_rx(const char *prefix, const uint8_t *data, size_t count, uint32_t errors)
{
    printf("%s ", prefix);
    print_bytes(data, count);
    putchar(' ');
    print_errors(errors);
}

static bool uart_available(void)
{
    if (!scope_active && !uart_task_busy()) return true;
    puts("error: uart is busy");
    return false;
}

static void print_edge(platform_line_mode_t mode, bool ok, uint32_t rise_us, uint32_t fall_us)
{
    const char *label = mode == PLATFORM_LINE_PUSH_PULL ? "pp" : "od";
    if (ok) {
        printf("edge %s: rise %.3f ms, fall %.3f ms\n", label,
               rise_us / 1000.0, fall_us / 1000.0);
    } else {
        printf("edge %s: timeout\n", label);
    }
}

static void cmd_edge(const command_t *command)
{
    platform_line_mode_t mode;
    if (command->argc == 1 && strcmp(command->argv[0], "pp") == 0) {
        mode = PLATFORM_LINE_PUSH_PULL;
    } else if (command->argc == 1 && strcmp(command->argv[0], "od") == 0) {
        mode = PLATFORM_LINE_OPEN_DRAIN;
    } else {
        puts("error: usage edge pp|od");
        return;
    }
    if (scope_active || !edge_task_start(mode, print_edge)) puts("error: edge is busy");
}

static void cmd_loop(const command_t *command)
{
    if (command->argc != 1 || (strcmp(command->argv[0], "internal") &&
        strcmp(command->argv[0], "pins"))) {
        puts("error: usage loop internal|pins");
        return;
    }
    if (!uart_available()) return;
    platform_uart_loop_set(strcmp(command->argv[0], "internal") == 0);
    printf("loop: %s\n", command->argv[0]);
}

static void echo_done(const uint8_t *data, size_t size, uint32_t errors)
{
    print_rx("rx:", data, size, errors);
}

static void link_back(const uint8_t *data, size_t size, uint32_t errors)
{
    print_rx("1->0:", data, size, errors);
}

static void link_forth(const uint8_t *data, size_t size, uint32_t errors)
{
    print_rx("0->1:", data, size, errors);
    if (size != 0) uart_task_start(PLATFORM_UART1, PLATFORM_UART0, data, size, link_back);
}

static const char *read_text(const command_t *command, const char *usage)
{
    if (command->argc != 1) {
        puts(usage);
        return NULL;
    }
    if (strlen(command->argv[0]) > TEXT_MAX) {
        puts("error: text longer than 32");
        return NULL;
    }
    return command->argv[0];
}

static void cmd_echo(const command_t *command)
{
    const char *data = read_text(command, "error: usage echo <text>");
    if (data && uart_available())
        uart_task_start(PLATFORM_UART0, PLATFORM_UART0, (const uint8_t *)data, strlen(data), echo_done);
}

static void cmd_link(const command_t *command)
{
    const char *data = read_text(command, "error: usage link <text>");
    if (data && uart_available()) {
        platform_uart_loop_set(false);
        uart_task_start(PLATFORM_UART0, PLATFORM_UART1, (const uint8_t *)data, strlen(data), link_forth);
    }
}

static bool read_integer(const char *text, long *value)
{
    const char *digit = text;
    if (*digit == '-' || *digit == '+') ++digit;
    if (*digit == '\0') return false;
    for (; *digit; ++digit) {
        if (*digit < '0' || *digit > '9') return false;
    }
    errno = 0;
    *value = strtol(text, NULL, 10);
    return errno != ERANGE;
}

static void cmd_baud_shift(const command_t *command)
{
    long percent;
    if (command->argc != 1 || !read_integer(command->argv[0], &percent)) {
        puts("error: usage baud_shift <percent>");
        return;
    }
    if (percent < -50 || percent > 50) {
        puts("error: percent must be -50..50");
        return;
    }
    if (!uart_available()) return;
    uint32_t baud = PLATFORM_UART_BAUD * (100 + percent) / 100;
    printf("baud_shift: uart1 %u baud\n", (unsigned)platform_uart_baud_set(PLATFORM_UART1, baud));
}

static bool read_parity(const char *text, platform_parity_t *parity)
{
    static const char *const modes[] = {"none", "even", "odd"};
    for (unsigned i = 0; i < sizeof(modes) / sizeof(*modes); ++i) {
        if (strcmp(text, modes[i]) == 0) {
            *parity = (platform_parity_t)i;
            return true;
        }
    }
    return false;
}

static void cmd_parity(const command_t *command)
{
    platform_parity_t rx, tx;
    if (command->argc != 2 || !read_parity(command->argv[0], &rx) ||
        !read_parity(command->argv[1], &tx)) {
        puts("error: usage parity none|even|odd none|even|odd");
        return;
    }
    if (!uart_available()) return;
    platform_uart_parity_set(PLATFORM_UART0, rx);
    platform_uart_parity_set(PLATFORM_UART1, tx);
    printf("parity: uart0 %s, uart1 %s\n", command->argv[0], command->argv[1]);
}

static void text_done(const uint8_t *data, size_t size, uint32_t errors)
{
    printf("text: %u chars ", (unsigned)size);
    print_bytes(data, size);
    putchar(' ');
    print_errors(errors);
}

static void cmd_text(const command_t *command)
{
    static const uint8_t text_line[] = "0123456789ABCDEFGHIJKLMNOPQRSTUV";
    if (command->argc != 0) {
        puts("error: usage text");
        return;
    }
    if (uart_available()) {
        platform_uart_loop_set(false);
        uart_task_start(PLATFORM_UART1, PLATFORM_UART0, text_line, sizeof(text_line) - 1, text_done);
    }
}

static void block_done(const uint8_t *data, size_t size, uint32_t errors)
{
    platform_uart_rx_irq_set(false);
    printf("block %s: %u/%u %s, ", block_irq ? "irq" : "poll", (unsigned)size, UART_TASK_MAX,
           size && memcmp(data, block_data, size) == 0 ? "match" : "mismatch");
    print_errors(errors);
}

static void cmd_block(const command_t *command)
{
    if (command->argc != 1 || (strcmp(command->argv[0], "irq") && strcmp(command->argv[0], "poll"))) {
        puts("error: usage block irq|poll");
        return;
    }
    if (!uart_available()) return;
    block_irq = strcmp(command->argv[0], "irq") == 0;
    for (size_t i = 0; i < sizeof(block_data); ++i) block_data[i] = (uint8_t)i;
    platform_uart_loop_set(false);
    platform_uart_rx_irq_set(block_irq);
    if (!uart_task_start(PLATFORM_UART1, PLATFORM_UART0, block_data, sizeof(block_data), block_done))
        platform_uart_rx_irq_set(false);
}

static void reset_scope_baud(void)
{
    platform_uart_baud_set(PLATFORM_UART0, PLATFORM_UART_BAUD);
    platform_uart_baud_set(PLATFORM_UART1, PLATFORM_UART_BAUD);
}

static void complete_scope(void)
{
    if (!scope_tx_done || !scope_dma_done) return;

    reset_scope_baud();
    printf("scope: %u samples, %u Hz, %u baud, uart1 ", (unsigned)scope_count,
           PLATFORM_SAMPLE_RATE_HZ, (unsigned)scope_baud);
    print_bytes(scope_rx, scope_rx_len);
    putchar(' ');
    print_errors(scope_errors);

    for (uint32_t i = 0; i < scope_count; i += 16) {
        char line[16 * 5 + 1];
        size_t used = 0;
        for (uint32_t j = i; j < scope_count && j < i + 16; ++j) {
            int length = snprintf(line + used, sizeof(line) - used, "%s%u",
                                  j == i ? "" : " ", (unsigned)scope_samples[j]);
            used += (size_t)length;
        }
        puts(line);
    }
    puts("scope: end");
    scope_active = false;
}

static void scope_rx_done(const uint8_t *data, size_t size, uint32_t errors)
{
    scope_rx_len = size < sizeof(scope_rx) ? size : sizeof(scope_rx);
    memcpy(scope_rx, data, scope_rx_len);
    scope_errors = errors;
    scope_tx_done = true;
    complete_scope();
}

static void scope_capture_done(const uint16_t *samples, uint32_t count, uint32_t elapsed_us)
{
    (void)elapsed_us;
    scope_samples = samples;
    scope_count = count;
    scope_dma_done = true;
    complete_scope();
}

static void cmd_scope(const command_t *command)
{
    long baud;
    if (command->argc != 2 || !read_integer(command->argv[0], &baud) ||
        baud < SCOPE_BAUD_MIN || baud > PLATFORM_UART_BAUD ||
        strlen(command->argv[1]) > SCOPE_TEXT_MAX) {
        puts("error: usage scope <baud> <text>");
        return;
    }
    if (!uart_available()) return;
    if (edge_task_busy()) {
        puts("error: adc busy");
        return;
    }
    platform_uart_loop_set(false);
    platform_uart_baud_set(PLATFORM_UART0, (uint32_t)baud);
    platform_uart_baud_set(PLATFORM_UART1, (uint32_t)baud);
    if (!block_task_start(PLATFORM_BLOCK_MAX, scope_capture_done)) {
        reset_scope_baud();
        puts("error: adc busy");
        return;
    }
    scope_active = true;
    scope_tx_done = false;
    scope_dma_done = false;
    scope_baud = (uint32_t)baud;
    const char *data = command->argv[1];
    uart_task_start(PLATFORM_UART0, PLATFORM_UART1, (const uint8_t *)data, strlen(data), scope_rx_done);
}

const api_command_t api_commands[] = {
    {"info", "device passport", print_info},
    {"uptime", "time since reset", print_uptime},
    { "led_enable", "turn LED on", cmd_led_enable },
    { "led_disable", "turn LED off", cmd_led_disable },
    { "led_blink", "blink LED", cmd_led_blink },
    { "led_period", "set blink period: led_period <period_ms>", cmd_led_period },
    { "button", "button state and press count", cmd_button },
    { "pi_start", "start pi calculation: pi_start [<terms>]", cmd_pi_start },
    { "pi", "pi calculation state or last result", cmd_pi },
    { "profiling", "stopwatch counts, means and maxima", cmd_profiling },
    { "profiling_reset", "reset all stopwatches", cmd_profiling_reset },
    {"edge", "rise and fall of the RC line: edge pp|od", cmd_edge},
    {"loop", "UART0 loopback: loop internal|pins", cmd_loop},
    {"echo", "text through UART0 and back: echo <text>", cmd_echo},
    {"link", "UART0 to UART1 and back: link <text>", cmd_link},
    {"baud_shift", "shift UART1 baud rate: baud_shift <percent>", cmd_baud_shift},
    {"text", "32 characters from UART1 to UART0", cmd_text},
    {"parity", "parity of UART0 and UART1: parity <rx> <tx>", cmd_parity},
    {"block", "64 bytes from UART1 to UART0: block irq|poll", cmd_block},
    {"scope", "UART0 line on ADC: scope <baud> <text>", cmd_scope},
};
const uint32_t api_command_count = sizeof(api_commands) / sizeof(api_commands[0]);
