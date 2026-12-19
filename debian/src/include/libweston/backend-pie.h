/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */

#ifndef WESTON_BACKEND_PIE_H
#define WESTON_BACKEND_PIE_H

#include <libweston/libweston.h>

#ifdef  __cplusplus
extern "C" {
#endif

#define WESTON_PIE_BACKEND_CONFIG_VERSION 3

/* Usage: the backend sets vulkan_failed when it tried the Vulkan renderer
 * and the renderer did not start. */
struct weston_pie_backend_config {
	struct weston_backend_config base;
	enum weston_renderer_type renderer;
	bool vulkan_failed;
};

/* Usage: the handler runs just before Weston exits because the GPU did not
 * complete its last frames at shutdown. It must be async-signal-safe. */
void
weston_pie_set_gpu_exit_handler(void (*handler)(const char *reason));

#ifdef  __cplusplus
}
#endif

#endif
