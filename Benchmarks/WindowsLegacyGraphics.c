// SPDX-License-Identifier: Apache-2.0
// Build for i686 Windows to exercise the same emulation path as 32-bit games.
// From this directory with llvm-mingw:
// i686-w64-mingw32-clang -D_WIN32_WINNT=0x0A00 -O2 -Wall -Wextra -Werror -nostdlib
//   -Wl,-e,_legacy_graphics_probe -Wl,--subsystem,windows WindowsLegacyGraphics.c
//   -luser32 -lkernel32 -o LegacyGraphics.exe
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d8.h>
// The legacy header supplies this type before DXGI sees it.
#ifndef D3DCOLORVALUE_DEFINED
#define D3DCOLORVALUE_DEFINED
#endif
#include <d3d11.h>

typedef IDirect3D8 *(WINAPI *Create8)(UINT);
typedef HRESULT (WINAPI *Create11)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT,
    const D3D_FEATURE_LEVEL *, UINT, UINT, ID3D11Device **, D3D_FEATURE_LEVEL *,
    ID3D11DeviceContext **);

static HRESULT probe_d3d8(HWND window) {
    HMODULE library = LoadLibraryExW(L"d3d8.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!library) return HRESULT_FROM_WIN32(GetLastError());

    Create8 create = (Create8)(void *)GetProcAddress(library, "Direct3DCreate8");
    IDirect3D8 *api = create ? create(D3D_SDK_VERSION) : NULL;
    HRESULT result = api ? S_OK : D3DERR_NOTAVAILABLE;
    if (api) {
        D3DDISPLAYMODE mode;
        result = IDirect3D8_GetAdapterDisplayMode(api, D3DADAPTER_DEFAULT, &mode);
        if (SUCCEEDED(result)) {
            D3DPRESENT_PARAMETERS parameters = {0};
            parameters.Windowed = TRUE;
            parameters.BackBufferFormat = mode.Format;
            parameters.SwapEffect = D3DSWAPEFFECT_DISCARD;
            parameters.hDeviceWindow = window;
            IDirect3DDevice8 *device = NULL;
            result = IDirect3D8_CreateDevice(api, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL,
                window, D3DCREATE_SOFTWARE_VERTEXPROCESSING, &parameters, &device);
            if (device) IDirect3DDevice8_Release(device);
        }
        IDirect3D8_Release(api);
    }
    FreeLibrary(library);
    return result;
}

static HRESULT probe_d3d11(Create11 create, D3D_DRIVER_TYPE driver) {
    if (!create) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    const D3D_FEATURE_LEVEL requested = D3D_FEATURE_LEVEL_11_0;
    ID3D11Device *device = NULL;
    HRESULT result = create(NULL, driver, NULL, 0, &requested, 1,
        D3D11_SDK_VERSION, &device, NULL, NULL);
    if (device) ID3D11Device_Release(device);
    return result;
}

void __cdecl legacy_graphics_probe(void) {
    HWND window = CreateWindowExW(0, L"STATIC", L"macOpenVM graphics probe",
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 640, 480,
        NULL, NULL, GetModuleHandleW(NULL), NULL);
    HRESULT direct3d8 = window ? probe_d3d8(window) : HRESULT_FROM_WIN32(GetLastError());
    if (window) DestroyWindow(window);

    HMODULE d3d11 = LoadLibraryExW(L"d3d11.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HRESULT d3d11_load = d3d11 ? S_OK : HRESULT_FROM_WIN32(GetLastError());
    Create11 create = d3d11 ? (Create11)(void *)GetProcAddress(d3d11, "D3D11CreateDevice") : NULL;
    HRESULT hardware = d3d11 ? probe_d3d11(create, D3D_DRIVER_TYPE_HARDWARE) : d3d11_load;
    HRESULT warp = d3d11 ? probe_d3d11(create, D3D_DRIVER_TYPE_WARP) : d3d11_load;
    if (d3d11) FreeLibrary(d3d11);

    WCHAR report[350];
    wsprintfW(report, L"32-bit graphics device creation\n\n"
        L"Direct3D 8 windowed hardware: 0x%08X\n"
        L"Direct3D 11 hardware (FL 11.0): 0x%08X\n"
        L"Direct3D 11 software (FL 11.0): 0x%08X\n\n"
        L"0x00000000 means the device was created.",
        (unsigned int)direct3d8, (unsigned int)hardware, (unsigned int)warp);
    MessageBoxW(NULL, report, L"macOpenVM Legacy Graphics Probe", MB_OK | MB_ICONINFORMATION);
    ExitProcess(0);
}
