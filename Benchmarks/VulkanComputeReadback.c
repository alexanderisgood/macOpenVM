// SPDX-License-Identifier: Apache-2.0
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#endif
#include <stdarg.h>
#include <string.h>
#include "vulkan_core.h"
#include "vulkan-compute-shader.h"

enum { group_size = 64, group_count = 4096, word_count = group_size * group_count, guard_words = 4 };

#ifdef _WIN32
void *memset(void *destination, int value, size_t size) {
    unsigned char *bytes = destination;
    while (size--) *bytes++ = (unsigned char)value;
    return destination;
}
#define finish ExitProcess
#define extension_compare lstrcmpA
#else
#define finish exit
#define extension_compare strcmp
#endif

static void report(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
#ifdef _WIN32
    char message[512];
    int length = wvsprintfA(message, format, arguments);
    DWORD written;
    if (length > 0)
        WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), message, (DWORD)length, &written, NULL);
#else
    vprintf(format, arguments);
#endif
    va_end(arguments);
}

static void require(int condition, const char *name) {
    if (!condition) {
        report("failedCheck=%s\n", name);
        finish(2);
    }
}

static void check(VkResult result, const char *operation) {
    if (result != VK_SUCCESS) {
        report("failedOperation=%s\nvulkanError=%d\n", operation, (int)result);
        finish(3);
    }
}

#define CHECK(call) check((call), #call)
#define GLOBAL(name) PFN_##name name = (PFN_##name)resolve(VK_NULL_HANDLE, #name); require(!!name, #name)
#define INSTANCE(name) PFN_##name name = (PFN_##name)resolve(instance, #name); require(!!name, #name)
#define DEVICE(name) PFN_##name name = (PFN_##name)vkGetDeviceProcAddr(device, #name); require(!!name, #name)

static int has_extension(const VkExtensionProperties *extensions, uint32_t count, const char *name) {
    for (uint32_t i = 0; i < count; ++i)
        if (extension_compare(extensions[i].extensionName, name) == 0) return 1;
    return 0;
}

static uint32_t input_word(uint32_t index) {
    return (index * 2654435761u) ^ (index >> 11) ^ 0xbad1055u;
}

static uint32_t computed_word(uint32_t input, uint32_t index) {
    return ((input ^ index) * 1664525u) + 1013904223u;
}

