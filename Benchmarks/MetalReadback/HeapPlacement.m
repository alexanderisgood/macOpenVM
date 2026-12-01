// SPDX-License-Identifier: Apache-2.0
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { placement = 65536, sampleBytes = 4096, width = 128, height = 64, rowBytes = width * 4 };

#define CHECK(expression) do { \
    if (!(expression)) { fprintf(stderr, "Placement check failed at line %d (%s)\n", __LINE__, #expression); return false; } \
} while (0)

static NSUInteger align_size(NSUInteger size, NSUInteger alignment) {
    return (size + alignment - 1) / alignment * alignment;
}

static id<MTLHeap> heap(id<MTLDevice> device, NSUInteger bytes,
                        MTLStorageMode storage, MTLCPUCacheMode cpu_cache) {
    MTLHeapDescriptor *descriptor = [MTLHeapDescriptor new];
    descriptor.type = MTLHeapTypePlacement;
    descriptor.size = bytes;
    descriptor.storageMode = storage;
    descriptor.cpuCacheMode = cpu_cache;
    descriptor.hazardTrackingMode = MTLHazardTrackingModeTracked;
    return [device newHeapWithDescriptor:descriptor];
}

static bool complete(id<MTLCommandBuffer> command) {
    CHECK(command != nil);
    [command commit];
    [command waitUntilCompleted];
    if (command.status != MTLCommandBufferStatusCompleted)
        fprintf(stderr, "%s\n", command.error.localizedDescription.UTF8String);
    return command.status == MTLCommandBufferStatusCompleted;
}

static bool buffers(id<MTLDevice> device, id<MTLCommandQueue> queue,
                    MTLStorageMode storage, MTLCPUCacheMode cache) {
    const MTLResourceOptions options = (MTLResourceOptions)(storage << MTLResourceStorageModeShift) |
        (MTLResourceOptions)(cache << MTLResourceCPUCacheModeShift);
    const MTLSizeAndAlign requirement = [device heapBufferSizeAndAlignWithLength:sampleBytes options:options];
    CHECK(requirement.size > 0 && requirement.align > 0 && placement % requirement.align == 0);
    const NSUInteger step = align_size(requirement.size, placement);
    id<MTLHeap> arena = heap(device, step * 2, storage, cache);
    CHECK(arena);
    id<MTLBuffer> first = [arena newBufferWithLength:sampleBytes options:options offset:0];
    id<MTLBuffer> second = [arena newBufferWithLength:sampleBytes options:options offset:step];
    CHECK(first && second && first.heap == arena && second.heap == arena);
    CHECK(first.heapOffset == 0 && second.heapOffset == step);
    CHECK((storage == MTLStorageModeShared) == (first.contents != NULL));

    id<MTLCommandBuffer> work = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [work blitCommandEncoder];
    CHECK(blit);
    [blit fillBuffer:first range:NSMakeRange(0, sampleBytes) value:0xa5];
    [blit fillBuffer:second range:NSMakeRange(0, sampleBytes) value:0x5a];
    [blit endEncoding];
    CHECK(complete(work));

    id<MTLBuffer> alias = [arena newBufferWithLength:sampleBytes options:options offset:0];
    CHECK(alias && alias.heap == arena && alias.heapOffset == first.heapOffset);
    id<MTLBuffer> readback = [device newBufferWithLength:sampleBytes * 2 options:MTLResourceStorageModeShared];
    CHECK(readback);
    work = [queue commandBuffer];
    blit = [work blitCommandEncoder];
    CHECK(blit);
    [blit copyFromBuffer:alias sourceOffset:0 toBuffer:readback destinationOffset:0 size:sampleBytes];
    [blit copyFromBuffer:second sourceOffset:0 toBuffer:readback destinationOffset:sampleBytes size:sampleBytes];
    [blit endEncoding];
    CHECK(complete(work));
    const uint8_t *pixels = readback.contents;
    for (NSUInteger i = 0; i < sampleBytes; ++i)
        CHECK(pixels[i] == 0xa5 && pixels[sampleBytes + i] == 0x5a);
    printf("buffers storage=%lu cache=%lu metalSize=%lu metalAlignment=%lu secondOffset=%lu matched=%u\n",
           (unsigned long)storage, (unsigned long)cache, (unsigned long)requirement.size,
           (unsigned long)requirement.align, (unsigned long)step, sampleBytes * 2);
    return true;
}

static MTLTextureDescriptor *texture_desc(MTLPixelFormat format, MTLTextureUsage usage) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
        width:width height:height mipmapped:NO];
    d.storageMode = MTLStorageModePrivate;
    d.usage = usage;
    return d;
}

static void read_texture(id<MTLBlitCommandEncoder> blit, id<MTLTexture> texture,
                         id<MTLBuffer> destination, NSUInteger offset) {
    [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(width, height, 1) toBuffer:destination destinationOffset:offset
    destinationBytesPerRow:rowBytes destinationBytesPerImage:rowBytes * height];
}

