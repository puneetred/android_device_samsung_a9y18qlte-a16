/*
 * Open-source Vulkan HAL wrapper for Qualcomm Adreno 512 (SDM660).
 *
 * Root-cause fix for vulkan.sdm660.so (Vulkan 1.1.87, build 6e9cf50):
 * The driver creates, allocates, binds, and creates VkImageView for
 * VK_FORMAT_A2B10G10R10_UNORM_PACK32 (64) with VK_IMAGE_USAGE_STORAGE_BIT (0x8)
 * with VK_SUCCESS (0), but omits VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT (0x2)
 * from format-property queries and returns VK_ERROR_FORMAT_NOT_SUPPORTED (-11)
 * from image-format-property queries when STORAGE_BIT is requested.
 */

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define HAL_MODULE_INFO_SYM HMI
#define HW_MODULE_TAG 0x48574D54u /* 'HWMT' */
#define VK_FORMAT_A2B10G10R10_UNORM_PACK32 64
#define VK_IMAGE_TILING_OPTIMAL 0
#define VK_IMAGE_USAGE_STORAGE_BIT 0x8u
#define VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT 0x1u
#define VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT 0x2u
#define VK_ERROR_FORMAT_NOT_SUPPORTED (-11)

typedef int VkResult;
typedef uint32_t VkFlags;
typedef void *VkInstance;
typedef void *VkPhysicalDevice;

typedef struct {
    uint32_t linearTilingFeatures;
    uint32_t optimalTilingFeatures;
    uint32_t bufferFeatures;
} VkFormatProperties;

typedef struct {
    uint32_t sType;
    void *pNext;
    VkFormatProperties formatProperties;
} VkFormatProperties2;

typedef struct {
    uint32_t maxExtent[3];
    uint32_t maxMipLevels;
    uint32_t maxArrayLayers;
    uint32_t sampleCounts;
    uint64_t maxResourceSize;
} VkImageFormatProperties;

typedef struct {
    uint32_t sType;
    const void *pNext;
    int format;
    int type;
    int tiling;
    VkFlags usage;
    VkFlags flags;
} VkPhysicalDeviceImageFormatInfo2;

struct hw_module_t;
struct hw_device_t;

typedef struct hw_module_methods_t {
    int (*open)(const struct hw_module_t *module, const char *id,
                struct hw_device_t **device);
} hw_module_methods_t;

typedef struct hw_module_t {
    uint32_t tag;
    uint16_t module_api_version;
    uint16_t hal_api_version;
    const char *id;
    const char *name;
    const char *author;
    const hw_module_methods_t *methods;
    void *dso;
#ifdef __LP64__
    uint64_t reserved[32 - 7];
#else
    uint32_t reserved[32 - 7];
#endif
} hw_module_t;

typedef struct hw_device_t {
    uint32_t tag;
    uint32_t version;
    struct hw_module_t *module;
#ifdef __LP64__
    uint64_t reserved[12];
#else
    uint32_t reserved[12];
#endif
    int (*close)(struct hw_device_t *device);
} hw_device_t;

typedef void *(*PFN_vkGetInstanceProcAddr)(VkInstance, const char *);
typedef void (*PFN_vkGetPhysicalDeviceFormatProperties)(
    VkPhysicalDevice, int, VkFormatProperties *);
typedef void (*PFN_vkGetPhysicalDeviceFormatProperties2)(
    VkPhysicalDevice, int, VkFormatProperties2 *);
typedef VkResult (*PFN_vkGetPhysicalDeviceImageFormatProperties)(
    VkPhysicalDevice, int, int, int, VkFlags, VkFlags, VkImageFormatProperties *);
typedef VkResult (*PFN_vkGetPhysicalDeviceImageFormatProperties2)(
    VkPhysicalDevice, const VkPhysicalDeviceImageFormatInfo2 *, void *);

typedef struct hwvulkan_device_t {
    hw_device_t common;
    void *EnumerateInstanceExtensionProperties;
    void *CreateInstance;
    PFN_vkGetInstanceProcAddr GetInstanceProcAddr;
} hwvulkan_device_t;

typedef struct wrapped_vk_device_t {
    hwvulkan_device_t dev;
    hwvulkan_device_t *real_dev;
} wrapped_vk_device_t;

#ifdef __LP64__
_Static_assert(sizeof(hw_module_t) == 248, "hw_module_t must be 248 bytes on LP64");
_Static_assert(sizeof(hw_device_t) == 120, "hw_device_t must be 120 bytes on LP64");
#define REAL_VULKAN_LIB "/vendor/lib64/hw/vulkan.sdm660_qcom.so"
#else
_Static_assert(sizeof(hw_module_t) == 128, "hw_module_t must be 128 bytes on ILP32");
_Static_assert(sizeof(hw_device_t) == 64, "hw_device_t must be 64 bytes on ILP32");
#define REAL_VULKAN_LIB "/vendor/lib/hw/vulkan.sdm660_qcom.so"
#endif

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static void *g_real_handle;
static const hw_module_t *g_real_hmi;

