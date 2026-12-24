#ifndef MLB17_LOG_H
#define MLB17_LOG_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum LogLevel {
    LOG_TRACE = 0,
    LOG_DEBUG = 1,
    LOG_INFO  = 2,
    LOG_WARN  = 3,
    LOG_ERROR = 4,
    LOG_FATAL = 5
} LogLevel;

typedef enum LogCategory {
    LOG_CAT_CORE   = 0,
    LOG_CAT_LOADER = 1,
    LOG_CAT_VMEM   = 2,
    LOG_CAT_SYNC   = 3,
    LOG_CAT_THREAD = 4,
    LOG_CAT_VFS    = 5,
    LOG_CAT_HLE    = 6,
    LOG_CAT_PM4    = 7,
    LOG_CAT_GCN    = 8,
    LOG_CAT_VK     = 9,
    LOG_CAT_PROF   = 10,
    LOG_CAT_COUNT
} LogCategory;

void log_init(LogLevel min_level, bool buffered);
void log_set_level(LogLevel min_level);
LogLevel log_get_level(void);
void log_set_buffered(bool buffered);
void log_flush(void);
void log_write(LogLevel level, LogCategory cat, const char *fmt, ...)
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;

const char *log_level_name(LogLevel level);
const char *log_cat_name(LogCategory cat);

/* Zero-overhead compile-out for TRACE/DEBUG when MLB17_ENABLE_DIAGNOSTICS == 0 */
#if defined(MLB17_ENABLE_DIAGNOSTICS) && (MLB17_ENABLE_DIAGNOSTICS == 1)
#  define LOG_TRACE_MSG(cat, ...) log_write(LOG_TRACE, (cat), __VA_ARGS__)
#  define LOG_DEBUG_MSG(cat, ...) log_write(LOG_DEBUG, (cat), __VA_ARGS__)
#else
#  define LOG_TRACE_MSG(cat, ...) ((void)0)
#  define LOG_DEBUG_MSG(cat, ...) ((void)0)
#endif

#define LOG_INFO_MSG(cat, ...)  log_write(LOG_INFO,  (cat), __VA_ARGS__)
#define LOG_WARN_MSG(cat, ...)  log_write(LOG_WARN,  (cat), __VA_ARGS__)
#define LOG_ERROR_MSG(cat, ...) log_write(LOG_ERROR, (cat), __VA_ARGS__)
#define LOG_FATAL_MSG(cat, ...) log_write(LOG_FATAL, (cat), __VA_ARGS__)

#ifdef __cplusplus
}
#endif

#endif /* MLB17_LOG_H */