static bool shader_texture(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    MTLTextureDescriptor *desc = texture_desc(MTLPixelFormatRGBA8Unorm, MTLTextureUsageShaderRead);
    const MTLSizeAndAlign required = [device heapTextureSizeAndAlignWithDescriptor:desc];
    CHECK(required.size && required.align && placement % required.align == 0);
    const NSUInteger offset = placement;
    id<MTLHeap> arena = heap(device, offset + align_size(required.size, placement), MTLStorageModePrivate,
                            MTLCPUCacheModeDefaultCache);
    CHECK(arena);
    id<MTLTexture> texture = [arena newTextureWithDescriptor:desc offset:offset];
    CHECK(texture && texture.heap == arena && texture.heapOffset == offset);
    id<MTLBuffer> data = [device newBufferWithLength:rowBytes * height * 2 options:MTLResourceStorageModeShared];
    CHECK(data);
    uint32_t *pixels = data.contents;
    for (NSUInteger index = 0; index < width * height; ++index)
        pixels[index] = 0xff000000u | (uint32_t)index * 541u;
    id<MTLCommandBuffer> work = [queue commandBuffer];
    id<MTLBlitCommandEncoder> upload = [work blitCommandEncoder];
    CHECK(upload);
    [upload copyFromBuffer:data sourceOffset:0 sourceBytesPerRow:rowBytes sourceBytesPerImage:rowBytes * height
                sourceSize:MTLSizeMake(width, height, 1) toTexture:texture destinationSlice:0
          destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    [upload endEncoding];
    CHECK(complete(work));
    work = [queue commandBuffer];
    id<MTLBlitCommandEncoder> download = [work blitCommandEncoder];
    CHECK(download);
    read_texture(download, texture, data, rowBytes * height);
    [download endEncoding];
    CHECK(complete(work));
    CHECK(!memcmp(pixels, pixels + width * height, rowBytes * height));
    printf("shaderTexture metalSize=%lu metalAlignment=%lu offset=%lu matched=%u\n",
           (unsigned long)required.size, (unsigned long)required.align, (unsigned long)offset, width * height);
    return true;
}

static bool render_and_depth(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    MTLTextureDescriptor *color_desc = texture_desc(MTLPixelFormatRGBA8Unorm, MTLTextureUsageRenderTarget);
    MTLTextureDescriptor *depth_desc = texture_desc(MTLPixelFormatDepth32Float, MTLTextureUsageRenderTarget);
    const MTLSizeAndAlign color_size = [device heapTextureSizeAndAlignWithDescriptor:color_desc];
    const MTLSizeAndAlign depth_size = [device heapTextureSizeAndAlignWithDescriptor:depth_desc];
    CHECK(color_size.size && color_size.align && depth_size.size && depth_size.align);
    CHECK(placement % color_size.align == 0 && placement % depth_size.align == 0);
    const NSUInteger depth_offset = align_size(color_size.size, placement);
    id<MTLHeap> arena = heap(device, depth_offset + align_size(depth_size.size, placement),
                            MTLStorageModePrivate, MTLCPUCacheModeDefaultCache);
    CHECK(arena);
    id<MTLTexture> color = [arena newTextureWithDescriptor:color_desc offset:0];
    id<MTLTexture> depth = [arena newTextureWithDescriptor:depth_desc offset:depth_offset];
    CHECK(color && depth && color.heap == arena && depth.heap == arena);
    CHECK(color.heapOffset == 0 && depth.heapOffset == depth_offset);
    id<MTLBuffer> results = [device newBufferWithLength:rowBytes * height * 2 options:MTLResourceStorageModeShared];
    CHECK(results);
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = color;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 1, 0, 1);
    pass.depthAttachment.texture = depth;
    pass.depthAttachment.loadAction = MTLLoadActionClear;
    pass.depthAttachment.storeAction = MTLStoreActionStore;
    pass.depthAttachment.clearDepth = 0.625;
    id<MTLCommandBuffer> work = [queue commandBuffer];
    id<MTLRenderCommandEncoder> render = [work renderCommandEncoderWithDescriptor:pass];
    CHECK(render);
    [render endEncoding];
    id<MTLBlitCommandEncoder> download = [work blitCommandEncoder];
    CHECK(download);
    read_texture(download, color, results, 0);
    read_texture(download, depth, results, rowBytes * height);
    [download endEncoding];
    CHECK(complete(work));
    const uint32_t *color_data = results.contents;
    const float *depth_data = (const float *)(color_data + width * height);
    for (NSUInteger i = 0; i < width * height; ++i)
        CHECK(color_data[i] == 0xff00ff00u && depth_data[i] == 0.625f);
    printf("renderAndDepth colorSize=%lu colorAlignment=%lu depthSize=%lu depthAlignment=%lu depthOffset=%lu matched=%u\n",
           (unsigned long)color_size.size, (unsigned long)color_size.align, (unsigned long)depth_size.size,
           (unsigned long)depth_size.align, (unsigned long)depth_offset, width * height * 2);
    return true;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        if (!queue)
            return 2;
        printf("device=%s\n", device.name.UTF8String);
        return buffers(device, queue, MTLStorageModePrivate, MTLCPUCacheModeDefaultCache) &&
            buffers(device, queue, MTLStorageModeShared, MTLCPUCacheModeDefaultCache) &&
            buffers(device, queue, MTLStorageModeShared, MTLCPUCacheModeWriteCombined) &&
            shader_texture(device, queue) && render_and_depth(device, queue) ? 0 : 1;
    }
}
