#include <android/log.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#define VK_USE_PLATFORM_ANDROID_KHR
#include <vulkan/vulkan.h>
#include "gpu_probe.h"

#define INFO(...) __android_log_print(ANDROID_LOG_INFO, "CameraGpuProbe", __VA_ARGS__)
#define WARN(...) __android_log_print(ANDROID_LOG_WARN, "CameraGpuProbe", __VA_ARGS__)

static void inspect_opencl(void) {
    void *lib = dlopen("libOpenCL.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        WARN("OpenCL unavailable: %s", dlerror());
        return;
    }
    int (*platforms)(uint32_t, void **, uint32_t *) = dlsym(lib, "clGetPlatformIDs");
    int (*devices)(void *, uint64_t, uint32_t, void **, uint32_t *) = dlsym(lib, "clGetDeviceIDs");
    int (*info)(void *, uint32_t, size_t, void *, size_t *) = dlsym(lib, "clGetDeviceInfo");
    void *platform = NULL, *device = NULL;
    int rc = -1;
    if (platforms && devices && info && !(rc = platforms(1, &platform, NULL)) && !(rc = devices(platform, 4, 1, &device, NULL))) {
        char ext[8192] = "", name[256] = "";
        rc = info(device, 0x1030, sizeof(ext), ext, NULL); /* CL_DEVICE_EXTENSIONS */
        if (!rc)
            rc = info(device, 0x102b, sizeof(name), name, NULL);
        if (!rc)
            INFO("OpenCL GPU=%s AndroidAHB=%d legacyAndroidBuffer=%d GLsharing=%d extensions=%s", name,
                 strstr(ext, "cl_qcom_android_ahardwarebuffer_host_ptr") != NULL, strstr(ext, "cl_qcom_android_native_buffer_host_ptr") != NULL,
                 strstr(ext, "cl_khr_gl_sharing") != NULL, ext);
    }
    if (rc)
        WARN("OpenCL enumeration error=%d", rc);
    dlclose(lib);
}

void inspect_gpu_apis(AHardwareBuffer *buffer) {
    inspect_opencl();
    VkInstance instance;
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1};
    VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkResult rc = vkCreateInstance(&ci, NULL, &instance);
    if (rc) {
        WARN("Vulkan app vkCreateInstance=%d", rc);
        return;
    }
    uint32_t n = 1;
    VkPhysicalDevice gpu;
    rc = vkEnumeratePhysicalDevices(instance, &n, &gpu);
    if ((rc == VK_SUCCESS || rc == VK_INCOMPLETE) && n) {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(gpu, &props);
        uint32_t count = 0;
        vkEnumerateDeviceExtensionProperties(gpu, NULL, &count, NULL);
        VkExtensionProperties *extensions = calloc(count, sizeof(*extensions));
        int ahb = 0;
        if (extensions && !vkEnumerateDeviceExtensionProperties(gpu, NULL, &count, extensions)) {
            for (uint32_t i = 0; i < count; i++)
                if (!strcmp(extensions[i].extensionName, VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME))
                    ahb = 1;
        }
        free(extensions);
        AHardwareBuffer_Desc desc;
        AHardwareBuffer_describe(buffer, &desc);
        INFO("Vulkan device=%s api=%u.%u AHB_extension=%d GPU_SAMPLED_IMAGE=%d", props.deviceName, VK_VERSION_MAJOR(props.apiVersion),
             VK_VERSION_MINOR(props.apiVersion), ahb, !!(desc.usage & AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE));
        if (ahb && (desc.usage & AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE)) {
            const char *names[] = {VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME};
            float priority = 1.0f;
            VkDeviceQueueCreateInfo q = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &priority};
            VkDeviceCreateInfo dc = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                                     .queueCreateInfoCount = 1,
                                     .pQueueCreateInfos = &q,
                                     .enabledExtensionCount = 2,
                                     .ppEnabledExtensionNames = names};
            VkDevice dev;
            rc = vkCreateDevice(gpu, &dc, NULL, &dev);
            if (!rc) {
                PFN_vkGetAndroidHardwareBufferPropertiesANDROID get =
                    (void *)vkGetDeviceProcAddr(dev, "vkGetAndroidHardwareBufferPropertiesANDROID");
                VkAndroidHardwareBufferFormatPropertiesANDROID fmt = {.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID};
                VkAndroidHardwareBufferPropertiesANDROID bp = {.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID,
                                                               .pNext = &fmt};
                rc = get ? get(dev, buffer, &bp) : VK_ERROR_EXTENSION_NOT_PRESENT;
                INFO("Vulkan RAW properties rc=%d format=%d external=%llu features=0x%x", rc, fmt.format, (unsigned long long)fmt.externalFormat,
                     fmt.formatFeatures);
                vkDestroyDevice(dev, NULL);
            } else
                WARN("Vulkan device creation error=%d", rc);
        }
    } else
        WARN("Vulkan physical device count=%u result=%d", n, rc);
    vkDestroyInstance(instance, NULL);
}
