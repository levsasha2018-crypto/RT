#include "stdio-text-protocol/stdio-text-protocol.h"

#include <stddef.h>
#include <stdio.h>

#include "pico/stdlib.h"

static char line[STDIO_TEXT_PROTOCOL_QUOTED_LINE_SIZE];
static uint32_t length;
static bool overflow;
static command_t command;

void stdio_text_protocol_init(void)
{
    length = 0;
    overflow = false;
    command = (command_t){0};
}

static const command_t *split_line(bool truncated)
{
    command = (command_t){ .truncated = truncated };
    char *word = line;
    while (*word != '\0') {
        while (*word == ' ') {
            word++;
        }
        if (*word == '\0') {
            break;
        }
        char *start = word;
        while (*word != '\0' && *word != ' ') {
            word++;
        }
        if (*word != '\0') {
            *word++ = '\0';
        }
        if (command.name == NULL) {
            command.name = start;
        } else if (command.argc < STDIO_TEXT_PROTOCOL_MAX_ARGS) {
            command.argv[command.argc++] = start;
        } else {
            command.truncated = true;
        }
    }
    return command.name != NULL || command.truncated ? &command : NULL;
}

static bool read_line(size_t capacity, bool *truncated)
{
    const int symbol = getchar_timeout_us(0);
    if (symbol == PICO_ERROR_TIMEOUT) {
        return false;
    }
    if (symbol == '\r' || symbol == '\n') {
        if (length == 0) {
            return false;
        }
        line[length] = '\0';
        putchar('\n'); // Pico stdio emits CR LF.
        *truncated = overflow;
        length = 0;
        overflow = false;
        return true;
    }
    if (symbol == 0x08 || symbol == 0x7f) {
        if (length > 0 && (!overflow || capacity == STDIO_TEXT_PROTOCOL_LINE_SIZE)) {
            length--;
            overflow = false;
            printf("\b \b");
        }
        return false;
    }
    if (symbol >= 0x20 && symbol <= 0x7e) {
        if (length < capacity - 1) {
            line[length++] = (char)symbol;
            putchar(symbol);
        } else {
            overflow = true;
        }
    }
    return false;
}

const command_t *stdio_text_protocol_handle(void)
{
    bool truncated;
    return read_line(STDIO_TEXT_PROTOCOL_LINE_SIZE, &truncated) ? split_line(truncated) : NULL;
}

static bool read_quoted_word(char **read, char **write)
{
    ++*read;
    while (**read != '"' && **read != '\0') {
        if (**read == '\\') {
            ++*read;
            if (**read != '\\' && **read != '"') {
                return false;
            }
        }
        *(*write)++ = *(*read)++;
    }

    if (**read != '"') {
        return false;
    }
    ++*read;
    return **read == ' ' || **read == '\0';
}

const command_t *stdio_text_protocol_handle_quoted(bool *invalid_quotes)
{
    bool truncated;
    *invalid_quotes = false;
    if (!read_line(sizeof line, &truncated)) {
        return NULL;
    }

    command = (command_t){.truncated = truncated};
    if (truncated) {
        return &command;
    }

    char *read = line;
    char *write = line;
    while (*read == ' ') {
        ++read;
    }

    while (*read != '\0') {
        if (command.name == NULL) {
            command.name = write;
        } else if (command.argc < STDIO_TEXT_PROTOCOL_QUOTED_MAX_ARGS) {
            command.argv[command.argc++] = write;
        } else {
            command.truncated = true;
            break;
        }

        if (*read == '"') {
            if (!read_quoted_word(&read, &write)) {
                *invalid_quotes = true;
                return NULL;
            }
        } else {
            while (*read != ' ' && *read != '\0') {
                if (*read == '"') {
                    *invalid_quotes = true;
                    return NULL;
                }
                *write++ = *read++;
            }
        }

        while (*read == ' ') {
            ++read;
        }
        *write++ = '\0';
    }
    return command.name == NULL ? NULL : &command;
}
