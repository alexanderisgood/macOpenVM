// SPDX-License-Identifier: Apache-2.0
// Exercise the real Neptune render-server rings without a post-install Windows guest.
#include <dlfcn.h>
#include <inttypes.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "drm/drm-uapi/virtgpu_drm.h"
#include "neptune_hw.h"
#include "neptune/neptune-protocol/npt_protocol_transport.h"
#include "virglrenderer.h"

enum {
    context_id = 1,
    ring_capacity = 128 * 1024,
    control_bytes = 4096,
    head_offset = 0,
    tail_offset = 64,
    status_offset = 128,
    marker_offset = 192,
    reply_offset = 256,
    ring_reply_offset = 1024,
    commands_per_batch = 4093,
    wake_checks = 512,
    device_id = 10,
    draw_context_id = 11,
};

struct ring {
    uint32_t id;
    uint8_t *mapping;
    uint32_t tail;
};

struct draw_command {
    struct npt_command_header header;
    uint32_t vertex_count;
    uint32_t start_vertex;
};

#define RENDERER_API(name) static __typeof__(&virgl_renderer_##name) renderer_##name
RENDERER_API(init);
RENDERER_API(cleanup);
RENDERER_API(context_create_with_flags);
RENDERER_API(context_destroy);
RENDERER_API(resource_create_blob);
RENDERER_API(resource_map);
RENDERER_API(resource_unmap);
RENDERER_API(resource_unref);
RENDERER_API(submit_cmd);

static void require(int success, const char *description)
{
    if (!success) {
        fprintf(stderr, "FAIL: %s\n", description);
        exit(EXIT_FAILURE);
    }
}

static void load_renderer(void *library)
{
#define LOAD(name) do { \
    renderer_##name = (__typeof__(renderer_##name))dlsym(library, "virgl_renderer_" #name); \
    require(renderer_##name != NULL, "load renderer function " #name); \
} while (0)
    LOAD(init);
    LOAD(cleanup);
    LOAD(context_create_with_flags);
    LOAD(context_destroy);
    LOAD(resource_create_blob);
    LOAD(resource_map);
    LOAD(resource_unmap);
    LOAD(resource_unref);
    LOAD(submit_cmd);
#undef LOAD
}

static uint64_t now_ns(void)
{
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static _Atomic uint32_t *control(struct ring *ring, size_t offset)
{
    return (_Atomic uint32_t *)(ring->mapping + offset);
}

static struct npt_command_header ring_command(uint32_t method, uint32_t size)
{
    return (struct npt_command_header) {
        .cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RING, method),
        .cmd_size = size,
    };
}

static void submit(void *command, size_t size)
{
    require(renderer_submit_cmd(command, context_id, (int)(size / sizeof(uint32_t))) == 0,
            "submit command to render server");
}

static struct npt_cmd_write_ring_extra marker_for(struct ring *ring, uint32_t value)
{
    return (struct npt_cmd_write_ring_extra) {
        .header = ring_command(NPT_TRANSPORT_RING_WRITE_EXTRA, sizeof(struct npt_cmd_write_ring_extra)),
        .ring_id = ring->id,
        .value = value,
    };
}

static struct ring create_ring(uint32_t id)
{
    struct virgl_renderer_resource_create_blob_args args = {
        .res_handle = id,
        .ctx_id = context_id,
        .blob_mem = VIRGL_RENDERER_BLOB_MEM_HOST3D,
        .blob_flags = VIRGL_RENDERER_BLOB_FLAG_USE_MAPPABLE,
        .size = control_bytes + ring_capacity,
    };
    require(renderer_resource_create_blob(&args) == 0, "create shared ring resource");

    void *mapping = NULL;
    uint64_t size = 0;
    require(renderer_resource_map(id, &mapping, &size) == 0 && size == args.size,
            "map shared ring resource");
    struct npt_cmd_create_ring command = {
        .header = ring_command(NPT_TRANSPORT_RING_CREATE, sizeof(command)),
        .ring_id = id,
        .res_id = id,
        .head_offset = head_offset,
        .tail_offset = tail_offset,
        .status_offset = status_offset,
        .buffer_offset = control_bytes,
        .buffer_size = ring_capacity,
        .extra_offset = marker_offset,
        .extra_size = sizeof(uint32_t),
        .idle_timeout = 500000,
    };
    submit(&command, sizeof(command));
    return (struct ring) { .id = id, .mapping = mapping };
}

static void publish(struct ring *ring, const void *source, uint32_t bytes)
{
    uint32_t offset = ring->tail & (ring_capacity - 1);
    uint32_t contiguous = ring_capacity - offset;
    if (contiguous > bytes)
        contiguous = bytes;
    memcpy(ring->mapping + control_bytes + offset, source, contiguous);
    memcpy(ring->mapping + control_bytes, (const uint8_t *)source + contiguous, bytes - contiguous);
    ring->tail += bytes;
    atomic_store_explicit(control(ring, tail_offset), ring->tail, memory_order_release);

    struct npt_cmd_notify_ring command = {
        .header = ring_command(NPT_TRANSPORT_RING_NOTIFY, sizeof(command)),
        .ring_id = ring->id,
    };
    submit(&command, sizeof(command));
}

static void await_value(struct ring *ring, size_t offset, uint32_t value, const char *description)
{
    uint64_t deadline = now_ns() + UINT64_C(2000000000);
    do {
        for (unsigned i = 0; i < 64; i++) {
            if (atomic_load_explicit(control(ring, offset), memory_order_acquire) == value)
                return;
        }
        require(!(atomic_load_explicit(control(ring, status_offset), memory_order_acquire) &
                  NPT_RING_STATUS_FATAL_BIT), "render ring reported a fatal error");
        sched_yield();
    } while (now_ns() < deadline);
    require(0, description);
}

