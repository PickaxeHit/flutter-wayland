#define VK_USE_PLATFORM_WAYLAND_KHR
#include <vulkan/vulkan.h>

#include "vulkan.h"

#include <glib.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

static const char *instance_extensions[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME};
static const char *optional_device_extensions[] = {
    VK_EXT_PIPELINE_CREATION_FEEDBACK_EXTENSION_NAME,
    VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME,
    VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME,
    VK_EXT_TEXTURE_COMPRESSION_ASTC_HDR_EXTENSION_NAME,
};

struct FwVulkan {
    struct wl_display *display;
    VkInstance instance;
    VkPhysicalDevice physical;
    VkDevice device;
    VkQueue queue;
    uint32_t family;
    VkCommandPool pool;
    unsigned interval;
    bool impeller;
    const char *enabled_device_extensions[8];
    uint32_t enabled_device_extension_count;
    GMutex retired_lock;
    GPtrArray *retired;
    GPtrArray *retired_swapchains;
    GPtrArray *store_pool;
};

typedef struct {
    VkImage image;
    VkSemaphore ready;
    VkCommandBuffer cmd;
    VkFence copied;
    bool submitted;
} SwapImage;

typedef struct {
    VkSurfaceKHR surface;
    VkSwapchainKHR swapchain;
    SwapImage *images;
    uint32_t count;
} RetiredSwapchain;

typedef struct {
    FwVulkan *vk;
    FlutterVulkanImage flutter;
    VkImage image;
    VkDeviceMemory memory;
    VkExtent2D size;
    gint refs;
    bool is_swapchain;
    bool presented;
    FwVkWindow *window;
    VkSwapchainKHR swapchain;
    uint32_t swap_index;
} VkStore;

typedef struct {
    VkStore *store;
    VkFence fence;
} RetiredStore;

struct FwVkWindow {
    FwVulkan *vk;
    VkSurfaceKHR surface;
    VkSwapchainKHR swapchain;
    VkSemaphore acquired;
    VkFence acquire_fence;
    SwapImage *images;
    uint32_t count;
    VkExtent2D extent;
    VkFormat format;
    VkStore *direct_image;
    int width, height;
    uint32_t acquire_timeouts;
    bool outdated;
    bool direct_capable;
    bool allow_oversize;
    bool is_static;
};

/* The engine and the host share an externally synchronized Vulkan queue. */
static GMutex queue_lock;
static void free_store(VkStore *buffer);
static VkResult create_swapchain(FwVkWindow *window, int width, int height);

static VkResult VKAPI_CALL queue_submit(VkQueue queue, uint32_t count, const VkSubmitInfo *submits, VkFence fence) {
    g_mutex_lock(&queue_lock);
    VkResult result = vkQueueSubmit(queue, count, submits, fence);
    g_mutex_unlock(&queue_lock);
    return result;
}

static VkResult VKAPI_CALL queue_wait_idle(VkQueue queue) {
    g_mutex_lock(&queue_lock);
    VkResult result = vkQueueWaitIdle(queue);
    g_mutex_unlock(&queue_lock);
    return result;
}

static VkResult VKAPI_CALL device_wait_idle(VkDevice device) {
    g_mutex_lock(&queue_lock);
    VkResult result = vkDeviceWaitIdle(device);
    g_mutex_unlock(&queue_lock);
    return result;
}

static VkResult queue_present(VkQueue queue, const VkPresentInfoKHR *present) {
    g_mutex_lock(&queue_lock);
    VkResult result = vkQueuePresentKHR(queue, present);
    g_mutex_unlock(&queue_lock);
    return result;
}

static PFN_vkVoidFunction queue_proc(const char *name) {
    if (!strcmp(name, "vkQueueSubmit")) return (PFN_vkVoidFunction)queue_submit;
    if (!strcmp(name, "vkQueueWaitIdle")) return (PFN_vkVoidFunction)queue_wait_idle;
    if (!strcmp(name, "vkDeviceWaitIdle")) return (PFN_vkVoidFunction)device_wait_idle;
    return NULL;
}

static PFN_vkVoidFunction VKAPI_CALL device_proc(VkDevice device, const char *name) {
    PFN_vkVoidFunction proc = vkGetDeviceProcAddr(device, name);
    PFN_vkVoidFunction locked = proc ? queue_proc(name) : NULL;
    return locked ? locked : proc;
}

static PFN_vkVoidFunction VKAPI_CALL instance_proc(VkInstance instance, const char *name) {
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)instance_proc;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)device_proc;
    PFN_vkVoidFunction proc = vkGetInstanceProcAddr(instance, name);
    PFN_vkVoidFunction locked = proc ? queue_proc(name) : NULL;
    return locked ? locked : proc;
}

static void *get_proc(void *data, FlutterVulkanInstanceHandle instance, const char *name) {
    (void)data;
    return (void *)instance_proc(instance, name);
}

static VkResult VKAPI_CALL impeller_render_pass(VkDevice device, const VkRenderPassCreateInfo *info,
                                                const VkAllocationCallbacks *allocator, VkRenderPass *pass) {
    const VkAttachmentReference *depth = info->subpassCount == 1 ? info->pSubpasses[0].pDepthStencilAttachment : NULL;
    if (depth && depth->attachment < info->attachmentCount &&
        info->pAttachments[depth->attachment].initialLayout != depth->layout) {
        const VkPipelineStageFlags stages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                            VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        const VkAccessFlags writes = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        const VkAccessFlags accesses = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | writes;
        for (uint32_t i = 0; i < info->dependencyCount; ++i) {
            const VkSubpassDependency *dependency = &info->pDependencies[i];
            if (dependency->srcSubpass != VK_SUBPASS_EXTERNAL || dependency->dstSubpass != 0) continue;
            if ((dependency->srcStageMask & stages) == stages && (dependency->dstStageMask & stages) == stages &&
                (dependency->srcAccessMask & writes) && (dependency->dstAccessMask & accesses) == accesses) break;
            /* Flutter's Vulkan render-pass builder can synchronize the implicit
             * depth/stencil transition only with color attachment access. Add
             * the depth/stencil stages and accesses to its incoming dependency. */
            g_autofree VkSubpassDependency *deps = g_new(VkSubpassDependency, info->dependencyCount);
            memcpy(deps, info->pDependencies, sizeof(*deps) * info->dependencyCount);
            deps[i].srcStageMask |= stages;
            deps[i].dstStageMask |= stages;
            deps[i].srcAccessMask |= writes;
            deps[i].dstAccessMask |= accesses;
            VkRenderPassCreateInfo adjusted = *info;
            adjusted.pDependencies = deps;
            return vkCreateRenderPass(device, &adjusted, allocator, pass);
        }
    }
    return vkCreateRenderPass(device, info, allocator, pass);
}

