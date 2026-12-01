// SPDX-License-Identifier: Apache-2.0
#include "airconv_public.h"
#include <cstdlib>
#include <cstring>

// The optional native DXMT caller frees the returned library bytes with free().
extern "C" int mvo_compile_dxil_compute(const void *shader_bytes, size_t shader_size,
                                       const void *root_bytes, size_t root_size, const char *entry_point,
                                       void **metal_bytes, size_t *metal_size, uint32_t group[3],
                                       char *diagnostic, size_t diagnostic_size) {
    if (!shader_bytes || !shader_size || !root_bytes || !root_size || !entry_point ||
        !metal_bytes || !metal_size || !group || !diagnostic || !diagnostic_size)
        return 1;
    *metal_bytes = nullptr;
    *metal_size = 0;
    *diagnostic = '\0';

    struct Shader {
        sm50_shader_t shader = nullptr;
        sm50_bitcode_t library = nullptr;
        sm50_error_t error = nullptr;
        ~Shader() {
            if (shader) SM50Destroy(shader);
            if (library) SM50DestroyBitcode(library);
            if (error) SM50FreeError(error);
        }
    } compiled;

    MTL_SHADER_REFLECTION reflection{};
    if (SM50Initialize(shader_bytes, shader_size, &compiled.shader, &reflection, &compiled.error)) {
        if (compiled.error) SM50GetErrorMessage(compiled.error, diagnostic, diagnostic_size);
        return 1;
    }
    const auto &threads = reflection.ThreadgroupSize;
    if (!threads[0] || !threads[1] || !threads[2] ||
        threads[0] > 1024 || threads[1] > 1024 || threads[2] > 64 ||
        uint64_t(threads[0]) * threads[1] * threads[2] > 1024)
        return 1;

    SM50_SHADER_ROOT_SIGNATURE_DATA root{nullptr, SM50_SHADER_ROOT_SIGNATURE, root_bytes, root_size};
    SM50_SHADER_COMMON_DATA options{};
    options.next = &root;
    options.type = SM50_SHADER_COMMON;
    options.metal_version = SM50_SHADER_METAL_310;
    auto args = reinterpret_cast<SM50_SHADER_COMPILATION_ARGUMENT_DATA *>(&options);
    if (SM50Compile(compiled.shader, args, entry_point, &compiled.library, &compiled.error)) {
        if (compiled.error) SM50GetErrorMessage(compiled.error, diagnostic, diagnostic_size);
        return 2;
    }

    SM50_COMPILED_BITCODE result{};
    SM50GetCompiledBitcode(compiled.library, &result);
    if (!result.Data || !result.Size)
        return 2;
    void *buffer = malloc(result.Size);
    if (!buffer)
        return 3;
    memcpy(buffer, result.Data, result.Size);
    memcpy(group, reflection.ThreadgroupSize, sizeof(uint32_t) * 3);
    *metal_bytes = buffer;
    *metal_size = result.Size;
    return 0;
}