static void check_wakes(struct ring *producer, struct ring *peer,
                         const struct npt_command_header *command)
{
    for (uint32_t sequence = 1; sequence <= wake_checks; sequence++) {
        struct npt_cmd_wait_virtqueue_seqno gate = {
            .header = ring_command(NPT_TRANSPORT_RING_WAIT_VQ_SEQNO, sizeof(gate)),
            .ring_id = producer->id,
            .seqno = sequence,
        };
        publish(producer, &gate, sizeof(gate));
        struct {
            struct npt_command_header noop;
            struct npt_cmd_wait_peer_ring edge;
        } dependent = {
            .noop = *command,
            .edge = {
                .header = ring_command(NPT_TRANSPORT_RING_WAIT_PEER, sizeof(dependent.edge)),
                .ring_id = producer->id,
                .seqno = producer->tail,
            },
        };
        publish(peer, &dependent, sizeof(dependent));
        await_value(peer, head_offset, peer->tail - sizeof(dependent.edge),
                    "peer passed a blocked producer");
        struct {
            struct npt_cmd_submit_virtqueue_seqno unblock;
            struct npt_cmd_wait_ring_seqno wait;
            struct npt_cmd_write_ring_extra marker;
        } sync = {
            .unblock = {
                .header = ring_command(NPT_TRANSPORT_RING_SUBMIT_VQ_SEQNO, sizeof(sync.unblock)),
                .ring_id = producer->id,
                .seqno = sequence,
            },
            .wait = {
                .header = ring_command(NPT_TRANSPORT_RING_WAIT_SEQNO, sizeof(sync.wait)),
                .ring_id = peer->id,
                .seqno = peer->tail,
            },
            .marker = marker_for(peer, sequence),
        };
        submit(&sync, sizeof(sync));
        await_value(peer, marker_offset, sequence, "context wait did not finish");
        require(atomic_load_explicit(control(producer, head_offset), memory_order_acquire) ==
                producer->tail, "peer wait passed before the required head position");
    }
    printf("PASS: %u ordered peer and context wake-ups\n", wake_checks);
}

static struct npt_cmd_set_reply_stream reply_stream(struct ring *ring, uint32_t offset)
{
    return (struct npt_cmd_set_reply_stream) {
        .header = {
            .cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_CORE,
                                              NPT_TRANSPORT_CORE_SET_REPLY_STREAM),
            .cmd_size = sizeof(struct npt_cmd_set_reply_stream),
        },
        .res_id = ring->id,
        .offset = offset,
        .size = 512,
    };
}

static struct npt_reply_header receive_reply(struct ring *ring, uint32_t sequence,
                                             struct npt_command_header *command)
{
    struct npt_cmd_set_reply_stream stream = reply_stream(ring, reply_offset);
    memset(ring->mapping + reply_offset, 0, stream.size);
    submit(&stream, sizeof(stream));
    submit(command, command->cmd_size);
    struct npt_cmd_write_ring_extra marker = marker_for(ring, sequence);
    submit(&marker, sizeof(marker));
    await_value(ring, marker_offset, sequence, "render server did not complete the command");

    struct npt_reply_header reply;
    memcpy(&reply, ring->mapping + reply_offset, sizeof(reply));
    require(reply.cmd_type == command->cmd_type, "receive the expected reply type");
    return reply;
}

static struct npt_command_header d3d12_command(uint32_t interface, uint32_t method,
                                                uint64_t object, size_t size)
{
    return (struct npt_command_header) {
        .cmd_type = NPT_CMD_TYPE(255, interface, method),
        .cmd_flags = NPT_CMD_FLAG_REPLY,
        .cmd_size = size,
        .object_id = object,
    };
}

// The generated encoder omits native alignment and pads each scalar to at
// least four bytes, including the 16-bit depth and mip count.
struct __attribute__((packed)) resource_description {
    uint32_t dimension;
    uint64_t alignment;
    uint64_t width;
    uint32_t height;
    uint32_t depth_or_array_size;
    uint32_t mip_levels;
    uint32_t format;
    uint32_t sample_count;
    uint32_t sample_quality;
    uint32_t layout;
    uint32_t flags;
};

enum { d3d12_buffer_size = 4096 };

static void create_d3d12_buffer(struct ring *ring, uint32_t sequence, uint64_t device,
                                uint64_t resource, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state,
                                D3D12_RESOURCE_FLAGS flags)
{
    struct __attribute__((packed, aligned(8))) {
        struct npt_command_header header;
        uint64_t heap_count;
        D3D12_HEAP_PROPERTIES heap;
        uint32_t heap_flags;
        uint64_t description_count;
        struct resource_description description;
        uint32_t initial_state;
        uint64_t clear_value_count;
        uint64_t iid_count;
        IID iid;
        uint64_t resource;
    } create = {
        .header = {
            .cmd_type = NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D12Device,
                                     NPT_METHOD_ID3D12Device_CreateCommittedResource),
            .cmd_flags = NPT_CMD_FLAG_REPLY,
            .cmd_size = sizeof(create),
            .object_id = device,
        },
        .heap_count = 1,
        .heap = { .Type = heap, .CreationNodeMask = 1, .VisibleNodeMask = 1 },
        .description_count = 1,
        .description = {
            .dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
            .width = d3d12_buffer_size,
            .height = 1,
            .depth_or_array_size = 1,
            .mip_levels = 1,
            .sample_count = 1,
            .layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
            .flags = flags,
        },
        .initial_state = state,
        .iid_count = 1,
        .iid = NPT_IID_ID3D12Resource,
        .resource = resource,
    };
    struct npt_reply_header reply = receive_reply(ring, sequence, &create.header);
    require(reply.cmd_return == 0, "create a D3D12 buffer through Neptune");
}

static void check_d3d12_resource(struct ring *ring, uint64_t resource)
{
    struct npt_command_header get_desc = d3d12_command(
        NPT_IFACE_ID_ID3D12Resource, NPT_METHOD_ID3D12Resource_GetDesc, resource, sizeof(get_desc));
    struct npt_reply_header reply = receive_reply(ring, 6, &get_desc);
    struct resource_description readback;
    memcpy(&readback, ring->mapping + reply_offset + sizeof(reply), sizeof(readback));
    require(reply.cmd_return == 0 && readback.dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
            readback.width == d3d12_buffer_size && readback.height == 1 &&
            readback.depth_or_array_size == 1 && readback.mip_levels == 1 &&
            readback.sample_count == 1 && readback.layout == D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
            "D3D12 resource descriptor survives the native ABI and wire round trip");
    puts("PASS: D3D12 upload buffer and descriptor round trip");
}