static PFN_vkVoidFunction VKAPI_CALL impeller_device_proc(VkDevice device, const char *name) {
    PFN_vkVoidFunction proc = device_proc(device, name);
    return proc && !strcmp(name, "vkCreateRenderPass") ? (PFN_vkVoidFunction)impeller_render_pass : proc;
}

static PFN_vkVoidFunction VKAPI_CALL impeller_instance_proc(VkInstance instance, const char *name) {
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)impeller_instance_proc;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)impeller_device_proc;
    PFN_vkVoidFunction proc = instance_proc(instance, name);
    return proc && !strcmp(name, "vkCreateRenderPass") ? (PFN_vkVoidFunction)impeller_render_pass : proc;
}

static void *get_impeller_proc(void *data, FlutterVulkanInstanceHandle instance, const char *name) {
    (void)data;
    return (void *)impeller_instance_proc(instance, name);
}

static bool vk_ok(VkResult result, const char *operation) {
    if (result == VK_SUCCESS) return true;
    fprintf(stderr, "%s failed (Vulkan result %d)\n", operation, result);
    return false;
}

static bool has_swapchain(VkPhysicalDevice physical) {
    uint32_t count = 0;
    if (vkEnumerateDeviceExtensionProperties(physical, NULL, &count, NULL) != VK_SUCCESS) return false;
    g_autofree VkExtensionProperties *properties = g_new(VkExtensionProperties, count);
    if (vkEnumerateDeviceExtensionProperties(physical, NULL, &count, properties) != VK_SUCCESS) return false;
    for (uint32_t i = 0; i < count; i++)
        if (!strcmp(properties[i].extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) return true;
    return false;
}

static bool choose_device(FwVulkan *vk, VkSurfaceKHR surface, bool impeller) {
    uint32_t count = 0;
    if (vkEnumeratePhysicalDevices(vk->instance, &count, NULL) != VK_SUCCESS || !count) return false;
    g_autofree VkPhysicalDevice *devices = g_new(VkPhysicalDevice, count);
    if (vkEnumeratePhysicalDevices(vk->instance, &count, devices) != VK_SUCCESS) return false;
    VkQueueFlags required_queue = VK_QUEUE_GRAPHICS_BIT;
    if (impeller) required_queue |= VK_QUEUE_COMPUTE_BIT;
    for (uint32_t i = 0; i < count; i++) {
        VkPhysicalDevice physical = devices[i];
        VkPhysicalDeviceProperties properties;
        vkGetPhysicalDeviceProperties(physical, &properties);
        if (properties.apiVersion < VK_API_VERSION_1_1 || !has_swapchain(physical)) continue;
        VkSurfaceCapabilitiesKHR capabilities;
        if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &capabilities) != VK_SUCCESS ||
            !(capabilities.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) continue;
        VkFormatProperties format;
        vkGetPhysicalDeviceFormatProperties(physical, VK_FORMAT_R8G8B8A8_UNORM, &format);
        VkFormatFeatureFlags required = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
        if ((format.optimalTilingFeatures & required) != required) continue;
        uint32_t families = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &families, NULL);
        g_autofree VkQueueFamilyProperties *queues = g_new(VkQueueFamilyProperties, families);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &families, queues);
        for (uint32_t j = 0; j < families; j++) {
            VkBool32 supported = VK_FALSE;
            if (!queues[j].queueCount || (queues[j].queueFlags & required_queue) != required_queue ||
                vkGetPhysicalDeviceSurfaceSupportKHR(physical, j, surface, &supported) != VK_SUCCESS || !supported)
                continue;
            vk->physical = physical;
            vk->family = j;
            fprintf(stderr, "VK_RENDERER=%s\n", properties.deviceName);
            return true;
        }
    }
    return false;
}

static bool create_device(FwVulkan *vk) {
    float priority = 1.0f;
    VkDeviceQueueCreateInfo queue = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = vk->family, .queueCount = 1, .pQueuePriorities = &priority};

    /* Collect supported optional device extensions (avoid enabling unneeded ones). */
    vk->enabled_device_extension_count = 0;
    vk->enabled_device_extensions[vk->enabled_device_extension_count++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    uint32_t avail_count = 0;
    if (vkEnumerateDeviceExtensionProperties(vk->physical, NULL, &avail_count, NULL) == VK_SUCCESS && avail_count) {
        g_autofree VkExtensionProperties *avail = g_new(VkExtensionProperties, avail_count);
        if (vkEnumerateDeviceExtensionProperties(vk->physical, NULL, &avail_count, avail) == VK_SUCCESS) {
            for (size_t i = 0; i < G_N_ELEMENTS(optional_device_extensions); i++) {
                for (uint32_t j = 0; j < avail_count; j++) {
                    if (!strcmp(avail[j].extensionName, optional_device_extensions[i])) {
                        vk->enabled_device_extensions[vk->enabled_device_extension_count++] =
                            optional_device_extensions[i];
                        break;
                    }
                }
            }
        }
    }

    /* Query supported features, then enable ONLY what Flutter/Impeller/Skia need.
     * Critically, leave robustBufferAccess = VK_FALSE so Adreno/Turnip avoids
     * per-load bounds checks in every shader. */
    VkPhysicalDevice16BitStorageFeatures sup_16bit = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES};
    VkPhysicalDeviceSamplerYcbcrConversionFeatures sup_ycbcr = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES,
        .pNext = &sup_16bit};
    VkPhysicalDeviceFeatures2 supported = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &sup_ycbcr};
    vkGetPhysicalDeviceFeatures2(vk->physical, &supported);

    /* Enable supported features (Skia queries physical device features and
     * assumes they are enabled), but explicitly disable robustBufferAccess so
     * Adreno/Turnip avoids per-load bounds checks in every shader. */
    supported.features.robustBufferAccess = VK_FALSE;
    VkDeviceCreateInfo device = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &supported,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue,
        .enabledExtensionCount = vk->enabled_device_extension_count,
        .ppEnabledExtensionNames = vk->enabled_device_extensions};
    if (!vk_ok(vkCreateDevice(vk->physical, &device, NULL, &vk->device), "vkCreateDevice")) return false;
    vkGetDeviceQueue(vk->device, vk->family, 0, &vk->queue);
    VkCommandPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = vk->family, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
    return vk_ok(vkCreateCommandPool(vk->device, &pool, NULL, &vk->pool), "vkCreateCommandPool");
}

