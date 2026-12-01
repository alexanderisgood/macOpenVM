// SPDX-License-Identifier: Apache-2.0
/* Native Metal control for a full-resolution procedural texture workload. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { texture_edge = 256, output_width = 3456, output_height = 2234, sample_frames = 50 };

static const char source[] =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "vertex float4 vertexMain(uint index [[vertex_id]]) {\n"
    "  float2 point = float2((index << 1) & 2, index & 2);\n"
    "  return float4(point * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "}\n"
    "fragment float4 pixelMain(float4 position [[position]],\n"
    "  texture2d<uint, access::read> source [[texture(0)]],\n"
    "  constant uint2 &parameters [[buffer(0)]]) {\n"
    "  uint2 pixel = uint2(position.xy);\n"
    "  uint frame = parameters.x;\n"
    "  uint3 sum = uint3(0);\n"
    "  for (uint tap = 0; tap < parameters.y; ++tap) {\n"
    "    uint2 offset = uint2(frame * 13 + tap * 17, frame * 7 + tap * 29);\n"
    "    sum += source.read((pixel + offset) & 255).xyz ^ ((tap * 17 + frame) ^ 167);\n"
    "  }\n"
    "  return float4(float3((sum + uint3(pixel, pixel.x + pixel.y)) & 255) / 255.0, 1);\n"
    "}\n";

struct Target {
    id<MTLRenderPipelineState> pipeline;
    id<MTLCommandQueue> queue;
    id<MTLTexture> source;
    id<MTLTexture> output;
};

static uint32_t expected(unsigned x, unsigned y, unsigned frame, unsigned taps) {
    unsigned result[3] = {x, y, x + y};
    for (unsigned tap = 0; tap < taps; ++tap) {
        unsigned u = (x + frame * 13 + tap * 17) & 255;
        unsigned v = (y + frame * 7 + tap * 29) & 255;
        unsigned mask = (tap * 17 + frame) ^ 167;
        result[0] += u ^ mask;
        result[1] += v ^ mask;
        result[2] += (u ^ v) ^ mask;
    }
    return (result[2] & 255) | (result[1] & 255) << 8 | (result[0] & 255) << 16 | 0xff000000;
}

static id<MTLCommandBuffer> encode(const struct Target *target, uint32_t frame, uint32_t taps,
                                   id<MTLCounterSampleBuffer> sampling) {
    id<MTLCommandBuffer> command = [target->queue commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target->output;
    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    if (sampling) {
        MTLRenderPassSampleBufferAttachmentDescriptor *counters = pass.sampleBufferAttachments[0];
        counters.sampleBuffer = sampling;
        counters.startOfVertexSampleIndex = 0;
        counters.endOfVertexSampleIndex = MTLCounterDontSample;
        counters.startOfFragmentSampleIndex = MTLCounterDontSample;
        counters.endOfFragmentSampleIndex = 1;
    }
    id<MTLRenderCommandEncoder> draw = [command renderCommandEncoderWithDescriptor:pass];
    if (!draw) return nil;
    const uint32_t words[] = {frame, taps};
    [draw setRenderPipelineState:target->pipeline];
    [draw setFragmentTexture:target->source atIndex:0];
    [draw setFragmentBytes:words length:sizeof(words) atIndex:0];
    [draw drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [draw endEncoding];
    return command;
}

static bool verify(const struct Target *target, id<MTLDevice> device, uint32_t frame, uint32_t taps) {
    const NSUInteger points[][2] = {{0, 0}, {96, 96}, {128, 160}, {160, 240},
                                    {1730, 1117}, {3455, 2233}};
    const size_t count = sizeof(points) / sizeof(points[0]);
    id<MTLBuffer> results = [device newBufferWithLength:count * 256 options:MTLResourceStorageModeShared];
    if (!results) return false;
    id<MTLCommandBuffer> command = encode(target, frame, taps, nil);
    id<MTLBlitCommandEncoder> copy = [command blitCommandEncoder];
    if (!copy) return false;
    for (size_t i = 0; i < count; ++i) {
        [copy copyFromTexture:target->output sourceSlice:0 sourceLevel:0
                 sourceOrigin:MTLOriginMake(points[i][0], points[i][1], 0)
                   sourceSize:MTLSizeMake(1, 1, 1) toBuffer:results destinationOffset:i * 256
       destinationBytesPerRow:256 destinationBytesPerImage:256];
    }
    [copy endEncoding];
    [command commit];
    [command waitUntilCompleted];
    if (command.status != MTLCommandBufferStatusCompleted) return false;
    const uint32_t *observed = results.contents;
    for (size_t i = 0; i < count; ++i) {
        const uint32_t value = expected((unsigned)points[i][0], (unsigned)points[i][1], frame, taps);
        if (observed[i * 64] != value) {
            fprintf(stderr, "frame=%u taps=%u pixel=%zu actual=%08x expected=%08x\n",
                    frame, taps, i, observed[i * 64], value);
            return false;
        }
    }
    return true;
}

static int measure(const struct Target *target, id<MTLDevice> device, uint32_t taps) {
    if (!verify(target, device, 3, taps) || !verify(target, device, 19, taps)) return 1;
    for (unsigned index = 0; index < sample_frames + 12; ++index) {
        @autoreleasepool {
            id<MTLCommandBuffer> command = encode(target, index, taps, nil);
            [command commit];
            [command waitUntilCompleted];
            const CFTimeInterval seconds = command.GPUEndTime - command.GPUStartTime;
            if (command.status != MTLCommandBufferStatusCompleted || !isfinite(seconds) || seconds <= 0) {
                fprintf(stderr, "Metal work or timing failed at frame %u\n", index);
                return 1;
            }
            if (index >= 12) printf("taps=%u gpuMs=%.6f\n", taps, seconds * 1000);
        }
    }
    return 0;
}

static int compare_timestamp_counters(const struct Target *target, id<MTLDevice> device) {
    if (![device supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary]) return 2;
    MTLCounterSampleBufferDescriptor *descriptor = [[MTLCounterSampleBufferDescriptor alloc] init];
    for (id<MTLCounterSet> counters in device.counterSets) {
        if ([counters.name isEqualToString:MTLCommonCounterSetTimestamp]) {
            descriptor.counterSet = counters;
            break;
        }
    }
    if (!descriptor.counterSet) return 2;
    descriptor.storageMode = MTLStorageModeShared;
    descriptor.sampleCount = 2;
    NSError *error = nil;
    id<MTLCounterSampleBuffer> counter_buffer = [device newCounterSampleBufferWithDescriptor:descriptor
                                                                                       error:&error];
    if (!counter_buffer) {
        fprintf(stderr, "%s\n", error.localizedDescription.UTF8String);
        return 1;
    }
    const unsigned tap_counts[] = {1, 4, 16};
    for (size_t pass = 0; pass < sizeof(tap_counts) / sizeof(tap_counts[0]); ++pass) {
        const unsigned taps = tap_counts[pass];
        if (!verify(target, device, 3, taps) || !verify(target, device, 19, taps)) return 1;
        for (unsigned frame = 0; frame < sample_frames + 12; ++frame) {
            @autoreleasepool {
                id<MTLCommandBuffer> command = encode(target, frame, taps, counter_buffer);
                if (!command) return 1;
                MTLTimestamp cpu_before, gpu_before, cpu_after, gpu_after;
                [device sampleTimestamps:&cpu_before gpuTimestamp:&gpu_before];
                [command commit];
                [command waitUntilCompleted];
                [device sampleTimestamps:&cpu_after gpuTimestamp:&gpu_after];
                NSData *result = [counter_buffer resolveCounterRange:NSMakeRange(0, 2)];
                if (command.status != MTLCommandBufferStatusCompleted || result.length != 2 * sizeof(MTLCounterResultTimestamp)
                    || cpu_after <= cpu_before || gpu_after <= gpu_before) return 1;
                const MTLCounterResultTimestamp *samples = result.bytes;
                uint64_t begin = samples[0].timestamp, end = samples[1].timestamp;
                if (begin == MTLCounterErrorValue || end == MTLCounterErrorValue || end <= begin) return 1;
                // Metal returns CPU timestamps in nanoseconds.
                double cpu_ns = (double)(cpu_after - cpu_before);
                double counter_ns = (double)(end - begin) * cpu_ns / (double)(gpu_after - gpu_before);
                double command_ms = (command.GPUEndTime - command.GPUStartTime) * 1000.0;
                if (!isfinite(command_ms) || command_ms <= 0 || !isfinite(counter_ns) || counter_ns <= 0) return 1;
                if (frame >= 12)
                    printf("taps=%u stageCounterMs=%.6f commandBufferMs=%.6f\n",
                           taps, counter_ns / 1000000.0, command_ms);
            }
        }
    }
    return 0;
}

int main(int argc, char **argv) {
    const bool gather_counters = argc == 2 && strcmp(argv[1], "--stage-timestamps") == 0;
    if (argc != 1 && !gather_counters) return 2;
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device || !device.hasUnifiedMemory) return 2;
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:@(source) options:nil error:&error];
        if (!library) {
            fprintf(stderr, "%s\n", error.localizedDescription.UTF8String);
            return 1;
        }
        MTLRenderPipelineDescriptor *descriptor = [[MTLRenderPipelineDescriptor alloc] init];
        descriptor.vertexFunction = [library newFunctionWithName:@"vertexMain"];
        descriptor.fragmentFunction = [library newFunctionWithName:@"pixelMain"];
        descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
        if (!pipeline) return 1;
        MTLTextureDescriptor *input_info = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:
            MTLPixelFormatRGBA8Uint width:texture_edge height:texture_edge mipmapped:NO];
        input_info.storageMode = MTLStorageModeShared;
        input_info.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> input = [device newTextureWithDescriptor:input_info];
        MTLTextureDescriptor *output_info = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:
            MTLPixelFormatBGRA8Unorm width:output_width height:output_height mipmapped:NO];
        output_info.storageMode = MTLStorageModePrivate;
        output_info.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> output = [device newTextureWithDescriptor:output_info];
        id<MTLCommandQueue> queue = [device newCommandQueue];
        if (!input || !output || !queue) return 1;
        NSMutableData *pixels = [NSMutableData dataWithLength:texture_edge * texture_edge * 4];
        uint32_t *row = pixels.mutableBytes;
        for (unsigned y = 0; y < texture_edge; ++y)
            for (unsigned x = 0; x < texture_edge; ++x)
                *row++ = x | y << 8 | (x ^ y) << 16 | 0xff000000;
        [input replaceRegion:MTLRegionMake2D(0, 0, texture_edge, texture_edge) mipmapLevel:0
                   withBytes:pixels.bytes bytesPerRow:texture_edge * 4];
        printf("device=%s width=%u height=%u\n", device.name.UTF8String, output_width, output_height);
        const struct Target target = { pipeline, queue, input, output };
        if (gather_counters) return compare_timestamp_counters(&target, device);
        if (measure(&target, device, 1) || measure(&target, device, 4) || measure(&target, device, 16))
            return 1;
    }
    return 0;
}