static PFN_vkGetInstanceProcAddr g_orig_gipa;
static PFN_vkGetPhysicalDeviceFormatProperties g_orig_fmt_props;
static PFN_vkGetPhysicalDeviceFormatProperties2 g_orig_fmt_props2;
static PFN_vkGetPhysicalDeviceFormatProperties2 g_orig_fmt_props2_khr;
static PFN_vkGetPhysicalDeviceImageFormatProperties g_orig_img_fmt_props;
static PFN_vkGetPhysicalDeviceImageFormatProperties2 g_orig_img_fmt_props2;
static PFN_vkGetPhysicalDeviceImageFormatProperties2 g_orig_img_fmt_props2_khr;

static void patch_fmt_props(int format, VkFormatProperties *props) {
    if (format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 && props) {
        if (props->optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)
            props->optimalTilingFeatures |= VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
        if (props->linearTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)
            props->linearTilingFeatures |= VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
    }
}

static void wrapped_fmt_props(VkPhysicalDevice pd, int format,
                              VkFormatProperties *props) {
    PFN_vkGetPhysicalDeviceFormatProperties fn =
        __atomic_load_n(&g_orig_fmt_props, __ATOMIC_ACQUIRE);
    fn(pd, format, props);
    patch_fmt_props(format, props);
}

static void wrapped_fmt_props2(VkPhysicalDevice pd, int format,
                               VkFormatProperties2 *props2) {
    PFN_vkGetPhysicalDeviceFormatProperties2 fn =
        __atomic_load_n(&g_orig_fmt_props2, __ATOMIC_ACQUIRE);
    fn(pd, format, props2);
    if (props2)
        patch_fmt_props(format, &props2->formatProperties);
}

static void wrapped_fmt_props2_khr(VkPhysicalDevice pd, int format,
                                   VkFormatProperties2 *props2) {
    PFN_vkGetPhysicalDeviceFormatProperties2 fn =
        __atomic_load_n(&g_orig_fmt_props2_khr, __ATOMIC_ACQUIRE);
    fn(pd, format, props2);
    if (props2)
        patch_fmt_props(format, &props2->formatProperties);
}

static VkResult wrapped_img_fmt_props(VkPhysicalDevice pd, int format, int type,
                                      int tiling, VkFlags usage, VkFlags flags,
                                      VkImageFormatProperties *props) {
    PFN_vkGetPhysicalDeviceImageFormatProperties fn =
        __atomic_load_n(&g_orig_img_fmt_props, __ATOMIC_ACQUIRE);
    VkResult rc = fn(pd, format, type, tiling, usage, flags, props);
    if (rc == VK_ERROR_FORMAT_NOT_SUPPORTED &&
        format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 &&
        tiling == VK_IMAGE_TILING_OPTIMAL &&
        (usage & VK_IMAGE_USAGE_STORAGE_BIT)) {
        rc = fn(pd, format, type, tiling,
                usage & ~VK_IMAGE_USAGE_STORAGE_BIT, flags, props);
    }
    return rc;
}

static VkResult wrapped_img_fmt_props2_common(
    PFN_vkGetPhysicalDeviceImageFormatProperties2 fn,
    VkPhysicalDevice pd,
    const VkPhysicalDeviceImageFormatInfo2 *info,
    void *props2) {
    VkResult rc = fn(pd, info, props2);
    if (rc == VK_ERROR_FORMAT_NOT_SUPPORTED && info &&
        info->format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 &&
        info->tiling == VK_IMAGE_TILING_OPTIMAL &&
        (info->usage & VK_IMAGE_USAGE_STORAGE_BIT)) {
        VkPhysicalDeviceImageFormatInfo2 copy = *info;
        copy.usage &= ~VK_IMAGE_USAGE_STORAGE_BIT;
        rc = fn(pd, &copy, props2);
    }
    return rc;
}

static VkResult wrapped_img_fmt_props2(
    VkPhysicalDevice pd, const VkPhysicalDeviceImageFormatInfo2 *info,
    void *props2) {
    return wrapped_img_fmt_props2_common(
        __atomic_load_n(&g_orig_img_fmt_props2, __ATOMIC_ACQUIRE),
        pd, info, props2);
}

static VkResult wrapped_img_fmt_props2_khr(
    VkPhysicalDevice pd, const VkPhysicalDeviceImageFormatInfo2 *info,
    void *props2) {
    return wrapped_img_fmt_props2_common(
        __atomic_load_n(&g_orig_img_fmt_props2_khr, __ATOMIC_ACQUIRE),
        pd, info, props2);
}