static void destroy_swapchain_resources(FwVulkan *vk, VkSwapchainKHR swapchain,
                                        SwapImage *images, uint32_t count, bool wait) {
    if (images) {
        for (uint32_t i = 0; i < count; i++) {
            if (wait && images[i].submitted && images[i].copied) {
                vkWaitForFences(vk->device, 1, &images[i].copied, VK_TRUE, UINT64_MAX);
                images[i].submitted = false;
            }
            if (images[i].ready) vkDestroySemaphore(vk->device, images[i].ready, NULL);
            if (images[i].copied) vkDestroyFence(vk->device, images[i].copied, NULL);
            if (images[i].cmd) vkFreeCommandBuffers(vk->device, vk->pool, 1, &images[i].cmd);
        }
        g_free(images);
    }
    if (swapchain) vkDestroySwapchainKHR(vk->device, swapchain, NULL);
}

static bool swapchain_images_ready(FwVulkan *vk, const SwapImage *images, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        if (images[i].submitted && images[i].copied &&
            vkGetFenceStatus(vk->device, images[i].copied) != VK_SUCCESS) {
            return false;
        }
    }
    return true;
}

static void drain_retired(FwVulkan *vk, bool force_free) {
    if (!vk || !vk->retired) return;
    g_mutex_lock(&vk->retired_lock);
    for (guint i = vk->retired->len; i > 0; i--) {
        RetiredStore *r = g_ptr_array_index(vk->retired, i - 1);
        bool ready = force_free ||
            vkGetFenceStatus(vk->device, r->fence) == VK_SUCCESS;
        if (!ready) continue;
        vkDestroyFence(vk->device, r->fence, NULL);
        if (!force_free && vk->store_pool && vk->store_pool->len < 4) {
            g_ptr_array_add(vk->store_pool, r->store);
        } else {
            free_store(r->store);
        }
        g_free(r);
        g_ptr_array_remove_index_fast(vk->retired, i - 1);
    }
    if (vk->retired_swapchains) {
        for (guint i = vk->retired_swapchains->len; i > 0; i--) {
            RetiredSwapchain *rs = g_ptr_array_index(vk->retired_swapchains, i - 1);
            if (!force_free && !swapchain_images_ready(vk, rs->images, rs->count)) continue;
            destroy_swapchain_resources(vk, rs->swapchain, rs->images, rs->count, force_free);
            g_free(rs);
            g_ptr_array_remove_index_fast(vk->retired_swapchains, i - 1);
        }
    }
    if (force_free && vk->store_pool) {
        for (guint i = 0; i < vk->store_pool->len; i++) {
            free_store(g_ptr_array_index(vk->store_pool, i));
        }
        g_ptr_array_set_size(vk->store_pool, 0);
    }
    g_mutex_unlock(&vk->retired_lock);
}

static void drain_surface_swapchains(FwVulkan *vk, VkSurfaceKHR surface) {
    if (!vk || !vk->retired_swapchains || !surface) return;
    g_mutex_lock(&vk->retired_lock);
    for (guint i = vk->retired_swapchains->len; i > 0; i--) {
        RetiredSwapchain *rs = g_ptr_array_index(vk->retired_swapchains, i - 1);
        if (rs->surface != surface) continue;
        destroy_swapchain_resources(vk, rs->swapchain, rs->images, rs->count, true);
        g_free(rs);
        g_ptr_array_remove_index_fast(vk->retired_swapchains, i - 1);
    }
    g_mutex_unlock(&vk->retired_lock);
}

static void retire_swapchain(FwVkWindow *window) {
    if (!window->swapchain) {
        window->count = 0;
        g_clear_pointer(&window->images, g_free);
        return;
    }
    FwVulkan *vk = window->vk;
    RetiredSwapchain *rs = g_new0(RetiredSwapchain, 1);
    rs->surface = window->surface;
    rs->swapchain = window->swapchain;
    rs->images = window->images;
    rs->count = window->count;
    window->swapchain = VK_NULL_HANDLE;
    window->images = NULL;
    window->count = 0;
    g_mutex_lock(&vk->retired_lock);
    g_ptr_array_add(vk->retired_swapchains, rs);
    g_mutex_unlock(&vk->retired_lock);
}

FwVulkan *fw_vk_create(struct wl_display *display, struct wl_surface *surface,
                       unsigned interval, bool impeller, FwVkWindow **primary) {
    *primary = NULL;
    FwVulkan *vk = g_new0(FwVulkan, 1);
    vk->display = display;
    vk->interval = interval;
    vk->impeller = impeller;
    g_mutex_init(&vk->retired_lock);
    vk->retired = g_ptr_array_new();
    vk->retired_swapchains = g_ptr_array_new();
    vk->store_pool = g_ptr_array_new();
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "flutter-wayland", .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo create = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
        .enabledExtensionCount = G_N_ELEMENTS(instance_extensions), .ppEnabledExtensionNames = instance_extensions};
    if (!vk_ok(vkCreateInstance(&create, NULL, &vk->instance), "vkCreateInstance")) goto fail;
    *primary = fw_vk_window_create(vk, surface);
    if (!*primary) goto fail;
    if (!choose_device(vk, (*primary)->surface, impeller)) {
        fprintf(stderr, "No Vulkan 1.1 %squeue can present to this Wayland display\n",
            impeller ? "graphics and compute " : "graphics ");
        goto fail;
    }
    if (!create_device(vk)) goto fail;
    return vk;
