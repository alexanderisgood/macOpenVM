// SPDX-License-Identifier: Apache-2.0
// Link with the full QEMU mvo-metal-readback.m before and after the shared
// memory copy patch. Prefix mvo_metal_* symbols in the baseline, then build
// this caller with ARC. Pass --pressure to add a concurrent Metal workload.
// Pass --rgb10 to check the experimental RGB10A2-to-BGRA8 transport path.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "mvo-metal-readback.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <stdatomic.h>
#include <dispatch/dispatch.h>

extern bool baseline_publish(void *, void *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
enum { COUNT = 96 };
static const uint8_t guard_byte = 0x5A;

static int compare(const void *a, const void *b) {
    uint64_t l = *(const uint64_t *)a, r = *(const uint64_t *)b;
    return (l > r) - (l < r);
}

typedef struct {
    unsigned width, height, x, y, outputWidth, outputHeight;
    bool linear, srgb;
    const char *name;
} Shape;

static bool trial(id<MTLDevice> dev, Shape c) {
    unsigned row = (c.width * 4 + 255) & ~255u;
    unsigned outRow = (c.outputWidth * 4 + 255) & ~255u;
    const NSUInteger offset = 2 * 16384, length = row * c.height;
    const NSUInteger outLength = outRow * c.outputHeight;
    id<MTLBuffer> backing = [dev newBufferWithLength:offset + length options:MTLResourceStorageModeShared];
    id<MTLBuffer> before = [dev newBufferWithLength:outLength + 16384 options:MTLResourceStorageModeShared];
    id<MTLBuffer> after = [dev newBufferWithLength:outLength + 16384 options:MTLResourceStorageModeShared];
    MTLPixelFormat format = c.srgb ? MTLPixelFormatBGRA8Unorm_sRGB : MTLPixelFormatBGRA8Unorm;
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
        width:c.width height:c.height mipmapped:NO];
    d.storageMode = MTLStorageModeShared;
    d.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> texture = c.linear ? [backing newTextureWithDescriptor:d offset:offset bytesPerRow:row] :
        [dev newTextureWithDescriptor:d];
    if (!backing || !before || !after || !texture) return false;
    uint8_t *pixels = (uint8_t *)backing.contents + offset;
    id<MTLBuffer> pattern = [dev newBufferWithLength:length options:MTLResourceStorageModeShared];
    if (!pattern) return false;
    uint8_t *expected = pattern.contents;
    for (NSUInteger i = 0; i < length; ++i)
        expected[i] = (uint8_t)((i * 37u ^ i / row) + i / 8192);
    id<MTLCommandQueue> producer = [dev newCommandQueue];
    id<MTLCommandBuffer> command = [producer commandBuffer];
    id<MTLBlitCommandEncoder> writer = [command blitCommandEncoder];
    if (!writer) return false;
    [writer copyFromBuffer:pattern sourceOffset:0 toBuffer:backing destinationOffset:offset size:length];
    [writer endEncoding];
    [command commit];
    [command waitUntilCompleted];
    if (command.status != MTLCommandBufferStatusCompleted || memcmp(pixels, expected, length))
        return false;
    if (!c.linear) {
        [texture replaceRegion:MTLRegionMake2D(0, 0, c.width, c.height) mipmapLevel:0
            withBytes:pixels bytesPerRow:row];
    }
    uint64_t samples[2][COUNT] = {};
    unsigned reps = c.outputWidth > 1000 ? COUNT + 8 : 1;
    for (unsigned n = 0; n < reps; ++n) {
        @autoreleasepool {
            if (c.linear) {
                pixels[c.y * row + c.x * 4] += 1;
                expected[c.y * row + c.x * 4] += 1;
            }
            for (unsigned j = 0; j < 2; ++j) {
                const unsigned which = (n + j) % 2;
                id<MTLBuffer> output = which ? after : before;
                memset(output.contents, guard_byte, output.length);
                const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                bool ok = (which ? mvo_metal_publish : baseline_publish)(
                    (__bridge void *)texture, (__bridge void *)output, outRow,
                    c.outputWidth, c.outputHeight, c.x, c.y);
                if (!ok) return false;
                if (n >= 8) samples[which][n - 8] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
            }
            if (memcmp(before.contents, after.contents, after.length)) return false;
        }
    }
    const uint8_t *shown = after.contents;
    for (unsigned y = 0; y < c.outputHeight; ++y) {
        if (memcmp(shown + y * outRow, expected + (y + c.y) * row + c.x * 4, c.outputWidth * 4)) return false;
        for (unsigned pad = c.outputWidth * 4; pad < outRow; pad++)
            if (shown[y * outRow + pad] != guard_byte) return false;
    }
    for (unsigned i = 0; i < 16384; ++i)
        if (shown[outLength + i] != guard_byte) return false;
    if (reps > 1) {
        for (unsigned k = 0; k < 2; ++k) qsort(samples[k], COUNT, sizeof(uint64_t), compare);
        printf("%s exact baseline/patched p50=%.3f/%.3fms p95=%.3f/%.3fms\n", c.name,
            samples[0][COUNT/2]/1e6, samples[1][COUNT/2]/1e6, samples[0][91]/1e6, samples[1][91]/1e6);
    } else {
        printf("%s exact, padding and trailing bytes preserved\n", c.name);
    }
    return true;
}

