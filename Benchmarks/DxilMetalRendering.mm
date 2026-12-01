// SPDX-License-Identifier: Apache-2.0
// Link against the native DXMT AIR converter and its LLVM dependencies with
// -std=c++20 -fobjc-arc -framework Foundation -framework Metal.
// Read the pinned shader inputs and invocation in the benchmark result.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "airconv_public.h"

static void printTranslationError(const char *stage, sm50_error_t error) {
    fprintf(stderr, "%s: %s\n", stage, error ? SM50GetErrorMessageString(error).c_str() : "no diagnostic");
    SM50FreeError(error);
}

static id<MTLFunction> translate(id<MTLDevice> device, const char *path, void *arguments,
                                 MTL_SHADER_REFLECTION *reflection) {
    NSData *input = [NSData dataWithContentsOfFile:@(path)];
    if (!input || input.length > 32768) {
        fprintf(stderr, "Invalid shader input: %s\n", path);
        return nil;
    }
    sm50_shader_t shader = nullptr;
    sm50_error_t error = nullptr;
    if (SM50Initialize(input.bytes, input.length, &shader, reflection, &error)) {
        printTranslationError("Identify shader", error);
        return nil;
    }
    SM50_SHADER_COMMON_DATA common{};
    common.next = arguments;
    common.type = SM50_SHADER_COMMON;
    common.metal_version = SM50_SHADER_METAL_310;
    sm50_bitcode_t compiled = nullptr;
    int result = SM50Compile(shader, reinterpret_cast<SM50_SHADER_COMPILATION_ARGUMENT_DATA *>(&common),
                             "shader_main", &compiled, &error);
    SM50Destroy(shader);
    if (result) {
        printTranslationError("Translate shader", error);
        return nil;
    }
    SM50_COMPILED_BITCODE code{};
    SM50GetCompiledBitcode(compiled, &code);
    auto libraryBytes = dispatch_data_create(code.Data, code.Size, nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    SM50DestroyBitcode(compiled);
    NSError *metalError = nil;
    id<MTLLibrary> library = [device newLibraryWithData:libraryBytes error:&metalError];
    if (!library) fprintf(stderr, "Metal library: %s\n", metalError.localizedDescription.UTF8String);
    return [library newFunctionWithName:@"shader_main"];
}

static bool complete(id<MTLCommandBuffer> commands) {
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.status == MTLCommandBufferStatusCompleted) return true;
    fprintf(stderr, "Metal command buffer: %s\n", commands.error.localizedDescription.UTF8String ?: "command failed");
    return false;
}

static uint32_t rootConstant(unsigned thread) {
    return 0x10203040u ^ ((thread + 1) * 0x01020103u);
}

