#ifndef MLB17_RENDERDOC_BRIDGE_H
#define MLB17_RENDERDOC_BRIDGE_H

#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

bool rdoc_init(void);
bool rdoc_is_available(void);
void rdoc_set_capture_template(const char *path_template);
void rdoc_trigger_capture(void);
void rdoc_trigger_multi_frame_capture(uint32_t num_frames);
void rdoc_start_frame_capture(VkInstance instance, void *wnd_handle);
bool rdoc_end_frame_capture(VkInstance instance, void *wnd_handle);
void rdoc_set_capture_title(const char *title);
uint32_t rdoc_get_num_captures(void);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_RENDERDOC_BRIDGE_H */