fail:
    fw_vk_window_destroy(*primary);
    *primary = NULL;
    fw_vk_destroy(vk);
    return NULL;
}

void fw_vk_destroy(FwVulkan *vk) {
    if (!vk) return;
    if (vk->device) {
        device_wait_idle(vk->device);
        drain_retired(vk, true);
        if (vk->pool) vkDestroyCommandPool(vk->device, vk->pool, NULL);
        vkDestroyDevice(vk->device, NULL);
    }
    if (vk->retired) {
        g_ptr_array_free(vk->retired, TRUE);
        vk->retired = NULL;
    }
    if (vk->retired_swapchains) {
        g_ptr_array_free(vk->retired_swapchains, TRUE);
        vk->retired_swapchains = NULL;
    }
    if (vk->store_pool) {
        g_ptr_array_free(vk->store_pool, TRUE);
        vk->store_pool = NULL;
    }
    g_mutex_clear(&vk->retired_lock);
    if (vk->instance) vkDestroyInstance(vk->instance, NULL);
    g_free(vk);
}

FwVkWindow *fw_vk_window_create(FwVulkan *vk, struct wl_surface *surface) {
    FwVkWindow *window = g_new0(FwVkWindow, 1);
    window->vk = vk;
    VkWaylandSurfaceCreateInfoKHR info = {.sType = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR,
        .display = vk->display, .surface = surface};
    if (!vk_ok(vkCreateWaylandSurfaceKHR(vk->instance, &info, NULL, &window->surface), "vkCreateWaylandSurfaceKHR"))
        goto fail;
    if (vk->physical) {
        VkBool32 supported = VK_FALSE;
        if (vkGetPhysicalDeviceSurfaceSupportKHR(vk->physical, vk->family, window->surface, &supported) != VK_SUCCESS ||
            !supported) goto fail;
    }
    return window;
fail:
    fw_vk_window_destroy(window);
    return NULL;
}

void fw_vk_window_set_oversize(FwVkWindow *window, bool enabled) {
    if (window) window->allow_oversize = enabled;
}

void fw_vk_window_set_static(FwVkWindow *window, bool is_static) {
    if (window) window->is_static = is_static;
}

static bool swapchain_fits(const FwVkWindow *window, int width, int height) {
    if (!window->swapchain || window->outdated || width <= 0 || height <= 0) return false;
    if (!window->allow_oversize) {
        return window->extent.width == (uint32_t)width &&
               window->extent.height == (uint32_t)height;
    }
    if ((uint32_t)width > window->extent.width || (uint32_t)height > window->extent.height)
        return false;
    if (((uint32_t)width * 2 < window->extent.width && window->extent.width > 2048) ||
        ((uint32_t)height * 2 < window->extent.height && window->extent.height > 2048))
        return false;
    return true;
}

static void clear_swapchain(FwVkWindow *window) {
    FwVulkan *vk = window->vk;
    destroy_swapchain_resources(vk, window->swapchain, window->images, window->count, true);
    window->swapchain = VK_NULL_HANDLE;
    window->images = NULL;
    window->count = 0;
}

void fw_vk_window_destroy(FwVkWindow *window) {
    if (!window) return;
    if (window->direct_image) {
        queue_wait_idle(window->vk->queue);
        free_store(window->direct_image);
    }
    clear_swapchain(window);
    drain_surface_swapchains(window->vk, window->surface);
    drain_retired(window->vk, false);
    if (window->vk->store_pool) {
        g_mutex_lock(&window->vk->retired_lock);
        for (guint i = 0; i < window->vk->store_pool->len; i++) {
            free_store(g_ptr_array_index(window->vk->store_pool, i));
        }
        g_ptr_array_set_size(window->vk->store_pool, 0);
        g_mutex_unlock(&window->vk->retired_lock);
    }
    if (window->acquired) vkDestroySemaphore(window->vk->device, window->acquired, NULL);
    if (window->acquire_fence) vkDestroyFence(window->vk->device, window->acquire_fence, NULL);
    if (window->surface) vkDestroySurfaceKHR(window->vk->instance, window->surface, NULL);
    g_free(window);
}

static FlutterVulkanImage unused_image(void *data, const FlutterFrameInfo *frame) {
    (void)data; (void)frame;
    return (FlutterVulkanImage){.struct_size = sizeof(FlutterVulkanImage)};
}

static bool unused_present(void *data, const FlutterVulkanImage *image) {
    (void)data; (void)image;
    return false;
}

FlutterRendererConfig fw_vk_renderer(FwVulkan *vk, FlutterVulkanImageCallback acquire,
                                     FlutterVulkanPresentCallback present) {
    return (FlutterRendererConfig){.type = kVulkan, .vulkan = {
        .struct_size = sizeof(FlutterVulkanRendererConfig), .version = VK_API_VERSION_1_1,
        .instance = vk->instance, .physical_device = vk->physical, .device = vk->device,
        .queue_family_index = vk->family, .queue = vk->queue,
        .enabled_instance_extension_count = G_N_ELEMENTS(instance_extensions),
        .enabled_instance_extensions = instance_extensions,
        .enabled_device_extension_count = vk->enabled_device_extension_count,
        .enabled_device_extensions = vk->enabled_device_extensions,
        .get_instance_proc_address_callback = (vk->impeller || acquire) ? get_impeller_proc : get_proc,
        .get_next_image_callback = acquire ? acquire : unused_image,
        .present_image_callback = present ? present : unused_present
    }};
}

