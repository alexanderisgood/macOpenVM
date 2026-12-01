// SPDX-License-Identifier: Apache-2.0
/*
 * Build with llvm-mingw from the repository root.
 * aarch64-w64-mingw32-clang -std=c11 -D_WIN32_WINNT=0x0A00 -O2 \
 *   -ffreestanding -fno-builtin -fno-stack-protector -nostdlib \
 *   -Wl,-e,mvo_graphics_start -Wl,--subsystem,console \
 *   Benchmarks/WindowsD3D11Readback.c -lkernel32 -luser32 -lshell32 -o MVOPROBE.EXE
 *
 * Run on a visible Windows desktop after installing the accelerated driver.
 * Pass --warp to run the same workload with the Windows software renderer.
 * Pass --fullscreen to render at the applied desktop size. In a disposable
 * guest, --mode WIDTH HEIGHT HZ also selects and verifies a temporary mode.
 * Pass --rgb10 to use a 10-bit SDR swap chain. Pass --exclusive to exercise
 * the DXGI fullscreen transition and restore windowed mode on exit.
 * Pass --seconds N for a longer measurement window, up to 60 seconds.
 * Pass --witness N (1 to 3) to identify this run's frames by their red and blue channels.
 * Present counts measure submitted frames in the guest. Measure display delivery
 * and physical presentation separately.
 */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <initguid.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <shellapi.h>
#include "WindowsDisplayMode.h"

#define RELEASE(object) do { if (object) IUnknown_Release((IUnknown *)(object)); } while (0)

typedef struct {
    ID3D11Device *device;
    ID3D11DeviceContext *context;
    IDXGISwapChain *swapchain;
} Graphics;

typedef struct {
    ID3D11Texture2D *texture, *staging;
    ID3D11RenderTargetView *view;
} RenderTarget;

enum { target_size = 16 };

void *memset(void *destination, int value, size_t size) {
    unsigned char *bytes = destination;
    while (size--)
        *bytes++ = (unsigned char)value;
    return destination;
}

static void report(const char *name, unsigned long value) {
    char line[128];
    int length = wsprintfA(line, "%s=0x%08lX\r\n", name, value);
    DWORD written;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), line, (DWORD)length, &written, NULL);
}

static HRESULT describe_adapter(Graphics *graphics, BOOL warp) {
    IDXGIDevice *device = NULL;
    IDXGIAdapter *adapter = NULL;
    DXGI_ADAPTER_DESC description;
    HRESULT result = ID3D11Device_QueryInterface(graphics->device, &IID_IDXGIDevice, (void **)&device);
    if (SUCCEEDED(result))
        result = IDXGIDevice_GetAdapter(device, &adapter);
    if (SUCCEEDED(result))
        result = IDXGIAdapter_GetDesc(adapter, &description);
    if (SUCCEEDED(result)) {
        report("adapterVendor", description.VendorId);
        report("adapterDevice", description.DeviceId);
        if (!warp && (description.VendorId != 0x1af4 || description.DeviceId != 0x1050))
            result = DXGI_ERROR_UNSUPPORTED;
    }
    RELEASE(adapter);
    RELEASE(device);
    return result;
}

static HRESULT create_target(Graphics *graphics, RenderTarget *target) {
    D3D11_TEXTURE2D_DESC desc = {0};
    desc.Width = desc.Height = target_size;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    HRESULT result = ID3D11Device_CreateTexture2D(graphics->device, &desc, NULL, &target->texture);
    if (FAILED(result)) return result;
    result = ID3D11Device_CreateRenderTargetView(graphics->device, (ID3D11Resource *)target->texture, NULL, &target->view);
    if (FAILED(result)) return result;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    return ID3D11Device_CreateTexture2D(graphics->device, &desc, NULL, &target->staging);
}

static void release_target(RenderTarget *target) {
    RELEASE(target->staging);
    RELEASE(target->view);
    RELEASE(target->texture);
}

static HRESULT read_target(Graphics *graphics, RenderTarget *target, D3D11_MAPPED_SUBRESOURCE *mapped) {
    ID3D11DeviceContext_CopyResource(graphics->context, (ID3D11Resource *)target->staging, (ID3D11Resource *)target->texture);
    return ID3D11DeviceContext_Map(graphics->context, (ID3D11Resource *)target->staging, 0, D3D11_MAP_READ, 0, mapped);
}

