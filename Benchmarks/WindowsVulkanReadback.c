// SPDX-License-Identifier: Apache-2.0
/* Offline Windows guest probe. Build for ARM64 or x64 with the Windows and
 * Vulkan headers. A test loader can sit beside the executable. Vulkan still
 * discovers the ICD through Windows using the installed display driver.
 * Use entry mvo_vulkan_start for readback or mvo_vulkan_capabilities_start
 * for the guest's Direct3D translation capability report.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "VulkanTranslationCapabilities.h"

void *memset(void *destination, int value, size_t size) {
    unsigned char *bytes = destination;
    while (size--)
        *bytes++ = (unsigned char)value;
    return destination;
}

static void output(const char *message) {
    DWORD length = 0;
    while (message[length]) ++length;
    DWORD written;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), message, length, &written, NULL);
}

static void print_vulkan_capability(const char *name, uint32_t value) {
    char line[128];
    wsprintfA(line, "%s=%u\r\n", name, value);
    output(line);
}

static void require(int condition, const char *name) {
    if (condition) return;
    output("missing=");
    output(name);
    output("\r\n");
    ExitProcess(2);
}

static void check(VkResult status, const char *operation) {
    if (status == VK_SUCCESS) return;
    char message[160];
    wsprintfA(message, "failedOperation=%s\r\nvulkanError=%d\r\n", operation, (int)status);
    output(message);
    ExitProcess(3);
}

static uint32_t coherent_memory_type(const VkPhysicalDeviceMemoryProperties *memory,
                                     uint32_t allowed_types) {
    const VkMemoryPropertyFlags required = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < memory->memoryTypeCount; ++i) {
        if ((allowed_types & (1u << i)) && (memory->memoryTypes[i].propertyFlags & required) == required) {
            return i;
        }
    }
    return UINT32_MAX;
}

#define CHECK(call) check((call), #call)
#define GLOBAL(name) PFN_##name name = (PFN_##name)resolve(VK_NULL_HANDLE, #name); require(!!name, #name)
#define INSTANCE(name) PFN_##name name = (PFN_##name)resolve(instance, #name); require(!!name, #name)
#define DEVICE(name) PFN_##name name = (PFN_##name)vkGetDeviceProcAddr(device, #name); require(!!name, #name)

static void run_vulkan_probe(int capabilities) {
    HMODULE loader = LoadLibraryExW(L"vulkan-1.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (loader) {
        output("loader=system32\r\n");
    } else {
        loader = LoadLibraryExW(L"vulkan-1.dll", NULL,
                               LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        require(!!loader, "Windows Vulkan loader");
        output("loader=application-directory\r\n");
    }

    PFN_vkGetInstanceProcAddr resolve = (PFN_vkGetInstanceProcAddr)GetProcAddress(loader, "vkGetInstanceProcAddr");
    require(!!resolve, "vkGetInstanceProcAddr");
    GLOBAL(vkCreateInstance);
    uint32_t instance_api = VK_API_VERSION_1_1;
    if (capabilities) {
        PFN_vkEnumerateInstanceVersion version = (PFN_vkEnumerateInstanceVersion)resolve(VK_NULL_HANDLE, "vkEnumerateInstanceVersion");
        require(!!version, "Vulkan 1.1 instance version query");
        uint32_t maximum_api = VK_API_VERSION_1_0;
        CHECK(version(&maximum_api));
        require(maximum_api >= VK_API_VERSION_1_1, "Vulkan 1.1 loader");
        instance_api = maximum_api < VK_API_VERSION_1_3 ? maximum_api : VK_API_VERSION_1_3;
    }
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = capabilities ? "macOpenVM Windows Vulkan capability report" : "macOpenVM Windows Vulkan readback",
        .apiVersion = instance_api};
    const VkInstanceCreateInfo instance_info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app};
    VkInstance instance;
    CHECK(vkCreateInstance(&instance_info, NULL, &instance));

    INSTANCE(vkDestroyInstance);
    INSTANCE(vkEnumeratePhysicalDevices);
    INSTANCE(vkGetPhysicalDeviceProperties);
    INSTANCE(vkGetPhysicalDeviceMemoryProperties);
    INSTANCE(vkGetPhysicalDeviceQueueFamilyProperties);
    INSTANCE(vkCreateDevice);
    INSTANCE(vkGetDeviceProcAddr);
    VkPhysicalDevice devices[8];
    uint32_t count = sizeof(devices) / sizeof(devices[0]);
    CHECK(vkEnumeratePhysicalDevices(instance, &count, devices));
    require(count == 1, "one fixture Vulkan device");
    const VkPhysicalDevice physical = devices[0];
    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(physical, &properties);
    char message[384];
    wsprintfA(message, "device=%s\r\nvendor=0x%04x\r\ndeviceID=0x%04x\r\ndeviceType=%u\r\napiVersion=%u.%u.%u\r\n",
        properties.deviceName, properties.vendorID, properties.deviceID, (unsigned)properties.deviceType,
        VK_API_VERSION_MAJOR(properties.apiVersion), VK_API_VERSION_MINOR(properties.apiVersion),
        VK_API_VERSION_PATCH(properties.apiVersion));
    output(message);
    require(properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ||
            properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ||
            properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU, "non-CPU Vulkan device");

    if (capabilities) {
        require(properties.apiVersion >= VK_API_VERSION_1_1, "Vulkan 1.1 physical device");
        INSTANCE(vkEnumerateDeviceExtensionProperties);
        INSTANCE(vkGetPhysicalDeviceFeatures2);
        INSTANCE(vkGetPhysicalDeviceProperties2);
        static VkExtensionProperties extensions[512];
        count = 0;
        CHECK(vkEnumerateDeviceExtensionProperties(physical, NULL, &count, NULL));
        require(count <= ARRAYSIZE(extensions), "device extension count");
        CHECK(vkEnumerateDeviceExtensionProperties(physical, NULL, &count, extensions));
        const uint32_t api = properties.apiVersion < instance_api ? properties.apiVersion : instance_api;
        report_vulkan_translation_capabilities(physical, api, vkGetPhysicalDeviceFeatures2, vkGetPhysicalDeviceProperties2,
                                               extensions, count, print_vulkan_capability);
        vkDestroyInstance(instance, NULL);
        FreeLibrary(loader);
        output("fixturePassed=1\r\n");
        ExitProcess(0);
    }

    VkQueueFamilyProperties families[32];
    count = sizeof(families) / sizeof(families[0]);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families);
    uint32_t family = 0;
    while (family < count && (!families[family].queueCount || !(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT))) {
        ++family;
    }
    require(family < count, "graphics queue");
    const float priority = 1.0f;
    const VkDeviceQueueCreateInfo queue_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    const VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info};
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
    DEVICE(vkCmdPipelineBarrier);
    DEVICE(vkEndCommandBuffer);
    DEVICE(vkQueueSubmit);
    DEVICE(vkQueueWaitIdle);

    enum { byte_count = 4096, source = 0, destination = 1 };
    VkPhysicalDeviceMemoryProperties memory;
    vkGetPhysicalDeviceMemoryProperties(physical, &memory);
    VkBuffer buffers[2];
    VkDeviceMemory allocations[2];
    unsigned char *mapped[2];
    for (unsigned i = 0; i < 2; ++i) {
        const VkBufferCreateInfo buffer = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = byte_count,
            .usage = i == source ? VK_BUFFER_USAGE_TRANSFER_SRC_BIT : VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
        CHECK(vkCreateBuffer(device, &buffer, NULL, &buffers[i]));
        VkMemoryRequirements requirements;
        vkGetBufferMemoryRequirements(device, buffers[i], &requirements);
        const uint32_t type = coherent_memory_type(&memory, requirements.memoryTypeBits);
        require(type != UINT32_MAX, "host-visible coherent memory");
        const VkMemoryAllocateInfo allocation = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = requirements.size, .memoryTypeIndex = type};
        CHECK(vkAllocateMemory(device, &allocation, NULL, &allocations[i]));
        CHECK(vkBindBufferMemory(device, buffers[i], allocations[i], 0));
        void *pointer;
        CHECK(vkMapMemory(device, allocations[i], 0, byte_count, 0, &pointer));
        mapped[i] = pointer;
    }
    for (size_t i = 0; i < byte_count; ++i) {
        mapped[source][i] = (unsigned char)(i * 47u + i / 251u);
        mapped[destination][i] = 0;
    }

    VkQueue queue;
    vkGetDeviceQueue(device, family, 0, &queue);
    const VkCommandPoolCreateInfo pool_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = family};
    VkCommandPool pool;
    CHECK(vkCreateCommandPool(device, &pool_info, NULL, &pool));
    const VkCommandBufferAllocateInfo command_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBuffer command;
    CHECK(vkAllocateCommandBuffers(device, &command_info, &command));
    const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    CHECK(vkBeginCommandBuffer(command, &begin));
    const VkBufferCopy region = {.size = byte_count};
    vkCmdCopyBuffer(command, buffers[source], buffers[destination], 1, &region);
    const VkMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                         1, &barrier, 0, NULL, 0, NULL);
    CHECK(vkEndCommandBuffer(command));
    const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1, .pCommandBuffers = &command};
    CHECK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
    CHECK(vkQueueWaitIdle(queue));
    for (size_t i = 0; i < byte_count; ++i) {
        require(mapped[destination][i] == (unsigned char)(i * 47u + i / 251u), "Vulkan copy matches source");
    }
    wsprintfA(message, "readbackBytes=%u\r\n", (unsigned)byte_count);
    output(message);

    vkDestroyCommandPool(device, pool, NULL);
    for (unsigned i = 0; i < 2; ++i) {
        vkUnmapMemory(device, allocations[i]);
        vkDestroyBuffer(device, buffers[i], NULL);
        vkFreeMemory(device, allocations[i], NULL);
    }
    vkDestroyDevice(device, NULL);
    vkDestroyInstance(instance, NULL);
    FreeLibrary(loader);
    output("fixturePassed=1\r\n");
    ExitProcess(0);
}

void mvo_vulkan_start(void) {
    run_vulkan_probe(0);
}

void mvo_vulkan_capabilities_start(void) {
    run_vulkan_probe(1);
}
