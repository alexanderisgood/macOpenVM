// SPDX-License-Identifier: Apache-2.0
/*
 * Validate a host Vulkan driver's imported-memory buffer copy on Apple silicon.
 * Build with clang -std=c11 -D_DARWIN_C_SOURCE and the pinned Vulkan headers
 * directory on the include path. Pass an absolute path to the Vulkan loader.
 * Set VK_DRIVER_FILES to the reviewed ICD manifest before starting the probe.
 * Use --image-copy for texture readback. --venus-memory-types additionally
 * verifies separate optimal-image and imported-pointer memory types.
 * Use --window-sync to query the semaphore capabilities required by Venus WSI.
 */
#include "VulkanTranslationCapabilities.h"

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(call) do { \
    VkResult status = (call); \
    if (status != VK_SUCCESS) { fprintf(stderr, "%s returned %d\n", #call, status); exit(1); } \
} while (0)
#define REQUIRE(condition) do { \
    if (!(condition)) { fprintf(stderr, "Missing prerequisite: %s\n", #condition); exit(2); } \
} while (0)

static uint32_t memory_type(const VkPhysicalDeviceMemoryProperties *properties, uint32_t allowed,
                            VkMemoryPropertyFlags flags) {
    for (uint32_t i = 0; i < properties->memoryTypeCount; ++i) {
        if ((allowed & (1u << i)) && (properties->memoryTypes[i].propertyFlags & flags) == flags)
            return i;
    }
    return UINT32_MAX;
}

struct ImageCopy {
    VkDevice device;
    PFN_vkGetDeviceProcAddr resolve;
    VkQueue queue;
    VkCommandPool pool;
    VkPhysicalDeviceMemoryProperties memory;
    VkDeviceSize pointer_alignment;
    int separate_image_memory;
};

static int verify_image_copy(const struct ImageCopy *test, VkExtent3D size, int import_destination) {
    VkDevice device = test->device;
#define LOAD(name) PFN_##name name = (PFN_##name)test->resolve(device, #name); REQUIRE(name)
    LOAD(vkCreateImage);
    LOAD(vkDestroyImage);
    LOAD(vkGetImageMemoryRequirements);
    LOAD(vkBindImageMemory);
    LOAD(vkCreateBuffer);
    LOAD(vkDestroyBuffer);
    LOAD(vkGetBufferMemoryRequirements);
    LOAD(vkBindBufferMemory);
    LOAD(vkAllocateMemory);
    LOAD(vkFreeMemory);
    LOAD(vkMapMemory);
    LOAD(vkUnmapMemory);
    LOAD(vkAllocateCommandBuffers);
    LOAD(vkFreeCommandBuffers);
    LOAD(vkBeginCommandBuffer);
    LOAD(vkCmdPipelineBarrier);
    LOAD(vkCmdClearColorImage);
    LOAD(vkCmdCopyImageToBuffer);
    LOAD(vkEndCommandBuffer);
    LOAD(vkQueueSubmit);
    LOAD(vkQueueWaitIdle);
    const VkImageCreateInfo image_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_B8G8R8A8_UNORM, .extent = size, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkImage image;
    CHECK(vkCreateImage(device, &image_info, NULL, &image));
    VkMemoryRequirements need;
    vkGetImageMemoryRequirements(device, image, &need);
    const uint32_t optimal_types = need.memoryTypeBits;
    if (test->separate_image_memory) {
        REQUIRE(memory_type(&test->memory, optimal_types, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) == UINT32_MAX);
        VkImageCreateInfo linear_info = image_info;
        linear_info.tiling = VK_IMAGE_TILING_LINEAR;
        linear_info.extent = (VkExtent3D){64, 16, 1};
        VkImage linear_image;
        CHECK(vkCreateImage(device, &linear_info, NULL, &linear_image));
        VkMemoryRequirements linear_need;
        vkGetImageMemoryRequirements(device, linear_image, &linear_need);
        vkDestroyImage(device, linear_image, NULL);
        const VkMemoryPropertyFlags coherent = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                               VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        REQUIRE(memory_type(&test->memory, linear_need.memoryTypeBits, coherent) != UINT32_MAX);
        printf("optimalImageMemoryTypes=0x%x linearImageMemoryTypes=0x%x\n", optimal_types,
               linear_need.memoryTypeBits);
    }
    const VkMemoryAllocateInfo image_allocation = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = need.size,
        .memoryTypeIndex = memory_type(&test->memory, need.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT),
    };
    REQUIRE(image_allocation.memoryTypeIndex != UINT32_MAX);
    VkDeviceMemory image_memory;
    CHECK(vkAllocateMemory(device, &image_allocation, NULL, &image_memory));
    CHECK(vkBindImageMemory(device, image, image_memory, 0));

    const VkDeviceSize bytes = (VkDeviceSize)size.width * size.height * 4;
    const VkExternalMemoryHandleTypeFlagBits handle = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    const VkExternalMemoryBufferCreateInfo external = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, .handleTypes = handle,
    };
    const VkBufferCreateInfo buffer_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .pNext = import_destination ? &external : NULL,
    };
    VkBuffer target;
    CHECK(vkCreateBuffer(device, &buffer_info, NULL, &target));
    vkGetBufferMemoryRequirements(device, target, &need);

    VkImportMemoryHostPointerInfoEXT import = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, .handleType = handle,
    };
    VkMemoryAllocateInfo allocation = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = need.size,
    };
    VkMemoryPropertyFlags flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    void *mapped = NULL;
    if (import_destination) {
        LOAD(vkGetMemoryHostPointerPropertiesEXT);
        VkDeviceSize alignment = test->pointer_alignment;
        REQUIRE(alignment >= sizeof(void *) && alignment <= (16u << 20));
        allocation.allocationSize = (need.size + alignment - 1) / alignment * alignment;
        REQUIRE(posix_memalign(&mapped, alignment, allocation.allocationSize) == 0);
        import.pHostPointer = mapped;
        allocation.pNext = &import;
        VkMemoryHostPointerPropertiesEXT pointer = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT,
        };
        CHECK(vkGetMemoryHostPointerPropertiesEXT(device, handle, mapped, &pointer));
        if (test->separate_image_memory) {
            REQUIRE((optimal_types & pointer.memoryTypeBits) == 0);
            printf("importedPointerMemoryTypes=0x%x\n", pointer.memoryTypeBits);
        }
        need.memoryTypeBits &= pointer.memoryTypeBits;
    }
    allocation.memoryTypeIndex = memory_type(&test->memory, need.memoryTypeBits, flags);
    REQUIRE(allocation.memoryTypeIndex != UINT32_MAX);
    VkDeviceMemory target_memory;
    CHECK(vkAllocateMemory(device, &allocation, NULL, &target_memory));
    CHECK(vkBindBufferMemory(device, target, target_memory, 0));
    if (!import_destination)
        CHECK(vkMapMemory(device, target_memory, 0, bytes, 0, &mapped));
    memset(mapped, 0xad, bytes);

    const VkCommandBufferAllocateInfo commands = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = test->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBuffer command;
    CHECK(vkAllocateCommandBuffers(device, &commands, &command));
    const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    CHECK(vkBeginCommandBuffer(command, &begin));
    const VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier transition = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image, .subresourceRange = all};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 0, NULL, 1, &transition);
    const VkClearColorValue color = {.float32 = {32.0f/255.0f, 64.0f/255.0f, 192.0f/255.0f, 1}};
    vkCmdClearColorImage(command, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &all);
    transition.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    transition.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    transition.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    transition.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 0, NULL, 1, &transition);
    const VkBufferImageCopy region = {
        .bufferRowLength = size.width, .bufferImageHeight = size.height,
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = size,
    };
    vkCmdCopyImageToBuffer(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target, 1, &region);
    const VkBufferMemoryBarrier to_host = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = target, .size = VK_WHOLE_SIZE};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 0, NULL, 1, &to_host, 0, NULL);
    CHECK(vkEndCommandBuffer(command));
    const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
                                 .pCommandBuffers = &command};
    CHECK(vkQueueSubmit(test->queue, 1, &submit, VK_NULL_HANDLE));
    CHECK(vkQueueWaitIdle(test->queue));

    unsigned count = 0;
    const uint32_t *words = mapped;
    for (unsigned pixel = 0; pixel < size.width * size.height; pixel++)
        count += words[pixel] == 0xff2040c0u;
    printf("imageWidth=%u imageHeight=%u importedDestination=%d matched=%u total=%u\n",
           size.width, size.height, import_destination, count, size.width * size.height);
    vkFreeCommandBuffers(device, test->pool, 1, &command);
    if (!import_destination)
        vkUnmapMemory(device, target_memory);
    vkDestroyBuffer(device, target, NULL);
    vkFreeMemory(device, target_memory, NULL);
    if (import_destination)
        free(mapped);
    vkDestroyImage(device, image, NULL);
    vkFreeMemory(device, image_memory, NULL);