static void retire_store(VkStore *buffer) {
    if (buffer->is_swapchain) {
        if (!buffer->presented && buffer->window &&
            buffer->window->swapchain == buffer->swapchain) {
            /* An acquired swapchain image was dropped without being presented.
             * Mark the swapchain outdated so its slot is never permanently leaked. */
            buffer->window->outdated = true;
        }
        g_free(buffer);
        return;
    }
    FwVulkan *vk = buffer->vk;
    gint64 t0 = g_get_monotonic_time();
    drain_retired(vk, false);
    VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence = VK_NULL_HANDLE;
    if (vk->retired &&
        vkCreateFence(vk->device, &fence_info, NULL, &fence) == VK_SUCCESS &&
        queue_submit(vk->queue, 0, NULL, fence) == VK_SUCCESS) {
        RetiredStore *r = g_new(RetiredStore, 1);
        r->store = buffer;
        r->fence = fence;
        g_mutex_lock(&vk->retired_lock);
        g_ptr_array_add(vk->retired, r);
        g_mutex_unlock(&vk->retired_lock);
    } else {
        if (fence != VK_NULL_HANDLE) vkDestroyFence(vk->device, fence, NULL);
        queue_wait_idle(vk->queue);
        free_store(buffer);
    }
    gint64 dt = g_get_monotonic_time() - t0;
    if (dt > 500) {
        fprintf(stderr, "FW_VK_COLLECT us=%" G_GINT64_FORMAT "\n", dt);
    }
}

static void release_image(void *data) {
    VkStore *buffer = data;
    if (!buffer || !buffer->vk->impeller) return;
    if (g_atomic_int_dec_and_test(&buffer->refs)) {
        retire_store(buffer);
    }
}

static void free_store(VkStore *buffer) {
    if (buffer->image) vkDestroyImage(buffer->vk->device, buffer->image, NULL);
    if (buffer->memory) vkFreeMemory(buffer->vk->device, buffer->memory, NULL);
    g_free(buffer);
}

static VkStore *new_store(FwVulkan *vk, uint32_t width, uint32_t height) {
    VkStore *buffer = g_new0(VkStore, 1);
    buffer->vk = vk;
    buffer->size = (VkExtent2D){width, height};
    VkImageCreateInfo info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = {width, height, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT};
    if (!vk_ok(vkCreateImage(vk->device, &info, NULL, &buffer->image), "vkCreateImage")) goto fail;
    VkMemoryRequirements req;
    VkPhysicalDeviceMemoryProperties properties;
    vkGetImageMemoryRequirements(vk->device, buffer->image, &req);
    vkGetPhysicalDeviceMemoryProperties(vk->physical, &properties);
    uint32_t memory_type = UINT32_MAX;
    for (uint32_t i = 0; i < properties.memoryTypeCount; i++) {
        if (!(req.memoryTypeBits & (1u << i))) continue;
        if (memory_type == UINT32_MAX) memory_type = i;
        if (properties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) {
            memory_type = i;
            break;
        }
    }
    if (memory_type == UINT32_MAX) goto fail;
    VkMemoryAllocateInfo mem = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size, .memoryTypeIndex = memory_type};
    if (!vk_ok(vkAllocateMemory(vk->device, &mem, NULL, &buffer->memory), "vkAllocateMemory") ||
        !vk_ok(vkBindImageMemory(vk->device, buffer->image, buffer->memory, 0), "vkBindImageMemory")) goto fail;
    buffer->flutter = (FlutterVulkanImage){.struct_size = sizeof(FlutterVulkanImage),
        .image = (FlutterVulkanImageHandle)buffer->image, .format = info.format};
    return buffer;
fail:
    free_store(buffer);
    return NULL;
}