enum { staging_offset = 2048, transfer_bytes = 256 };

static void map_d3d12_buffer(struct ring *ring, uint32_t sequence, uint64_t resource, uint32_t access)
{
    struct npt_cmd_map_resource map = {
        .header = {
            .cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RESOURCE, NPT_TRANSPORT_RESOURCE_MAP),
            .cmd_flags = NPT_CMD_FLAG_REPLY,
            .cmd_size = sizeof(map),
        },
        .resource_id = resource,
        .access_flags = access,
        .shmem_res_id = ring->id,
        .read_range_end = access == NPT_MAP_ACCESS_READ ? transfer_bytes : 0,
        .byte_size = transfer_bytes,
        .shmem_offset = staging_offset,
    };
    require(receive_reply(ring, sequence, &map.header).cmd_return == 0, "map D3D12 buffer through Neptune");
}

static void unmap_d3d12_buffer(struct ring *ring, uint32_t sequence, uint64_t resource, size_t written)
{
    struct npt_cmd_unmap_resource unmap = {
        .header = {
            .cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RESOURCE, NPT_TRANSPORT_RESOURCE_UNMAP),
            .cmd_flags = NPT_CMD_FLAG_REPLY,
            .cmd_size = sizeof(unmap),
        },
        .resource_id = resource,
        .shmem_res_id = ring->id,
        .written_range_end = written,
        .byte_size = transfer_bytes,
        .shmem_offset = staging_offset,
    };
    require(receive_reply(ring, sequence, &unmap.header).cmd_return == 0, "unmap D3D12 buffer through Neptune");
}

static void create_d3d12_fence(struct ring *ring, uint32_t sequence, uint64_t device, uint64_t fence)
{
    struct __attribute__((packed, aligned(8))) {
        struct npt_command_header header;
        uint64_t initial_value;
        uint32_t flags;
        uint64_t iid_count;
        IID iid;
        uint64_t fence;
    } create = {
        .header = d3d12_command(NPT_IFACE_ID_ID3D12Device, NPT_METHOD_ID3D12Device_CreateFence, device, sizeof(create)),
        .iid_count = 1,
        .iid = NPT_IID_ID3D12Fence,
        .fence = fence,
    };
    require(receive_reply(ring, sequence, &create.header).cmd_return == 0, "create D3D12 fence through Neptune");
}

static uint64_t d3d12_completed_value(struct ring *ring, uint32_t sequence, uint64_t fence)
{
    struct npt_command_header get_value = d3d12_command(
        NPT_IFACE_ID_ID3D12Fence, NPT_METHOD_ID3D12Fence_GetCompletedValue, fence, sizeof(get_value));
    struct npt_reply_header reply = receive_reply(ring, sequence, &get_value);
    require(reply.cmd_return == 0, "receive completed D3D12 fence value");
    uint64_t value;
    memcpy(&value, ring->mapping + reply_offset + sizeof(reply), sizeof(value));
    return value;
}

static void await_d3d12_completion(struct ring *ring, uint32_t *sequence, uint64_t fence)
{
    uint64_t deadline = now_ns() + UINT64_C(2000000000);
    while (d3d12_completed_value(ring, (*sequence)++, fence) == 0) {
        require(now_ns() < deadline, "GPU work and completion fence did not finish");
        nanosleep(&(struct timespec) { .tv_nsec = 1000000 }, NULL);
    }
}

static void create_d3d12_list(struct ring *ring, uint32_t *sequence, uint64_t device,
                              D3D12_COMMAND_LIST_TYPE type, uint64_t allocator,
                              uint64_t list, uint64_t pipeline)
{
    // The 64-bit presence field follows the 32-bit type without padding.
    struct __attribute__((packed, aligned(8))) {
        struct npt_command_header header;
        uint32_t type;
        uint64_t iid_count;
        IID iid;
        uint64_t allocator;
    } create_allocator = {
        .header = d3d12_command(NPT_IFACE_ID_ID3D12Device, NPT_METHOD_ID3D12Device_CreateCommandAllocator,
                                device, sizeof(create_allocator)),
        .type = type,
        .iid_count = 1,
        .iid = NPT_IID_ID3D12CommandAllocator,
        .allocator = allocator,
    };
    require(receive_reply(ring, (*sequence)++, &create_allocator.header).cmd_return == 0, "create D3D12 allocator");

    struct {
        struct npt_command_header header;
        uint32_t node_mask;
        uint32_t type;
        uint64_t allocator;
        uint64_t initial_state;
        uint64_t iid_count;
        IID iid;
        uint64_t list;
    } create_list = {
        .header = d3d12_command(NPT_IFACE_ID_ID3D12Device, NPT_METHOD_ID3D12Device_CreateCommandList,
                                device, sizeof(create_list)),
        .type = type,
        .allocator = allocator,
        .initial_state = pipeline,
        .iid_count = 1,
        .iid = NPT_IID_ID3D12GraphicsCommandList,
        .list = list,
    };
    require(receive_reply(ring, (*sequence)++, &create_list.header).cmd_return == 0, "create D3D12 list");
}

static void copy_d3d12_buffer(struct ring *ring, uint32_t sequence, uint64_t list, uint64_t source,
                              uint64_t source_offset, uint64_t destination, uint64_t destination_offset,
                              uint64_t bytes)
{
    struct {
        struct npt_command_header header;
        uint64_t destination;
        uint64_t destination_offset;
        uint64_t source;
        uint64_t source_offset;
        uint64_t bytes;
    } copy = {
        .header = d3d12_command(NPT_IFACE_ID_ID3D12GraphicsCommandList,
                                NPT_METHOD_ID3D12GraphicsCommandList_CopyBufferRegion, list, sizeof(copy)),
        .destination = destination,
        .destination_offset = destination_offset,
        .source = source,
        .source_offset = source_offset,
        .bytes = bytes,
    };
    require(receive_reply(ring, sequence, &copy.header).cmd_return == 0, "record D3D12 copy through Neptune");
}