static HRESULT clear_texture(Graphics *graphics, ID3D11DeviceContext1 *context1) {
    RenderTarget target = {0};
    HRESULT result = create_target(graphics, &target);
    if (FAILED(result)) goto cleanup;

    const FLOAT black[] = {0, 0, 0, 1}, red[] = {1, 0, 0, 1};
    const D3D11_RECT rect = {3, 4, 9, 11};
    ID3D11DeviceContext_ClearRenderTargetView(graphics->context, target.view, black);
    ID3D11DeviceContext1_ClearView(context1, (ID3D11View *)target.view, red, &rect, 1);
    D3D11_MAPPED_SUBRESOURCE mapped;
    result = read_target(graphics, &target, &mapped);
    if (FAILED(result)) goto cleanup;
    unsigned incorrect = 0;
    for (LONG y = 0; y < target_size; ++y) {
        const DWORD *row = (const DWORD *)((const BYTE *)mapped.pData + y * mapped.RowPitch);
        for (LONG x = 0; x < target_size; ++x) {
            BOOL inside = x >= rect.left && x < rect.right && y >= rect.top && y < rect.bottom;
            incorrect += row[x] != (inside ? 0xff0000ffu : 0xff000000u);
        }
    }
    ID3D11DeviceContext_Unmap(graphics->context, (ID3D11Resource *)target.staging, 0);
    report("wrongTexturePixels", incorrect);
    if (incorrect) result = E_FAIL;

cleanup:
    release_target(&target);
    return result;
}