bool fw_vk_create_store(FwVulkan *vk, FwVkWindow *window, int view_w, int view_h,
                        const FlutterBackingStoreConfig *config, FlutterBackingStore *store) {
    drain_retired(vk, false);

    /* Zero-copy direct-to-swapchain fast path: render directly into an acquired
     * Wayland swapchain image instead of an offscreen VkStore + vkCmdCopyImage. */
    if (window && view_w > 0 && view_h > 0 &&
        view_w == (int)config->size.width && view_h == (int)config->size.height) {
        if (!swapchain_fits(window, view_w, view_h)) {
            create_swapchain(window, view_w, view_h);
        }
        if (window->swapchain && window->direct_capable && window->acquire_fence &&
            window->extent.width >= (uint32_t)view_w &&
            window->extent.height >= (uint32_t)view_h &&
            (window->allow_oversize ||
             (window->extent.width == (uint32_t)view_w &&
              window->extent.height == (uint32_t)view_h))) {
            window->width = view_w;
            window->height = view_h;
            uint32_t index = 0;
            VkResult ar = vkAcquireNextImageKHR(vk->device, window->swapchain, 10000000,
                VK_NULL_HANDLE, window->acquire_fence, &index);
            if (ar == VK_ERROR_OUT_OF_DATE_KHR) {
                window->outdated = true;
            } else if (ar == VK_TIMEOUT || ar == VK_NOT_READY) {
                if (++window->acquire_timeouts >= 2) window->outdated = true;
            } else if (ar == VK_SUCCESS || ar == VK_SUBOPTIMAL_KHR) {
                window->acquire_timeouts = 0;
                if (vkWaitForFences(vk->device, 1, &window->acquire_fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS &&
                    vkResetFences(vk->device, 1, &window->acquire_fence) == VK_SUCCESS) {
                    SwapImage *slot = &window->images[index];
                    if (slot->submitted) {
                        vkWaitForFences(vk->device, 1, &slot->copied, VK_TRUE, UINT64_MAX);
                        slot->submitted = false;
                    }
                    VkStore *buffer = g_new0(VkStore, 1);
                    buffer->vk = vk;
                    buffer->is_swapchain = true;
                    buffer->window = window;
                    buffer->swapchain = window->swapchain;
                    buffer->swap_index = index;
                    buffer->image = slot->image;
                    buffer->size = (VkExtent2D){(uint32_t)view_w, (uint32_t)view_h};
                    buffer->flutter = (FlutterVulkanImage){
                        .struct_size = sizeof(FlutterVulkanImage),
                        .image = (FlutterVulkanImageHandle)slot->image,
                        .format = window->format};
                    buffer->refs = vk->impeller ? 2 : 1;
                    store->type = kFlutterBackingStoreTypeVulkan;
                    store->user_data = buffer;
                    store->vulkan = (FlutterVulkanBackingStore){
                        .struct_size = sizeof(FlutterVulkanBackingStore),
                        .image = &buffer->flutter,
                        .user_data = buffer,
                        .destruction_callback = vk->impeller ? release_image : NULL,
#ifdef FW_HAS_VK_PRESENTATION_LAYOUT
                        .presentation_layout = vk->impeller ? VK_IMAGE_LAYOUT_PRESENT_SRC_KHR : 0,
#endif
                    };
                    return true;
                }
            }
        }
    }

    VkStore *buffer = NULL;
    if (vk->store_pool) {
        g_mutex_lock(&vk->retired_lock);
        for (guint i = vk->store_pool->len; i > 0; i--) {
            VkStore *cand = g_ptr_array_index(vk->store_pool, i - 1);
            if (cand->size.width == (uint32_t)config->size.width &&
                cand->size.height == (uint32_t)config->size.height) {
                buffer = cand;
                g_ptr_array_remove_index_fast(vk->store_pool, i - 1);
                break;
            }
        }
        g_mutex_unlock(&vk->retired_lock);
    }
    if (!buffer) {
        buffer = new_store(vk, config->size.width, config->size.height);
    }
    if (!buffer) return false;
    buffer->refs = vk->impeller ? 2 : 1;
    store->type = kFlutterBackingStoreTypeVulkan;
    store->user_data = buffer;
    store->vulkan = (FlutterVulkanBackingStore){.struct_size = sizeof(FlutterVulkanBackingStore),
        .image = &buffer->flutter, .user_data = buffer,
        .destruction_callback = vk->impeller ? release_image : NULL};
    return true;
}

FlutterVulkanImage fw_vk_acquire_image(FwVkWindow *window, FlutterUIntSize size) {
    if (size.width && size.height && size.width <= INT_MAX && size.height <= INT_MAX) {
        VkStore *current = window->direct_image;
        if (current && current->size.width == size.width && current->size.height == size.height)
            return current->flutter;
        VkStore *next = new_store(window->vk, size.width, size.height);
        if (next) {
            if (current) {
                queue_wait_idle(window->vk->queue);
                free_store(current);
            }
            window->direct_image = next;
            return next->flutter;
        }
    }
    return (FlutterVulkanImage){.struct_size = sizeof(FlutterVulkanImage)};
}

bool fw_vk_collect_store(const FlutterBackingStore *store) {
    VkStore *buffer = store->user_data;
    if (buffer && g_atomic_int_dec_and_test(&buffer->refs)) {
        retire_store(buffer);
    }
    return true;
}

static bool surface_format(FwVkWindow *window, VkSurfaceFormatKHR *selected) {
    FwVulkan *vk = window->vk;
    uint32_t count = 0;
    if (vkGetPhysicalDeviceSurfaceFormatsKHR(vk->physical, window->surface, &count, NULL) != VK_SUCCESS || !count)
        return false;
    g_autofree VkSurfaceFormatKHR *formats = g_new(VkSurfaceFormatKHR, count);
    if (vkGetPhysicalDeviceSurfaceFormatsKHR(vk->physical, window->surface, &count, formats) != VK_SUCCESS) return false;
    const VkFormat preferred[] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM};
    for (size_t j = 0; j < G_N_ELEMENTS(preferred); j++) {
        for (uint32_t i = 0; i < count; i++) {
            if (formats[i].format != preferred[j] && formats[i].format != VK_FORMAT_UNDEFINED) continue;
            VkFormatProperties props;
            vkGetPhysicalDeviceFormatProperties(vk->physical, preferred[j], &props);
            if (!(props.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) continue;
            *selected = (VkSurfaceFormatKHR){preferred[j], formats[i].colorSpace};
            return true;
        }
    }
    return false;
}

static VkPresentModeKHR present_mode(FwVkWindow *window) {
    if (window->vk->interval || window->is_static) return VK_PRESENT_MODE_FIFO_KHR;
    uint32_t count = 0;
    VkPhysicalDevice device = window->vk->physical;
    if (vkGetPhysicalDeviceSurfacePresentModesKHR(device, window->surface, &count, NULL) != VK_SUCCESS)
        return VK_PRESENT_MODE_FIFO_KHR;
    g_autofree VkPresentModeKHR *modes = g_new(VkPresentModeKHR, count);
    if (vkGetPhysicalDeviceSurfacePresentModesKHR(device, window->surface, &count, modes) != VK_SUCCESS)
        return VK_PRESENT_MODE_FIFO_KHR;
    VkPresentModeKHR selected = VK_PRESENT_MODE_FIFO_KHR;
    for (uint32_t i = 0; i < count; i++) {
        if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR) return modes[i];
        if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) selected = modes[i];
    }
    return selected;
}

static VkCompositeAlphaFlagBitsKHR alpha_mode(VkCompositeAlphaFlagsKHR modes) {
    const VkCompositeAlphaFlagBitsKHR preferred[] = {VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
        VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR, VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR};
    for (size_t i = 0; i < G_N_ELEMENTS(preferred); i++)
        if (modes & preferred[i]) return preferred[i];
    return VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
}

