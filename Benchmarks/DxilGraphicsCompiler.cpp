// SPDX-License-Identifier: Apache-2.0
#include "airconv_public.h"
#include "dxmt_native_dxil_graphics.hpp"
#include <cstdlib>
#include <cstring>

namespace {

struct Shader {
    sm50_shader_t shader = nullptr;
    sm50_bitcode_t library = nullptr;
    sm50_error_t error = nullptr;
    ~Shader() {
        if (shader) SM50Destroy(shader);
        if (library) SM50DestroyBitcode(library);
        if (error) SM50FreeError(error);
    }
};

} // namespace

extern "C" int mvo_compile_dxil_graphics(const void *shader_bytes, size_t shader_size,
                                        const void *root_bytes, size_t root_size, const char *entry_point,
                                        const NativeDXILGraphicsState *state,
                                        void **metal_bytes, size_t *metal_size,
                                        char *diagnostic, size_t diagnostic_size) {
    if (!shader_bytes || !shader_size || !root_bytes || !root_size || !entry_point ||
        !state || !metal_bytes || !metal_size || !diagnostic || !diagnostic_size)
        return 1;
    *metal_bytes = nullptr;
    *metal_size = 0;
    *diagnostic = '\0';
    if (state->stage != NativeDXILGraphicsState::vertex && state->stage != NativeDXILGraphicsState::pixel)
        return 1;

    Shader compiled;
    MTL_SHADER_REFLECTION reflection{};
    if (SM50Initialize(shader_bytes, shader_size, &compiled.shader, &reflection, &compiled.error)) {
        if (compiled.error) SM50GetErrorMessage(compiled.error, diagnostic, diagnostic_size);
        return 1;
    }

    SM50_SHADER_ROOT_SIGNATURE_DATA root{nullptr, SM50_SHADER_ROOT_SIGNATURE, root_bytes, root_size};
    SM50_SHADER_COMMON_DATA options{};
    options.type = SM50_SHADER_COMMON;
    options.metal_version = SM50_SHADER_METAL_310;
    SM50_SHADER_IA_INPUT_LAYOUT_DATA layout{};
    SM50_IA_INPUT_ELEMENT elements[32];
    static_assert(sizeof(SM50_IA_INPUT_ELEMENT) == 20);
    SM50_SHADER_PSO_PIXEL_SHADER_DATA pixel{};
    if (state->stage == NativeDXILGraphicsState::vertex) {
        if (state->element_count > 32 || (state->element_count && !state->elements))
            return 1;
        if (state->element_count)
            memcpy(elements, state->elements, state->element_count * sizeof(elements[0]));
        layout.next = &root;
        layout.type = SM50_SHADER_IA_INPUT_LAYOUT;
        layout.index_buffer_format = SM50_INDEX_BUFFER_FORMAT_NONE;
        layout.slot_mask = state->slot_mask;
        layout.num_elements = state->element_count;
        layout.elements = elements;
        options.next = &layout;
    } else {
        pixel.next = &root;
        pixel.type = SM50_SHADER_PSO_PIXEL_SHADER;
        pixel.sample_mask = state->sample_mask;
        pixel.dual_source_blending = state->dual_source_blending != 0;
        memcpy(pixel.pixel_formats, state->pixel_formats, sizeof(pixel.pixel_formats));
        options.next = &pixel;
    }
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
    *metal_bytes = buffer;
    *metal_size = result.Size;
    return 0;
}
