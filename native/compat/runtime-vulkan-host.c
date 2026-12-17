#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Hardware-generic Sailfish OS Vulkan 1.1 WSI bridge
 * (VK_KHR_android_surface -> VK_KHR_wayland_surface).
 * Zero link-time dependency on libvulkan.so.1 or <vulkan/vulkan.h>; degrades
 * gracefully to VK_ERROR_INCOMPATIBLE_DRIVER when host lacks a hardware
 * Wayland Vulkan ICD or when SAILDROID_DISABLE_VULKAN=1. */

enum {
    SD_VK_SUCCESS = 0,
    SD_VK_INCOMPLETE = 5,
    SD_VK_SUBOPTIMAL_KHR = 1000001003,
    SD_VK_ERROR_OUT_OF_HOST_MEMORY = -1,
    SD_VK_ERROR_EXTENSION_NOT_PRESENT = -7,
    SD_VK_ERROR_INCOMPATIBLE_DRIVER = -9,
    SD_VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO = 1,
    SD_VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR = 1000006000,
    SD_VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR = 1000008000,
    SD_VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR = 0x1,
    SD_VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR = 0x8,
    SD_VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU = 1,
    SD_VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU = 2,
    SD_VK_PHYSICAL_DEVICE_TYPE_CPU = 4,
    SD_VK_VERSION_1_0_0 = (1u << 22),
};

#define SD_VK_AHB_EXT "VK_ANDROID_external_memory_android_hardware_buffer"
#define SD_VK_MAX_INSTANCES 16
#define SD_VK_MAX_SURFACES 64
#define SD_VK_MAX_SWAPCHAINS 64

struct sd_vk_extension_properties {
    char extensionName[256];
    uint32_t specVersion;
};

struct sd_vk_instance_create_info {
    int32_t sType;
    const void *pNext;
    uint32_t flags;
    const void *pApplicationInfo;
    uint32_t enabledLayerCount;
    const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char *const *ppEnabledExtensionNames;
};

struct sd_vk_android_surface_create_info {
    int32_t sType;
    const void *pNext;
    uint32_t flags;
    void *window;
};

struct sd_vk_wayland_surface_create_info {
    int32_t sType;
    const void *pNext;
    uint32_t flags;
    void *display;
    void *surface;
};

struct sd_vk_extent2d {
    uint32_t width;
    uint32_t height;
};

struct sd_vk_surface_caps {
    uint32_t minImageCount;
    uint32_t maxImageCount;
    struct sd_vk_extent2d currentExtent;
    struct sd_vk_extent2d minImageExtent;
    struct sd_vk_extent2d maxImageExtent;
    uint32_t maxImageArrayLayers;
    uint32_t supportedTransforms;
    uint32_t currentTransform;
    uint32_t supportedCompositeAlpha;
    uint32_t supportedUsageFlags;
};

struct sd_vk_swapchain_create_info {
    int32_t sType;
    const void *pNext;
    uint32_t flags;
    uint64_t surface;
    uint32_t minImageCount;
    int32_t imageFormat;
    int32_t imageColorSpace;
    struct sd_vk_extent2d imageExtent;
    uint32_t imageArrayLayers;
    uint32_t imageUsage;
    int32_t imageSharingMode;
    uint32_t queueFamilyIndexCount;
    const uint32_t *pQueueFamilyIndices;
    uint32_t preTransform;
    uint32_t compositeAlpha;
    int32_t presentMode;
    uint32_t clipped;
    uint64_t oldSwapchain;
};

struct sd_vk_present_info {
    int32_t sType;
    const void *pNext;
    uint32_t waitSemaphoreCount;
    const uint64_t *pWaitSemaphores;
    uint32_t swapchainCount;
    const uint64_t *pSwapchains;
    const uint32_t *pImageIndices;
    int32_t *pResults;
};

_Static_assert(sizeof(struct sd_vk_surface_caps) == 52, "VkSurfaceCapabilitiesKHR ABI size");
_Static_assert(offsetof(struct sd_vk_surface_caps, supportedCompositeAlpha) == 44, "supportedCompositeAlpha offset");
#if defined(__LP64__)
_Static_assert(sizeof(struct sd_vk_swapchain_create_info) == 104, "VkSwapchainCreateInfoKHR ABI size");
_Static_assert(offsetof(struct sd_vk_swapchain_create_info, surface) == 24, "swapchain surface offset");
_Static_assert(offsetof(struct sd_vk_swapchain_create_info, compositeAlpha) == 84, "swapchain alpha offset");
_Static_assert(sizeof(struct sd_vk_present_info) == 64, "VkPresentInfoKHR ABI size");
_Static_assert(offsetof(struct sd_vk_present_info, swapchainCount) == 32, "present swapchainCount offset");
_Static_assert(offsetof(struct sd_vk_present_info, pSwapchains) == 40, "present pSwapchains offset");
#endif

typedef void *(*vk_get_instance_proc_addr_fn)(void *instance, const char *pName);
typedef void *(*vk_get_device_proc_addr_fn)(void *device, const char *pName);
typedef int32_t (*vk_enum_inst_ver_fn)(uint32_t *pApiVersion);
typedef int32_t (*vk_enum_ext_fn)(const char *pLayerName, uint32_t *pPropertyCount,
                                  struct sd_vk_extension_properties *pProperties);
typedef int32_t (*vk_enum_dev_ext_fn)(void *physicalDevice, const char *pLayerName,
                                      uint32_t *pPropertyCount,
                                      struct sd_vk_extension_properties *pProperties);
typedef int32_t (*vk_create_instance_fn)(const struct sd_vk_instance_create_info *pCreateInfo,
                                         const void *pAllocator, void **pInstance);
typedef void (*vk_destroy_instance_fn)(void *instance, const void *pAllocator);
typedef int32_t (*vk_enum_pds_fn)(void *instance, uint32_t *pCount, void **pDevices);
typedef void (*vk_get_pd_props_fn)(void *pd, void *pProps);
typedef void (*vk_get_pd_feats_fn)(void *pd, uint32_t *pFeats);
typedef int32_t (*vk_create_wayland_surface_fn)(void *instance,
                                                const struct sd_vk_wayland_surface_create_info *pCreateInfo,
                                                const void *pAllocator, uint64_t *pSurface);
