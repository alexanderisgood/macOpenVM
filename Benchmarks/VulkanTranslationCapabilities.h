// SPDX-License-Identifier: Apache-2.0
#ifndef MACOPENVM_VULKAN_TRANSLATION_CAPABILITIES_H
#define MACOPENVM_VULKAN_TRANSLATION_CAPABILITIES_H

#include "vulkan_core.h"

typedef void (*VulkanCapabilityReporter)(const char *name, uint32_t value);

static int has_vulkan_extension(const VkExtensionProperties *extensions, uint32_t count, const char *name) {
    for (uint32_t i = 0; i < count; ++i) {
        const char *actual = extensions[i].extensionName, *wanted = name;
        while (*actual && *actual == *wanted) {
            ++actual;
            ++wanted;
        }
        if (*actual == *wanted) return 1;
    }
    return 0;
}

static void report_vulkan_translation_capabilities(VkPhysicalDevice physical, uint32_t api,
        PFN_vkGetPhysicalDeviceFeatures2 get_features, PFN_vkGetPhysicalDeviceProperties2 get_properties,
        const VkExtensionProperties *extensions, uint32_t count, VulkanCapabilityReporter report) {
    const char *names[] = {
        "VK_EXT_depth_clip_enable", "VK_KHR_maintenance5", "VK_KHR_maintenance6",
        "VK_KHR_load_store_op_none", "VK_EXT_robustness2", "VK_KHR_robustness2", "VK_EXT_transform_feedback",
        "VK_KHR_push_descriptor", "VK_EXT_image_view_min_lod", "VK_EXT_mutable_descriptor_type", "VK_EXT_descriptor_buffer",
    };
    for (uint32_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i)
        report(names[i], (uint32_t)has_vulkan_extension(extensions, count, names[i]));

    const int has_core12 = api >= VK_API_VERSION_1_2;
    const int has_robustness = has_vulkan_extension(extensions, count, "VK_EXT_robustness2") ||
                               has_vulkan_extension(extensions, count, "VK_KHR_robustness2");
    VkPhysicalDeviceRobustness2FeaturesEXT robustness = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT};
    VkPhysicalDeviceVulkan12Features features12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = has_robustness ? &robustness : NULL,
    };
    VkPhysicalDeviceVulkan11Features features11 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &features12,
    };
    VkPhysicalDeviceFeatures2 features = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    if (has_core12)
        features.pNext = &features11;
    else if (has_robustness)
        features.pNext = &robustness;
    get_features(physical, &features);

    VkPhysicalDeviceVulkan12Properties limits12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
    VkPhysicalDeviceProperties2 properties = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = has_core12 ? &limits12 : NULL,
    };
    get_properties(physical, &properties);
    report("coreVulkan12Queried", (uint32_t)has_core12);
#define REPORT(object, field) report(#field, (object).field)
    REPORT(features.features, shaderInt16);
    REPORT(features.features, shaderInt64);
    REPORT(properties.properties.limits, maxPushConstantsSize);
    REPORT(properties.properties.limits, maxBoundDescriptorSets);
    if (has_core12) {
        REPORT(features11, shaderDrawParameters);
        REPORT(features12, shaderInt8);
        REPORT(features12, samplerMirrorClampToEdge);
        REPORT(features12, scalarBlockLayout);
        REPORT(features12, bufferDeviceAddress);
        REPORT(features12, timelineSemaphore);
        REPORT(features12, descriptorIndexing);
        REPORT(features12, runtimeDescriptorArray);
        REPORT(features12, descriptorBindingPartiallyBound);
        REPORT(features12, descriptorBindingVariableDescriptorCount);
        REPORT(features12, descriptorBindingUpdateUnusedWhilePending);
        REPORT(features12, descriptorBindingSampledImageUpdateAfterBind);
        REPORT(features12, descriptorBindingStorageImageUpdateAfterBind);
        REPORT(features12, descriptorBindingStorageBufferUpdateAfterBind);
        REPORT(features12, descriptorBindingUniformTexelBufferUpdateAfterBind);
        REPORT(features12, descriptorBindingStorageTexelBufferUpdateAfterBind);
        REPORT(limits12, maxUpdateAfterBindDescriptorsInAllPools);
        REPORT(limits12, maxDescriptorSetUpdateAfterBindSamplers);
        REPORT(limits12, maxDescriptorSetUpdateAfterBindStorageBuffers);
        REPORT(limits12, maxDescriptorSetUpdateAfterBindSampledImages);
        REPORT(limits12, maxDescriptorSetUpdateAfterBindStorageImages);
    }
    REPORT(robustness, robustBufferAccess2);
    REPORT(robustness, robustImageAccess2);
    REPORT(robustness, nullDescriptor);
#undef REPORT
}

#endif
