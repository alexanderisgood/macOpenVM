// SPDX-License-Identifier: Apache-2.0
/*
 * Direct3D 11 version of MetalReadback/TextureWorkload.m. Build with the
 * same llvm-mingw flags as WindowsD3D11Readback.c and entry mvo_texture_start.
 * Run on a Windows guest with the accelerated VirtIO driver.
 * Build with entry mvo_texture_capture_start to also print the shaders used for timing.
 */
#include "D3D11TextureWorkload.h"

#define mvo_graphics_start mvo_unused_graphics_start
#include "WindowsD3D11Readback.c"
#undef mvo_graphics_start

static uint32_t source_data[texture_edge * texture_edge];

static const char texture_shader[] =
    "Texture2D<uint4> source : register(t0);\n"
    "cbuffer Parameters : register(b0) { uint frame; uint taps; };\n"
    "float4 vertexMain(uint index : SV_VertexID) : SV_Position {\n"
    "  float2 corner = float2((index << 1) & 2, index & 2);\n"
    "  return float4(corner * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "}\n"
    "float4 pixelMain(float4 position : SV_Position) : SV_Target {\n"
    "  uint2 pixel = uint2(position.xy);\n"
    "  uint3 sum = uint3(0, 0, 0);\n"
    "  for (uint tap = 0; tap < taps; ++tap) {\n"
    "    uint2 offset = uint2(frame * 13 + tap * 17, frame * 7 + tap * 29);\n"
    "    sum += source.Load(int3((pixel + offset) & 255, 0)).xyz ^ ((tap * 17 + frame) ^ 167);\n"
    "  }\n"
    "  return float4(float3((sum + uint3(pixel, pixel.x + pixel.y)) & 255) / 255.0, 1);\n"
    "}\n";

static void texture_draw(ID3D11DeviceContext *context, ID3D11Buffer *parameters, unsigned frame, unsigned taps) {
    const UINT words[4] = {frame, taps, 0, 0};
    ID3D11DeviceContext_UpdateSubresource(context, (ID3D11Resource *)parameters, 0, NULL, words, 0, 0);
    ID3D11DeviceContext_Draw(context, 3, 0);
}

static HRESULT verify_texture_pixels(ID3D11DeviceContext *context, ID3D11RenderTargetView *view,
                                     ID3D11Texture2D *output, ID3D11Texture2D *staging,
                                     ID3D11Buffer *parameters, unsigned frame, unsigned taps) {
    ID3D11DeviceContext_OMSetRenderTargets(context, 1, &view, NULL);
    texture_draw(context, parameters, frame, taps);
    ID3D11DeviceContext_OMSetRenderTargets(context, 0, NULL, NULL);
    for (UINT i = 0; i < ARRAYSIZE(texture_points); ++i) {
        const UINT x = texture_points[i][0], y = texture_points[i][1];
        const D3D11_BOX sample = {x, y, 0, x + 1, y + 1, 1};
        ID3D11DeviceContext_CopySubresourceRegion(context, (ID3D11Resource *)staging, 0, i, 0, 0,
                                                 (ID3D11Resource *)output, 0, &sample);
    }
    D3D11_MAPPED_SUBRESOURCE mapped;
    HRESULT result = ID3D11DeviceContext_Map(context, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(result)) return result;
    const uint32_t *pixels = mapped.pData;
    for (UINT i = 0; i < ARRAYSIZE(texture_points); ++i) {
        const UINT expected = expected_texture_pixel(texture_points[i][0], texture_points[i][1], frame, taps);
        if (pixels[i] != expected) {
            report("incorrectPixel", i);
            report("actualPixel", pixels[i]);
            report("expectedPixel", expected);
            result = E_FAIL;
            break;
        }
    }
    ID3D11DeviceContext_Unmap(context, (ID3D11Resource *)staging, 0);
    return result;
}

