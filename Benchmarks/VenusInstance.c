// SPDX-License-Identifier: Apache-2.0
/*
 * Exercise one instance and device enumeration through the Venus render process.
 * Build with clang -std=c11 -D_DARWIN_C_SOURCE and the reviewed virglrenderer
 * source, generated virgl-version.h, and pinned Vulkan headers include paths.
 * Pass the absolute path to the Venus-enabled libvirglrenderer. The renderer
 * process and Vulkan ICD must be selected in the probe's environment.
 * --memory-types also queries the selected device's heap and type flags.
 */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "virglrenderer.h"
#include "venus_hw.h"
#include "vulkan_core.h"

#define REQUIRE(condition) do { \
    if (!(condition)) { fprintf(stderr, "Venus check failed: %s\n", #condition); return 1; } \
} while (0)

enum VenusCommand {
    create_instance = 0, destroy_instance = 1, enumerate_physical_devices = 2,
    get_memory_properties = 8,
    set_reply_stream = 178, generate_reply = 1
};

struct CommandStream {
    uint32_t words[128];
    int count;
};

static void word(struct CommandStream *stream, uint32_t value) {
    stream->words[stream->count++] = value;
}

static void double_word(struct CommandStream *stream, uint64_t value) {
    word(stream, (uint32_t)value);
    word(stream, (uint32_t)(value >> 32));
}

static void context_fence(void *cookie, uint32_t context, uint32_t ring, uint64_t fence) {
    (void)cookie;
    (void)context;
    (void)ring;
    (void)fence;
}

int main(int argc, char **argv) {
    const int query_memory = argc == 3 && strcmp(argv[2], "--memory-types") == 0;
    REQUIRE((argc == 2 || query_memory) && argv[1][0] == '/');
    void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!library) { fprintf(stderr, "%s\n", dlerror()); return 2; }
#define LOAD(symbol) typedef __typeof__(&symbol) symbol##_proc; symbol##_proc symbol = (symbol##_proc)dlsym(library, #symbol); REQUIRE(symbol)
    LOAD(virgl_renderer_init);
    LOAD(virgl_renderer_cleanup);
    LOAD(virgl_renderer_get_cap_set);
    LOAD(virgl_renderer_fill_caps);
    LOAD(virgl_renderer_context_create_with_flags);
    LOAD(virgl_renderer_context_destroy);
    LOAD(virgl_renderer_resource_create_blob);
    LOAD(virgl_renderer_resource_map);
    LOAD(virgl_renderer_resource_unmap);
    LOAD(virgl_renderer_ctx_attach_resource);
    LOAD(virgl_renderer_ctx_detach_resource);
    LOAD(virgl_renderer_resource_unref);
    LOAD(virgl_renderer_submit_cmd);

    enum { venus_capset = 4, context = 1, reply_resource = 2, reply_bytes = 16384,
           instance_id = 7, physical_device_id = 9 };
    uint32_t caps_version = 0, caps_size = 0;
    virgl_renderer_get_cap_set(venus_capset, &caps_version, &caps_size);
    REQUIRE(caps_size == sizeof(struct virgl_renderer_capset_venus));
    struct virgl_renderer_callbacks callbacks = {
        .version = VIRGL_RENDERER_CALLBACKS_VERSION, .write_context_fence = context_fence};
    uint32_t initial_flags = VIRGL_RENDERER_VENUS | VIRGL_RENDERER_RENDER_SERVER |
        VIRGL_RENDERER_NO_VIRGL | VIRGL_RENDERER_THREAD_SYNC | VIRGL_RENDERER_ASYNC_FENCE_CB |
        VIRGL_RENDERER_USE_EXTERNAL_BLOB;
    REQUIRE(virgl_renderer_init(&callbacks, initial_flags, &callbacks) == 0);
    struct virgl_renderer_capset_venus caps;
    virgl_renderer_fill_caps(venus_capset, caps_version, &caps);
    REQUIRE(caps.supports_blob_id_0 && caps.vk_xml_version);
    const char name[] = "macOpenVM Venus check";
    REQUIRE(virgl_renderer_context_create_with_flags(context, venus_capset, sizeof(name) - 1, name) == 0);
    const struct virgl_renderer_resource_create_blob_args blob = {.res_handle = reply_resource,
        .ctx_id = context, .blob_mem = VIRGL_RENDERER_BLOB_MEM_HOST3D,
        .blob_flags = VIRGL_RENDERER_BLOB_FLAG_USE_MAPPABLE, .blob_id = 0, .size = reply_bytes};
    REQUIRE(virgl_renderer_resource_create_blob(&blob) == 0);
    virgl_renderer_ctx_attach_resource(context, reply_resource);
    void *mapped;
    uint64_t size;
    REQUIRE(virgl_renderer_resource_map(reply_resource, &mapped, &size) == 0);
    REQUIRE(size >= reply_bytes);
    memset(mapped, 0xff, reply_bytes);
    struct CommandStream stream = {0};

    /* Configure a normal bounded reply stream backed by the shared resource. */
    word(&stream, set_reply_stream);
    word(&stream, 0);
    double_word(&stream, 1);
    word(&stream, reply_resource);
    double_word(&stream, 0);
    double_word(&stream, reply_bytes);

    /* VkInstanceCreateInfo with Vulkan 1.1 and no guest layers or extensions. */
    word(&stream, create_instance);
    word(&stream, generate_reply);
    double_word(&stream, 1);
    word(&stream, VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
    double_word(&stream, 0);
    word(&stream, 0);
    double_word(&stream, 1);
    word(&stream, VK_STRUCTURE_TYPE_APPLICATION_INFO);
    double_word(&stream, 0);
    double_word(&stream, 0);
    word(&stream, 0);
    double_word(&stream, 0);
    word(&stream, 0);
    word(&stream, VK_API_VERSION_1_1);
    word(&stream, 0);
    double_word(&stream, 0);
    word(&stream, 0);
    double_word(&stream, 0);
    double_word(&stream, 0);
    double_word(&stream, 1);
    double_word(&stream, instance_id);

    word(&stream, enumerate_physical_devices);
    word(&stream, generate_reply);
    double_word(&stream, instance_id);
    double_word(&stream, 1);
    word(&stream, 0);
    double_word(&stream, 0);
    if (query_memory) {
        word(&stream, enumerate_physical_devices);
        word(&stream, generate_reply);
        double_word(&stream, instance_id);
        double_word(&stream, 1);
        word(&stream, 1);
        double_word(&stream, 1);
        double_word(&stream, physical_device_id);

        word(&stream, get_memory_properties);
        word(&stream, generate_reply);
        double_word(&stream, physical_device_id);
        double_word(&stream, 1);
        double_word(&stream, VK_MAX_MEMORY_TYPES);
        double_word(&stream, VK_MAX_MEMORY_HEAPS);
    }
    REQUIRE(virgl_renderer_submit_cmd(stream.words, context, stream.count) == 0);

    const volatile uint32_t *reply = mapped;
    const struct timespec pause = {.tv_nsec = 10 * 1000 * 1000};
    enum { memory_reply = 22, types_start = memory_reply + 6,
           heap_count_word = types_start + VK_MAX_MEMORY_TYPES * 2,
           heaps_start = heap_count_word + 3,
           last_memory_word = heaps_start + VK_MAX_MEMORY_HEAPS * 3 - 1 };
    const unsigned last_word = query_memory ? last_memory_word : 12;
    for (unsigned i = 0; i < 500 && reply[last_word] == UINT32_MAX; ++i)
        nanosleep(&pause, NULL);
    REQUIRE(reply[last_word] != UINT32_MAX);
    REQUIRE(reply[0] == create_instance && reply[1] == VK_SUCCESS && reply[2] == 1 &&
            reply[3] == 0 && reply[4] == instance_id && reply[5] == 0);
    REQUIRE(reply[6] == enumerate_physical_devices && reply[7] == VK_SUCCESS && reply[8] == 1 &&
            reply[9] == 0 && reply[10] == 1 && reply[11] == 0 && reply[12] == 0);
    printf("capsVersion=%u\ncapsBytes=%u\nvulkanXML=%u\nreplyStreamBytes=%llu\nphysicalDevices=%u\n",
           caps_version,caps_size,caps.vk_xml_version,(unsigned long long)size,reply[10]);
    if (query_memory) {
        REQUIRE(reply[13] == enumerate_physical_devices && reply[14] == VK_SUCCESS &&
                reply[15] == 1 && reply[16] == 0 && reply[17] == 1 && reply[18] == 1 &&
                reply[19] == 0 && reply[20] == physical_device_id && reply[21] == 0);
        REQUIRE(reply[memory_reply] == get_memory_properties && reply[memory_reply + 1] == 1 &&
                reply[memory_reply + 2] == 0 && reply[memory_reply + 4] == VK_MAX_MEMORY_TYPES &&
                reply[memory_reply + 5] == 0);
        const uint32_t types = reply[memory_reply + 3];
        const uint32_t heaps = reply[heap_count_word];
        REQUIRE(types > 0 && types <= VK_MAX_MEMORY_TYPES && heaps > 0 && heaps <= VK_MAX_MEMORY_HEAPS);
        REQUIRE(reply[heap_count_word + 1] == VK_MAX_MEMORY_HEAPS && reply[heap_count_word + 2] == 0);
        printf("memoryTypeCount=%u\nmemoryHeapCount=%u\n", types, heaps);
        for (uint32_t i = 0; i < types; ++i) {
            size_t position = types_start + i * 2;
            REQUIRE(reply[position + 1] < heaps);
            printf("memoryType=%u flags=0x%x heapIndex=%u\n", i, reply[position], reply[position + 1]);
        }
    }
    struct CommandStream release = {0};
    word(&release, destroy_instance);
    word(&release, 0);
    double_word(&release, instance_id);
    double_word(&release, 0);
    REQUIRE(virgl_renderer_submit_cmd(release.words, context, release.count) == 0);
    REQUIRE(virgl_renderer_resource_unmap(reply_resource) == 0);
    virgl_renderer_ctx_detach_resource(context, reply_resource);
    virgl_renderer_resource_unref(reply_resource);
    virgl_renderer_context_destroy(context);
    virgl_renderer_cleanup(&callbacks);
    dlclose(library);
    return 0;
}
