#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

#include "log.h"

static int shown = SLOG2_INFO;

void log_start(const char *program, int detail)
{
    slog2_buffer_set_config_t config = { .num_buffers = 1, .buffer_set_name = program,
                                         .buffer_config[0] = { .buffer_name = "events", .num_pages = 8 } };
    slog2_buffer_t buffer;

    if (detail) shown = SLOG2_DEBUG1;
    config.verbosity_level = (uint8_t)shown;
    if (slog2_register(&config, &buffer, 0) == 0) slog2_set_default_buffer(buffer);
}

void say(int severity, const char *format, ...)
{
    char line[PATH_MAX + 256];
    va_list args;
    int n;

    if (severity > shown) return;
    va_start(args, format);
    n = vsnprintf(line, sizeof line - 1, format, args);
    va_end(args);
    if (n > (int)sizeof line - 2) n = (int)sizeof line - 2;
    slog2f(NULL, 0, (uint8_t)severity, "%s", line);
    /* One write for each line, so lines from several processes don't run into each other. */
    line[n++] = '\n';
    if (write(STDERR_FILENO, line, (size_t)n) == -1) return;
}