static bool checkRGB10(id<MTLDevice> device, Shape shape) {
    const NSUInteger stride = (shape.width * 4u + 255u) & ~255u;
    const NSUInteger outStride = (shape.outputWidth * 4u + 255u) & ~255u;
    const NSUInteger offset = 16384;
    const NSUInteger outputBytes = outStride * shape.outputHeight;
    id<MTLBuffer> source = [device newBufferWithLength:offset + stride * shape.height
                                               options:MTLResourceStorageModeShared];
    id<MTLBuffer> output = [device newBufferWithLength:outputBytes + 16384
                                               options:MTLResourceStorageModeShared];
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGB10A2Unorm
                                        width:shape.width height:shape.height mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> texture = shape.linear ? [source newTextureWithDescriptor:desc offset:offset bytesPerRow:stride] :
                                          [device newTextureWithDescriptor:desc];
    if (!source || !output || !texture) return false;

    uint8_t *src = (uint8_t *)source.contents + offset;
    for (unsigned y = 0; y < shape.height; ++y) {
        uint32_t *row = (uint32_t *)(src + y * stride);
        for (unsigned x = 0; x < shape.width; ++x) {
            uint32_t r = (x + y * 13u) % 1024u;
            uint32_t g = (x * 11u + y * 3u) % 1024u;
            uint32_t b = (x * 5u + y * 7u) % 1024u;
            uint32_t a = (x + y) % 4u;
            row[x] = r | (g << 10) | (b << 20) | (a << 30);
        }
    }
    if (!shape.linear) {
        [texture replaceRegion:MTLRegionMake2D(0, 0, shape.width, shape.height) mipmapLevel:0
                     withBytes:src bytesPerRow:stride];
    }

    void *metalTexture = (__bridge void *)texture;
    void *metalBuffer = (__bridge void *)output;
    uint8_t *dst = output.contents;
    memset(dst, guard_byte, output.length);
    if (!mvo_metal_publish(metalTexture, metalBuffer, (uint32_t)outStride,
                           shape.outputWidth, shape.outputHeight, shape.x, shape.y))
        return false;
    for (unsigned y = 0; y < shape.outputHeight; ++y) {
        const uint32_t *input = (const uint32_t *)(src + (y + shape.y) * stride) + shape.x;
        const uint8_t *result = dst + y * outStride;
        for (unsigned x = 0; x < shape.outputWidth; ++x) {
            uint32_t sample = input[x];
            uint8_t expected[] = {
                (uint8_t)lround(((sample >> 20) & 1023u) / 1023.0 * 255.0),
                (uint8_t)lround(((sample >> 10) & 1023u) / 1023.0 * 255.0),
                (uint8_t)lround((sample & 1023u) / 1023.0 * 255.0),
                (uint8_t)((sample >> 30) * 85u)
            };
            if (memcmp(result + x * 4u, expected, sizeof(expected))) return false;
        }
        for (NSUInteger i = shape.outputWidth * 4u; i < outStride; ++i)
            if (result[i] != guard_byte) return false;
    }
    for (NSUInteger i = outputBytes; i < output.length; ++i)
        if (dst[i] != guard_byte) return false;
    if (shape.outputWidth > 1000) {
        uint64_t samples[COUNT];
        for (unsigned i = 0; i < COUNT; ++i) {
            const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            if (!mvo_metal_publish(metalTexture, metalBuffer, (uint32_t)outStride,
                                   shape.outputWidth, shape.outputHeight, shape.x, shape.y)) return false;
            samples[i] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
        }
        qsort(samples, COUNT, sizeof(uint64_t), compare);
        printf("%s exact, p50=%.3fms p95=%.3fms\n", shape.name, samples[COUNT/2] / 1e6, samples[91] / 1e6);
    } else {
        printf("%s exact, padding and trailing bytes preserved\n", shape.name);
    }
    return true;
}