static unsigned run_dispatches(VkDevice device, uint32_t family, const VkPhysicalDeviceMemoryProperties *memory,
                               PFN_vkGetDeviceProcAddr vkGetDeviceProcAddr) {
    DEVICE(vkGetDeviceQueue);
    DEVICE(vkCreateBuffer);
    DEVICE(vkDestroyBuffer);
    DEVICE(vkGetBufferMemoryRequirements);
    DEVICE(vkAllocateMemory);
    DEVICE(vkFreeMemory);
    DEVICE(vkBindBufferMemory);
    DEVICE(vkMapMemory);
    DEVICE(vkUnmapMemory);
    DEVICE(vkCreateDescriptorSetLayout);
    DEVICE(vkDestroyDescriptorSetLayout);
    DEVICE(vkCreateDescriptorPool);
    DEVICE(vkDestroyDescriptorPool);
    DEVICE(vkAllocateDescriptorSets);
    DEVICE(vkUpdateDescriptorSets);
    DEVICE(vkCreateShaderModule);
    DEVICE(vkDestroyShaderModule);
    DEVICE(vkCreatePipelineLayout);
    DEVICE(vkDestroyPipelineLayout);
    DEVICE(vkCreateComputePipelines);
    DEVICE(vkDestroyPipeline);
    DEVICE(vkCreateCommandPool);
    DEVICE(vkDestroyCommandPool);
    DEVICE(vkAllocateCommandBuffers);
    DEVICE(vkBeginCommandBuffer);
    DEVICE(vkEndCommandBuffer);
    DEVICE(vkCmdBindPipeline);
    DEVICE(vkCmdBindDescriptorSets);
    DEVICE(vkCmdDispatch);
    DEVICE(vkCmdPipelineBarrier);
    DEVICE(vkCreateFence);
    DEVICE(vkDestroyFence);
    DEVICE(vkQueueSubmit);
    DEVICE(vkWaitForFences);

    const VkDeviceSize payload_bytes = word_count * sizeof(uint32_t);
    const VkDeviceSize buffer_bytes = (word_count + guard_words) * sizeof(uint32_t);
    const VkMemoryPropertyFlags coherent = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                          VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VkBuffer buffers[3];
    VkDeviceMemory allocations[3];
    uint32_t *mapped[3];
    const uint32_t guard = 0xdecafbad;
    for (unsigned i = 0; i < 3; ++i) {
        const VkBufferCreateInfo buffer = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = buffer_bytes, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
        CHECK(vkCreateBuffer(device, &buffer, NULL, &buffers[i]));
        VkMemoryRequirements requirements;
        vkGetBufferMemoryRequirements(device, buffers[i], &requirements);
        uint32_t type = 0;
        while (type < memory->memoryTypeCount &&
               (!(requirements.memoryTypeBits & (1u << type)) ||
                (memory->memoryTypes[type].propertyFlags & coherent) != coherent))
            ++type;
        require(type < memory->memoryTypeCount, "coherent storage buffer");
        const VkMemoryAllocateInfo allocation = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = requirements.size, .memoryTypeIndex = type};
        CHECK(vkAllocateMemory(device, &allocation, NULL, &allocations[i]));
        CHECK(vkBindBufferMemory(device, buffers[i], allocations[i], 0));
        void *address;
        CHECK(vkMapMemory(device, allocations[i], 0, buffer_bytes, 0, &address));
        mapped[i] = address;
        for (uint32_t word = 0; word < word_count + guard_words; ++word)
            mapped[i][word] = i == 0 && word < word_count ? input_word(word) : guard;
    }

    const VkDescriptorSetLayoutBinding bindings[] = {
        {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
         .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
        {.binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
         .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
    };
    const VkDescriptorSetLayoutCreateInfo descriptor_layout = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = bindings};
    VkDescriptorSetLayout layout;
    CHECK(vkCreateDescriptorSetLayout(device, &descriptor_layout, NULL, &layout));
    const VkDescriptorPoolSize pool_size = {.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 4};
    const VkDescriptorPoolCreateInfo pool_info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 2, .poolSizeCount = 1, .pPoolSizes = &pool_size};
    VkDescriptorPool descriptors;
    CHECK(vkCreateDescriptorPool(device, &pool_info, NULL, &descriptors));
    const VkDescriptorSetLayout layouts[] = {layout, layout};
    const VkDescriptorSetAllocateInfo set_info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = descriptors, .descriptorSetCount = 2, .pSetLayouts = layouts};
    VkDescriptorSet sets[2];
    CHECK(vkAllocateDescriptorSets(device, &set_info, sets));
    for (unsigned i = 0; i < 2; ++i) {
        const VkDescriptorBufferInfo read_buffer = {.buffer = buffers[i], .range = payload_bytes};
        const VkDescriptorBufferInfo write_buffer = {.buffer = buffers[i + 1], .range = payload_bytes};
        const VkWriteDescriptorSet writes[] = {
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sets[i], .dstBinding = 0,
             .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &read_buffer},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sets[i], .dstBinding = 1,
             .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &write_buffer},
        };
        vkUpdateDescriptorSets(device, 2, writes, 0, NULL);
    }

    const VkShaderModuleCreateInfo shader_info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(vulkan_compute_shader), .pCode = vulkan_compute_shader};
    VkShaderModule shader;
    CHECK(vkCreateShaderModule(device, &shader_info, NULL, &shader));
    const VkPipelineLayoutCreateInfo pipeline_layout_info = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &layout};
    VkPipelineLayout pipeline_layout;
    CHECK(vkCreatePipelineLayout(device, &pipeline_layout_info, NULL, &pipeline_layout));
    const VkComputePipelineCreateInfo pipeline_info = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                  .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = shader, .pName = "main"},
        .layout = pipeline_layout, .basePipelineIndex = -1};
    VkPipeline pipeline;
    CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &pipeline));

    VkQueue queue;
    vkGetDeviceQueue(device, family, 0, &queue);
    const VkCommandPoolCreateInfo commands_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = family};
    VkCommandPool commands;
    CHECK(vkCreateCommandPool(device, &commands_info, NULL, &commands));
    const VkCommandBufferAllocateInfo command_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = commands, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBuffer command;
    CHECK(vkAllocateCommandBuffers(device, &command_info, &command));
    const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    CHECK(vkBeginCommandBuffer(command, &begin));
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_layout, 0, 1, &sets[0], 0, NULL);
    vkCmdDispatch(command, group_count, 1, 1);
    VkMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_READ_BIT};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                         1, &barrier, 0, NULL, 0, NULL);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_layout, 0, 1, &sets[1], 0, NULL);
    vkCmdDispatch(command, group_count, 1, 1);
    barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                         1, &barrier, 0, NULL, 0, NULL);
    CHECK(vkEndCommandBuffer(command));
    const VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    CHECK(vkCreateFence(device, &fence_info, NULL, &fence));
    const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
        .pCommandBuffers = &command};
    CHECK(vkQueueSubmit(queue, 1, &submit, fence));
    CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, 10000000000ull));

    unsigned mismatches = 0;
    for (uint32_t word = 0; word < word_count; ++word) {
        const uint32_t input = input_word(word);
        const uint32_t intermediate = computed_word(input, word);
        const uint32_t final = computed_word(intermediate, word);
        mismatches += (mapped[0][word] != input) + (mapped[1][word] != intermediate) + (mapped[2][word] != final);
    }
    for (unsigned i = 0; i < 3; ++i)
        for (unsigned word = word_count; word < word_count + guard_words; ++word)
            mismatches += mapped[i][word] != guard;
    report("shaderDispatches=2\nverifiedPayloadWords=%u\nverifiedGuardWords=%u\nmismatchedWords=%u\n",
           3u * word_count, 3u * guard_words, mismatches);

    vkDestroyFence(device, fence, NULL);
    vkDestroyCommandPool(device, commands, NULL);
    vkDestroyPipeline(device, pipeline, NULL);
    vkDestroyPipelineLayout(device, pipeline_layout, NULL);
    vkDestroyShaderModule(device, shader, NULL);
    vkDestroyDescriptorPool(device, descriptors, NULL);
    vkDestroyDescriptorSetLayout(device, layout, NULL);
    for (unsigned i = 0; i < 3; ++i) {
        vkUnmapMemory(device, allocations[i]);
        vkDestroyBuffer(device, buffers[i], NULL);
        vkFreeMemory(device, allocations[i], NULL);
    }
    return mismatches;
}

