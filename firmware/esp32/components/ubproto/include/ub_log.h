// Logging shared by the portable components. The default writes to stderr;
// the ESP app routes it to ESP_LOG via ub_log_set_sink.
#pragma once

#include <stdarg.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { UB_LOG_ERROR = 1, UB_LOG_WARN, UB_LOG_INFO, UB_LOG_DEBUG };

typedef void (*ub_log_sink_fn)(int level, const char *msg);

void ub_log_set_sink(ub_log_sink_fn fn);
void ub_log_set_level(int level);
void ub_log(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

#define UB_LOGE(...) ub_log(UB_LOG_ERROR, __VA_ARGS__)
#define UB_LOGW(...) ub_log(UB_LOG_WARN, __VA_ARGS__)
#define UB_LOGI(...) ub_log(UB_LOG_INFO, __VA_ARGS__)
#define UB_LOGD(...) ub_log(UB_LOG_DEBUG, __VA_ARGS__)

#ifdef __cplusplus
}
#endif