static bool checkRGB10Render(id<MTLDevice> device) {
    const uint32_t size = 16;
    MTLTextureDescriptor *description = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGB10A2Unorm
                                                                width:size height:size mipmapped:NO];
    description.storageMode = MTLStorageModeShared;
    description.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> texture = [device newTextureWithDescriptor:description];
    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (!texture || !queue) return false;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0.875, 0.25, 0.625, 1.0 / 3.0);
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
    if (!encoder) return false;
    [encoder endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    uint8_t pixels[16 * 16 * 4];
    const uint8_t expected[] = {159, 64, 223, 85};
    if (commands.status != MTLCommandBufferStatusCompleted ||
        !mvo_metal_copy((__bridge void *)texture, pixels, size * 4, size, size, 0, 0)) return false;
    for (uint32_t i = 0; i < size * size; ++i)
        if (memcmp(pixels + i * 4, expected, sizeof(expected))) return false;
    puts("RGB10 Metal render target preserves channel order, rounding and alpha");
    return true;
}

static atomic_bool stop_pressure;
static atomic_uint pressure_completed;

static bool start_pressure(id<MTLDevice> device, dispatch_group_t group) {
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLBuffer> target = [device newBufferWithLength:1024 * 1024 * sizeof(float)
                                            options:MTLResourceStorageModePrivate];
    id<MTLLibrary> shaders = [device newLibraryWithSource:
        @"#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void contend(device float *out [[buffer(0)]], uint i [[thread_position_in_grid]]) {"
        "float x = float(i % 1021) / 1021; for (ushort n = 0; n < 512; ++n)"
        " x = fma(x, x, 0.000013); out[i] = x; }"
        options:nil error:NULL];
    id<MTLFunction> function = [shaders newFunctionWithName:@"contend"];
    if (!queue || !target || !function) return false;
    id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:function
                                                                                error:NULL];
    if (!pipeline) return false;
    dispatch_semaphore_t started = dispatch_semaphore_create(0);
    dispatch_group_async(group, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        while (!atomic_load(&stop_pressure)) {
            @autoreleasepool {
                id<MTLCommandBuffer> command = [queue commandBuffer];
                id<MTLComputeCommandEncoder> encoder = [command computeCommandEncoder];
                [encoder setComputePipelineState:pipeline];
                [encoder setBuffer:target offset:0 atIndex:0];
                [encoder dispatchThreads:MTLSizeMake(1024 * 1024, 1, 1)
                   threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
                [encoder endEncoding];
                [command commit];
                [command waitUntilCompleted];
                if (command.status != MTLCommandBufferStatusCompleted) break;
                if (atomic_fetch_add(&pressure_completed, 1) == 0)
                    dispatch_semaphore_signal(started);
            }
        }
    });
    return dispatch_semaphore_wait(started, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)) == 0;
}

int main(int argc, char *argv[]) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) return 2;
        if (argc == 2 && !strcmp(argv[1], "--rgb10")) {
            if (!checkRGB10Render(dev)) return 1;
            const Shape rgb10[] = {
                {193, 128, 29, 17, 129, 64, true, false, "RGB10 linear crop"},
                {193, 128, 29, 17, 129, 64, false, false, "RGB10 raster fallback crop"},
                {3456, 2234, 0, 0, 3456, 2234, true, false, "RGB10 native-size desktop"},
            };
            for (unsigned index = 0; index < sizeof(rgb10) / sizeof(rgb10[0]); ++index) {
                @autoreleasepool {
                    if (!checkRGB10(dev, rgb10[index])) {
                        fprintf(stderr, "failed: %s\n", rgb10[index].name);
                        return 1;
                    }
                }
            }
            return 0;
        }
        bool pressure = argc == 2 && !strcmp(argv[1], "--pressure");
        if (argc != (pressure ? 2 : 1)) return 2;
        dispatch_group_t group = dispatch_group_create();
        if (pressure && !start_pressure(dev, group)) {
            atomic_store(&stop_pressure, true);
            dispatch_group_wait(group, DISPATCH_TIME_FOREVER);
            return 3;
        }
        bool passed = true;
        const Shape cases[] = {
            {1920, 1200, 0, 0, 1920, 1200, true, false, "1920x1200"},
            {2880, 1800, 0, 0, 2880, 1800, true, false, "2880x1800"},
            {3456, 2168, 0, 0, 3456, 2168, true, false, "3456x2168"},
            {3840, 2160, 0, 0, 3840, 2160, true, false, "3840x2160"},
            {128, 128, 0, 11, 128, 64, true, true, "sRGB nonzero buffer and vertical offsets"},
            {129, 128, 0, 0, 129, 64, true, false, "padded linear rows"},
            {192, 128, 32, 17, 128, 64, true, false, "cropped linear rows"},
            {128, 128, 0, 0, 128, 64, false, false, "standalone texture"},
        };
        for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
            @autoreleasepool {
                if (!trial(dev, cases[i])) {
                    fprintf(stderr, "failed: %s\n", cases[i].name);
                    passed = false;
                    break;
                }
            }
        }
        atomic_store(&stop_pressure, true);
        dispatch_group_wait(group, DISPATCH_TIME_FOREVER);
        if (pressure) printf("Concurrent GPU commands completed: %u\n", atomic_load(&pressure_completed));
        return passed ? 0 : 1;
    }
}
