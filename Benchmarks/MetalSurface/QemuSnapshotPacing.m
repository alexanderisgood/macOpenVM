// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise the real QEMU Metal producer and the frame socket under reader pressure.
#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "ui/mvo-shared-frame.h"
#include "ui/mvo-metal-readback.h"
#include "SharedFrameWire.h"
#import <Metal/Metal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/un.h>

enum { sample_count = 32 };
static unsigned width = 2880, height = 1800, stride = 2880 * 4;
static const uint64_t interval_ns = 8333333;

typedef struct {
    int socket;
    MVOSharedFrameReceive receiver;
    MVOSharedFrameHeader request;
    const uint8_t *slots[MVO_SF_LEASED_SLOTS];
    uint32_t count, mapped;
} Consumer;

static void send_packet(Consumer *consumer, MVOSharedFrameHeader packet, uint32_t kind)
{
    uint8_t bytes[MVO_SF_BYTES];
    packet.kind = kind;
    mvo_sf_encode(&packet, bytes);
    g_assert_cmpint(send(consumer->socket, bytes, sizeof(bytes), 0), ==, sizeof(bytes));
}

static bool receive(Consumer *consumer, MVOSharedFrameHeader *header, uint32_t kind)
{
    for (unsigned i = 0; i < 8; ++i) {
        main_loop_wait(true);
        int code = mvo_sf_receive(consumer->socket, &consumer->receiver);
        g_assert_cmpint(code, >=, 0);
        if (code == 1) {
            g_assert_true(mvo_sf_decode(consumer->receiver.bytes, header));
            g_assert_cmpuint(header->kind, ==, kind);
            if (kind == MVO_SF_ATTACH) {
                consumer->count = header->slot;
                consumer->mapped = header->mapped_bytes;
                g_assert_true(consumer->count == MVO_SF_SNAPSHOT_SLOTS ||
                              consumer->count == MVO_SF_LEASED_SLOTS);
                g_assert_cmpuint(consumer->receiver.descriptor_count, ==, consumer->count);
                for (unsigned slot = 0; slot < consumer->count; ++slot) {
                    int fd = mvo_sf_take_descriptor(&consumer->receiver, slot);
                    g_assert_true(mvo_sf_is_readonly_shared_memory(fd, consumer->mapped));
                    const void *map = mmap(NULL, consumer->mapped, PROT_READ, MAP_SHARED, fd, 0);
                    close(fd);
                    g_assert_true(map != MAP_FAILED);
                    consumer->slots[slot] = map;
                }
            } else {
                g_assert_cmpuint(consumer->receiver.descriptor_count, ==, 0);
            }
            mvo_sf_receive_clear(&consumer->receiver);
            return true;
        }
    }
    return false;
}

static void next(Consumer *consumer, MVOSharedFrameHeader acknowledged)
{
    send_packet(consumer, acknowledged, MVO_SF_ACK);
    send_packet(consumer, consumer->request, MVO_SF_REQUEST);
    main_loop_wait(true);
}

static void check_pixels(const Consumer *consumer, MVOSharedFrameHeader frame, uint8_t value)
{
    g_assert_cmpuint(frame.slot, <, consumer->count);
    g_assert_cmpuint(frame.width, ==, width);
    g_assert_cmpuint(frame.height, ==, height);
    g_assert_cmpuint(frame.row_bytes, ==, stride);
    const uint8_t *pixels = consumer->slots[frame.slot];
    for (unsigned y = 0; y < height; y += 7) {
        g_assert_cmpuint(pixels[y * stride], ==, value);
        g_assert_cmpuint(pixels[y * stride + stride - 1], ==, value);
    }
    g_assert_cmpuint(pixels[stride * height - 1], ==, value);
}

