#pragma once

#include <flutter_wayland/host.h>

typedef struct FwVulkan FwVulkan;
typedef struct FwVkWindow FwVkWindow;

FwVulkan *fw_vk_create(struct wl_display *display, struct wl_surface *surface,
                       unsigned interval, bool impeller, FwVkWindow **primary);
void fw_vk_destroy(FwVulkan *vk);
FwVkWindow *fw_vk_window_create(FwVulkan *vk, struct wl_surface *surface);
void fw_vk_window_set_oversize(FwVkWindow *window, bool enabled);
void fw_vk_window_set_static(FwVkWindow *window, bool is_static);
void fw_vk_window_destroy(FwVkWindow *window);
FlutterRendererConfig fw_vk_renderer(FwVulkan *vk, FlutterVulkanImageCallback acquire,
                                     FlutterVulkanPresentCallback present);
bool fw_vk_create_store(FwVulkan *vk, FwVkWindow *window, int view_w, int view_h,
                        const FlutterBackingStoreConfig *config, FlutterBackingStore *store);
bool fw_vk_collect_store(const FlutterBackingStore *store);
typedef enum { FW_VK_FAILED, FW_VK_PRESENTED, FW_VK_RETRY } FwVkPresentResult;
FwVkPresentResult fw_vk_present(FwVkWindow *window, int width, int height, const FlutterPresentViewInfo *info,
                                VoidCallback before_present, void *userdata);
FlutterVulkanImage fw_vk_acquire_image(FwVkWindow *window, FlutterUIntSize size);
FwVkPresentResult fw_vk_present_image(FwVkWindow *window, int width, int height,
                                      const FlutterVulkanImage *image, VoidCallback before_present, void *userdata);