typedef void (*vk_destroy_surface_fn)(void *instance, uint64_t surface, const void *pAllocator);
typedef int32_t (*vk_get_surface_caps_fn)(void *pd, uint64_t surface, struct sd_vk_surface_caps *pCaps);
typedef int32_t (*vk_create_swapchain_fn)(void *device, const struct sd_vk_swapchain_create_info *pCreateInfo,
                                          const void *pAllocator, uint64_t *pSwapchain);
typedef void (*vk_destroy_swapchain_fn)(void *device, uint64_t swapchain, const void *pAllocator);
typedef int32_t (*vk_queue_present_fn)(void *queue, const struct sd_vk_present_info *pPresentInfo);

struct sd_vk_surface_rec {
    uint64_t surface;
    int id;
    uint64_t gen;
    uint32_t host_alpha_mask;
    int acquired;
};

struct sd_vk_swapchain_rec {
    uint64_t swapchain;
    uint64_t surface;
};

static pthread_once_t g_vk_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t g_vk_state_mu = PTHREAD_MUTEX_INITIALIZER;
static void *g_vk_lib = NULL;
static vk_get_instance_proc_addr_fn g_vk_get_proc = NULL;
static vk_get_device_proc_addr_fn g_vk_get_dev_proc = NULL;
static vk_enum_inst_ver_fn g_vk_enum_ver = NULL;
static vk_enum_ext_fn g_vk_enum_ext = NULL;
static vk_create_instance_fn g_vk_create_instance = NULL;
static vk_destroy_instance_fn g_vk_destroy_instance = NULL;
static int g_vk_available = 0;
static int g_vk_wayland_wsi = 0;
static uint32_t g_vk_api_version = 0;
static int g_vk_hw_level = -1;
static char g_vk_status[192] = "unprobed";
static void *g_vk_instances[SD_VK_MAX_INSTANCES];
static struct sd_vk_surface_rec g_vk_surfaces[SD_VK_MAX_SURFACES];
static struct sd_vk_swapchain_rec g_vk_swapchains[SD_VK_MAX_SWAPCHAINS];

static void *sd_vk_any_instance(void) {
    void *res = NULL;
    pthread_mutex_lock(&g_vk_state_mu);
    for (int i = 0; i < SD_VK_MAX_INSTANCES; ++i) {
        if (g_vk_instances[i]) {
            res = g_vk_instances[i];
            break;
        }
    }
    pthread_mutex_unlock(&g_vk_state_mu);
    return res;
}

static void sd_vk_track_instance(void *inst) {
    if (!inst) return;
    pthread_mutex_lock(&g_vk_state_mu);
    for (int i = 0; i < SD_VK_MAX_INSTANCES; ++i) {
        if (!g_vk_instances[i]) {
            g_vk_instances[i] = inst;
            break;
        }
    }
    pthread_mutex_unlock(&g_vk_state_mu);
}

