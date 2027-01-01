/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */

#ifndef WESTON_BACKEND_PIE_H
#define WESTON_BACKEND_PIE_H

#include <libweston/libweston.h>

#ifdef  __cplusplus
extern "C" {
#endif

#define WESTON_PIE_BACKEND_CONFIG_VERSION 4

/* Usage: the backend calls vulkan_start just before it starts the Vulkan
 * renderer. When it returns false, WESTON_RENDERER_AUTO starts pixman. The
 * backend sets vulkan_failed when it tried the Vulkan renderer and the
 * renderer did not start. */
struct weston_pie_backend_config {
	struct weston_backend_config base;
	enum weston_renderer_type renderer;
	bool (*vulkan_start)(void);
	bool vulkan_failed;
};

/* Usage: the handler runs just before Weston exits because the GPU did not
 * complete its last frames at shutdown, and when the display service stopped
 * under the Vulkan renderer. It must be async-signal-safe.
 * weston_pie_gpu_exit calls it. */
void
weston_pie_set_gpu_exit_handler(void (*handler)(const char *reason));
void
weston_pie_gpu_exit(const char *reason);

#ifdef  __cplusplus
}
#endif

#endif