static VkResult create_swapchain(FwVkWindow *window, int width, int height) {
    gint64 t0 = g_get_monotonic_time();
    FwVulkan *vk = window->vk;
    g_autofree VkImage *images = NULL;
    VkSurfaceCapabilitiesKHR caps;
    VkSurfaceFormatKHR format;
    VkResult result = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vk->physical, window->surface, &caps);
    if (result != VK_SUCCESS) return result;
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) || !surface_format(window, &format))
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    uint32_t target_w = (uint32_t)width;
    uint32_t target_h = (uint32_t)height;
    if (window->allow_oversize) {
        if (window->swapchain) {
            target_w = ((target_w + 384u + 511u) / 512u) * 512u;
            target_h = ((target_h + 384u + 511u) / 512u) * 512u;
        } else {
            target_w = ((target_w + 255u) / 256u) * 256u;
            target_h = ((target_h + 255u) / 256u) * 256u;
        }
    }
    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX) extent = (VkExtent2D){
        CLAMP(target_w, caps.minImageExtent.width, caps.maxImageExtent.width),
        CLAMP(target_h, caps.minImageExtent.height, caps.maxImageExtent.height)};
    if (!extent.width || !extent.height) return VK_NOT_READY;
    uint32_t target_images = window->is_static ? 2u : 3u;
    uint32_t count = MAX(caps.minImageCount, target_images);
    if (caps.maxImageCount) count = MIN(count, caps.maxImageCount);
    VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    bool direct_capable = false;
    if (caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) {
        usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        if (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)
            usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (caps.supportedUsageFlags & VK_IMAGE_USAGE_SAMPLED_BIT)
            usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
        direct_capable = true;
    }
    VkSwapchainCreateInfoKHR info = {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = window->surface, .minImageCount = count, .imageFormat = format.format,
        .imageColorSpace = format.colorSpace, .imageExtent = extent, .imageArrayLayers = 1,
        .imageUsage = usage, .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = caps.currentTransform, .compositeAlpha = alpha_mode(caps.supportedCompositeAlpha),
        .presentMode = present_mode(window), .clipped = VK_TRUE, .oldSwapchain = window->swapchain};
    VkSwapchainKHR replacement = VK_NULL_HANDLE;
    result = vkCreateSwapchainKHR(vk->device, &info, NULL, &replacement);
    retire_swapchain(window);
    drain_retired(vk, false);
    if (result != VK_SUCCESS) return result;
    window->swapchain = replacement;
    result = vkGetSwapchainImagesKHR(vk->device, window->swapchain, &count, NULL);
    if (result != VK_SUCCESS) goto fail;
    images = g_new(VkImage, count);
    result = vkGetSwapchainImagesKHR(vk->device, window->swapchain, &count, images);
    if (result != VK_SUCCESS) goto fail;
    window->images = g_new0(SwapImage, count);
    window->count = count;
    VkSemaphoreCreateInfo semaphore = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkFenceCreateInfo fence = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkCommandBufferAllocateInfo cmd_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = vk->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    if (!window->acquired) {
        result = vkCreateSemaphore(vk->device, &semaphore, NULL, &window->acquired);
        if (result != VK_SUCCESS) goto fail;
    }
    if (!window->acquire_fence) {
        result = vkCreateFence(vk->device, &fence, NULL, &window->acquire_fence);
        if (result != VK_SUCCESS) goto fail;
    }
    for (uint32_t i = 0; i < count; i++) {
        window->images[i].image = images[i];
        result = vkCreateSemaphore(vk->device, &semaphore, NULL, &window->images[i].ready);
        if (result != VK_SUCCESS) goto fail;
        result = vkCreateFence(vk->device, &fence, NULL, &window->images[i].copied);
        if (result != VK_SUCCESS) goto fail;
        result = vkAllocateCommandBuffers(vk->device, &cmd_info, &window->images[i].cmd);
        if (result != VK_SUCCESS) goto fail;
    }
    window->width = width;
    window->height = height;
    window->extent = extent;
    window->format = format.format;
    window->acquire_timeouts = 0;
    window->outdated = false;
    window->direct_capable = direct_capable;
    gint64 dt = g_get_monotonic_time() - t0;
    if (dt > 500) {
        fprintf(stderr, "FW_VK_SWAPCHAIN w=%d h=%d us=%" G_GINT64_FORMAT "\n", width, height, dt);
    }
    return VK_SUCCESS;
fail:
    clear_swapchain(window);
    return result;
}

static void image_barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout old, VkImageLayout new,
                          VkPipelineStageFlags src_stage, VkAccessFlags src_access,
                          VkPipelineStageFlags dst_stage, VkAccessFlags dst_access) {
    VkImageMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = src_access, .dstAccessMask = dst_access, .oldLayout = old, .newLayout = new,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, NULL, 0, NULL, 1, &barrier);
}