static int verify_compute(PFN_vkGetInstanceProcAddr resolve) {
    require(!!resolve, "vkGetInstanceProcAddr");
    GLOBAL(vkEnumerateInstanceExtensionProperties);
    GLOBAL(vkCreateInstance);
    static VkExtensionProperties extensions[512];
    uint32_t count = sizeof(extensions) / sizeof(extensions[0]);
    CHECK(vkEnumerateInstanceExtensionProperties(NULL, &count, extensions));
    const char *portability = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME;
    const int enumerate_portability = has_extension(extensions, count, portability);
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "macOpenVM Vulkan compute readback", .apiVersion = VK_API_VERSION_1_1};
    const VkInstanceCreateInfo instance_info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app, .flags = enumerate_portability ? VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR : 0,
        .enabledExtensionCount = (uint32_t)enumerate_portability,
        .ppEnabledExtensionNames = enumerate_portability ? &portability : NULL};
    VkInstance instance;
    CHECK(vkCreateInstance(&instance_info, NULL, &instance));
    INSTANCE(vkDestroyInstance);
    INSTANCE(vkEnumeratePhysicalDevices);
    INSTANCE(vkGetPhysicalDeviceProperties);
    INSTANCE(vkGetPhysicalDeviceQueueFamilyProperties);
    INSTANCE(vkGetPhysicalDeviceMemoryProperties);
    INSTANCE(vkEnumerateDeviceExtensionProperties);
    INSTANCE(vkCreateDevice);
    INSTANCE(vkGetDeviceProcAddr);
    VkPhysicalDevice devices[8];
    count = sizeof(devices) / sizeof(devices[0]);
    CHECK(vkEnumeratePhysicalDevices(instance, &count, devices));
    require(count == 1, "one Vulkan fixture device");
    const VkPhysicalDevice physical = devices[0];
    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(physical, &properties);
    require(properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ||
            properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ||
            properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU, "hardware Vulkan device");
    require(properties.apiVersion >= VK_API_VERSION_1_1, "Vulkan 1.1 device");
    report("device=%s\napiVersion=%u.%u.%u\n", properties.deviceName, VK_API_VERSION_MAJOR(properties.apiVersion),
           VK_API_VERSION_MINOR(properties.apiVersion), VK_API_VERSION_PATCH(properties.apiVersion));
    static VkQueueFamilyProperties families[64];
    count = sizeof(families) / sizeof(families[0]);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families);
    uint32_t family = 0;
    while (family < count && (!families[family].queueCount || !(families[family].queueFlags & VK_QUEUE_COMPUTE_BIT)))
        ++family;
    require(family < count, "compute queue");
    const float priority = 1;
    const VkDeviceQueueCreateInfo queue = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    count = sizeof(extensions) / sizeof(extensions[0]);
    CHECK(vkEnumerateDeviceExtensionProperties(physical, NULL, &count, extensions));
    const char *subset = "VK_KHR_portability_subset";
    const int enable_subset = has_extension(extensions, count, subset);
    const VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue, .enabledExtensionCount = (uint32_t)enable_subset,
        .ppEnabledExtensionNames = enable_subset ? &subset : NULL};
    VkDevice device;
    CHECK(vkCreateDevice(physical, &device_info, NULL, &device));
    DEVICE(vkDestroyDevice);
    VkPhysicalDeviceMemoryProperties memory;
    vkGetPhysicalDeviceMemoryProperties(physical, &memory);
    const unsigned mismatches = run_dispatches(device, family, &memory, vkGetDeviceProcAddr);
    vkDestroyDevice(device, NULL);
    vkDestroyInstance(instance, NULL);
    report("fixturePassed=%u\n", (unsigned)(mismatches == 0));
    return mismatches ? 1 : 0;
}

#ifdef _WIN32
void mvo_vulkan_compute_start(void) {
    HMODULE loader = LoadLibraryExW(L"vulkan-1.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (loader) {
        report("loader=system32\n");
    } else {
        loader = LoadLibraryExW(L"vulkan-1.dll", NULL,
            LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        require(!!loader, "Windows Vulkan loader");
        report("loader=application-directory\n");
    }
    const int result = verify_compute((PFN_vkGetInstanceProcAddr)GetProcAddress(loader, "vkGetInstanceProcAddr"));
    FreeLibrary(loader);
    finish((unsigned)result);
}
#else
int main(int argc, char **argv) {
    require(argc == 2 && argv[1][0] == '/', "absolute Vulkan loader path argument");
    void *loader = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!loader) {
        fprintf(stderr, "%s\n", dlerror());
        return 2;
    }
    const int result = verify_compute((PFN_vkGetInstanceProcAddr)dlsym(loader, "vkGetInstanceProcAddr"));
    dlclose(loader);
    return result;
}
#endif