static uint64_t now(void)
{
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static void wait_until(uint64_t deadline)
{
    uint64_t current = now();
    if (current < deadline) {
        g_usleep((deadline - current + 999) / 1000);
    }
}

static void paint(MVOSharedFrameServer *server, int *owner, id<MTLTexture> texture,
                  void *shared_bytes, uint8_t value)
{
    memset(shared_bytes, value, stride * height);
    g_assert_true(mvo_shared_frame_render(server, owner, 0, texture,
                                          width, height, 0, 0, NULL));
}

static int ascending(const void *left, const void *right)
{
    uint64_t a = *(const uint64_t *)left, b = *(const uint64_t *)right;
    return (a > b) - (a < b);
}

// The desktop fixture links the actual producer with these two calls counted.
// Count bytes written into shared slots, independent of CPU or GPU cache traffic.
static unsigned requested_copies, early_copies;
__typeof__(mvo_metal_publish) fixture_metal_publish;
__typeof__(mvo_metal_publish_cpu) fixture_metal_publish_cpu;
bool fixture_metal_publish(void *texture, void *buffer, uint32_t pitch,
                           uint32_t w, uint32_t h, uint32_t x, uint32_t y)
{
    bool copied = mvo_metal_publish(texture, buffer, pitch, w, h, x, y);
    requested_copies += copied;
    return copied;
}

bool fixture_metal_publish_cpu(void *texture, void *buffer, uint32_t pitch,
                               uint32_t w, uint32_t h, uint32_t x, uint32_t y)
{
    bool copied = mvo_metal_publish_cpu(texture, buffer, pitch, w, h, x, y);
    early_copies += copied;
    return copied;
}

static double cpu_seconds(void)
{
    struct rusage usage;
    g_assert_cmpint(getrusage(RUSAGE_SELF, &usage), ==, 0);
    return usage.ru_utime.tv_sec + usage.ru_stime.tv_sec +
        (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1e6;
}

static void measure_desktop(MVOSharedFrameServer *server, int *owner, Consumer *consumer,
                            MVOSharedFrameHeader *current, id<MTLTexture> source,
                            const char *label, unsigned reader_interval, unsigned flushes)
{
    // Start each mode with a real direct frame. Idle readers must not time out
    // while the paced writer is waiting for the next simulated refresh.
    next(consumer, *current);
    if (receive(consumer, current, MVO_SF_FRAME)) {
        next(consumer, *current);
    }
    g_assert_true(mvo_shared_frame_render(server, owner, 0, source, width, height, 0, 0, NULL));
    g_assert_true(receive(consumer, current, MVO_SF_FRAME));
    requested_copies = early_copies = 0;
    enum { ticks = 120 };
    uint64_t draw_gaps[ticks], previous = now(), started = previous;
    double cpu_start = cpu_seconds();
    unsigned delivered = 0;
    bool waiting = false;
    for (unsigned tick = 1; tick <= ticks; tick++) {
        wait_until(started + tick * interval_ns);
        bool read_tick = tick % reader_interval == 0;
        if (read_tick && !waiting) {
            next(consumer, *current);
            waiting = true;
        }
        for (unsigned i = 0; i < flushes; i++) {
            g_assert_true(mvo_shared_frame_render(server, owner, 0, source,
                                                  width, height, 0, 0, NULL));
        }
        if (read_tick && receive(consumer, current, MVO_SF_FRAME)) {
            uint64_t arrived = now();
            draw_gaps[delivered++] = arrived - previous;
            previous = arrived;
            waiting = false;
        }
    }
    double elapsed = (now() - started) / 1e9, cpu = cpu_seconds() - cpu_start;
    g_assert_cmpuint(delivered, >, 0);
    qsort(draw_gaps, delivered, sizeof(uint64_t), ascending);
    printf("desktop mode=%s flushes=%u received=%u fps=%.3f mean_ms=%.3f "
           "p95_ms=%.3f cpu_ms=%.3f requested_copies=%u early_copies=%u\n",
           label, ticks * flushes, delivered, delivered / elapsed,
           elapsed * 1e3 / delivered, draw_gaps[(delivered * 95 - 1) / 100] / 1e6,
           cpu * 1e3, requested_copies, early_copies);
    if (waiting) {
        g_assert_true(mvo_shared_frame_render(server, owner, 0, source,
                                              width, height, 0, 0, NULL));
        g_assert_true(receive(consumer, current, MVO_SF_FRAME));
    }
}

int main(int argc, char **argv)
{
    const bool require_buffered = argc == 3 && strcmp(argv[2], "--expect-buffered") == 0;
    const bool desktop = argc == 3 && strcmp(argv[2], "--desktop-120hz") == 0;
    g_assert_true(argc == 2 || require_buffered || desktop);
    if (desktop) {
        width = 3456;
        height = 2168;
        stride = width * 4;
    }
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        g_assert_nonnull(device);
        g_assert_true(device.hasUnifiedMemory);
        id<MTLBuffer> buffer = [device newBufferWithLength:stride * height
                                                  options:MTLResourceStorageModeShared];
        MTLTextureDescriptor *descriptor = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
            width:width height:height mipmapped:NO];
        descriptor.storageMode = MTLStorageModeShared;
        descriptor.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> texture = [buffer newTextureWithDescriptor:descriptor
                                                         offset:0 bytesPerRow:stride];
        g_assert_nonnull(texture);
        void *shared_bytes = buffer.contents;
        g_assert_nonnull(shared_bytes);

        qemu_init_main_loop(&error_abort);
        MVOSharedFrameServer *server = mvo_shared_frame_new(argv[1], &error_abort);
        g_assert_nonnull(server);
        int owner = 0;
        g_autofree void *raster = g_malloc0(stride * height);
        mvo_shared_frame_update(server, &owner, 0, raster, width, height, stride);

        Consumer consumer = {.socket = socket(AF_UNIX, SOCK_STREAM, 0)};
        g_assert_cmpint(consumer.socket, >=, 0);
        struct sockaddr_un address = {.sun_len = sizeof(address), .sun_family = AF_UNIX};
        g_assert_cmpuint(g_strlcpy(address.sun_path, argv[1], sizeof(address.sun_path)),
                         <, sizeof(address.sun_path));
        g_assert_cmpint(connect(consumer.socket, (struct sockaddr *)&address, sizeof(address)), ==, 0);
        mvo_sf_receive_init(&consumer.receiver);
        MVOSharedFrameHeader ready, attached, current;
        g_assert_true(receive(&consumer, &ready, MVO_SF_READY));
        memcpy(consumer.request.epoch, ready.epoch, sizeof(ready.epoch));
        send_packet(&consumer, consumer.request, MVO_SF_REQUEST);
        g_assert_true(receive(&consumer, &attached, MVO_SF_ATTACH));
        send_packet(&consumer, attached, MVO_SF_ACK);
        g_assert_true(receive(&consumer, &current, MVO_SF_FRAME));

        if (desktop) {
            memset(shared_bytes, 7, stride * height);
            id<MTLTexture> tiled = [device newTextureWithDescriptor:descriptor];
            g_assert_nonnull(tiled);
            g_assert_null(tiled.buffer);
            [tiled replaceRegion:MTLRegionMake2D(0, 0, width, height)
                      mipmapLevel:0 withBytes:shared_bytes bytesPerRow:stride];
            measure_desktop(server, &owner, &consumer, &current, texture, "linear120", 1, 1);
            measure_desktop(server, &owner, &consumer, &current, texture, "linear60", 2, 1);
            measure_desktop(server, &owner, &consumer, &current, texture, "burst120", 1, 3);
            measure_desktop(server, &owner, &consumer, &current, tiled, "tiled120", 1, 1);
            measure_desktop(server, &owner, &consumer, &current, tiled, "tiled60", 2, 1);
            [tiled release];
        } else {
            uint64_t timings[sample_count] = {0};
            unsigned buffered = 0;
            uint8_t current_value = 0;
            uint64_t throughput_start = now();
            for (unsigned i = 0; i < sample_count; ++i) {
                next(&consumer, current);
                const uint8_t first_value = 4 * i + 1, early_value = first_value + 1;
                const uint8_t later_value = first_value + 2;
                paint(server, &owner, texture, shared_bytes, first_value);
                MVOSharedFrameHeader first, result;
                g_assert_true(receive(&consumer, &first, MVO_SF_FRAME));
                uint64_t received_first = now();
                // 120 Hz producer. Deliberately keep the previous slot borrowed
                // through the next flush, as a busy compositor may do.
                wait_until(received_first + interval_ns);
                paint(server, &owner, texture, shared_bytes, early_value);
                wait_until(received_first + 10000000);
                check_pixels(&consumer, current, current_value);
                check_pixels(&consumer, first, first_value);
                // The GPU producer may reuse its own backing as soon as flush returns.
                memset(shared_bytes, later_value, stride * height);
                uint64_t ack_start = now();
                next(&consumer, first);
                bool immediate = receive(&consumer, &result, MVO_SF_FRAME);
                if (immediate) {
                    ++buffered;
                } else {
                    wait_until(received_first + 2 * interval_ns);
                    paint(server, &owner, texture, shared_bytes, later_value);
                    g_assert_true(receive(&consumer, &result, MVO_SF_FRAME));
                }
                timings[i] = now() - ack_start;
                current_value = immediate ? early_value : later_value;
                check_pixels(&consumer, result, current_value);
                check_pixels(&consumer, first, first_value);
                current = result;
            }
            double frames_per_second = (2.0 * sample_count * 1e9) / (now() - throughput_start);

            // No further flush follows this desktop change. The guest may reuse
            // its source as soon as the flush returns. Delay the reader past 33 ms.
            next(&consumer, current);
            paint(server, &owner, texture, shared_bytes, 250);
            MVOSharedFrameHeader held_final, terminal;
            g_assert_true(receive(&consumer, &held_final, MVO_SF_FRAME));
            paint(server, &owner, texture, shared_bytes, 251);
            memset(shared_bytes, 252, stride * height);
            g_usleep(50000);
            uint64_t terminal_start = now();
            next(&consumer, held_final);
            bool delivered_terminal = receive(&consumer, &terminal, MVO_SF_FRAME);
            if (delivered_terminal) {
                printf("Final frame after 50 ms idle: delivered in %.3f ms\n",
                       (now() - terminal_start) / 1e6);
                check_pixels(&consumer, terminal, 251);
                current = terminal;
                current_value = 251;
            } else {
                puts("Final frame after 50 ms idle: missing");
                // Continue comparison against older producers that lost this flush.
                paint(server, &owner, texture, shared_bytes, 252);
                g_assert_true(receive(&consumer, &current, MVO_SF_FRAME));
                current_value = 252;
            }
            check_pixels(&consumer, held_final, 250);

            if (require_buffered) {
                g_assert_cmpuint(buffered, ==, sample_count);
                g_assert_true(delivered_terminal);
                // Keep both consumer slots borrowed through several flushes at
                // roughly 75 Hz. The spare slot should contain the latest frame
                // even though the first buffered frame has already expired.
                next(&consumer, current);
                paint(server, &owner, texture, shared_bytes, 130);
                MVOSharedFrameHeader held, latest;
                g_assert_true(receive(&consumer, &held, MVO_SF_FRAME));
                for (uint8_t value = 131; value <= 135; ++value) {
                    g_usleep(13000);
                    paint(server, &owner, texture, shared_bytes, value);
                }
                check_pixels(&consumer, current, current_value);
                check_pixels(&consumer, held, 130);
                memset(shared_bytes, 136, stride * height);
                uint64_t catchup_start = now();
                next(&consumer, held);
                g_assert_true(receive(&consumer, &latest, MVO_SF_FRAME));
                printf("Delayed ACK catch-up: %.3f ms\n", (now() - catchup_start) / 1e6);
                check_pixels(&consumer, latest, 135);
                check_pixels(&consumer, held, 130);
                current = latest;

                // A raster refresh produced after a buffered Metal frame wins.
                MVOSharedFrameHeader fresh;
                next(&consumer, current);
                g_assert_false(receive(&consumer, &fresh, MVO_SF_FRAME));
                paint(server, &owner, texture, shared_bytes, 170);
                g_assert_true(receive(&consumer, &current, MVO_SF_FRAME));
                paint(server, &owner, texture, shared_bytes, 171);
                memset(raster, 172, stride * height);
                mvo_shared_frame_update(server, &owner, 0, raster, width, height, stride);
                next(&consumer, current);
                g_assert_true(receive(&consumer, &fresh, MVO_SF_FRAME));
                check_pixels(&consumer, fresh, 172);

                // A later tiled flush supersedes this early snapshot even when
                // it cannot be copied early. Keep the normal staleness limit.
                paint(server, &owner, texture, shared_bytes, 173);
                id<MTLTexture> tiled = [device newTextureWithDescriptor:descriptor];
                g_assert_nonnull(tiled);
                g_assert_null(tiled.buffer);
                memset(raster, 174, stride * height);
                [tiled replaceRegion:MTLRegionMake2D(0, 0, width, height)
                          mipmapLevel:0 withBytes:raster bytesPerRow:stride];
                g_assert_true(mvo_shared_frame_render(server, &owner, 0, tiled,
                                                       width, height, 0, 0, NULL));
                g_usleep(50000);
                next(&consumer, fresh);
                g_assert_false(receive(&consumer, &current, MVO_SF_FRAME));
                g_assert_true(mvo_shared_frame_render(server, &owner, 0, tiled,
                                                       width, height, 0, 0, NULL));
                g_assert_true(receive(&consumer, &current, MVO_SF_FRAME));
                check_pixels(&consumer, current, 174);
                [tiled release];
            }

            qsort(timings, sample_count, sizeof(uint64_t), ascending);
            printf("120Hz %ux%u immediate=%u/%u slots=%u p50_ms=%.3f p95_ms=%.3f delivered_fps=%.3f\n",
                   width, height, buffered, sample_count, consumer.count,
                   timings[sample_count / 2] / 1e6, timings[30] / 1e6, frames_per_second);
        }

        close(consumer.socket);
        main_loop_wait(true);
        mvo_sf_receive_clear(&consumer.receiver);
        for (unsigned i = 0; i < consumer.count; ++i) {
            munmap((void *)consumer.slots[i], consumer.mapped);
        }
        g_assert_cmpint(unlink(argv[1]), ==, 0);
        [texture release];
        [buffer release];

    }
    return 0;
}