static void execute_d3d12_list(struct ring *ring, uint32_t sequence, uint64_t queue, uint64_t list)
{
    struct __attribute__((packed, aligned(8))) {
        struct npt_command_header header;
        uint32_t count;
        uint64_t array_count;
        uint64_t list;
    } execute = {
        .header = d3d12_command(NPT_IFACE_ID_ID3D12CommandQueue, NPT_METHOD_ID3D12CommandQueue_ExecuteCommandLists,
                                queue, sizeof(execute)),
        .count = 1,
        .array_count = 1,
        .list = list,
    };
    require(receive_reply(ring, sequence, &execute.header).cmd_return == 0, "submit a D3D12 list without blocking");
}

static void signal_d3d12_queue(struct ring *ring, uint32_t sequence, uint64_t queue, uint64_t fence)
{
    struct {
        struct npt_command_header header;
        uint64_t fence;
        uint64_t value;
    } signal = {
        .header = d3d12_command(NPT_IFACE_ID_ID3D12CommandQueue, NPT_METHOD_ID3D12CommandQueue_Signal,
                                queue, sizeof(signal)),
        .fence = fence,
        .value = 1,
    };
    require(receive_reply(ring, sequence, &signal.header).cmd_return == 0, "queue a D3D12 completion signal");
}

static void check_d3d12_copy(struct ring *ring, uint64_t device, uint64_t queue, uint64_t upload)
{
    enum { readback = 22, allocator = 23, list = 24, gate = 25, completion = 26,
           upload_start = 16, readback_start = 64, copy_size = 128 };
    uint32_t sequence = 7;
    create_d3d12_buffer(ring, sequence++, device, readback, D3D12_HEAP_TYPE_READBACK,
                        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);
    create_d3d12_fence(ring, sequence++, device, gate);
    create_d3d12_fence(ring, sequence++, device, completion);

    uint8_t pattern[transfer_bytes];
    for (size_t i = 0; i < sizeof(pattern); i++)
        pattern[i] = (uint8_t)(151 + 37 * i);
    map_d3d12_buffer(ring, sequence++, upload, NPT_MAP_ACCESS_WRITE);
    memcpy(ring->mapping + staging_offset, pattern, sizeof(pattern));
    unmap_d3d12_buffer(ring, sequence++, upload, sizeof(pattern));
    memset(ring->mapping + staging_offset, 0xa5, transfer_bytes);

    create_d3d12_list(ring, &sequence, device, D3D12_COMMAND_LIST_TYPE_COPY, allocator, list, 0);
    copy_d3d12_buffer(ring, sequence++, list, upload, upload_start, readback, readback_start, copy_size);
    struct npt_command_header close = d3d12_command(NPT_IFACE_ID_ID3D12GraphicsCommandList,
        NPT_METHOD_ID3D12GraphicsCommandList_Close, list, sizeof(close));
    require(receive_reply(ring, sequence++, &close).cmd_return == 0, "close D3D12 copy list");

    struct {
        struct npt_command_header header;
        uint64_t fence;
        uint64_t value;
    } wait = {
        .header = d3d12_command(NPT_IFACE_ID_ID3D12CommandQueue, NPT_METHOD_ID3D12CommandQueue_Wait, queue, sizeof(wait)),
        .fence = gate,
        .value = 1,
    };
    require(receive_reply(ring, sequence++, &wait.header).cmd_return == 0, "enqueue a GPU-side queue gate");
    execute_d3d12_list(ring, sequence++, queue, list);
    signal_d3d12_queue(ring, sequence++, queue, completion);
    require(d3d12_completed_value(ring, sequence++, completion) == 0, "copy remains pending while the GPU waits");

    struct {
        struct npt_command_header header;
        uint64_t value;
    } release = {
        .header = d3d12_command(NPT_IFACE_ID_ID3D12Fence, NPT_METHOD_ID3D12Fence_Signal, gate, sizeof(release)),
        .value = 1,
    };
    require(receive_reply(ring, sequence++, &release.header).cmd_return == 0, "release GPU gate through the same context");
    await_d3d12_completion(ring, &sequence, completion);
    map_d3d12_buffer(ring, sequence++, readback, NPT_MAP_ACCESS_READ);
    require(memcmp(ring->mapping + staging_offset + readback_start, pattern + upload_start, copy_size) == 0,
            "D3D12 GPU copy matches all mapped readback bytes");
    unmap_d3d12_buffer(ring, sequence++, readback, 0);
    puts("PASS: D3D12 asynchronous GPU copy and mapped readback through Neptune");
}

static void create_d3d12_queue(struct ring *ring, uint32_t sequence, uint64_t device, uint64_t queue,
                               D3D12_COMMAND_LIST_TYPE type, D3D12_COMMAND_QUEUE_PRIORITY priority)
{
    struct {
        struct npt_command_header header;
        uint64_t description_count;
        D3D12_COMMAND_QUEUE_DESC description;
        uint64_t iid_count;
        IID iid;
        uint64_t queue;
    } command = {
        .header = d3d12_command(NPT_IFACE_ID_ID3D12Device, NPT_METHOD_ID3D12Device_CreateCommandQueue,
                                device, sizeof(command)),
        .description_count = 1,
        .description = { .Type = type, .Priority = priority },
        .iid_count = 1,
        .iid = NPT_IID_ID3D12CommandQueue,
        .queue = queue,
    };
    require(receive_reply(ring, sequence, &command.header).cmd_return == 0, "create a D3D12 queue through Neptune");
}

enum { shader_limit = 32768, root_limit = 256, root_id = 30, pipeline_id = 31, compute_groups = 12 };

// Both generated commands carry one byte array padded to four bytes, followed
// by scalars without implicit native alignment.
static HRESULT send_d3d12_blob(struct ring *ring, uint32_t sequence, const void *prefix, size_t prefix_bytes,
                               const void *blob, size_t blob_bytes, const void *suffix, size_t suffix_bytes)
{
    struct {
        struct npt_command_header header;
        uint8_t body[shader_limit + 128];
    } command = {0};
    size_t suffix_offset = prefix_bytes + ((blob_bytes + 3) & ~(size_t)3);
    size_t command_bytes = (suffix_offset + suffix_bytes + 7) & ~(size_t)7;
    require(command_bytes <= sizeof(command), "fit bounded bytecode in a Neptune command");
    uint8_t *wire = (uint8_t *)&command;
    memcpy(wire, prefix, prefix_bytes);
    memcpy(wire + prefix_bytes, blob, blob_bytes);
    memcpy(wire + suffix_offset, suffix, suffix_bytes);
    command.header.cmd_size = (uint32_t)command_bytes;
    return (HRESULT)receive_reply(ring, sequence, &command.header).cmd_return;
}