static void *wrapped_GetInstanceProcAddr(VkInstance inst, const char *name) {
    PFN_vkGetInstanceProcAddr orig =
        __atomic_load_n(&g_orig_gipa, __ATOMIC_ACQUIRE);
    void *fn;

    if (!orig)
        return NULL;
    fn = orig(inst, name);
    if (!fn || !name)
        return fn;

    if (strcmp(name, "vkGetPhysicalDeviceFormatProperties") == 0) {
        __atomic_store_n(&g_orig_fmt_props,
                         (PFN_vkGetPhysicalDeviceFormatProperties)fn,
                         __ATOMIC_RELEASE);
        return (void *)wrapped_fmt_props;
    }
    if (strcmp(name, "vkGetPhysicalDeviceFormatProperties2") == 0) {
        __atomic_store_n(&g_orig_fmt_props2,
                         (PFN_vkGetPhysicalDeviceFormatProperties2)fn,
                         __ATOMIC_RELEASE);
        return (void *)wrapped_fmt_props2;
    }
    if (strcmp(name, "vkGetPhysicalDeviceFormatProperties2KHR") == 0) {
        __atomic_store_n(&g_orig_fmt_props2_khr,
                         (PFN_vkGetPhysicalDeviceFormatProperties2)fn,
                         __ATOMIC_RELEASE);
        return (void *)wrapped_fmt_props2_khr;
    }
    if (strcmp(name, "vkGetPhysicalDeviceImageFormatProperties") == 0) {
        __atomic_store_n(&g_orig_img_fmt_props,
                         (PFN_vkGetPhysicalDeviceImageFormatProperties)fn,
                         __ATOMIC_RELEASE);
        return (void *)wrapped_img_fmt_props;
    }
    if (strcmp(name, "vkGetPhysicalDeviceImageFormatProperties2") == 0) {
        __atomic_store_n(&g_orig_img_fmt_props2,
                         (PFN_vkGetPhysicalDeviceImageFormatProperties2)fn,
                         __ATOMIC_RELEASE);
        return (void *)wrapped_img_fmt_props2;
    }
    if (strcmp(name, "vkGetPhysicalDeviceImageFormatProperties2KHR") == 0) {
        __atomic_store_n(&g_orig_img_fmt_props2_khr,
                         (PFN_vkGetPhysicalDeviceImageFormatProperties2)fn,
                         __ATOMIC_RELEASE);
        return (void *)wrapped_img_fmt_props2_khr;
    }

    return fn;
}

static int wrapper_close(hw_device_t *dev) {
    wrapped_vk_device_t *w = (wrapped_vk_device_t *)dev;
    int rc = 0;

    if (!w)
        return -EINVAL;
    if (w->real_dev && w->real_dev->common.close)
        rc = w->real_dev->common.close(&w->real_dev->common);
    free(w);
    return rc;
}

static int wrapper_open(const hw_module_t *mod, const char *name,
                        hw_device_t **dev) {
    const hw_module_t *real_hmi;
    hw_device_t *real_hwdev = NULL;
    hwvulkan_device_t *real_vkdev;
    wrapped_vk_device_t *w;
    int rc;

    (void)mod;
    pthread_mutex_lock(&g_lock);
    if (!g_real_handle) {
        g_real_handle = dlopen(REAL_VULKAN_LIB, RTLD_NOW | RTLD_LOCAL);
        if (!g_real_handle) {
            pthread_mutex_unlock(&g_lock);
            return -ENOENT;
        }
        g_real_hmi = (const hw_module_t *)dlsym(g_real_handle, "HMI");
        if (!g_real_hmi || !g_real_hmi->methods || !g_real_hmi->methods->open) {
            pthread_mutex_unlock(&g_lock);
            return -EINVAL;
        }
    }
    real_hmi = g_real_hmi;
    pthread_mutex_unlock(&g_lock);

    rc = real_hmi->methods->open(real_hmi, name, &real_hwdev);
    if (rc != 0 || !real_hwdev)
        return rc;

    real_vkdev = (hwvulkan_device_t *)real_hwdev;
    w = (wrapped_vk_device_t *)calloc(1, sizeof(*w));
    if (!w) {
        if (real_hwdev->close)
            real_hwdev->close(real_hwdev);
        return -ENOMEM;
    }

    w->dev = *real_vkdev;
    w->dev.common.close = wrapper_close;
    w->real_dev = real_vkdev;
    __atomic_store_n(&g_orig_gipa, real_vkdev->GetInstanceProcAddr,
                     __ATOMIC_RELEASE);
    w->dev.GetInstanceProcAddr = wrapped_GetInstanceProcAddr;

    *dev = &w->dev.common;
    return 0;
}

static const hw_module_methods_t wrapper_module_methods = {
    .open = wrapper_open,
};

__attribute__((visibility("default")))
hw_module_t HAL_MODULE_INFO_SYM = {
    .tag = HW_MODULE_TAG,
    .module_api_version = 1,
    .hal_api_version = 0,
    .id = "vulkan",
    .name = "Adreno 512 Vulkan HAL Wrapper (SDM660)",
    .author = "Puneet Jain",
    .methods = &wrapper_module_methods,
};