static unsigned compute(id<MTLDevice> device, const char *path, bool add) {
    // Version 1.1 RTS0 containers for UAV(u0) and for
    // RootConstants(b0, 48 DWORDs) followed by UAV(u0).
    const uint32_t uav[] = {
        0x43425844, 0, 0, 0, 0, 1, 92, 1, 36, 0x30535452, 48,
        2, 1, 24, 0, 48, 0,
        4, 0, 36,
        0, 0, 0,
    };
    const uint32_t constants[] = {
        0x43425844, 0, 0, 0, 0, 1, 116, 1, 36, 0x30535452, 72,
        2, 2, 24, 0, 72, 0,
        1, 0, 48,
        4, 0, 60,
        0, 0, 48,
        0, 0, 0,
    };
    static_assert(sizeof(uav) == 92 && sizeof(constants) == 116);
    SM50_SHADER_ROOT_SIGNATURE_DATA root = {
        nullptr, SM50_SHADER_ROOT_SIGNATURE, add ? uav : constants, add ? sizeof(uav) : sizeof(constants)
    };
    MTL_SHADER_REFLECTION reflection{};
    id<MTLFunction> function = translate(device, path, &root, &reflection);
    if (!function) return 0;
    unsigned groupWidth = add ? 8 : 1;
    if (reflection.ThreadgroupSize[0] != groupWidth ||
        reflection.ThreadgroupSize[1] != 1 || reflection.ThreadgroupSize[2] != 1) {
        fprintf(stderr, "Unexpected compute threadgroup dimensions\n");
        return 0;
    }
    NSError *metalError = nil;
    id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:function error:&metalError];
    if (!pipeline) {
        fprintf(stderr, "Metal compute pipeline: %s\n", metalError.localizedDescription.UTF8String);
        return 0;
    }
    constexpr unsigned addGroups = 4, constantGroups = 12, addThreads = addGroups * 8;
    constexpr unsigned constantWords = constantGroups * 4;
    NSUInteger outputBytes = add ? (addThreads + 2) * 2 * sizeof(float) : (constantGroups + 2) * sizeof(uint32_t);
    NSUInteger argumentBytes = sizeof(uint64_t) + (add ? 0 : constantWords * sizeof(uint32_t));
    id<MTLBuffer> output = [device newBufferWithLength:outputBytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> arguments = [device newBufferWithLength:argumentBytes options:MTLResourceStorageModeShared];
    if (!output || !arguments) return 0;
    auto pairs = static_cast<float *>(output.contents);
    auto integers = static_cast<uint32_t *>(output.contents);
    auto words = static_cast<uint32_t *>(arguments.contents);
    if (add) {
        for (unsigned i = 0; i < addThreads + 2; i++) {
            pairs[i * 2] = i * 2 + 0.25f;
            pairs[i * 2 + 1] = i * 3 + 0.5f;
        }
    } else {
        for (unsigned i = 0; i < constantGroups; i++) {
            words[i * 4] = rootConstant(i);
            words[i * 4 + 1] = ~rootConstant(i);
            words[i * 4 + 2] = 0xf0f0f0f0;
            words[i * 4 + 3] = 0x0f0f0f0f;
        }
        for (unsigned i = 0; i < constantGroups + 2; i++) integers[i] = 0xdeadbeef;
    }
    uint64_t gpuAddress = output.gpuAddress;
    memcpy(words + (add ? 0 : constantWords), &gpuAddress, sizeof(gpuAddress));
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
    if (!encoder) return 0;
    [encoder setComputePipelineState:pipeline];
    [encoder setBuffer:arguments offset:0 atIndex:SM50_BINDING_INDEX_ROOT_ARGUMENTS];
    [encoder useResource:output usage:MTLResourceUsageRead | MTLResourceUsageWrite];
    [encoder dispatchThreadgroups:MTLSizeMake(add ? addGroups : constantGroups, 1, 1)
              threadsPerThreadgroup:MTLSizeMake(groupWidth, 1, 1)];
    [encoder endEncoding];
    if (!complete(commands)) return 0;

    if (add) {
        for (unsigned i = 0; i < addThreads + 2; i++) {
            bool modified = i >= 1 && i <= addThreads;
            float x = i * 2 + 0.25f + (modified ? 1 : 0);
            float y = i * 3 + 0.5f + (modified ? 2 : 0);
            if (pairs[i * 2] != x || pairs[i * 2 + 1] != y) {
                fprintf(stderr, "Readback %u: %g,%g expected %g,%g\n", i, pairs[i * 2], pairs[i * 2 + 1], x, y);
                return 0;
            }
        }
        return (addThreads + 2) * 2;
    }
    for (unsigned i = 0; i < constantGroups + 2; i++) {
        uint32_t expected = i < constantGroups ? rootConstant(i) : 0xdeadbeef;
        if (integers[i] != expected) {
            fprintf(stderr, "Readback %u: %08x expected %08x\n", i, integers[i], expected);
            return 0;
        }
    }
    return constantGroups + 2;
}