static void create_d3d12_root(struct ring *ring, uint32_t *sequence, uint64_t device)
{
    struct __attribute__((packed, aligned(8))) {
        struct npt_command_header header;
        uint64_t description_present;
        uint32_t parameters;
        uint64_t parameter_count;
        uint32_t constants[5];
        uint32_t uav[4];
        uint32_t samplers;
        uint64_t sampler_count;
        uint32_t flags;
        uint32_t version;
        uint64_t blob_size_present;
        uint32_t blob_capacity;
        uint64_t error_size_present;
        uint32_t error_capacity;
    } serialize = {
        .header = {
            .cmd_type = NPT_CMD_TYPE_TOPLEVEL(3, 3),
            .cmd_flags = NPT_CMD_FLAG_REPLY,
            .cmd_size = sizeof(serialize),
        },
        .description_present = 1,
        .parameters = 2,
        .parameter_count = 2,
        .constants = {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, 0, 0, compute_groups * 4,
                      D3D12_SHADER_VISIBILITY_ALL},
        .uav = {D3D12_ROOT_PARAMETER_TYPE_UAV, 0, 0, D3D12_SHADER_VISIBILITY_ALL},
        .version = D3D_ROOT_SIGNATURE_VERSION_1,
        .blob_size_present = 1,
        .blob_capacity = root_limit,
        .error_size_present = 1,
    };
    struct npt_reply_header reply = receive_reply(ring, (*sequence)++, &serialize.header);
    require(reply.cmd_return == 0, "serialize the Direct3D 12 root signature through Neptune");
    struct __attribute__((packed)) {
        uint64_t size_present;
        uint32_t bytes;
        uint64_t byte_count;
    } response;
    const uint8_t *payload = ring->mapping + reply_offset + sizeof(reply);
    memcpy(&response, payload, sizeof(response));
    require(response.size_present == 1 && response.bytes && response.bytes <= root_limit &&
            response.byte_count == response.bytes, "receive the serialized Direct3D 12 root signature");
    uint8_t signature[root_limit];
    memcpy(signature, payload + sizeof(response), response.bytes);

    struct __attribute__((packed)) {
        struct npt_command_header header;
        uint32_t node_mask;
        uint64_t byte_count;
    } prefix = {
        .header = d3d12_command(NPT_IFACE_ID_ID3D12Device, NPT_METHOD_ID3D12Device_CreateRootSignature, device, 0),
        .byte_count = response.bytes,
    };
    struct {
        uint64_t byte_count;
        uint64_t iid_present;
        IID iid;
        uint64_t root;
    } suffix = {response.bytes, 1, NPT_IID_ID3D12RootSignature, root_id};
    require(send_d3d12_blob(ring, (*sequence)++, &prefix, sizeof(prefix), signature, response.bytes,
                            &suffix, sizeof(suffix)) == 0, "create the Direct3D 12 root signature through Neptune");
}

static void transition_d3d12_buffer(struct ring *ring, uint32_t sequence, uint64_t list, uint64_t resource,
                                    D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    struct __attribute__((packed, aligned(8))) {
        struct npt_command_header header;
        uint32_t count;
        uint64_t array_count;
        uint32_t type;
        uint32_t flags;
        uint64_t resource;
        uint32_t subresource;
        uint32_t before;
        uint32_t after;
    } command = {
        .header = d3d12_command(NPT_IFACE_ID_ID3D12GraphicsCommandList, NPT_METHOD_ID3D12GraphicsCommandList_ResourceBarrier,
                                list, sizeof(command)),
        .count = 1,
        .array_count = 1,
        .type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
        .resource = resource,
        .subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        .before = before,
        .after = after,
    };
    require(receive_reply(ring, sequence, &command.header).cmd_return == 0, "record a D3D12 buffer transition");
}

static uint32_t compute_value(unsigned group)
{
    return UINT32_C(0x10203040) ^ ((group + 1) * UINT32_C(0x01020103));
}