static HRESULT await_query(ID3D11DeviceContext *context, ID3D11Query *query, void *value, UINT bytes) {
    ULONGLONG deadline = GetTickCount64() + 5000;
    do {
        HRESULT result = ID3D11DeviceContext_GetData(context, (ID3D11Asynchronous *)query, value, bytes,
                                                    D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (result != S_FALSE) return result;
        Sleep(1);
    } while (GetTickCount64() < deadline);
    return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
}

struct TextureQueries { ID3D11Query *begin, *end, *frequency; };

static HRESULT measure_texture(ID3D11DeviceContext *context, ID3D11Buffer *parameters,
                               const struct TextureQueries *queries, unsigned taps) {
    report("textureTaps", taps);
    UINT64 frequency = 0;
    for (unsigned frame = 0; frame < 12 + sample_frames; ++frame) {
        const UINT words[4] = {frame, taps, 0, 0};
        ID3D11DeviceContext_UpdateSubresource(context, (ID3D11Resource *)parameters, 0, NULL, words, 0, 0);
        ID3D11DeviceContext_Begin(context, (ID3D11Asynchronous *)queries->frequency);
        ID3D11DeviceContext_End(context, (ID3D11Asynchronous *)queries->begin);
        ID3D11DeviceContext_Draw(context, 3, 0);
        ID3D11DeviceContext_End(context, (ID3D11Asynchronous *)queries->end);
        ID3D11DeviceContext_End(context, (ID3D11Asynchronous *)queries->frequency);
        ID3D11DeviceContext_Flush(context);
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT clock;
        HRESULT result = await_query(context, queries->frequency, &clock, sizeof(clock));
        if (FAILED(result)) return result;
        if (clock.Disjoint || !clock.Frequency) return E_FAIL;
        UINT64 first = 0, last = 0;
        result = await_query(context, queries->begin, &first, sizeof(first));
        if (SUCCEEDED(result)) result = await_query(context, queries->end, &last, sizeof(last));
        if (FAILED(result)) return result;
        if (last < first) return E_FAIL;
        if (!frequency) {
            frequency = clock.Frequency;
            report("gpuFrequencyLow", (DWORD)frequency);
            report("gpuFrequencyHigh", (DWORD)(frequency >> 32));
        } else if (clock.Frequency != frequency) {
            return E_FAIL;
        }
        if (frame >= 12) {
            UINT64 elapsed = last - first;
            report("gpuElapsedTicksLow", (DWORD)elapsed);
            report("gpuElapsedTicksHigh", (DWORD)(elapsed >> 32));
        }
    }
    return S_OK;
}

static HRESULT compile_texture_shader(pD3DCompile compile, const char *entry, const char *profile,
                                      ID3DBlob **code) {
    ID3DBlob *diagnostics = NULL;
    const UINT flags = D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3;
    HRESULT result = compile(texture_shader, sizeof(texture_shader) - 1, "TextureWorkload.hlsl", NULL, NULL,
                             entry, profile, flags, 0, code, &diagnostics);
    if (FAILED(result) && diagnostics) {
        const char *message = ID3D10Blob_GetBufferPointer(diagnostics);
        const size_t size = ID3D10Blob_GetBufferSize(diagnostics);
        DWORD length = 0, written;
        while (length < size && length < 2048 && message[length]) ++length;
        HANDLE stream = GetStdHandle(STD_OUTPUT_HANDLE);
        WriteFile(stream, message, length, &written, NULL);
        WriteFile(stream, "\r\n", 2, &written, NULL);
    }
    RELEASE(diagnostics);
    return result;
}

static BOOL write_shader_hex(const char *label, DWORD length, ID3DBlob *code) {
    if (!code) return FALSE;
    const unsigned char *data = ID3D10Blob_GetBufferPointer(code);
    const SIZE_T size = ID3D10Blob_GetBufferSize(code);
    if (!data || size < 32 || size > 12000) return FALSE;
    HANDLE stream = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD written;
    if (!WriteFile(stream, label, length, &written, NULL) || written != length)
        return FALSE;
    const char digits[] = "0123456789abcdef";
    char text[128];
    for (SIZE_T start = 0; start < size; start += sizeof(text) / 2) {
        DWORD count = (DWORD)(size - start);
        if (count > sizeof(text) / 2) count = sizeof(text) / 2;
        for (DWORD index = 0; index < count; ++index) {
            const unsigned char value = data[start + index];
            text[index * 2] = digits[value >> 4];
            text[index * 2 + 1] = digits[value & 15];
        }
        if (!WriteFile(stream, text, 2 * count, &written, NULL) || written != 2 * count)
            return FALSE;
    }
    return WriteFile(stream, "\r\n", 2, &written, NULL) && written == 2;
}

static HRESULT run_texture_workload(Graphics *graphics, BOOL capture_shaders) {
    HMODULE module = LoadLibraryExW(L"d3dcompiler_47.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    pD3DCompile compile = module ? (pD3DCompile)(void *)GetProcAddress(module, "D3DCompile") : NULL;
    ID3D11Device *device = graphics->device;
    ID3D11DeviceContext *context = graphics->context;
    ID3DBlob *vertex_code = NULL, *pixel_code = NULL;
    ID3D11VertexShader *vertex = NULL;
    ID3D11PixelShader *pixel = NULL;
    ID3D11Texture2D *source = NULL, *output = NULL, *staging = NULL;
    ID3D11ShaderResourceView *input_view = NULL;
    ID3D11RenderTargetView *target_view = NULL;
    ID3D11Buffer *parameters = NULL;
    struct TextureQueries queries = {0};
    HRESULT result = E_FAIL;
#define TEXTURE_CHECK(stage, call) do { \
    result = (call); \
    if (FAILED(result)) { \
        report(stage, (DWORD)result); \
        goto done; \
    } \
} while (0)
    if (!compile) {
        report("loadD3DCompileWin32Error", GetLastError());
        goto done;
    }
    TEXTURE_CHECK("compileVertexShader", compile_texture_shader(compile, "vertexMain", "vs_5_0", &vertex_code));
    TEXTURE_CHECK("compilePixelShader", compile_texture_shader(compile, "pixelMain", "ps_5_0", &pixel_code));
    if (capture_shaders)
        TEXTURE_CHECK("captureShaderBytecode",
            write_shader_hex("vertexDXBC=", sizeof("vertexDXBC=") - 1, vertex_code) &&
            write_shader_hex("pixelDXBC=", sizeof("pixelDXBC=") - 1, pixel_code) ? S_OK : E_FAIL);
    TEXTURE_CHECK("createVertexShader", ID3D11Device_CreateVertexShader(device, ID3D10Blob_GetBufferPointer(vertex_code),
                                                                       ID3D10Blob_GetBufferSize(vertex_code), NULL, &vertex));
    TEXTURE_CHECK("createPixelShader", ID3D11Device_CreatePixelShader(device, ID3D10Blob_GetBufferPointer(pixel_code),
                                                                     ID3D10Blob_GetBufferSize(pixel_code), NULL, &pixel));
    for (unsigned y = 0; y < texture_edge; ++y)
        for (unsigned x = 0; x < texture_edge; ++x)
            source_data[y * texture_edge + x] = source_texture_pixel(x, y);
    D3D11_TEXTURE2D_DESC desc = {.Width=texture_edge, .Height=texture_edge, .MipLevels=1, .ArraySize=1,
        .Format=DXGI_FORMAT_R8G8B8A8_UINT, .SampleDesc.Count=1, .Usage=D3D11_USAGE_IMMUTABLE,
        .BindFlags=D3D11_BIND_SHADER_RESOURCE};
    const D3D11_SUBRESOURCE_DATA initial = {source_data, texture_edge * 4, 0};
    TEXTURE_CHECK("createSourceTexture", ID3D11Device_CreateTexture2D(device, &desc, &initial, &source));
    TEXTURE_CHECK("createSourceView", ID3D11Device_CreateShaderResourceView(device, (ID3D11Resource *)source, NULL, &input_view));
    desc.Width = output_width;
    desc.Height = output_height;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    TEXTURE_CHECK("createRenderTexture", ID3D11Device_CreateTexture2D(device, &desc, NULL, &output));
    TEXTURE_CHECK("createRenderView", ID3D11Device_CreateRenderTargetView(device, (ID3D11Resource *)output, NULL, &target_view));
    desc.Width = ARRAYSIZE(texture_points);
    desc.Height = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    TEXTURE_CHECK("createStagingTexture", ID3D11Device_CreateTexture2D(device, &desc, NULL, &staging));
    const D3D11_BUFFER_DESC params = {16,D3D11_USAGE_DEFAULT,D3D11_BIND_CONSTANT_BUFFER,0,0,0};
    TEXTURE_CHECK("createParameterBuffer", ID3D11Device_CreateBuffer(device, &params, NULL, &parameters));
    D3D11_QUERY_DESC query = {D3D11_QUERY_TIMESTAMP, 0};
    TEXTURE_CHECK("createBeginQuery", ID3D11Device_CreateQuery(device, &query, &queries.begin));
    TEXTURE_CHECK("createEndQuery", ID3D11Device_CreateQuery(device, &query, &queries.end));
    query.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
    TEXTURE_CHECK("createFrequencyQuery", ID3D11Device_CreateQuery(device, &query, &queries.frequency));
    const D3D11_VIEWPORT layout = {0,0,output_width,output_height,0,1};
    ID3D11DeviceContext_RSSetViewports(context, 1, &layout);
    ID3D11DeviceContext_IASetPrimitiveTopology(context, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(context, vertex, NULL, 0);
    ID3D11DeviceContext_PSSetShader(context, pixel, NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(context, 0, 1, &input_view);
    ID3D11DeviceContext_PSSetConstantBuffers(context, 0, 1, &parameters);
    for (unsigned i = 0; i < ARRAYSIZE(texture_tap_counts); ++i) {
        unsigned taps = texture_tap_counts[i];
        TEXTURE_CHECK("firstPixelReadback", verify_texture_pixels(context, target_view, output, staging, parameters, 3, taps));
        TEXTURE_CHECK("secondPixelReadback", verify_texture_pixels(context, target_view, output, staging, parameters, 19, taps));
        ID3D11DeviceContext_OMSetRenderTargets(context, 1, &target_view, NULL);
        TEXTURE_CHECK("measureTextureDraw", measure_texture(context, parameters, &queries, taps));
        ID3D11DeviceContext_OMSetRenderTargets(context, 0, NULL, NULL);
    }
done:
    ID3D11DeviceContext_ClearState(context);
    RELEASE(queries.frequency);
    RELEASE(queries.end);
    RELEASE(queries.begin);
    RELEASE(parameters);
    RELEASE(staging);
    RELEASE(target_view);
    RELEASE(output);
    RELEASE(input_view);
    RELEASE(source);
    RELEASE(pixel);
    RELEASE(vertex);
    RELEASE(pixel_code);
    RELEASE(vertex_code);
    if (module) FreeLibrary(module);
#undef TEXTURE_CHECK
    return result;
}

static void run_fixture(BOOL capture_shaders) {
    HMODULE library = LoadLibraryExW(L"d3d11.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    PFN_D3D11_CREATE_DEVICE create = library ? (PFN_D3D11_CREATE_DEVICE)(void *)
        GetProcAddress(library, "D3D11CreateDevice") : NULL;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1,D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL level = 0;
    Graphics graphics = {0};
    HRESULT result = create ? create(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
        &graphics.device, &level, &graphics.context) : E_FAIL;
    report("device", (DWORD)result);
    report("featureLevel", (DWORD)level);
    if (SUCCEEDED(result)) result = describe_adapter(&graphics, FALSE);
    if (SUCCEEDED(result)) result = run_texture_workload(&graphics, capture_shaders);
    RELEASE(graphics.context);
    RELEASE(graphics.device);
    if (library) FreeLibrary(library);
    report("textureWorkload", (DWORD)result);
    ExitProcess(result == S_OK ? 0 : 1);
}

void mvo_texture_start(void) {
    run_fixture(FALSE);
}

void mvo_texture_capture_start(void) {
    run_fixture(TRUE);
}
