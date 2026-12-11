#pragma once

#include "wayland_flutter_host.h"

typedef struct WfVulkan WfVulkan;
typedef struct WfVkWindow WfVkWindow;

WfVulkan *wf_vk_create(struct wl_display *display, struct wl_surface *surface,
                       unsigned interval, bool impeller, WfVkWindow **primary);
void wf_vk_destroy(WfVulkan *vk);
WfVkWindow *wf_vk_window_create(WfVulkan *vk, struct wl_surface *surface);
void wf_vk_window_destroy(WfVkWindow *window);
FlutterRendererConfig wf_vk_renderer(WfVulkan *vk, FlutterVulkanImageCallback acquire,
                                     FlutterVulkanPresentCallback present);
bool wf_vk_create_store(WfVulkan *vk, const FlutterBackingStoreConfig *config, FlutterBackingStore *store);
bool wf_vk_collect_store(const FlutterBackingStore *store);
typedef enum { WF_VK_FAILED, WF_VK_PRESENTED, WF_VK_RETRY } WfVkPresentResult;
WfVkPresentResult wf_vk_present(WfVkWindow *window, int width, int height, const FlutterPresentViewInfo *info,
                                VoidCallback before_present, void *userdata);
FlutterVulkanImage wf_vk_acquire_image(WfVkWindow *window, FlutterUIntSize size);
WfVkPresentResult wf_vk_present_image(WfVkWindow *window, int width, int height,
                                      const FlutterVulkanImage *image, VoidCallback before_present, void *userdata);