static unsigned draw(id<MTLDevice> device, const char *vertexPath, const char *pixelPath) {
    SM50_IA_INPUT_ELEMENT element{};
    element.format = MTLAttributeFormatFloat4;
    element.step_rate = 1;
    SM50_SHADER_IA_INPUT_LAYOUT_DATA layout{};
    layout.type = SM50_SHADER_IA_INPUT_LAYOUT;
    layout.slot_mask = 1;
    layout.num_elements = 1;
    layout.elements = &element;
    SM50_SHADER_PSO_PIXEL_SHADER_DATA pixelData{};
    pixelData.type = SM50_SHADER_PSO_PIXEL_SHADER;
    pixelData.sample_mask = UINT32_MAX;
    pixelData.unorm_output_reg_mask = 1;
    pixelData.pixel_formats[0] = MTLPixelFormatRGBA8Unorm;
    id<MTLFunction> vertex = translate(device, vertexPath, &layout, nullptr);
    id<MTLFunction> fragment = translate(device, pixelPath, &pixelData, nullptr);
    if (!vertex || !fragment) return 0;

    MTLRenderPipelineDescriptor *pipelineDescriptor = [MTLRenderPipelineDescriptor new];
    pipelineDescriptor.vertexFunction = vertex;
    pipelineDescriptor.fragmentFunction = fragment;
    pipelineDescriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    NSError *metalError = nil;
    id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:pipelineDescriptor error:&metalError];
    if (!pipeline) {
        fprintf(stderr, "Metal render pipeline: %s\n", metalError.localizedDescription.UTF8String);
        return 0;
    }

    constexpr unsigned width = 16, height = 16, rowBytes = 256;
    float positions[][4] = {{-1, -1, 0.5, 1}, {-1, 3, 0.5, 1}, {3, -1, 0.5, 1}};
    id<MTLBuffer> vertices = [device newBufferWithBytes:positions length:sizeof(positions) options:MTLResourceStorageModeShared];
    struct VertexBufferEntry {
        uint64_t address;
        uint32_t stride;
        uint32_t length;
    };
    VertexBufferEntry entry = {vertices.gpuAddress, sizeof(positions[0]), sizeof(positions)};
    id<MTLBuffer> inputs = [device newBufferWithBytes:&entry length:sizeof(entry) options:MTLResourceStorageModeShared];
    MTLTextureDescriptor *textureDescriptor = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:width height:height mipmapped:NO];
    textureDescriptor.usage = MTLTextureUsageRenderTarget;
    textureDescriptor.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [device newTextureWithDescriptor:textureDescriptor];
    id<MTLBuffer> readback = [device newBufferWithLength:rowBytes * height options:MTLResourceStorageModeShared];
    if (!vertices || !inputs || !target || !readback) return 0;

    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 0, 1);
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLRenderCommandEncoder> render = [commands renderCommandEncoderWithDescriptor:pass];
    if (!render) return 0;
    [render setRenderPipelineState:pipeline];
    [render setVertexBuffer:inputs offset:0 atIndex:SM50_BINDING_INDEX_VERTEX_BUFFER];
    [render useResource:vertices usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
    [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [render endEncoding];

    id<MTLBlitCommandEncoder> copy = [commands blitCommandEncoder];
    if (!copy) return 0;
    [copy copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(width, height, 1) toBuffer:readback destinationOffset:0
        destinationBytesPerRow:rowBytes destinationBytesPerImage:rowBytes * height];
    [copy endEncoding];
    if (!complete(commands)) return 0;

    const auto *pixels = static_cast<const uint8_t *>(readback.contents);
    const uint8_t green[] = {0, 255, 0, 255};
    for (unsigned y = 0; y < height; y++) {
        for (unsigned x = 0; x < width; x++) {
            const auto *pixel = pixels + y * rowBytes + x * sizeof(green);
            if (memcmp(pixel, green, sizeof(green))) {
                fprintf(stderr, "Pixel %u,%u: %u,%u,%u,%u expected 0,255,0,255\n", x, y,
                        pixel[0], pixel[1], pixel[2], pixel[3]);
                return 0;
            }
        }
    }
    return width * height;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        bool drawTest = argc == 4 && !strcmp(argv[1], "draw");
        bool addTest = argc == 3 && !strcmp(argv[1], "structured-add");
        bool constantsTest = argc == 3 && !strcmp(argv[1], "root-constants");
        if (!drawTest && !addTest && !constantsTest) {
            fprintf(stderr, "Use %s draw <vertex> <pixel>, structured-add <compute>, or root-constants <compute>\n", argv[0]);
            return 2;
        }
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) return 3;
        unsigned matches = drawTest ? draw(device, argv[2], argv[3]) : compute(device, argv[2], addTest);
        if (!matches) return 1;
        printf("%s: %u exact %s on %s\n", argv[1], matches, drawTest ? "pixels" : "values", device.name.UTF8String);
        return 0;
    }
}