static void dispatch_d3d12_dxil(struct ring *ring, uint32_t *sequence, uint64_t device, uint64_t upload)
{
    enum { queue = 32, allocator = 33, list = 34, output = 35, readback = 36, fence = 37,
           words = compute_groups + 2, bytes = words * sizeof(uint32_t) };
    const uint32_t guard = UINT32_C(0xdeadbeef);
    create_d3d12_queue(ring, (*sequence)++, device, queue, D3D12_COMMAND_LIST_TYPE_COMPUTE,
                       D3D12_COMMAND_QUEUE_PRIORITY_NORMAL);
    create_d3d12_list(ring, sequence, device, D3D12_COMMAND_LIST_TYPE_COMPUTE, allocator, list, pipeline_id);
    create_d3d12_buffer(ring, (*sequence)++, device, output, D3D12_HEAP_TYPE_DEFAULT,
                        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    create_d3d12_buffer(ring, (*sequence)++, device, readback, D3D12_HEAP_TYPE_READBACK,
                        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);
    create_d3d12_fence(ring, (*sequence)++, device, fence);
    uint32_t initial[words];
    for (unsigned word = 0; word < words; word++)
        initial[word] = guard;
    map_d3d12_buffer(ring, (*sequence)++, upload, NPT_MAP_ACCESS_WRITE);
    memcpy(ring->mapping + staging_offset, initial, sizeof(initial));
    unmap_d3d12_buffer(ring, (*sequence)++, upload, sizeof(initial));
    copy_d3d12_buffer(ring, (*sequence)++, list, upload, 0, output, 0, bytes);
    transition_d3d12_buffer(ring, (*sequence)++, list, output, D3D12_RESOURCE_STATE_COPY_DEST,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    struct npt_command_header address = d3d12_command(
        NPT_IFACE_ID_ID3D12Resource, NPT_METHOD_ID3D12Resource_GetGPUVirtualAddress, output, sizeof(address));
    struct npt_reply_header reply = receive_reply(ring, (*sequence)++, &address);
    uint64_t gpu_address;
    memcpy(&gpu_address, ring->mapping + reply_offset + sizeof(reply), sizeof(gpu_address));
    require(reply.cmd_return == 0 && gpu_address, "receive the D3D12 UAV address");

    struct {
        struct npt_command_header header;
        uint64_t root;
    } bind_root = {
        .header = d3d12_command(NPT_IFACE_ID_ID3D12GraphicsCommandList,
                                NPT_METHOD_ID3D12GraphicsCommandList_SetComputeRootSignature, list, sizeof(bind_root)),
        .root = root_id,
    };
    require(receive_reply(ring, (*sequence)++, &bind_root.header).cmd_return == 0, "bind the DXIL root signature");

    struct __attribute__((packed, aligned(8))) {
        struct npt_command_header header;
        uint32_t parameter;
        uint32_t count;
        uint64_t byte_count;
        uint32_t values[compute_groups * 4];
        uint32_t offset;
    } constants = {
        .header = d3d12_command(NPT_IFACE_ID_ID3D12GraphicsCommandList,
                                NPT_METHOD_ID3D12GraphicsCommandList_SetComputeRoot32BitConstants, list, sizeof(constants)),
        .count = compute_groups * 4,
        .byte_count = sizeof(constants.values),
    };
    for (unsigned group = 0; group < compute_groups; group++) {
        constants.values[group * 4] = compute_value(group);
        constants.values[group * 4 + 1] = ~compute_value(group);
        constants.values[group * 4 + 2] = UINT32_C(0xf0f0f0f0);
        constants.values[group * 4 + 3] = UINT32_C(0x0f0f0f0f);
    }
    require(receive_reply(ring, (*sequence)++, &constants.header).cmd_return == 0, "bind the DXIL constants");

    struct __attribute__((packed, aligned(8))) {
        struct npt_command_header header;
        uint32_t parameter;
        uint64_t address;
    } uav = {
        .header = d3d12_command(NPT_IFACE_ID_ID3D12GraphicsCommandList,
                                NPT_METHOD_ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView, list, sizeof(uav)),
        .parameter = 1,
        .address = gpu_address,
    };
    require(receive_reply(ring, (*sequence)++, &uav.header).cmd_return == 0, "bind the DXIL UAV");

    struct {
        struct npt_command_header header;
        uint32_t x, y, z;
    } dispatch = {
        .header = d3d12_command(NPT_IFACE_ID_ID3D12GraphicsCommandList, NPT_METHOD_ID3D12GraphicsCommandList_Dispatch,
                                list, sizeof(dispatch)),
        .x = compute_groups, .y = 1, .z = 1,
    };
    require(receive_reply(ring, (*sequence)++, &dispatch.header).cmd_return == 0, "record the DXIL dispatch");
    transition_d3d12_buffer(ring, (*sequence)++, list, output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                            D3D12_RESOURCE_STATE_COPY_SOURCE);
    copy_d3d12_buffer(ring, (*sequence)++, list, output, 0, readback, 0, bytes);
    struct npt_command_header close = d3d12_command(NPT_IFACE_ID_ID3D12GraphicsCommandList,
        NPT_METHOD_ID3D12GraphicsCommandList_Close, list, sizeof(close));
    require(receive_reply(ring, (*sequence)++, &close).cmd_return == 0, "close the DXIL command list");
    execute_d3d12_list(ring, (*sequence)++, queue, list);
    signal_d3d12_queue(ring, (*sequence)++, queue, fence);
    await_d3d12_completion(ring, sequence, fence);

    memset(ring->mapping + staging_offset, 0xa5, transfer_bytes);
    map_d3d12_buffer(ring, (*sequence)++, readback, NPT_MAP_ACCESS_READ);
    uint32_t actual[words];
    memcpy(actual, ring->mapping + staging_offset, sizeof(actual));
    unmap_d3d12_buffer(ring, (*sequence)++, readback, 0);
    for (unsigned word = 0; word < words; word++) {
        uint32_t expected = word < compute_groups ? compute_value(word) : guard;
        require(actual[word] == expected, "DXIL GPU readback matches every output and both guard words");
    }
    puts("PASS: Direct3D 12 DXIL GPU readback through Neptune matches all 14 words");
}

static void check_d3d12_dxil(struct ring *ring, uint64_t device, uint64_t upload, const char *shader_path)
{
    FILE *stream = fopen(shader_path, "rb");
    require(stream != NULL, "open the indexed-constants DXIL fixture");
    uint8_t bytecode[shader_limit + 1];
    size_t bytes = fread(bytecode, 1, sizeof(bytecode), stream);
    require(!ferror(stream) && bytes > 32 && bytes <= shader_limit, "read a bounded DXIL fixture");
    fclose(stream);

    uint32_t sequence = 1u << 24;
    create_d3d12_root(ring, &sequence, device);
    struct {
        struct npt_command_header header;
        uint64_t desc_present;
        uint64_t root;
        uint64_t byte_count;
    } prefix = {
        .header = d3d12_command(NPT_IFACE_ID_ID3D12Device, NPT_METHOD_ID3D12Device_CreateComputePipelineState,
                                device, 0),
        .desc_present = 1,
        .root = root_id,
        .byte_count = bytes,
    };
    struct __attribute__((packed)) {
        uint64_t byte_count;
        uint32_t node_mask;
        uint64_t cache_count;
        uint64_t cache_bytes;
        uint32_t flags;
        uint64_t iid_present;
        IID iid;
        uint64_t pipeline;
    } suffix = {
        .byte_count = bytes,
        .iid_present = 1,
        .iid = NPT_IID_ID3D12PipelineState,
        .pipeline = pipeline_id,
    };
    HRESULT result = send_d3d12_blob(ring, sequence++, &prefix, sizeof(prefix), bytecode, bytes,
                                     &suffix, sizeof(suffix));
    if (result != 0)
        fprintf(stderr, "DXIL pipeline creation returned 0x%08" PRIx32 "\n", (uint32_t)result);
    require(result == 0, "create the Direct3D 12 DXIL pipeline through Neptune");
    puts("PASS: Direct3D 12 DXIL pipeline creation through Neptune");
    dispatch_d3d12_dxil(ring, &sequence, device, upload);
}

static void check_d3d12(void *library, struct ring *ring, int enabled, const char *shader_path)
{
    __typeof__(&virgl_renderer_get_cap_set) get_cap_set =
        (__typeof__(get_cap_set))dlsym(library, "virgl_renderer_get_cap_set");
    __typeof__(&virgl_renderer_fill_caps) fill_caps =
        (__typeof__(fill_caps))dlsym(library, "virgl_renderer_fill_caps");
    require(get_cap_set && fill_caps, "load capability queries");

    uint32_t version, size;
    struct virgl_renderer_capset_neptune caps = {0};
    get_cap_set(VIRTGPU_DRM_CAPSET_NEPTUNE, &version, &size);
    require(size == sizeof(caps), "get Neptune capability size");
    fill_caps(VIRTGPU_DRM_CAPSET_NEPTUNE, version, &caps);
    require(caps.wire_format_version == 2, "read the Neptune protocol version");
    require(!!(caps.caps_flags & VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_D3D12) == enabled,
            "advertise D3D12 only for the candidate library");
    require(!(caps.caps_flags & VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_DXIL),
            "DXMT does not advertise DXIL");

    // Generated encoders write the 32-bit feature level directly before the
    // 64-bit pointer count. Leave alignment padding only at the end.
    struct __attribute__((packed, aligned(8))) {
        struct npt_command_header header;
        uint64_t adapter;
        uint32_t feature_level;
        uint64_t iid_count;
        IID iid;
        uint64_t device;
    } create = {
        .header = {
            .cmd_type = NPT_CMD_TYPE_TOPLEVEL(3, 0),
            .cmd_flags = NPT_CMD_FLAG_REPLY,
            .cmd_size = sizeof(create),
        },
        .feature_level = D3D_FEATURE_LEVEL_12_0,
        .iid_count = 1,
        .iid = NPT_IID_ID3D12Device,
        .device = device_id,
    };
    struct npt_reply_header reply = receive_reply(ring, 1, &create.header);
    require((HRESULT)reply.cmd_return < 0, "refuse unsupported feature level 12.0");

    create.feature_level = D3D_FEATURE_LEVEL_11_0;
    create.device++;
    reply = receive_reply(ring, 2, &create.header);
    if (!enabled) {
        require((HRESULT)reply.cmd_return < 0, "bundled library refuses D3D12");
        puts("PASS: bundled capset and server disable D3D12");
        return;
    }
    require(reply.cmd_return == 0, "create the experimental D3D12 device through Neptune");
    puts("PASS: experimental capset, device creation, and feature-level rejection");

    const uint64_t queue_id = 20;
    create_d3d12_queue(ring, 3, create.device, queue_id, D3D12_COMMAND_LIST_TYPE_COPY,
                       D3D12_COMMAND_QUEUE_PRIORITY_HIGH);

    struct npt_command_header get_desc = {
        .cmd_type = NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D12CommandQueue,
                                 NPT_METHOD_ID3D12CommandQueue_GetDesc),
        .cmd_flags = NPT_CMD_FLAG_REPLY,
        .cmd_size = sizeof(get_desc),
        .object_id = queue_id,
    };
    reply = receive_reply(ring, 4, &get_desc);
    D3D12_COMMAND_QUEUE_DESC description;
    memcpy(&description, ring->mapping + reply_offset + sizeof(reply), sizeof(description));
    require(reply.cmd_return == 0 && description.Type == D3D12_COMMAND_LIST_TYPE_COPY &&
            description.Priority == D3D12_COMMAND_QUEUE_PRIORITY_HIGH && description.NodeMask == 1,
            "D3D12 command queue descriptor survives the native ABI and wire round trip");
    puts("PASS: D3D12 command queue and descriptor round trip");
    const uint64_t upload_id = 21;
    create_d3d12_buffer(ring, 5, create.device, upload_id, D3D12_HEAP_TYPE_UPLOAD,
                        D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE);
    check_d3d12_resource(ring, upload_id);
    check_d3d12_copy(ring, create.device, queue_id, upload_id);
    if (shader_path)
        check_d3d12_dxil(ring, create.device, upload_id, shader_path);
}

static void create_d3d_device(struct ring *ring)
{
    // Scalar parameters follow the generated encoder's order. Only a u32 is
    // consumed for the driver type, so do not add native padding before Software.
    struct __attribute__((packed, aligned(8))) {
        struct npt_command_header header;
        uint64_t adapter;
        uint32_t driver;
        uint64_t software;
        uint32_t flags;
        uint64_t feature_levels_pointer;
        uint32_t feature_level_count;
        uint32_t sdk_version;
        uint64_t device;
        uint64_t immediate_context;
    } create = {
        .header = {
            .cmd_type = NPT_CMD_TYPE_TOPLEVEL(2, 0),
            .cmd_flags = NPT_CMD_FLAG_REPLY,
            .cmd_size = sizeof(create),
        },
        .driver = D3D_DRIVER_TYPE_HARDWARE,
        .sdk_version = D3D11_SDK_VERSION,
        .device = device_id,
        .immediate_context = draw_context_id,
    };
    struct npt_reply_header reply = receive_reply(ring, 1, &create.header);
    require(reply.cmd_return == 0, "create hardware D3D11 device through Neptune");
}

static void check_ordered_release(struct ring *ring, struct draw_command draw,
                                  const struct npt_command_header *noop)
{
    struct npt_cmd_set_reply_stream stream = reply_stream(ring, ring_reply_offset);
    publish(ring, &stream, sizeof(stream));
    await_value(ring, head_offset, ring->tail, "set ring reply stream");

    draw.header.cmd_flags = NPT_CMD_FLAG_REPLY;
    struct {
        struct npt_cmd_wait_virtqueue_seqno gate;
        struct draw_command draw;
        struct npt_command_header noop;
    } packet = {
        .gate = {
            .header = ring_command(NPT_TRANSPORT_RING_WAIT_VQ_SEQNO, sizeof(packet.gate)),
            .ring_id = ring->id,
            .seqno = wake_checks + 1,
        },
        .draw = draw,
        .noop = *noop,
    };
    publish(ring, &packet, sizeof(packet));
    struct {
        struct npt_command_header header;
        struct npt_cmd_com_release_wait wait;
    } release = {
        .header = {
            .cmd_type = noop->cmd_type,
            .cmd_size = sizeof(release),
            .object_id = draw_context_id,
        },
        .wait = { .ring_id = ring->id, .seqno = ring->tail - sizeof(packet.noop) },
    };
    submit(&release, sizeof(release));
    struct npt_cmd_submit_virtqueue_seqno unblock = {
        .header = ring_command(NPT_TRANSPORT_RING_SUBMIT_VQ_SEQNO, sizeof(unblock)),
        .ring_id = ring->id,
        .seqno = packet.gate.seqno,
    };
    submit(&unblock, sizeof(unblock));
    await_value(ring, head_offset, ring->tail, "finish the ring's final use before release");

    struct npt_reply_header reply;
    memcpy(&reply, ring->mapping + ring_reply_offset, sizeof(reply));
    require(reply.cmd_type == draw.header.cmd_type && reply.cmd_return == 0,
            "D3D11 context remained valid for its last command");

    submit(&stream, sizeof(stream));
    struct npt_cmd_com_query_interface query = {
        .header = {
            .cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_COM,
                                              NPT_TRANSPORT_COM_QUERY_INTERFACE),
            .cmd_flags = NPT_CMD_FLAG_REPLY,
            .cmd_size = sizeof(query),
            .object_id = draw_context_id,
        },
        .iid = NPT_IID_ID3D11DeviceContext,
        .guest_id = 12,
    };
    submit(&query, sizeof(query));
    struct npt_cmd_write_ring_extra marker = marker_for(ring, 2);
    submit(&marker, sizeof(marker));
    await_value(ring, marker_offset, 2, "check deferred COM release");
    memcpy(&reply, ring->mapping + ring_reply_offset, sizeof(reply));
    require(reply.cmd_type == query.header.cmd_type && (HRESULT)reply.cmd_return < 0,
            "D3D11 context was released once its last use finished");
    puts("PASS: D3D11 hardware device and ordered context release");
}

