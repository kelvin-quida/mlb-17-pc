#ifndef MLB17_TRACY_BRIDGE_H
#define MLB17_TRACY_BRIDGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef MLB17_ENABLE_TRACY
#define MLB17_ENABLE_TRACY 0
#endif

bool mlb17_tracy_is_compiled(void);
uint64_t mlb17_tracy_zone_begin(const char *name,
                                const char *func,
                                const char *file,
                                uint32_t line,
                                uint32_t color);
void mlb17_tracy_zone_end(uint64_t ctx);
void mlb17_tracy_frame_mark(const char *name);
void mlb17_tracy_plot_f64(const char *name, double val);
void mlb17_tracy_message(const char *msg, uint32_t color);
void mlb17_tracy_set_thread_name(const char *name);
void mlb17_tracy_alloc(const void *ptr, size_t size);
void mlb17_tracy_free(const void *ptr);

#if MLB17_ENABLE_TRACY
#  define MLB17_TRACY_ZONE_BEGIN(name, color) \
       mlb17_tracy_zone_begin((name), __func__, __FILE__, (uint32_t)__LINE__, (color))
#  define MLB17_TRACY_ZONE_END(tok)           mlb17_tracy_zone_end((tok))
#  define MLB17_TRACY_FRAME_MARK(name)        mlb17_tracy_frame_mark((name))
#  define MLB17_TRACY_PLOT(name, val)         mlb17_tracy_plot_f64((name), (val))
#  define MLB17_TRACY_MSG(msg, color)         mlb17_tracy_message((msg), (color))
#  define MLB17_TRACY_THREAD_NAME(name)       mlb17_tracy_set_thread_name((name))
#  define MLB17_TRACY_ALLOC(ptr, size)        mlb17_tracy_alloc((ptr), (size))
#  define MLB17_TRACY_FREE(ptr)               mlb17_tracy_free((ptr))
#else
#  define MLB17_TRACY_ZONE_BEGIN(name, color) ((uint64_t)0)
#  define MLB17_TRACY_ZONE_END(tok)           ((void)(tok))
#  define MLB17_TRACY_FRAME_MARK(name)        ((void)0)
#  define MLB17_TRACY_PLOT(name, val)         ((void)0)
#  define MLB17_TRACY_MSG(msg, color)         ((void)0)
#  define MLB17_TRACY_THREAD_NAME(name)       ((void)0)
#  define MLB17_TRACY_ALLOC(ptr, size)        ((void)0)
#  define MLB17_TRACY_FREE(ptr)               ((void)0)
#endif

#ifdef __cplusplus
}
#endif

#endif /* MLB17_TRACY_BRIDGE_H */
