#ifndef LOG_H
#define LOG_H

#include <sys/slog2.h>

/* Lines go to the system log (read them with slog2info) and to stderr. Detail lines only when asked for. */
void log_start(const char *program, int detail);
void say(int severity, const char *format, ...) __attribute__((format(printf, 2, 3)));

#endif