static void time_batches(struct ring *ring, const char *name, const void *batch,
                          size_t bytes, unsigned samples)
{
    for (unsigned sample = 0; sample <= samples; sample++) {
        unsigned count = 480;
        uint64_t started = now_ns();
        for (unsigned i = 0; i < count; i++) {
            publish(ring, batch, (uint32_t)bytes);
            await_value(ring, head_offset, ring->tail, "ring batch did not finish");
        }
        if (sample)
            printf("BATCH %s nsPerCommand=%.3f\n", name,
                   (double)(now_ns() - started) / (count * commands_per_batch));
    }
}

static void destroy_ring(struct ring *ring)
{
    struct npt_cmd_destroy_ring command = {
        .header = ring_command(NPT_TRANSPORT_RING_DESTROY, sizeof(command)),
        .ring_id = ring->id,
    };
    submit(&command, sizeof(command));
    require(renderer_resource_unmap(ring->id) == 0, "unmap finished ring");
    renderer_resource_unref(ring->id);
}

int main(int argc, char *argv[])
{
    int profile = argc == 3 && strcmp(argv[2], "--profile") == 0;
    int d3d12_enabled = (argc == 3 || argc == 4) && strcmp(argv[2], "--d3d12=enabled") == 0;
    int d3d12_disabled = argc == 3 && strcmp(argv[2], "--d3d12=disabled") == 0;
    require(argc == 2 || profile || d3d12_enabled || d3d12_disabled,
            "usage: neptune-ring LIBVIRGL [--profile | --d3d12=enabled [indexed-constants.dxil] | --d3d12=disabled]");
    void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        fprintf(stderr, "%s\n", dlerror());
        return EXIT_FAILURE;
    }
    load_renderer(library);

    int cookie = 0;
    struct virgl_renderer_callbacks callbacks = { .version = 1 };
    require(renderer_init(&cookie, VIRGL_RENDERER_NEPTUNE | VIRGL_RENDERER_NO_VIRGL |
                                  VIRGL_RENDERER_RENDER_SERVER, &callbacks) == 0,
            "initialize render server");
    const char name[] = "macOpenVM Neptune benchmark";
    require(renderer_context_create_with_flags(context_id, VIRTGPU_DRM_CAPSET_NEPTUNE,
                                               sizeof(name) - 1, name) == 0,
            "create Neptune context");
    struct ring producer = create_ring(1);
    if (d3d12_enabled || d3d12_disabled) {
        check_d3d12(library, &producer, d3d12_enabled, argc == 4 ? argv[3] : NULL);
        destroy_ring(&producer);
        renderer_context_destroy(context_id);
        renderer_cleanup(&cookie);
        dlclose(library);
        return EXIT_SUCCESS;
    }
    struct ring peer = create_ring(2);

    // Releasing the null object is a defined transport no-op. Measure the CPU cost
    // of dispatch and ring bookkeeping without conflating it with Metal draws.
    struct npt_command_header batch[commands_per_batch];
    for (unsigned i = 0; i < commands_per_batch; i++) {
        batch[i] = (struct npt_command_header) {
            .cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_COM, NPT_TRANSPORT_COM_RELEASE),
            .cmd_size = sizeof(batch[i]),
        };
    }
    time_batches(&producer, "transport", batch, sizeof(batch), profile ? 240 : 9);
    check_wakes(&producer, &peer, batch);

    create_d3d_device(&producer);
    struct draw_command draws[commands_per_batch];
    for (unsigned i = 0; i < commands_per_batch; i++) {
        draws[i] = (struct draw_command) {
            .header = {
                .cmd_type = NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D11DeviceContext,
                                         NPT_METHOD_ID3D11DeviceContext_Draw),
                .cmd_size = sizeof(draws[i]),
                .object_id = draw_context_id,
            },
        };
    }
    // Zero vertices exercise decode, cached COM lookup, and DXMT dispatch.
    time_batches(&producer, "d3d11", draws, sizeof(draws), 9);
    check_ordered_release(&producer, draws[0], batch);
    destroy_ring(&peer);
    destroy_ring(&producer);
    renderer_context_destroy(context_id);
    renderer_cleanup(&cookie);
    dlclose(library);
    return EXIT_SUCCESS;
}