static bool record_frame(FwVkWindow *window, const VkStore *buffer, VkImage target, VkCommandBuffer cmd) {
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (!vk_ok(vkResetCommandBuffer(cmd, 0), "vkResetCommandBuffer") ||
        !vk_ok(vkBeginCommandBuffer(cmd, &begin), "vkBeginCommandBuffer")) return false;
    /* Chain the first layout transition to the acquire semaphore's transfer
     * stage wait. An UNDEFINED layout alone does not wait for presentation. */
    image_barrier(cmd, target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    if (buffer) {
        /* Impeller hands backing stores back in VK_IMAGE_LAYOUT_GENERAL by
         * default (no extra engine layout-transition submit), whereas Skia
         * leaves them in VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL. */
        VkImageLayout store_layout = window->vk->impeller
            ? VK_IMAGE_LAYOUT_GENERAL
            : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        image_barrier(cmd, buffer->image, store_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        if (buffer->size.width == window->extent.width &&
            buffer->size.height == window->extent.height &&
            window->format == VK_FORMAT_R8G8B8A8_UNORM) {
            VkImageCopy copy = {
                .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                .srcOffset = {0, 0, 0},
                .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                .dstOffset = {0, 0, 0},
                .extent = {window->extent.width, window->extent.height, 1},
            };
            vkCmdCopyImage(cmd, buffer->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        } else {
            VkImageBlit blit = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                .srcOffsets = {{0, 0, 0}, {buffer->size.width, buffer->size.height, 1}},
                .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                .dstOffsets = {{0, 0, 0}, {window->extent.width, window->extent.height, 1}}};
            vkCmdBlitImage(cmd, buffer->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
        }
        image_barrier(cmd, buffer->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, store_layout,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
    } else {
        VkClearColorValue transparent = {{0, 0, 0, 0}};
        VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cmd, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &transparent, 1, &range);
    }
    image_barrier(cmd, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);
    return vk_ok(vkEndCommandBuffer(cmd), "vkEndCommandBuffer");
}

static bool record_direct_present_barrier(VkImage target, VkCommandBuffer cmd) {
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (!vk_ok(vkResetCommandBuffer(cmd, 0), "vkResetCommandBuffer") ||
        !vk_ok(vkBeginCommandBuffer(cmd, &begin), "vkBeginCommandBuffer")) return false;
    image_barrier(cmd, target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);
    return vk_ok(vkEndCommandBuffer(cmd), "vkEndCommandBuffer");
}

static FwVkPresentResult present_store(FwVkWindow *window, int width, int height, const VkStore *buffer,
                                       VoidCallback before_present, void *userdata) {
    FwVulkan *vk = window->vk;
    drain_retired(vk, false);

    /* Zero-copy direct-to-swapchain fast path: no vkCmdCopyImage! */
    if (buffer && buffer->is_swapchain &&
        buffer->window == window && buffer->swapchain == window->swapchain &&
        buffer->swap_index < window->count) {
        uint32_t index = buffer->swap_index;
        SwapImage *image = &window->images[index];
        if (!vk_ok(vkResetFences(vk->device, 1, &image->copied), "vkResetFences"))
            return FW_VK_FAILED;
        VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .signalSemaphoreCount = 1, .pSignalSemaphores = &image->ready};
        if (!vk->impeller) {
            if (!record_direct_present_barrier(image->image, image->cmd))
                return FW_VK_FAILED;
            submit.commandBufferCount = 1;
            submit.pCommandBuffers = &image->cmd;
        }
        if (!vk_ok(queue_submit(vk->queue, 1, &submit, image->copied), "vkQueueSubmit"))
            return FW_VK_FAILED;
        image->submitted = true;
        VkPresentInfoKHR present = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
            .waitSemaphoreCount = 1, .pWaitSemaphores = &image->ready,
            .swapchainCount = 1, .pSwapchains = &window->swapchain, .pImageIndices = &index};
        if (before_present) before_present(userdata);
        ((VkStore *)buffer)->presented = true;
        VkResult result = queue_present(vk->queue, &present);
        if (result == VK_ERROR_OUT_OF_DATE_KHR) {
            window->outdated = true;
            return FW_VK_RETRY;
        }
        if (result == VK_SUBOPTIMAL_KHR) return FW_VK_PRESENTED;
        return vk_ok(result, "vkQueuePresentKHR") ? FW_VK_PRESENTED : FW_VK_FAILED;
    }

    if (!swapchain_fits(window, width, height)) {
        VkResult result = create_swapchain(window, width, height);
        if (result == VK_NOT_READY || result == VK_ERROR_OUT_OF_DATE_KHR) return FW_VK_RETRY;
        if (!vk_ok(result, "Vulkan swapchain creation")) return FW_VK_FAILED;
    }
    window->width = width;
    window->height = height;
    uint32_t index;
    VkResult result = vkAcquireNextImageKHR(vk->device, window->swapchain, 10000000,
        window->acquired, VK_NULL_HANDLE, &index);
    if (result == VK_ERROR_OUT_OF_DATE_KHR) window->outdated = true;
    if (result == VK_TIMEOUT || result == VK_NOT_READY) {
        if (++window->acquire_timeouts >= 2) window->outdated = true;
    } else if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) {
        window->acquire_timeouts = 0;
    }
    if (window->outdated || result == VK_TIMEOUT || result == VK_NOT_READY) return FW_VK_RETRY;
    if (result != VK_SUBOPTIMAL_KHR && !vk_ok(result, "vkAcquireNextImageKHR")) return FW_VK_FAILED;
    SwapImage *image = &window->images[index];
    if (image->submitted) {
        if (!vk_ok(vkWaitForFences(vk->device, 1, &image->copied, VK_TRUE, UINT64_MAX), "vkWaitForFences"))
            return FW_VK_FAILED;
        image->submitted = false;
    }
    if (!vk_ok(vkResetFences(vk->device, 1, &image->copied), "vkResetFences") ||
        !record_frame(window, buffer, image->image, image->cmd)) return FW_VK_FAILED;

    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &window->acquired, .pWaitDstStageMask = &stage,
        .commandBufferCount = 1, .pCommandBuffers = &image->cmd,
        .signalSemaphoreCount = 1, .pSignalSemaphores = &image->ready};
    if (!vk_ok(queue_submit(vk->queue, 1, &submit, image->copied), "vkQueueSubmit")) return FW_VK_FAILED;
    image->submitted = true;
    VkPresentInfoKHR present = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &image->ready,
        .swapchainCount = 1, .pSwapchains = &window->swapchain, .pImageIndices = &index};
    if (before_present) before_present(userdata);
    result = queue_present(vk->queue, &present);
    if (result == VK_ERROR_OUT_OF_DATE_KHR) {
        window->outdated = true;
        return FW_VK_RETRY;
    }
    if (result == VK_SUBOPTIMAL_KHR) return FW_VK_PRESENTED;
    return vk_ok(result, "vkQueuePresentKHR") ? FW_VK_PRESENTED : FW_VK_FAILED;
}

FwVkPresentResult fw_vk_present(FwVkWindow *window, int width, int height, const FlutterPresentViewInfo *info,
                                VoidCallback before_present, void *userdata) {
    const VkStore *buffer = NULL;
    for (size_t i = 0; i < info->layers_count; i++) {
        const FlutterLayer *layer = info->layers[i];
        if (layer->type != kFlutterLayerContentTypeBackingStore || buffer) {
            fputs("Vulkan windows require a single Flutter backing layer\n", stderr);
            return FW_VK_FAILED;
        }
        buffer = layer->backing_store->user_data;
    }
    return present_store(window, width, height, buffer, before_present, userdata);
}

FwVkPresentResult fw_vk_present_image(FwVkWindow *window, int width, int height,
                                      const FlutterVulkanImage *image, VoidCallback before_present, void *userdata) {
    const VkStore *buffer = window->direct_image;
    if (!buffer || buffer->flutter.image != image->image || buffer->flutter.format != image->format)
        return FW_VK_FAILED;
    FwVkPresentResult result = present_store(window, width, height, buffer, before_present, userdata);
    /* A skipped copy may leave the submitted Impeller render in flight. */
    if (result == FW_VK_RETRY && !vk_ok(queue_wait_idle(window->vk->queue), "vkQueueWaitIdle"))
        return FW_VK_FAILED;
    return result;
}