static void sd_vk_untrack_instance(void *inst) {
    if (!inst) return;
    pthread_mutex_lock(&g_vk_state_mu);
    for (int i = 0; i < SD_VK_MAX_INSTANCES; ++i) {
        if (g_vk_instances[i] == inst) {
            g_vk_instances[i] = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&g_vk_state_mu);
}

static void sd_vk_track_surface(uint64_t surface, int id, uint64_t gen, int acquired) {
    if (!surface) return;
    pthread_mutex_lock(&g_vk_state_mu);
    int free_idx = -1;
    for (int i = 0; i < SD_VK_MAX_SURFACES; ++i) {
        if (g_vk_surfaces[i].surface == surface) {
            free_idx = i;
            break;
        }
        if (free_idx < 0 && g_vk_surfaces[i].surface == 0) free_idx = i;
    }
    if (free_idx >= 0) {
        g_vk_surfaces[free_idx].surface = surface;
        g_vk_surfaces[free_idx].id = id;
        g_vk_surfaces[free_idx].gen = gen;
        g_vk_surfaces[free_idx].host_alpha_mask = 0;
        g_vk_surfaces[free_idx].acquired = acquired;
    }
    pthread_mutex_unlock(&g_vk_state_mu);
}

static int sd_vk_take_surface(uint64_t surface, int *id_out, uint64_t *gen_out, int *acquired_out) {
    int found = 0;
    pthread_mutex_lock(&g_vk_state_mu);
    for (int i = 0; i < SD_VK_MAX_SURFACES; ++i) {
        if (g_vk_surfaces[i].surface == surface && surface != 0) {
            if (id_out) *id_out = g_vk_surfaces[i].id;
            if (gen_out) *gen_out = g_vk_surfaces[i].gen;
            if (acquired_out) *acquired_out = g_vk_surfaces[i].acquired;
            memset(&g_vk_surfaces[i], 0, sizeof(g_vk_surfaces[i]));
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_vk_state_mu);
    return found;
}

static int sd_vk_surface_info(uint64_t surface, int *id_out, uint64_t *gen_out,
                              uint32_t *alpha_out, int set_alpha, uint32_t new_alpha) {
    int found = 0;
    pthread_mutex_lock(&g_vk_state_mu);
    for (int i = 0; i < SD_VK_MAX_SURFACES; ++i) {
        if (g_vk_surfaces[i].surface == surface && surface != 0) {
            if (set_alpha) g_vk_surfaces[i].host_alpha_mask = new_alpha;
            if (id_out) *id_out = g_vk_surfaces[i].id;
            if (gen_out) *gen_out = g_vk_surfaces[i].gen;
            if (alpha_out) *alpha_out = g_vk_surfaces[i].host_alpha_mask;
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_vk_state_mu);
    return found;
}

static void sd_vk_track_swapchain(uint64_t swapchain, uint64_t surface) {
    if (!swapchain || !surface) return;
    pthread_mutex_lock(&g_vk_state_mu);
    int free_idx = -1;
    for (int i = 0; i < SD_VK_MAX_SWAPCHAINS; ++i) {
        if (g_vk_swapchains[i].swapchain == swapchain) {
            free_idx = i;
            break;
        }
        if (free_idx < 0 && g_vk_swapchains[i].swapchain == 0) free_idx = i;
    }
    if (free_idx >= 0) {
        g_vk_swapchains[free_idx].swapchain = swapchain;
        g_vk_swapchains[free_idx].surface = surface;
    }
    pthread_mutex_unlock(&g_vk_state_mu);
}

static void sd_vk_untrack_swapchain(uint64_t swapchain) {
    if (!swapchain) return;
    pthread_mutex_lock(&g_vk_state_mu);
    for (int i = 0; i < SD_VK_MAX_SWAPCHAINS; ++i) {
        if (g_vk_swapchains[i].swapchain == swapchain) {
            memset(&g_vk_swapchains[i], 0, sizeof(g_vk_swapchains[i]));
            break;
        }
    }
    pthread_mutex_unlock(&g_vk_state_mu);
}

static int sd_vk_swapchain_target(uint64_t swapchain, int *id_out, uint64_t *gen_out) {
    int found = 0;
    pthread_mutex_lock(&g_vk_state_mu);
    uint64_t surf = 0;
    for (int i = 0; i < SD_VK_MAX_SWAPCHAINS; ++i) {
        if (g_vk_swapchains[i].swapchain == swapchain && swapchain != 0) {
            surf = g_vk_swapchains[i].surface;
            break;
        }
    }
    if (surf != 0) {
        for (int i = 0; i < SD_VK_MAX_SURFACES; ++i) {
            if (g_vk_surfaces[i].surface == surf) {
                if (id_out) *id_out = g_vk_surfaces[i].id;
                if (gen_out) *gen_out = g_vk_surfaces[i].gen;
                found = 1;
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_vk_state_mu);
    return found;
}

static int sd_vk_has_swapchain_ext(vk_enum_dev_ext_fn enum_dev_ext, void *pd) {
    if (!enum_dev_ext || !pd) return 0;
    uint32_t count = 0;
    if (enum_dev_ext(pd, NULL, &count, NULL) != SD_VK_SUCCESS || count == 0 || count > 2048) {
        return 0;
    }
    struct sd_vk_extension_properties *exts =
        (struct sd_vk_extension_properties *)calloc(count, sizeof(*exts));
    if (!exts) return 0;
    int found = 0;
    if (enum_dev_ext(pd, NULL, &count, exts) == SD_VK_SUCCESS) {
        for (uint32_t i = 0; i < count; ++i) {
            if (strcmp(exts[i].extensionName, "VK_KHR_swapchain") == 0) {
                found = 1;
                break;
            }
        }
    }
    free(exts);
    return found;
}

static void probe_vulkan_device_caps(void) {
    uint32_t inst_ver = SD_VK_VERSION_1_0_0;
    if (g_vk_enum_ver) {
        uint32_t v = 0;
        if (g_vk_enum_ver(&v) == SD_VK_SUCCESS && v >= SD_VK_VERSION_1_0_0) {
            inst_ver = v;
        }
    }
    struct sd_vk_instance_create_info ici;
    memset(&ici, 0, sizeof(ici));
    ici.sType = SD_VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    void *inst = NULL;
    if (g_vk_create_instance(&ici, NULL, &inst) != SD_VK_SUCCESS || !inst) {
        return;
    }
    vk_enum_pds_fn enum_pds = (vk_enum_pds_fn)g_vk_get_proc(inst, "vkEnumeratePhysicalDevices");
    vk_get_pd_props_fn get_props = (vk_get_pd_props_fn)g_vk_get_proc(inst, "vkGetPhysicalDeviceProperties");
    vk_get_pd_feats_fn get_feats = (vk_get_pd_feats_fn)g_vk_get_proc(inst, "vkGetPhysicalDeviceFeatures");
    vk_enum_dev_ext_fn enum_dev_ext =
        (vk_enum_dev_ext_fn)g_vk_get_proc(inst, "vkEnumerateDeviceExtensionProperties");
    vk_destroy_instance_fn destroy_inst = g_vk_destroy_instance
        ? g_vk_destroy_instance
        : (vk_destroy_instance_fn)g_vk_get_proc(inst, "vkDestroyInstance");

    uint32_t ndev = 0;
    if (enum_pds && get_props && enum_pds(inst, &ndev, NULL) == SD_VK_SUCCESS && ndev > 0) {
        if (ndev > 16) ndev = 16;
        void *pds[16];
        memset(pds, 0, sizeof(pds));
        if (enum_pds(inst, &ndev, pds) == SD_VK_SUCCESS && ndev > 0) {
            void *best_pd = NULL;
            uint32_t best_api = 0;
            int best_rank = -1;
            for (uint32_t i = 0; i < ndev; ++i) {
                uint32_t props[256];
                memset(props, 0, sizeof(props));
                get_props(pds[i], props);
                uint32_t dev_api = props[0];
                uint32_t dev_type = props[4];
                if (dev_type == SD_VK_PHYSICAL_DEVICE_TYPE_CPU || dev_api < SD_VK_VERSION_1_0_0) {
                    continue;
                }
                if (!sd_vk_has_swapchain_ext(enum_dev_ext, pds[i])) {
                    continue;
                }
                int rank = (dev_type == SD_VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ||
                            dev_type == SD_VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) ? 2 : 1;
                if (rank > best_rank) {
                    best_rank = rank;
                    best_pd = pds[i];
                    best_api = dev_api;
                }
            }
            if (best_pd) {
                g_vk_api_version = (inst_ver < best_api) ? inst_ver : best_api;
                g_vk_hw_level = 0;
                if (get_feats) {
                    uint32_t feats[64];
                    memset(feats, 0, sizeof(feats));
                    get_feats(best_pd, feats);
                    /* Android FEATURE_VULKAN_HARDWARE_LEVEL=1 VkPhysicalDeviceFeatures indices:
                     * fullDrawIndexUint32(1), imageCubeArray(2), independentBlend(3),
                     * geometryShader(4), tessellationShader(5), sampleRateShading(6),
                     * textureCompressionETC2(20), fragmentStoresAndAtomics(26),
                     * shaderStorageImageExtendedFormats(29),
                     * shaderUniformBuffer/SampledImage/StorageBuffer/StorageImageArrayDynamicIndexing(33..36). */
                    static const uint32_t kLevel1[] = {
                        1, 2, 3, 4, 5, 6, 20, 26, 29, 33, 34, 35, 36
                    };
                    int all_set = 1;
                    for (size_t k = 0; k < sizeof(kLevel1) / sizeof(kLevel1[0]); ++k) {
                        if (!feats[kLevel1[k]]) {
                            all_set = 0;
                            break;
                        }
                    }
                    if (all_set) g_vk_hw_level = 1;
                }
            }
        }
    }
    if (destroy_inst) destroy_inst(inst, NULL);
}

static void probe_vulkan_host(void) {
    const char *disabled = getenv("SAILDROID_DISABLE_VULKAN");
    if (disabled && disabled[0] == '1') {
        snprintf(g_vk_status, sizeof(g_vk_status), "disabled-by-env");
        return;
    }

    const char *override = getenv("SAILDROID_VULKAN_LIB");
    const char *candidates[4];
    int n = 0;
    if (override && *override) candidates[n++] = override;
    candidates[n++] = "libvulkan.so.1";
    candidates[n++] = "/usr/lib64/libvulkan.so.1";
    candidates[n++] = "/usr/lib/aarch64-linux-gnu/libvulkan.so.1";

    for (int i = 0; i < n && !g_vk_lib; ++i) {
        g_vk_lib = dlopen(candidates[i], RTLD_NOW | RTLD_LOCAL);
    }
    if (!g_vk_lib) {
        snprintf(g_vk_status, sizeof(g_vk_status), "unavailable (no host libvulkan.so.1; GLES fallback)");
        return;
    }

    g_vk_get_proc = (vk_get_instance_proc_addr_fn)dlsym(g_vk_lib, "vkGetInstanceProcAddr");
    g_vk_get_dev_proc = (vk_get_device_proc_addr_fn)dlsym(g_vk_lib, "vkGetDeviceProcAddr");
    g_vk_enum_ver = (vk_enum_inst_ver_fn)dlsym(g_vk_lib, "vkEnumerateInstanceVersion");
    g_vk_enum_ext = (vk_enum_ext_fn)dlsym(g_vk_lib, "vkEnumerateInstanceExtensionProperties");
    g_vk_create_instance = (vk_create_instance_fn)dlsym(g_vk_lib, "vkCreateInstance");
    g_vk_destroy_instance = (vk_destroy_instance_fn)dlsym(g_vk_lib, "vkDestroyInstance");
    if (!g_vk_get_proc) {
        snprintf(g_vk_status, sizeof(g_vk_status), "unavailable (missing vkGetInstanceProcAddr)");
        return;
    }
    if (!g_vk_enum_ver) {
        g_vk_enum_ver = (vk_enum_inst_ver_fn)g_vk_get_proc(NULL, "vkEnumerateInstanceVersion");
    }
    if (!g_vk_enum_ext) {
        g_vk_enum_ext = (vk_enum_ext_fn)g_vk_get_proc(NULL, "vkEnumerateInstanceExtensionProperties");
    }
    if (!g_vk_create_instance) {
        g_vk_create_instance = (vk_create_instance_fn)g_vk_get_proc(NULL, "vkCreateInstance");
    }
    if (!g_vk_enum_ext || !g_vk_create_instance) {
        snprintf(g_vk_status, sizeof(g_vk_status), "unavailable (incomplete Vulkan loader)");
        return;
    }

    uint32_t count = 0;
    if (g_vk_enum_ext(NULL, &count, NULL) == SD_VK_SUCCESS && count > 0 && count < 1024) {
        struct sd_vk_extension_properties *props =
            (struct sd_vk_extension_properties *)calloc(count, sizeof(*props));
        if (props) {
            if (g_vk_enum_ext(NULL, &count, props) == SD_VK_SUCCESS) {
                for (uint32_t i = 0; i < count; ++i) {
                    if (strcmp(props[i].extensionName, "VK_KHR_wayland_surface") == 0) {
                        g_vk_wayland_wsi = 1;
                        break;
                    }
                }
            }
            free(props);
        }
    }

    if (g_vk_wayland_wsi) {
        probe_vulkan_device_caps();
    }

    g_vk_available = (g_vk_wayland_wsi && g_vk_api_version >= SD_VK_VERSION_1_0_0) ? 1 : 0;
    if (g_vk_available) {
        snprintf(g_vk_status, sizeof(g_vk_status),
                 "available (api=%u.%u.%u level=%d Wayland WSI)",
                 (g_vk_api_version >> 22) & 0x7fu,
                 (g_vk_api_version >> 12) & 0x3ffu,
                 g_vk_api_version & 0xfffu,
                 g_vk_hw_level);
    } else if (g_vk_wayland_wsi) {
        snprintf(g_vk_status, sizeof(g_vk_status), "loader-only (no hardware GPU ICD; GLES fallback)");
    } else {
        snprintf(g_vk_status, sizeof(g_vk_status), "loader-only (no VK_KHR_wayland_surface; GLES fallback)");
    }
}

static void *sd_vk_resolve_slow(void **slot, const char *name) {
    pthread_once(&g_vk_once, probe_vulkan_host);
    if (!g_vk_lib || !g_vk_available || !name) return NULL;
    void *fn = dlsym(g_vk_lib, name);
    if (fn) {
        if (slot) __atomic_store_n(slot, fn, __ATOMIC_RELEASE);
        return fn;
    }
    if (g_vk_get_proc) {
        fn = g_vk_get_proc(NULL, name);
        if (fn) {
            if (slot) __atomic_store_n(slot, fn, __ATOMIC_RELEASE);
            return fn;
        }
        void *inst = sd_vk_any_instance();
        if (inst) {
            return g_vk_get_proc(inst, name);
        }
    }
    return NULL;
}

static inline void *sd_vk_resolve_cached(void **slot, const char *name) {
    void *fn = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (__builtin_expect(fn != NULL, 1)) return fn;
    return sd_vk_resolve_slow(slot, name);
}

__attribute__((visibility("default")))
int sd_vulkan_available(void) {
    pthread_once(&g_vk_once, probe_vulkan_host);
    return g_vk_available;
}

__attribute__((visibility("default")))
int sd_vulkan_api_version(void) {
    pthread_once(&g_vk_once, probe_vulkan_host);
    return g_vk_available ? (int)g_vk_api_version : 0;
}

__attribute__((visibility("default")))
int sd_vulkan_hardware_level(void) {
    pthread_once(&g_vk_once, probe_vulkan_host);
    return g_vk_available ? g_vk_hw_level : -1;
}

__attribute__((visibility("default")))
const char *sd_vulkan_status(void) {
    pthread_once(&g_vk_once, probe_vulkan_host);
    return g_vk_status;
}

__attribute__((visibility("default")))
int32_t bionic_vkEnumerateInstanceVersion(uint32_t *pApiVersion) {
    pthread_once(&g_vk_once, probe_vulkan_host);
    if (!pApiVersion) return SD_VK_ERROR_INCOMPATIBLE_DRIVER;
    if (!g_vk_available) {
        *pApiVersion = 0;
        return SD_VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    if (g_vk_enum_ver) return g_vk_enum_ver(pApiVersion);
    *pApiVersion = SD_VK_VERSION_1_0_0;
    return SD_VK_SUCCESS;
}

__attribute__((visibility("default")))
int32_t bionic_vkEnumerateInstanceExtensionProperties(
    const char *pLayerName, uint32_t *pPropertyCount,
    struct sd_vk_extension_properties *pProperties) {
    pthread_once(&g_vk_once, probe_vulkan_host);
    if (!pPropertyCount) return SD_VK_ERROR_INCOMPATIBLE_DRIVER;
    if (!g_vk_enum_ext || !g_vk_available) {
        *pPropertyCount = 0;
        return SD_VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    if (!g_vk_wayland_wsi || pLayerName != NULL) {
        return g_vk_enum_ext(pLayerName, pPropertyCount, pProperties);
    }

    uint32_t host_count = 0;
    int32_t rc = g_vk_enum_ext(NULL, &host_count, NULL);
    if (rc != SD_VK_SUCCESS) return rc;
    if (host_count > 2048) host_count = 2048;

    struct sd_vk_extension_properties *all = NULL;
    if (host_count > 0) {
        all = (struct sd_vk_extension_properties *)calloc(host_count, sizeof(*all));
        if (!all) return SD_VK_ERROR_OUT_OF_HOST_MEMORY;
        rc = g_vk_enum_ext(NULL, &host_count, all);
        if (rc != SD_VK_SUCCESS && rc != SD_VK_INCOMPLETE) {
            free(all);
            return rc;
        }
    }

    int already_has_android = 0;
    for (uint32_t i = 0; i < host_count; ++i) {
        if (strcmp(all[i].extensionName, "VK_KHR_android_surface") == 0) {
            already_has_android = 1;
            break;
        }
    }
    uint32_t total = host_count + (already_has_android ? 0u : 1u);
    if (!pProperties) {
        *pPropertyCount = total;
        free(all);
        return SD_VK_SUCCESS;
    }

    uint32_t cap = *pPropertyCount;
    uint32_t copy_n = cap < host_count ? cap : host_count;
    if (copy_n > 0 && all) {
        memcpy(pProperties, all, copy_n * sizeof(*pProperties));
    }
    free(all);

    if (!already_has_android && cap > copy_n) {
        memset(&pProperties[copy_n], 0, sizeof(pProperties[copy_n]));
        snprintf(pProperties[copy_n].extensionName, sizeof(pProperties[copy_n].extensionName),
                 "VK_KHR_android_surface");
        pProperties[copy_n].specVersion = 6;
        copy_n++;
    }
    *pPropertyCount = copy_n;
    return (cap >= total) ? SD_VK_SUCCESS : SD_VK_INCOMPLETE;
}

__attribute__((visibility("default")))
int32_t bionic_vkEnumerateDeviceExtensionProperties(
    void *physicalDevice, const char *pLayerName, uint32_t *pPropertyCount,
    struct sd_vk_extension_properties *pProperties) {
    static void *slot = NULL;
    vk_enum_dev_ext_fn fn = (vk_enum_dev_ext_fn)sd_vk_resolve_cached(&slot, "vkEnumerateDeviceExtensionProperties");
    if (!fn || !pPropertyCount) {
        if (pPropertyCount) *pPropertyCount = 0;
        return SD_VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    if (pLayerName != NULL) {
        return fn(physicalDevice, pLayerName, pPropertyCount, pProperties);
    }
    uint32_t host_count = 0;
    int32_t rc = fn(physicalDevice, NULL, &host_count, NULL);
    if (rc != SD_VK_SUCCESS) return rc;
    if (host_count > 4096) host_count = 4096;
    if (host_count == 0) {
        *pPropertyCount = 0;
        return SD_VK_SUCCESS;
    }
    struct sd_vk_extension_properties *all =
        (struct sd_vk_extension_properties *)calloc(host_count, sizeof(*all));
    if (!all) return SD_VK_ERROR_OUT_OF_HOST_MEMORY;
    rc = fn(physicalDevice, NULL, &host_count, all);
    if (rc != SD_VK_SUCCESS && rc != SD_VK_INCOMPLETE) {
        free(all);
        return rc;
    }
    /* Strip AHardwareBuffer extension because guest bionic AHardwareBuffer ABI
     * differs from the host Wayland/libhybris Vulkan driver's native struct. */
    uint32_t total = 0;
    for (uint32_t i = 0; i < host_count; ++i) {
        if (strcmp(all[i].extensionName, SD_VK_AHB_EXT) == 0) continue;
        total++;
    }
    if (!pProperties) {
        *pPropertyCount = total;
        free(all);
        return SD_VK_SUCCESS;
    }
    uint32_t cap = *pPropertyCount;
    uint32_t out = 0;
    for (uint32_t i = 0; i < host_count && out < cap; ++i) {
        if (strcmp(all[i].extensionName, SD_VK_AHB_EXT) == 0) continue;
        pProperties[out++] = all[i];
    }
    free(all);
    *pPropertyCount = out;
    return (cap >= total) ? SD_VK_SUCCESS : SD_VK_INCOMPLETE;
}

__attribute__((visibility("default")))
int32_t bionic_vkGetAndroidHardwareBufferPropertiesANDROID(void *device, const void *buffer, void *pProps) {
    (void)device; (void)buffer; (void)pProps;
    return SD_VK_ERROR_EXTENSION_NOT_PRESENT;
}

__attribute__((visibility("default")))
int32_t bionic_vkGetMemoryAndroidHardwareBufferANDROID(void *device, const void *pInfo, void **pBuffer) {
    (void)device; (void)pInfo;
    if (pBuffer) *pBuffer = NULL;
    return SD_VK_ERROR_EXTENSION_NOT_PRESENT;
}

__attribute__((visibility("default")))
int32_t bionic_vkCreateInstance(const struct sd_vk_instance_create_info *pCreateInfo,
                                const void *pAllocator, void **pInstance) {
    pthread_once(&g_vk_once, probe_vulkan_host);
    if (!g_vk_create_instance || !g_vk_available) {
        return SD_VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    int32_t rc = SD_VK_ERROR_INCOMPATIBLE_DRIVER;
    if (!pCreateInfo || pCreateInfo->enabledExtensionCount == 0 || !pCreateInfo->ppEnabledExtensionNames) {
        rc = g_vk_create_instance(pCreateInfo, pAllocator, pInstance);
    } else {
        struct sd_vk_instance_create_info copy = *pCreateInfo;
        const char **exts = (const char **)calloc(copy.enabledExtensionCount, sizeof(char *));
        if (!exts) return SD_VK_ERROR_OUT_OF_HOST_MEMORY;

        uint32_t out_n = 0;
        int has_wayland = 0;
        for (uint32_t i = 0; i < copy.enabledExtensionCount; ++i) {
            const char *name = copy.ppEnabledExtensionNames[i];
            if (!name) continue;
            if (strcmp(name, "VK_KHR_android_surface") == 0) {
                if (!has_wayland) {
                    exts[out_n++] = "VK_KHR_wayland_surface";
                    has_wayland = 1;
                }
            } else if (strcmp(name, "VK_KHR_wayland_surface") == 0) {
                if (!has_wayland) {
                    exts[out_n++] = name;
                    has_wayland = 1;
                }
            } else {
                exts[out_n++] = name;
            }
        }
        copy.enabledExtensionCount = out_n;
        copy.ppEnabledExtensionNames = exts;

        rc = g_vk_create_instance(&copy, pAllocator, pInstance);
        free(exts);
    }
    if (rc == SD_VK_SUCCESS && pInstance && *pInstance) {
        sd_vk_track_instance(*pInstance);
    }
    return rc;
}

__attribute__((visibility("default")))
void bionic_vkDestroyInstance(void *instance, const void *pAllocator) {
    if (!instance) return;
    sd_vk_untrack_instance(instance);
    pthread_once(&g_vk_once, probe_vulkan_host);
    vk_destroy_instance_fn fn = g_vk_destroy_instance;
    if (!fn && g_vk_get_proc) {
        fn = (vk_destroy_instance_fn)g_vk_get_proc(instance, "vkDestroyInstance");
    }
    if (fn) fn(instance, pAllocator);
}

__attribute__((visibility("default")))
int32_t bionic_vkCreateAndroidSurfaceKHR(void *instance,
                                         const struct sd_vk_android_surface_create_info *pCreateInfo,
                                         const void *pAllocator, uint64_t *pSurface) {
    pthread_once(&g_vk_once, probe_vulkan_host);
    if (!g_vk_get_proc || !g_vk_available || !instance || !pCreateInfo || !pSurface) {
        return SD_VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    if (!pCreateInfo->window) {
        return SD_VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    vk_create_wayland_surface_fn create_wl =
        (vk_create_wayland_surface_fn)g_vk_get_proc(instance, "vkCreateWaylandSurfaceKHR");
    if (!create_wl) return SD_VK_ERROR_EXTENSION_NOT_PRESENT;

    typedef void *(*gpu_display_fn)(void);
    typedef void *(*gpu_wl_acquire_fn)(int, uint64_t *);
    typedef void (*gpu_wl_release_fn)(int, uint64_t);
    typedef int (*identify_fn)(void *);
    gpu_display_fn get_dpy = (gpu_display_fn)dlsym(RTLD_DEFAULT, "sd_window_gpu_display");
    gpu_wl_acquire_fn acquire_surf = (gpu_wl_acquire_fn)dlsym(RTLD_DEFAULT, "sd_window_gpu_wl_surface_acquire");
    gpu_wl_release_fn release_surf = (gpu_wl_release_fn)dlsym(RTLD_DEFAULT, "sd_window_gpu_wl_surface_release");
    identify_fn identify = (identify_fn)dlsym(RTLD_DEFAULT, "sd_hwui_identify_window");
    if (!get_dpy || !acquire_surf || !identify) return SD_VK_ERROR_INCOMPATIBLE_DRIVER;

    int id = identify(pCreateInfo->window);
    if (id <= 0) {
        /* BufferQueue/TextureView windows have no host Wayland wl_surface; do not
         * hijack the primary parent surface. */
        return SD_VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    void *wl_dpy = get_dpy();
    uint64_t gen = 0;
    void *wl_surf = wl_dpy ? acquire_surf(id, &gen) : NULL;
    if (!wl_dpy || !wl_surf) return SD_VK_ERROR_INCOMPATIBLE_DRIVER;

    struct sd_vk_wayland_surface_create_info wl_info;
    wl_info.sType = SD_VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR;
    wl_info.pNext = pCreateInfo->pNext;
    wl_info.flags = 0;
    wl_info.display = wl_dpy;
    wl_info.surface = wl_surf;
    int32_t rc = create_wl(instance, &wl_info, pAllocator, pSurface);
    if (rc == SD_VK_SUCCESS && *pSurface) {
        sd_vk_track_surface(*pSurface, id, gen, 1);
    } else if (release_surf && gen != 0) {
        release_surf(id, gen);
    }
    return rc;
}

__attribute__((visibility("default")))
void bionic_vkDestroySurfaceKHR(void *instance, uint64_t surface, const void *pAllocator) {
    static void *slot = NULL;
    vk_destroy_surface_fn fn = (vk_destroy_surface_fn)sd_vk_resolve_cached(&slot, "vkDestroySurfaceKHR");
    if (fn && instance && surface) {
        fn(instance, surface, pAllocator);
    }
    int id = 0, acquired = 0;
    uint64_t gen = 0;
    if (sd_vk_take_surface(surface, &id, &gen, &acquired) && acquired && id > 0 && gen != 0) {
        typedef void (*gpu_wl_release_fn)(int, uint64_t);
        gpu_wl_release_fn release_surf = (gpu_wl_release_fn)dlsym(RTLD_DEFAULT, "sd_window_gpu_wl_surface_release");
        if (release_surf) release_surf(id, gen);
    }
}

__attribute__((visibility("default")))
int32_t bionic_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(
    void *physicalDevice, uint64_t surface, struct sd_vk_surface_caps *pCaps) {
    static void *slot = NULL;
    vk_get_surface_caps_fn fn =
        (vk_get_surface_caps_fn)sd_vk_resolve_cached(&slot, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    if (!fn) return SD_VK_ERROR_INCOMPATIBLE_DRIVER;
    int32_t rc = fn(physicalDevice, surface, pCaps);
    if (rc == SD_VK_SUCCESS && pCaps) {
        int id = 0;
        uint32_t host_alpha = pCaps->supportedCompositeAlpha;
        int tracked = sd_vk_surface_info(surface, &id, NULL, NULL, 1, host_alpha);
        if ((host_alpha & SD_VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) &&
            !(host_alpha & SD_VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)) {
            pCaps->supportedCompositeAlpha |= SD_VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        }
        int need_extent =
            (pCaps->currentExtent.width <= 1u && pCaps->currentExtent.height <= 1u) ||
            (pCaps->currentExtent.width == 0xFFFFFFFFu && pCaps->currentExtent.height == 0xFFFFFFFFu);
        if (tracked && id > 0 && need_extent) {
            typedef int (*geom_fn)(int, int *, int *, int *, int *, int *);
            geom_fn qgeom = (geom_fn)dlsym(RTLD_DEFAULT, "sd_window_gpu_logical_geometry");
            int lw = 0, lh = 0, pw = 0, ph = 0, rot = 0;
            if (qgeom && qgeom(id, &lw, &lh, &pw, &ph, &rot) == 0 && pw > 0 && ph > 0) {
                uint32_t w = (uint32_t)pw;
                uint32_t h = (uint32_t)ph;
                if (w < pCaps->minImageExtent.width) w = pCaps->minImageExtent.width;
                if (w > pCaps->maxImageExtent.width) w = pCaps->maxImageExtent.width;
                if (h < pCaps->minImageExtent.height) h = pCaps->minImageExtent.height;
                if (h > pCaps->maxImageExtent.height) h = pCaps->maxImageExtent.height;
                pCaps->currentExtent.width = w;
                pCaps->currentExtent.height = h;
            }
        }
    }
    return rc;
}

__attribute__((visibility("default")))
int32_t bionic_vkCreateSwapchainKHR(void *device,
                                    const struct sd_vk_swapchain_create_info *pCreateInfo,
                                    const void *pAllocator, uint64_t *pSwapchain) {
    static void *slot = NULL;
    vk_create_swapchain_fn fn = (vk_create_swapchain_fn)sd_vk_resolve_cached(&slot, "vkCreateSwapchainKHR");
    if (!fn) return SD_VK_ERROR_INCOMPATIBLE_DRIVER;
    if (!pCreateInfo) return fn(device, pCreateInfo, pAllocator, pSwapchain);

    struct sd_vk_swapchain_create_info copy = *pCreateInfo;
    uint32_t host_alpha = 0;
    sd_vk_surface_info(copy.surface, NULL, NULL, &host_alpha, 0, 0);
    int remapped = 0;
    if (host_alpha != 0 && (copy.compositeAlpha & host_alpha) == 0) {
        copy.compositeAlpha = (host_alpha & SD_VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR)
            ? SD_VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR
            : (host_alpha & (~host_alpha + 1u));
        remapped = 1;
    }
    int32_t rc = fn(device, &copy, pAllocator, pSwapchain);
    if (rc != SD_VK_SUCCESS && !remapped && host_alpha == 0 &&
        copy.compositeAlpha != SD_VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) {
        copy.compositeAlpha = SD_VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
        rc = fn(device, &copy, pAllocator, pSwapchain);
    }
    if (rc == SD_VK_SUCCESS && pSwapchain && *pSwapchain) {
        sd_vk_track_swapchain(*pSwapchain, copy.surface);
    }
    return rc;
}

__attribute__((visibility("default")))
void bionic_vkDestroySwapchainKHR(void *device, uint64_t swapchain, const void *pAllocator) {
    sd_vk_untrack_swapchain(swapchain);
    static void *slot = NULL;
    vk_destroy_swapchain_fn fn = (vk_destroy_swapchain_fn)sd_vk_resolve_cached(&slot, "vkDestroySwapchainKHR");
    if (fn) fn(device, swapchain, pAllocator);
}

__attribute__((visibility("default")))
int32_t bionic_vkQueuePresentKHR(void *queue, const struct sd_vk_present_info *pPresentInfo) {
    static void *slot = NULL;
    vk_queue_present_fn fn = (vk_queue_present_fn)sd_vk_resolve_cached(&slot, "vkQueuePresentKHR");
    if (!fn) return SD_VK_ERROR_INCOMPATIBLE_DRIVER;
    int32_t rc = fn(queue, pPresentInfo);
    if ((rc == SD_VK_SUCCESS || rc == SD_VK_SUBOPTIMAL_KHR) &&
        pPresentInfo && pPresentInfo->pSwapchains && pPresentInfo->swapchainCount > 0) {
        typedef void (*presented_gen_fn)(int, uint64_t);
        static presented_gen_fn notify_gen = NULL;
        presented_gen_fn nfn = __atomic_load_n(&notify_gen, __ATOMIC_ACQUIRE);
        if (!nfn) {
            nfn = (presented_gen_fn)dlsym(RTLD_DEFAULT, "sd_window_gpu_presented_gen");
            if (nfn) __atomic_store_n(&notify_gen, nfn, __ATOMIC_RELEASE);
        }
        if (nfn) {
            uint32_t cnt = pPresentInfo->swapchainCount < 16 ? pPresentInfo->swapchainCount : 16;
            for (uint32_t i = 0; i < cnt; ++i) {
                int id = 0;
                uint64_t gen = 0;
                if (sd_vk_swapchain_target(pPresentInfo->pSwapchains[i], &id, &gen) && id > 0) {
                    nfn(id, gen);
                }
            }
        }
    }
    return rc;
}

__attribute__((visibility("default")))
void *bionic_vkGetDeviceProcAddr(void *device, const char *pName) {
    pthread_once(&g_vk_once, probe_vulkan_host);
    if (!pName || !g_vk_available) return NULL;
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0) return (void *)bionic_vkGetDeviceProcAddr;
    if (strcmp(pName, "vkCreateSwapchainKHR") == 0) return (void *)bionic_vkCreateSwapchainKHR;
    if (strcmp(pName, "vkDestroySwapchainKHR") == 0) return (void *)bionic_vkDestroySwapchainKHR;
    if (strcmp(pName, "vkQueuePresentKHR") == 0) return (void *)bionic_vkQueuePresentKHR;
    if (strcmp(pName, "vkGetAndroidHardwareBufferPropertiesANDROID") == 0) {
        return (void *)bionic_vkGetAndroidHardwareBufferPropertiesANDROID;
    }
    if (strcmp(pName, "vkGetMemoryAndroidHardwareBufferANDROID") == 0) {
        return (void *)bionic_vkGetMemoryAndroidHardwareBufferANDROID;
    }
    vk_get_device_proc_addr_fn fn = g_vk_get_dev_proc;
    if (!fn && g_vk_get_proc) {
        fn = (vk_get_device_proc_addr_fn)g_vk_get_proc(sd_vk_any_instance(), "vkGetDeviceProcAddr");
    }
    return fn ? fn(device, pName) : NULL;
}

__attribute__((visibility("default")))
void *bionic_vkGetInstanceProcAddr(void *instance, const char *pName) {
    pthread_once(&g_vk_once, probe_vulkan_host);
    if (!pName) return NULL;
    if (strcmp(pName, "vkGetInstanceProcAddr") == 0) return (void *)bionic_vkGetInstanceProcAddr;
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0) return (void *)bionic_vkGetDeviceProcAddr;
    if (strcmp(pName, "vkEnumerateInstanceVersion") == 0) return (void *)bionic_vkEnumerateInstanceVersion;
    if (strcmp(pName, "vkEnumerateInstanceExtensionProperties") == 0) {
        return (void *)bionic_vkEnumerateInstanceExtensionProperties;
    }
    if (strcmp(pName, "vkEnumerateDeviceExtensionProperties") == 0) {
        return (void *)bionic_vkEnumerateDeviceExtensionProperties;
    }
    if (strcmp(pName, "vkCreateInstance") == 0) return (void *)bionic_vkCreateInstance;
    if (strcmp(pName, "vkDestroyInstance") == 0) return (void *)bionic_vkDestroyInstance;
    if (strcmp(pName, "vkCreateAndroidSurfaceKHR") == 0) {
        return g_vk_available ? (void *)bionic_vkCreateAndroidSurfaceKHR : NULL;
    }
    if (strcmp(pName, "vkDestroySurfaceKHR") == 0) return (void *)bionic_vkDestroySurfaceKHR;
    if (strcmp(pName, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR") == 0) {
        return (void *)bionic_vkGetPhysicalDeviceSurfaceCapabilitiesKHR;
    }
    if (strcmp(pName, "vkCreateSwapchainKHR") == 0) return (void *)bionic_vkCreateSwapchainKHR;
    if (strcmp(pName, "vkDestroySwapchainKHR") == 0) return (void *)bionic_vkDestroySwapchainKHR;
    if (strcmp(pName, "vkQueuePresentKHR") == 0) return (void *)bionic_vkQueuePresentKHR;
    if (strcmp(pName, "vkGetAndroidHardwareBufferPropertiesANDROID") == 0) {
        return (void *)bionic_vkGetAndroidHardwareBufferPropertiesANDROID;
    }
    if (strcmp(pName, "vkGetMemoryAndroidHardwareBufferANDROID") == 0) {
        return (void *)bionic_vkGetMemoryAndroidHardwareBufferANDROID;
    }
    if (!g_vk_get_proc || !g_vk_available) return NULL;
    return g_vk_get_proc(instance, pName);
}

__attribute__((visibility("default")))
void *sd_vulkan_get_instance_proc_addr(void *instance, const char *pName) {
    return bionic_vkGetInstanceProcAddr(instance, pName);
}

#include "runtime-vulkan-dispatch.inc"
