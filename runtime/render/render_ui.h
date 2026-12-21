/*
 * render_ui.h - the part of the renderer the menus (runtime/ui) use: they draw whole pictures into the
 * window themselves, with their own lists of GPU commands (sent while holding render_queue_lock), before
 * the game starts or while it is paused. (Kept apart from render.h, which C++ code can't include.)
 */
#ifndef RENDER_UI_H
#define RENDER_UI_H

#include <pthread.h>
#include "vk.h"

#ifdef __cplusplus
extern "C" {
#endif

/* render_ui_begin waits until the screen has taken the previous picture, then gives a window-sized image
 * to draw into (in Vulkan's GENERAL layout, read as plain UNORM colours) and the game's last picture
 * (last_view, or VK_NULL_HANDLE), which must not be changed; render_ui_end (after sending the commands) shows it. */
typedef struct { int slot, last; VkImage image; VkImageView view, last_view; uint32_t width, height; } RenderUiTarget;
VkFormat render_ui_format(void);
int render_ui_begin(RenderUiTarget *t);
void render_ui_end(const RenderUiTarget *t);
extern pthread_mutex_t render_queue_lock;

#ifdef __cplusplus
}
#endif
#endif