static HRESULT draw_shaders(Graphics *graphics) {
    static const char hlsl[] =
        "float4 vertex(uint i : SV_VertexID) : SV_Position {"
        "  float2 corner = float2((i << 1) & 2, i & 2);"
        "  return float4(corner * float2(2, -2) + float2(-1, 1), 0, 1);"
        "}"
        "float4 pixel(float4 p : SV_Position) : SV_Target {"
        "  return ((p.x < 8) == (p.y < 8)) ? float4(0, 1, 0, 1) : float4(1, 0, 1, 1);"
        "}";
    HMODULE compiler = LoadLibraryExW(L"d3dcompiler_47.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    pD3DCompile compile = compiler ? (pD3DCompile)(void *)GetProcAddress(compiler, "D3DCompile") : NULL;
    const UINT flags = D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3;
    ID3DBlob *vertex_code = NULL, *pixel_code = NULL;
    ID3D11VertexShader *vertex = NULL;
    ID3D11PixelShader *pixel = NULL;
    RenderTarget target = {0};
    HRESULT result = compile ? compile(hlsl, sizeof(hlsl) - 1, NULL, NULL, NULL, "vertex", "vs_5_0", flags, 0,
                                       &vertex_code, NULL) : HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    if (SUCCEEDED(result))
        result = compile(hlsl, sizeof(hlsl) - 1, NULL, NULL, NULL, "pixel", "ps_5_0", flags, 0, &pixel_code, NULL);
    report("shaderCompiler", (DWORD)result);
    if (FAILED(result)) goto cleanup;
    result = ID3D11Device_CreateVertexShader(graphics->device, ID3D10Blob_GetBufferPointer(vertex_code),
                                             ID3D10Blob_GetBufferSize(vertex_code), NULL, &vertex);
    if (FAILED(result)) goto cleanup;
    result = ID3D11Device_CreatePixelShader(graphics->device, ID3D10Blob_GetBufferPointer(pixel_code),
                                            ID3D10Blob_GetBufferSize(pixel_code), NULL, &pixel);
    if (FAILED(result)) goto cleanup;
    result = create_target(graphics, &target);
    if (FAILED(result)) goto cleanup;

    const FLOAT black[] = {0, 0, 0, 1};
    const D3D11_VIEWPORT viewport = {0, 0, target_size, target_size, 0, 1};
    ID3D11DeviceContext_ClearRenderTargetView(graphics->context, target.view, black);
    ID3D11DeviceContext_OMSetRenderTargets(graphics->context, 1, &target.view, NULL);
    ID3D11DeviceContext_RSSetViewports(graphics->context, 1, &viewport);
    ID3D11DeviceContext_IASetPrimitiveTopology(graphics->context, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(graphics->context, vertex, NULL, 0);
    ID3D11DeviceContext_PSSetShader(graphics->context, pixel, NULL, 0);
    ID3D11DeviceContext_Draw(graphics->context, 3, 0);
    ID3D11DeviceContext_OMSetRenderTargets(graphics->context, 0, NULL, NULL);
    D3D11_MAPPED_SUBRESOURCE mapped;
    result = read_target(graphics, &target, &mapped);
    if (FAILED(result)) goto cleanup;
    unsigned incorrect = 0;
    for (UINT y = 0; y < target_size; ++y) {
        const DWORD *row = (const DWORD *)((const BYTE *)mapped.pData + y * mapped.RowPitch);
        for (UINT x = 0; x < target_size; ++x) {
            const BOOL diagonal = (x < target_size / 2) == (y < target_size / 2);
            incorrect += row[x] != (diagonal ? 0xff00ff00u : 0xffff00ffu);
        }
    }
    ID3D11DeviceContext_Unmap(graphics->context, (ID3D11Resource *)target.staging, 0);
    report("wrongShaderPixels", incorrect);
    if (incorrect) result = E_FAIL;

cleanup:
    release_target(&target);
    RELEASE(pixel);
    RELEASE(vertex);
    RELEASE(pixel_code);
    RELEASE(vertex_code);
    if (compiler) FreeLibrary(compiler);
    return result;
}

static HRESULT clear_typed_buffer(Graphics *graphics, ID3D11DeviceContext1 *context1) {
    const UINT initial[16] = {0};
    const D3D11_SUBRESOURCE_DATA data = {initial, 0, 0};
    D3D11_BUFFER_DESC desc = {sizeof(initial), D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, 0, 0};
    ID3D11Buffer *buffer = NULL, *staging = NULL;
    ID3D11UnorderedAccessView *view = NULL;
    HRESULT result = ID3D11Device_CreateBuffer(graphics->device, &desc, &data, &buffer);
    if (FAILED(result)) goto cleanup;

    D3D11_UNORDERED_ACCESS_VIEW_DESC view_desc = {0};
    view_desc.Format = DXGI_FORMAT_R32_UINT;
    view_desc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    view_desc.Buffer.FirstElement = 3;
    view_desc.Buffer.NumElements = 8;
    result = ID3D11Device_CreateUnorderedAccessView(graphics->device, (ID3D11Resource *)buffer, &view_desc, &view);
    if (FAILED(result)) goto cleanup;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    result = ID3D11Device_CreateBuffer(graphics->device, &desc, NULL, &staging);
    if (FAILED(result)) goto cleanup;

    const FLOAT value[] = {235, 0, 0, 0};
    const D3D11_RECT rect = {2, 0, 6, 1};
    ID3D11DeviceContext1_ClearView(context1, (ID3D11View *)view, value, &rect, 1);
    ID3D11DeviceContext_CopyResource(graphics->context, (ID3D11Resource *)staging, (ID3D11Resource *)buffer);
    D3D11_MAPPED_SUBRESOURCE mapped;
    result = ID3D11DeviceContext_Map(graphics->context, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(result)) goto cleanup;
    const UINT *values = mapped.pData;
    unsigned incorrect = 0, changed = 0;
    for (UINT i = 0; i < ARRAYSIZE(initial); ++i) {
        incorrect += values[i] != (i >= 5 && i < 9 ? 235u : 0u);
        changed |= (values[i] != 0) << i;
    }
    ID3D11DeviceContext_Unmap(graphics->context, (ID3D11Resource *)staging, 0);
    report("wrongBufferWords", incorrect);
    report("changedBufferWordMask", changed);
    if (incorrect) result = E_FAIL;

cleanup:
    RELEASE(staging);
    RELEASE(view);
    RELEASE(buffer);
    return result;
}

static HRESULT query_timestamp(Graphics *graphics) {
    const D3D11_QUERY_DESC desc = {D3D11_QUERY_TIMESTAMP, 0};
    ID3D11Query *query = NULL;
    HRESULT result = ID3D11Device_CreateQuery(graphics->device, &desc, &query);
    if (FAILED(result)) return result;
    ID3D11DeviceContext_End(graphics->context, (ID3D11Asynchronous *)query);
    ID3D11DeviceContext_Flush(graphics->context);
    ULONGLONG deadline = GetTickCount64() + 5000;
    UINT64 timestamp = 0;
    do {
        result = ID3D11DeviceContext_GetData(graphics->context, (ID3D11Asynchronous *)query, &timestamp,
                                            sizeof(timestamp), D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (result != S_FALSE) break;
        Sleep(1);
    } while (GetTickCount64() < deadline);
    report("timestampReported", timestamp != 0);
    if (result == S_OK && !timestamp) result = E_FAIL;
    if (result == S_OK) {
        UINT64 sentinel = ~(UINT64)0;
        result = ID3D11DeviceContext_GetData(graphics->context, (ID3D11Asynchronous *)query, &sentinel, 0,
                                            D3D11_ASYNC_GETDATA_DONOTFLUSH);
        report("statusPreservedBuffer", sentinel == ~(UINT64)0);
        if (sentinel != ~(UINT64)0) result = E_FAIL;
    }
    RELEASE(query);
    return result;
}

static void drain_window_messages(void) {
    MSG message;
    while (PeekMessageW(&message, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}

static HRESULT wait_for_visible_swapchain(IDXGISwapChain *swapchain) {
    const ULONGLONG began = GetTickCount64();
    HRESULT result;
    do {
        drain_window_messages();
        result = IDXGISwapChain_Present(swapchain, 0, DXGI_PRESENT_TEST);
        if (result != DXGI_STATUS_OCCLUDED) break;
        Sleep(20);
    } while (GetTickCount64() - began < 2000);
    return result;
}

static HRESULT present(Graphics *graphics, BOOL warp, BOOL rgb10, DWORD duration, DWORD witness) {
    ID3D11Texture2D *buffer = NULL;
    ID3D11RenderTargetView *view = NULL;
    HRESULT result = IDXGISwapChain_GetBuffer(graphics->swapchain, 0, &IID_ID3D11Texture2D, (void **)&buffer);
    if (FAILED(result)) goto cleanup;
    result = ID3D11Device_CreateRenderTargetView(graphics->device, (ID3D11Resource *)buffer, NULL, &view);
    if (FAILED(result)) goto cleanup;
    ULONGLONG began = GetTickCount64();
    FLOAT red = rgb10 ? 0.375f : 0.125f;
    FLOAT blue = rgb10 ? 0.625f : 0.75f;
    if (warp) {
        red = 0.625f;
        blue = 0.25f;
    }
    if (witness) {
        red = (float)(32 + 24 * witness) / 255.0f;
        blue = (float)(224 - 16 * witness) / 255.0f;
    }
    UINT frames = 0;
    BOOL tried_visibility_recovery = FALSE;
    while (GetTickCount64() - began < duration && frames < 65536) {
        drain_window_messages();
        const FLOAT color[] = {red, (float)(16 + frames % 224) / 255.0f, blue, 1.0f};
        ID3D11DeviceContext_ClearRenderTargetView(graphics->context, view, color);
        result = IDXGISwapChain_Present(graphics->swapchain, 1, 0);
        if (result == DXGI_STATUS_OCCLUDED && !frames && !tried_visibility_recovery) {
            tried_visibility_recovery = TRUE;
            result = wait_for_visible_swapchain(graphics->swapchain);
            report("initialVisibilityRecovery", (DWORD)result);
            if (result == S_OK) {
                began = GetTickCount64();
                continue;
            }
        }
        if (result != S_OK) break;
        ++frames;
    }
    const DWORD elapsed = (DWORD)(GetTickCount64() - began);
    report("presentElapsedMs", elapsed);
    report("successfulPresents", frames);
    if (result == S_OK && (!frames || elapsed < duration)) result = E_FAIL;

cleanup:
    RELEASE(view);
    RELEASE(buffer);
    return result;
}

static DWORD parse_quantity(const WCHAR *text, DWORD maximum) {
    DWORD value = 0;
    for (; *text >= L'0' && *text <= L'9'; ++text) {
        value = value * 10 + (*text - L'0');
        if (value > maximum) return 0;
    }
    return *text == L'\0' ? value : 0;
}

static BOOL matches_mode(const DEVMODEW *mode, DWORD width, DWORD height, DWORD refresh) {
    return mode->dmPelsWidth == width && mode->dmPelsHeight == height &&
           mode->dmDisplayFrequency == refresh && mode->dmBitsPerPel == 32 &&
           !(mode->dmDisplayFlags & DM_INTERLACED);
}

static BOOL matches_refresh(DXGI_RATIONAL rate, DWORD requested_hz) {
    const UINT denominator = rate.Denominator;
    if (!denominator) return FALSE;
    const UINT whole_hz = rate.Numerator / denominator;
    const UINT remainder = rate.Numerator % denominator;
    return whole_hz + (remainder >= denominator - denominator / 2) == requested_hz;
}

static LONG apply_mode(LPCWSTR display, DWORD width, DWORD height, DWORD refresh) {
    for (DWORD index = 0; index < 1024; ++index) {
        DEVMODEW mode = {0};
        mode.dmSize = sizeof(mode);
        if (!EnumDisplaySettingsW(display, index, &mode)) break;
        char line[64];
        int length = wsprintfA(line, "availableMode=%lu,%lu,%lu\r\n", mode.dmPelsWidth, mode.dmPelsHeight,
                               mode.dmDisplayFrequency);
        DWORD written;
        WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), line, (DWORD)length, &written, NULL);
        if (matches_mode(&mode, width, height, refresh)) {
            report("modeEnumerated", TRUE);
            report("modeIndex", index);
            const LONG result = change_display_mode(display, &mode, CDS_TEST);
            report("modeTestStatus", (DWORD)result);
            return result == DISP_CHANGE_SUCCESSFUL ? change_display_mode(display, &mode, CDS_FULLSCREEN) : result;
        }
    }
    report("modeEnumerated", FALSE);
    return DISP_CHANGE_BADMODE;
}

void __cdecl mvo_graphics_start(void) {
    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    BOOL warp = FALSE, fullscreen = FALSE, rgb10 = FALSE, arguments_valid = argv != NULL;
    BOOL exclusive = FALSE;
    DWORD width = 0, height = 0, refresh = 0;
    DWORD seconds = 0, witness = 0;
    for (int i = 1; i < argc && arguments_valid; ++i) {
        if (!lstrcmpW(argv[i], L"--warp")) warp = TRUE;
        else if (!lstrcmpW(argv[i], L"--fullscreen")) fullscreen = TRUE;
        else if (!lstrcmpW(argv[i], L"--rgb10")) rgb10 = TRUE;
        else if (!lstrcmpW(argv[i], L"--exclusive")) {
            exclusive = TRUE;
            fullscreen = TRUE;
        } else if (!lstrcmpW(argv[i], L"--seconds") && !seconds && argc - i >= 2) {
            seconds = parse_quantity(argv[++i], 60);
            arguments_valid = seconds != 0;
        } else if (!lstrcmpW(argv[i], L"--witness") && !witness && argc - i >= 2) {
            witness = parse_quantity(argv[++i], 3);
            arguments_valid = witness != 0;
        } else if (!lstrcmpW(argv[i], L"--mode") && !width && argc - i >= 4) {
            width = parse_quantity(argv[++i], 8192);
            height = parse_quantity(argv[++i], 8192);
            refresh = parse_quantity(argv[++i], 1000);
            arguments_valid = width && height && refresh;
            fullscreen = TRUE;
        } else arguments_valid = FALSE;
    }
    if (argv) LocalFree(argv);
    if (!arguments_valid) ExitProcess(2);
    SetProcessDPIAware();
    DISPLAY_DEVICEW primary;
    const LPCWSTR display = find_attached_primary_display(&primary) ? primary.DeviceName : NULL;
    report("attachedPrimaryDisplay", display != NULL);
    if (width && !display) {
        report("modeChangeStatus", (DWORD)DISP_CHANGE_FAILED);
        ExitProcess(3);
    }
    DEVMODEW original = {0};
    original.dmSize = sizeof(original);
    const BOOL had_original = EnumDisplaySettingsW(display, ENUM_CURRENT_SETTINGS, &original);
    BOOL changed = FALSE;
    if (width && (!had_original || !matches_mode(&original, width, height, refresh))) {
        const LONG status = had_original ? apply_mode(display, width, height, refresh) : DISP_CHANGE_FAILED;
        report("modeChangeStatus", (DWORD)status);
        if (status != DISP_CHANGE_SUCCESSFUL) ExitProcess(3);
        changed = TRUE;
    }

    DEVMODEW mode = {0};
    mode.dmSize = sizeof(mode);
    const BOOL has_mode = EnumDisplaySettingsW(display, ENUM_CURRENT_SETTINGS, &mode);
    if (has_mode) {
        report("primaryWidth", mode.dmPelsWidth);
        report("primaryHeight", mode.dmPelsHeight);
        report("primaryRefreshHz", mode.dmDisplayFrequency);
    }
    if (fullscreen && (!has_mode || (width && !matches_mode(&mode, width, height, refresh)))) {
        if (changed) report("modeRestoreStatus", (DWORD)change_display_mode(display, &original, CDS_FULLSCREEN));
        ExitProcess(3);
    }
    const UINT render_width = fullscreen ? mode.dmPelsWidth : 512;
    const UINT render_height = fullscreen ? mode.dmPelsHeight : 384;
    const int offset = fullscreen ? 0 : 32;
    report("renderWidth", render_width);
    report("renderHeight", render_height);
    HWND window = CreateWindowExW(WS_EX_TOPMOST, L"STATIC", L"macOpenVM D3D11 fixture", WS_POPUP | WS_VISIBLE,
                                 mode.dmPosition.x + offset, mode.dmPosition.y + offset,
                                 render_width, render_height, NULL, NULL, GetModuleHandleW(NULL), NULL);
    if (window) SetForegroundWindow(window);
    report("foregroundWindow", window && GetForegroundWindow() == window);
    HMODULE library = LoadLibraryExW(L"d3d11.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN create = library ?
        (PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN)(void *)GetProcAddress(library, "D3D11CreateDeviceAndSwapChain") : NULL;
    Graphics graphics = {0};
    DXGI_SWAP_CHAIN_DESC swap = {0};
    swap.BufferDesc.Width = render_width;
    swap.BufferDesc.Height = render_height;
    swap.BufferDesc.Format = rgb10 ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    report("swapchainFormat", swap.BufferDesc.Format);
    swap.SampleDesc.Count = 1;
    swap.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swap.BufferCount = 2;
    swap.OutputWindow = window;
    swap.Windowed = TRUE;
    swap.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    if (exclusive) swap.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    const D3D_FEATURE_LEVEL requested[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL level = 0;
    HRESULT device_result = create && window ? create(NULL, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE,
        NULL, 0, requested, ARRAYSIZE(requested), D3D11_SDK_VERSION, &swap, &graphics.swapchain, &graphics.device,
        &level, &graphics.context) : E_FAIL;
    report("deviceAndSwapchain", (DWORD)device_result);
    report("featureLevel", level);
    if (SUCCEEDED(device_result))
        device_result = describe_adapter(&graphics, warp);
    report("requestedAdapter", (DWORD)device_result);

    HRESULT fullscreen_result = S_OK;
    BOOL entered_fullscreen = FALSE;
    if (exclusive && device_result == S_OK) {
        IDXGIOutput *output = NULL;
        DXGI_MODE_DESC requested_mode = swap.BufferDesc;
        requested_mode.RefreshRate.Numerator = mode.dmDisplayFrequency;
        requested_mode.RefreshRate.Denominator = 1;
        DXGI_MODE_DESC output_mode = {0};
        fullscreen_result = IDXGISwapChain_GetContainingOutput(graphics.swapchain, &output);
        if (fullscreen_result == S_OK) {
            fullscreen_result = IDXGIOutput_FindClosestMatchingMode(output, &requested_mode, &output_mode, NULL);
            if (fullscreen_result == S_OK && (output_mode.Width != render_width ||
                output_mode.Height != render_height || output_mode.Format != swap.BufferDesc.Format ||
                !matches_refresh(output_mode.RefreshRate, mode.dmDisplayFrequency))) {
                fullscreen_result = DXGI_ERROR_NOT_FOUND;
            }
        }
        report("exclusiveModeStatus", (DWORD)fullscreen_result);
        if (fullscreen_result == S_OK) {
            report("exclusiveModeFormat", output_mode.Format);
            report("exclusiveRefreshNumerator", output_mode.RefreshRate.Numerator);
            report("exclusiveRefreshDenominator", output_mode.RefreshRate.Denominator);
            fullscreen_result = IDXGISwapChain_ResizeTarget(graphics.swapchain, &output_mode);
        }
        if (fullscreen_result == S_OK) {
            fullscreen_result = IDXGISwapChain_SetFullscreenState(graphics.swapchain, TRUE, output);
            entered_fullscreen = fullscreen_result == S_OK;
        }
        RELEASE(output);
        if (entered_fullscreen) {
            BOOL active = FALSE;
            fullscreen_result = IDXGISwapChain_GetFullscreenState(graphics.swapchain, &active, NULL);
            if (fullscreen_result == S_OK) {
                output_mode.RefreshRate.Numerator = 0;
                output_mode.RefreshRate.Denominator = 0;
                fullscreen_result = active ? IDXGISwapChain_ResizeTarget(graphics.swapchain, &output_mode) : E_FAIL;
            }
            if (fullscreen_result == S_OK) {
                fullscreen_result = IDXGISwapChain_ResizeBuffers(graphics.swapchain,
                    swap.BufferCount, render_width, render_height, swap.BufferDesc.Format, swap.Flags);
            }
        }
        report("exclusiveFullscreen", (DWORD)fullscreen_result);
    }

    HRESULT texture = E_FAIL, buffer = E_FAIL, shaders = E_FAIL, query = E_FAIL, scanout = E_FAIL;
    if (SUCCEEDED(device_result) && fullscreen_result == S_OK) {
        D3D11_FEATURE_DATA_D3D11_OPTIONS options = {0};
        HRESULT status = ID3D11Device_CheckFeatureSupport(graphics.device, D3D11_FEATURE_D3D11_OPTIONS,
                                                         &options, sizeof(options));
        report("clearViewAdvertised", SUCCEEDED(status) && options.ClearView);
        ID3D11DeviceContext1 *context1 = NULL;
        if (SUCCEEDED(status) && options.ClearView && SUCCEEDED(ID3D11DeviceContext_QueryInterface(graphics.context,
                &IID_ID3D11DeviceContext1, (void **)&context1))) {
            texture = clear_texture(&graphics, context1);
            buffer = clear_typed_buffer(&graphics, context1);
        }
        RELEASE(context1);
        shaders = draw_shaders(&graphics);
        query = query_timestamp(&graphics);
        scanout = present(&graphics, warp, rgb10, seconds ? seconds * 1000 : 8000, witness);
    }
    report("textureClearView", (DWORD)texture);
    report("bufferClearView", (DWORD)buffer);
    report("shaderDraw", (DWORD)shaders);
    report("timestampQuery", (DWORD)query);
    report("flipPresent", (DWORD)scanout);
    HRESULT windowed_result = S_OK;
    BOOL retained_fullscreen = TRUE;
    if (entered_fullscreen) {
        retained_fullscreen = FALSE;
        HRESULT status = IDXGISwapChain_GetFullscreenState(graphics.swapchain, &retained_fullscreen, NULL);
        retained_fullscreen = status == S_OK && retained_fullscreen;
        report("exclusiveRetained", retained_fullscreen);
        windowed_result = IDXGISwapChain_SetFullscreenState(graphics.swapchain, FALSE, NULL);
        report("exclusiveRestoreStatus", (DWORD)windowed_result);
    }
    RELEASE(graphics.swapchain);
    RELEASE(graphics.context);
    RELEASE(graphics.device);
    if (library) FreeLibrary(library);
    if (window) DestroyWindow(window);
    BOOL passed = device_result == S_OK && texture == S_OK && buffer == S_OK && shaders == S_OK &&
                  query == S_OK && scanout == S_OK && retained_fullscreen && windowed_result == S_OK;
    if (changed) {
        const LONG restored = change_display_mode(display, &original, CDS_FULLSCREEN);
        report("modeRestoreStatus", (DWORD)restored);
        passed = passed && restored == DISP_CHANGE_SUCCESSFUL;
    }
    report("fixturePassed", passed);
    ExitProcess(passed ? 0 : 1);
}
