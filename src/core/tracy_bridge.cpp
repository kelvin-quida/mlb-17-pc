#include "core/tracy_bridge.h"

#include <cstring>

#if defined(MLB17_ENABLE_TRACY) && (MLB17_ENABLE_TRACY == 1)

#include <tracy/Tracy.hpp>
#include <tracy/TracyC.h>

extern "C" {

bool mlb17_tracy_is_compiled(void) {
    return true;
}

uint64_t mlb17_tracy_zone_begin(const char *name,
                                const char *func,
                                const char *file,
                                uint32_t line,
                                uint32_t color) {
    uint64_t srcloc = ___tracy_alloc_srcloc_name(
        line,
        file ? file : "",
        file ? std::strlen(file) : 0u,
        func ? func : "",
        func ? std::strlen(func) : 0u,
        name ? name : "",
        name ? std::strlen(name) : 0u,
        color);
    TracyCZoneCtx ctx = ___tracy_emit_zone_begin_alloc(srcloc, 1);
    uint64_t tok = 0;
    std::memcpy(&tok, &ctx, sizeof(ctx) < sizeof(tok) ? sizeof(ctx) : sizeof(tok));
    return tok;
}

void mlb17_tracy_zone_end(uint64_t tok) {
    TracyCZoneCtx ctx{};
    std::memcpy(&ctx, &tok, sizeof(ctx) < sizeof(tok) ? sizeof(ctx) : sizeof(tok));
    ___tracy_emit_zone_end(ctx);
}

void mlb17_tracy_frame_mark(const char *name) {
    if (name && *name) {
        TracyCFrameMarkNamed(name);
    } else {
        TracyCFrameMark;
    }
}

void mlb17_tracy_plot_f64(const char *name, double val) {
    if (!name) return;
    ___tracy_emit_plot(name, val);
}

void mlb17_tracy_message(const char *msg, uint32_t color) {
    if (!msg) return;
    ___tracy_emit_messageC(msg, std::strlen(msg), color, 0);
}

void mlb17_tracy_set_thread_name(const char *name) {
    if (!name) return;
    ___tracy_set_thread_name(name);
}

void mlb17_tracy_alloc(const void *ptr, size_t size) {
    if (!ptr) return;
    ___tracy_emit_memory_alloc(ptr, size, 0);
}

void mlb17_tracy_free(const void *ptr) {
    if (!ptr) return;
    ___tracy_emit_memory_free(ptr, 0);
}

} /* extern "C" */

#else /* !MLB17_ENABLE_TRACY */

extern "C" {

bool mlb17_tracy_is_compiled(void) {
    return false;
}

uint64_t mlb17_tracy_zone_begin(const char *name,
                                const char *func,
                                const char *file,
                                uint32_t line,
                                uint32_t color) {
    (void)name; (void)func; (void)file; (void)line; (void)color;
    return 0u;
}

void mlb17_tracy_zone_end(uint64_t ctx) {
    (void)ctx;
}

void mlb17_tracy_frame_mark(const char *name) {
    (void)name;
}

void mlb17_tracy_plot_f64(const char *name, double val) {
    (void)name; (void)val;
}

void mlb17_tracy_message(const char *msg, uint32_t color) {
    (void)msg; (void)color;
}

void mlb17_tracy_set_thread_name(const char *name) {
    (void)name;
}

void mlb17_tracy_alloc(const void *ptr, size_t size) {
    (void)ptr; (void)size;
}

void mlb17_tracy_free(const void *ptr) {
    (void)ptr;
}

} /* extern "C" */

#endif /* MLB17_ENABLE_TRACY */
