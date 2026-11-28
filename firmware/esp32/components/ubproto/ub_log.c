#include "ub_log.h"

#include <stdio.h>
#include <time.h>

static ub_log_sink_fn sink;
static int max_level = UB_LOG_INFO;

void ub_log_set_sink(ub_log_sink_fn fn) { sink = fn; }
void ub_log_set_level(int level) { max_level = level; }

void ub_log(int level, const char *fmt, ...)
{
    if (level > max_level) {
        return;
    }
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (sink) {
        sink(level, msg);
        return;
    }
    static const char *names[] = {"", "ERROR", "WARN", "INFO", "DEBUG"};
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    fprintf(stderr, "%02d:%02d:%02d %-5s %s\n", tm.tm_hour, tm.tm_min, tm.tm_sec,
            names[level >= 1 && level <= 4 ? level : 0], msg);
}