#undef LOAD
    return count == size.width * size.height;
}

static void print_vulkan_capability(const char *name, uint32_t value) {
    printf("%s=%u\n", name, value);
}

int main(int argc, char **argv) {
    const int separate_image_memory = argc == 3 && strcmp(argv[2], "--venus-memory-types") == 0;
    const int window_sync = argc == 3 && strcmp(argv[2], "--window-sync") == 0;
    const int image_copy = argc == 3 && strcmp(argv[2], "--image-copy") == 0;
    const int translation_caps = argc == 3 && strcmp(argv[2], "--direct3d-translation-caps") == 0;
    REQUIRE((argc == 2 || separate_image_memory || window_sync || image_copy || translation_caps) && argv[1][0] == '/');
    void *loader = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!loader) { fprintf(stderr, "%s\n", dlerror()); return 2; }
    PFN_vkGetInstanceProcAddr resolve = (PFN_vkGetInstanceProcAddr)dlsym(loader, "vkGetInstanceProcAddr");
    REQUIRE(resolve);
#define GLOBAL(name) PFN_##name name = (PFN_##name)resolve(VK_NULL_HANDLE, #name); REQUIRE(name)
#define INSTANCE(name) PFN_##name name = (PFN_##name)resolve(instance, #name); REQUIRE(name)
#define DEVICE(name) PFN_##name name = (PFN_##name)vkGetDeviceProcAddr(device, #name); REQUIRE(name)
    GLOBAL(vkEnumerateInstanceExtensionProperties);
    GLOBAL(vkCreateInstance);
    VkExtensionProperties instance_extensions[128];
    uint32_t count = sizeof(instance_extensions) / sizeof(instance_extensions[0]);
    CHECK(vkEnumerateInstanceExtensionProperties(NULL, &count, instance_extensions));
    const char *portability = "VK_KHR_portability_enumeration";
    const uint32_t enumerate_portability = has_vulkan_extension(instance_extensions, count, portability);
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "macOpenVM offline Vulkan test",
        .apiVersion = translation_caps ? VK_API_VERSION_1_3 : VK_API_VERSION_1_1};
    const VkInstanceCreateInfo instance_info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app, .flags = enumerate_portability ? VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR : 0,
        .enabledExtensionCount = enumerate_portability, .ppEnabledExtensionNames = &portability};
    VkInstance instance;
    CHECK(vkCreateInstance(&instance_info, NULL, &instance));
    INSTANCE(vkDestroyInstance);
    INSTANCE(vkEnumeratePhysicalDevices);
    INSTANCE(vkEnumerateDeviceExtensionProperties);
    INSTANCE(vkGetPhysicalDeviceProperties);
    INSTANCE(vkGetPhysicalDeviceProperties2);
    INSTANCE(vkGetPhysicalDeviceExternalBufferProperties);
    INSTANCE(vkGetPhysicalDeviceQueueFamilyProperties);
    INSTANCE(vkGetPhysicalDeviceMemoryProperties);
    INSTANCE(vkCreateDevice);
    INSTANCE(vkGetDeviceProcAddr);
    VkPhysicalDevice physical_devices[8];
    count = sizeof(physical_devices) / sizeof(physical_devices[0]);
    CHECK(vkEnumeratePhysicalDevices(instance, &count, physical_devices));
    REQUIRE(count == 1);
    const VkPhysicalDevice physical = physical_devices[0];
    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(physical, &properties);
    printf("device=%s\nvulkan=%u.%u.%u\n", properties.deviceName, VK_API_VERSION_MAJOR(properties.apiVersion),
           VK_API_VERSION_MINOR(properties.apiVersion), VK_API_VERSION_PATCH(properties.apiVersion));
    REQUIRE(properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU);
    VkExtensionProperties device_extensions[384];
    count = sizeof(device_extensions) / sizeof(device_extensions[0]);
    CHECK(vkEnumerateDeviceExtensionProperties(physical, NULL, &count, device_extensions));
    if (translation_caps) {
        INSTANCE(vkGetPhysicalDeviceFeatures2);
        report_vulkan_translation_capabilities(physical, properties.apiVersion, vkGetPhysicalDeviceFeatures2,
                                               vkGetPhysicalDeviceProperties2, device_extensions, count,
                                               print_vulkan_capability);
        vkDestroyInstance(instance, NULL);
        dlclose(loader);
        return 0;
    }
    if (window_sync) {
        INSTANCE(vkGetPhysicalDeviceExternalSemaphoreProperties);
        const VkPhysicalDeviceExternalSemaphoreInfo semaphore = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,
            .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
        };
        VkExternalSemaphoreProperties sync = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
        vkGetPhysicalDeviceExternalSemaphoreProperties(physical, &semaphore, &sync);
        printf("externalSemaphoreFD=%d\nsyncFDImportable=%d\nsyncFDExportable=%d\n",
               has_vulkan_extension(device_extensions, count, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME),
               !!(sync.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT),
               !!(sync.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT));
        vkDestroyInstance(instance, NULL);
        dlclose(loader);
        return 0;
    }
    const uint32_t device_extension_count = count;
    const char *pointer_extension = "VK_EXT_external_memory_host";
    const int pointer_supported = has_vulkan_extension(device_extensions, count, pointer_extension);
    printf("externalMemoryHost=%d\nexternalMemoryFD=%d\nmetalObjects=%d\n", pointer_supported,
           has_vulkan_extension(device_extensions, count, "VK_KHR_external_memory_fd"),
           has_vulkan_extension(device_extensions, count, "VK_EXT_metal_objects"));
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT host_properties = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
    VkPhysicalDeviceProperties2 properties2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                               .pNext = &host_properties};
    const VkExternalMemoryHandleTypeFlagBits memory_handle = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    const VkPhysicalDeviceExternalBufferInfo external_info = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT, .handleType = memory_handle};
    VkExternalBufferProperties external = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
    if (pointer_supported) {
        vkGetPhysicalDeviceProperties2(physical, &properties2);
        vkGetPhysicalDeviceExternalBufferProperties(physical, &external_info, &external);
    }
    const int can_import = !!(external.externalMemoryProperties.externalMemoryFeatures &
                              VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT);
    printf("hostPointerImportable=%d\nhostPointerAlignment=%llu\n", can_import,
           (unsigned long long)host_properties.minImportedHostPointerAlignment);

    VkQueueFamilyProperties families[64];
    count = sizeof(families) / sizeof(families[0]);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families);
    uint32_t family = 0;
    while (family < count && (!(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT) || !families[family].queueCount))
        ++family;
    REQUIRE(family < count);
    const float priority = 1.0f;
    const VkDeviceQueueCreateInfo queue_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    const char *enabled[2];
    uint32_t enabled_count = 0;
    if (pointer_supported) enabled[enabled_count++] = pointer_extension;
    if (has_vulkan_extension(device_extensions, device_extension_count, "VK_KHR_portability_subset"))
        enabled[enabled_count++] = "VK_KHR_portability_subset";
    const VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info,
        .enabledExtensionCount = enabled_count, .ppEnabledExtensionNames = enabled};
    VkDevice device;
    CHECK(vkCreateDevice(physical, &device_info, NULL, &device));
    DEVICE(vkDestroyDevice);
    DEVICE(vkGetDeviceQueue);
    DEVICE(vkCreateBuffer);
    DEVICE(vkDestroyBuffer);
    DEVICE(vkGetBufferMemoryRequirements);
    DEVICE(vkAllocateMemory);
    DEVICE(vkFreeMemory);
    DEVICE(vkBindBufferMemory);
    DEVICE(vkMapMemory);
    DEVICE(vkUnmapMemory);
    DEVICE(vkCreateCommandPool);
    DEVICE(vkDestroyCommandPool);
    DEVICE(vkAllocateCommandBuffers);
    DEVICE(vkBeginCommandBuffer);
    DEVICE(vkCmdCopyBuffer);
    DEVICE(vkEndCommandBuffer);
    DEVICE(vkQueueSubmit);
    DEVICE(vkQueueWaitIdle);

    enum { size = 4096 };
    const VkExternalMemoryBufferCreateInfo external_buffer = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, .handleTypes = memory_handle};
    VkBufferCreateInfo buffer_info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .pNext = can_import ? &external_buffer : NULL};
    VkBuffer source, destination;
    CHECK(vkCreateBuffer(device, &buffer_info, NULL, &source));
    buffer_info.pNext = NULL;
    buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    CHECK(vkCreateBuffer(device, &buffer_info, NULL, &destination));

    VkPhysicalDeviceMemoryProperties memory_properties;
    vkGetPhysicalDeviceMemoryProperties(physical, &memory_properties);
    const VkMemoryPropertyFlags coherent = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VkDeviceMemory source_memory, destination_memory;
    VkMemoryRequirements need;
    vkGetBufferMemoryRequirements(device, source, &need);
    VkMemoryAllocateInfo allocation = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    unsigned char *input, *output;
    if (can_import) {
        DEVICE(vkGetMemoryHostPointerPropertiesEXT);
        const VkDeviceSize alignment = host_properties.minImportedHostPointerAlignment;
        REQUIRE(alignment >= sizeof(void *) && alignment < UINT32_MAX && alignment <= (16u << 20));
        allocation.allocationSize = (need.size + alignment - 1) / alignment * alignment;
        void *pointer;
        REQUIRE(posix_memalign(&pointer, alignment, allocation.allocationSize) == 0);
        input = pointer;
        const VkImportMemoryHostPointerInfoEXT import = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
            .handleType = memory_handle, .pHostPointer = pointer};
        VkMemoryHostPointerPropertiesEXT pointer_properties = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
        CHECK(vkGetMemoryHostPointerPropertiesEXT(device, memory_handle, pointer, &pointer_properties));
        allocation.pNext = &import;
        allocation.memoryTypeIndex = memory_type(&memory_properties,
            need.memoryTypeBits & pointer_properties.memoryTypeBits, coherent);
        REQUIRE(allocation.memoryTypeIndex != UINT32_MAX);
        CHECK(vkAllocateMemory(device, &allocation, NULL, &source_memory));
    } else {
        allocation.allocationSize = need.size;
        allocation.memoryTypeIndex = memory_type(&memory_properties, need.memoryTypeBits, coherent);
        REQUIRE(allocation.memoryTypeIndex != UINT32_MAX);
        CHECK(vkAllocateMemory(device, &allocation, NULL, &source_memory));
        void *mapped;
        CHECK(vkMapMemory(device, source_memory, 0, size, 0, &mapped));
        input = mapped;
    }
    CHECK(vkBindBufferMemory(device, source, source_memory, 0));
    vkGetBufferMemoryRequirements(device, destination, &need);
    allocation.pNext = NULL;
    allocation.allocationSize = need.size;
    allocation.memoryTypeIndex = memory_type(&memory_properties, need.memoryTypeBits, coherent);
    REQUIRE(allocation.memoryTypeIndex != UINT32_MAX);
    CHECK(vkAllocateMemory(device, &allocation, NULL, &destination_memory));
    CHECK(vkBindBufferMemory(device, destination, destination_memory, 0));
    void *mapped;
    CHECK(vkMapMemory(device, destination_memory, 0, size, 0, &mapped));
    output = mapped;
    for (size_t i = 0; i < size; ++i) input[i] = (unsigned char)(i * 47u + 191u);
    memset(output, 0, size);

    VkQueue queue;
    vkGetDeviceQueue(device, family, 0, &queue);
    const VkCommandPoolCreateInfo pool_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                               .queueFamilyIndex = family};
    VkCommandPool pool;
    CHECK(vkCreateCommandPool(device, &pool_info, NULL, &pool));
    const VkCommandBufferAllocateInfo commands = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBuffer command;
    CHECK(vkAllocateCommandBuffers(device, &commands, &command));
    const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    CHECK(vkBeginCommandBuffer(command, &begin));
    const VkBufferCopy copy = {.size = size};
    vkCmdCopyBuffer(command, source, destination, 1, &copy);
    CHECK(vkEndCommandBuffer(command));
    const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
                                 .pCommandBuffers = &command};
    CHECK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
    CHECK(vkQueueWaitIdle(queue));
    int passed = memcmp(input, output, size) == 0;
    printf("copyBytes=%d\nhostPointerUsed=%d\ncopyMatched=%d\n", size, can_import, passed);

    if (image_copy || separate_image_memory) {
        const VkPhysicalDeviceExternalBufferInfo destination_info = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO,
            .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .handleType = memory_handle,
        };
        VkExternalBufferProperties properties = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
        if (pointer_supported)
            vkGetPhysicalDeviceExternalBufferProperties(physical, &destination_info, &properties);
        const int imported_destination = !!(properties.externalMemoryProperties.externalMemoryFeatures &
                                            VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT);
        REQUIRE(!separate_image_memory || imported_destination);
        const struct ImageCopy test = {
            .device = device, .resolve = vkGetDeviceProcAddr, .queue = queue, .pool = pool,
            .memory = memory_properties, .pointer_alignment = host_properties.minImportedHostPointerAlignment,
            .separate_image_memory = separate_image_memory,
        };
        const VkExtent3D surfaces[] = {{64,16,1}, {1024,768,1}, {3456,2234,1}};
        for (unsigned i = 0; i < sizeof(surfaces) / sizeof(surfaces[0]); i++) {
            passed &= verify_image_copy(&test, surfaces[i], 0);
            if (imported_destination)
                passed &= verify_image_copy(&test, surfaces[i], 1);
        }
    }

    vkDestroyCommandPool(device, pool, NULL);
    vkUnmapMemory(device, destination_memory);
    if (!can_import) vkUnmapMemory(device, source_memory);
    vkDestroyBuffer(device, source, NULL);
    vkDestroyBuffer(device, destination, NULL);
    vkFreeMemory(device, source_memory, NULL);
    vkFreeMemory(device, destination_memory, NULL);
    if (can_import) free(input);
    vkDestroyDevice(device, NULL);
    vkDestroyInstance(instance, NULL);
    dlclose(loader);
    return passed ? 0 : 3;
}
