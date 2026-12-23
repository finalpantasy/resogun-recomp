/* The port's log files: every line starts with the local date and time,
 *
 *     2026-12-22 14:22:25.123 - Window: Borderless
 *
 * The program that writes the lines knows nothing of it: it prints into a pipe, and whoever started
 * it (launcher.c for the game, launcher_gui/main.cpp for the server and the relay tunnel) writes the
 * log from the other end. What was printed last before a crash is still in the pipe, so it is kept. */
#ifndef GOLF_LOG_LINES_H
#define GOLF_LOG_LINES_H

#include <stdio.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#endif

enum { GOLF_LOG_TIME = 80 };

/* "2026-12-22 14:22:25.123 - " */
static inline void golf_log_time(char out[GOLF_LOG_TIME]) {
#ifdef _WIN32
    SYSTEMTIME now;
    GetLocalTime(&now);
    snprintf(out, GOLF_LOG_TIME, "%04d-%02d-%02d %02d:%02d:%02d.%03d - ", now.wYear, now.wMonth, now.wDay,
             now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
#else
    struct timespec now;
    struct tm local;
    char date[32];
    clock_gettime(CLOCK_REALTIME, &now);
    localtime_r(&now.tv_sec, &local);
    strftime(date, sizeof date, "%Y-%m-%d %H:%M:%S", &local);
    snprintf(out, GOLF_LOG_TIME, "%s.%03d - ", date, (int)(now.tv_nsec / 1000000));
#endif
}

/* `file` is open in text mode; `mid_line` is set while its last line has no end yet. */
typedef struct { FILE *file; int mid_line; } GolfLog;

/* Adds output as it arrives, in pieces of any size. A line has the time its first piece arrived;
 * empty lines stay empty. */
static inline void golf_log_write(GolfLog *log, const char *data, size_t size) {
    char now[GOLF_LOG_TIME] = "";
    while (size) {
        const char *newline = (const char *)memchr(data, '\n', size);
        const size_t whole = newline ? (size_t)(newline - data) : size;
        size_t length = whole;
        if (newline && length && data[length - 1] == '\r') --length; /* the file's text mode adds its own */
        if (length) {
            if (!log->mid_line) {
                if (!now[0]) golf_log_time(now);
                fputs(now, log->file);
            }
            fwrite(data, 1, length, log->file);
            log->mid_line = 1;
        }
        if (!newline) break;
        fputc('\n', log->file);
        log->mid_line = 0;
        data += whole + 1;
        size -= whole + 1;
    }
    fflush(log->file);
}

/* The program ended, maybe in the middle of a line. */
static inline void golf_log_end(GolfLog *log) {
    if (log->mid_line) fputc('\n', log->file);
    log->mid_line = 0;
    fflush(log->file);
}

#endif
