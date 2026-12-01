// SPDX-License-Identifier: Apache-2.0
/*
 * Build with llvm-mingw from the repository root.
 * aarch64-w64-mingw32-clang -std=c11 -D_WIN32_WINNT=0x0a00 -O2 \
 *   -ffreestanding -fno-builtin -fno-stack-protector -nostdlib \
 *   -Wl,-e,mvo_d3d12_start -Wl,--subsystem,console \
 *   Benchmarks/WindowsD3D12Readback.c -lkernel32 -luser32 -lshell32 -o MVODX12.EXE
 *
 * Pass the pinned cs_root_constant_indexing_code_dxil binary documented in
 * Benchmarks/results/dxil-metal-rendering-2026-11-24.json. The probe selects the
 * VirtIO display adapter and reads back a Shader Model 6.0 compute dispatch.
 */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <initguid.h>
#include <d3d12.h>
#include <dxgi1_2.h>
#include <shellapi.h>
#include <stdint.h>

#define RELEASE(object) do { if (object) IUnknown_Release((IUnknown *)(object)); } while (0)
#define CHECK(operation) do { \
    result = (operation); \
    report(#operation, (unsigned long)result); \
    if (FAILED(result)) goto done; \
} while (0)

enum { group_count = 12, buffer_words = group_count + 2 };
static const UINT buffer_bytes = buffer_words * sizeof(uint32_t);
static unsigned char shader_bytecode[32768];

void *memset(void *destination, int value, size_t size) {
    unsigned char *bytes = destination;
    while (size--)
        *bytes++ = (unsigned char)value;
    return destination;
}

static void report(const char *name, unsigned long value) {
    char line[380];
    int length = wsprintfA(line, "%s=0x%08lX\r\n", name, value);
    DWORD written;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), line, (DWORD)length, &written, NULL);
}

static uint32_t expected_word(unsigned index) {
    return 0x10203040u ^ ((index + 1) * 0x01020103u);
}

static uint32_t little_endian_dword(const unsigned char *bytes) {
    return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 |
           (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

static BOOL contains_shader_model_6_compute(DWORD byte_count) {
    const unsigned char *bytes = shader_bytecode;
    if (little_endian_dword(bytes) != 0x43425844 ||
        little_endian_dword(bytes + 24) != byte_count)
        return FALSE;
    uint32_t chunks = little_endian_dword(bytes + 28);
    if (chunks > (byte_count - 32) / 4)
        return FALSE;
    for (uint32_t index = 0; index < chunks; index++) {
        uint32_t offset = little_endian_dword(bytes + 32 + index * 4);
        if (offset < 32 + chunks * 4 || offset > byte_count - 8)
            return FALSE;
        uint32_t length = little_endian_dword(bytes + offset + 4);
        if (length > byte_count - offset - 8)
            return FALSE;
        if (length >= 4 && little_endian_dword(bytes + offset) == 0x4c495844) {
            uint32_t version = little_endian_dword(bytes + offset + 8);
            return (version >> 16) == 5 && (version & 0xfff0) == 0x60;
        }
    }
    return FALSE;
}

static SIZE_T read_shader(const WCHAR *path) {
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
        return 0;
    LARGE_INTEGER size;
    DWORD read_bytes = 0;
    BOOL ok = GetFileSizeEx(file, &size) && size.QuadPart >= 32 &&
              size.QuadPart <= (LONGLONG)sizeof(shader_bytecode) &&
              ReadFile(file, shader_bytecode, (DWORD)size.QuadPart, &read_bytes, NULL) &&
              read_bytes == (DWORD)size.QuadPart;
    CloseHandle(file);
    return ok && contains_shader_model_6_compute(read_bytes) ? read_bytes : 0;
}

static HRESULT select_virtio(IDXGIFactory1 *factory, IDXGIAdapter1 **adapter) {
    for (UINT index = 0; index < 64; index++) {
        HRESULT result = IDXGIFactory1_EnumAdapters1(factory, index, adapter);
        if (FAILED(result))
            return result;
        DXGI_ADAPTER_DESC1 desc;
        result = IDXGIAdapter1_GetDesc1(*adapter, &desc);
        if (SUCCEEDED(result) && desc.VendorId == 0x1af4 && desc.DeviceId == 0x1050 &&
            !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
            report("adapterVendor", desc.VendorId);
            report("adapterDevice", desc.DeviceId);
            return S_OK;
        }
        RELEASE(*adapter);
        *adapter = NULL;
    }
    return DXGI_ERROR_NOT_FOUND;
}

static HRESULT buffer(ID3D12Device *device, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state,
                      D3D12_RESOURCE_FLAGS flags, ID3D12Resource **resource) {
    D3D12_HEAP_PROPERTIES heap = {0};
    heap.Type = type;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc = {0};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = buffer_bytes;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    return ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE,
        &desc, state, NULL, &IID_ID3D12Resource, (void **)resource);
}

static void transition(ID3D12GraphicsCommandList *list, ID3D12Resource *resource,
                       D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER barrier = {0};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = from;
    barrier.Transition.StateAfter = to;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
}

typedef HRESULT (WINAPI *FactoryProc)(REFIID, void **);
typedef HRESULT (WINAPI *DeviceProc)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
typedef HRESULT (WINAPI *SerializeProc)(const D3D12_ROOT_SIGNATURE_DESC *,
                                       D3D_ROOT_SIGNATURE_VERSION, ID3DBlob **, ID3DBlob **);

static HRESULT readback(SIZE_T shader_bytes) {
    HRESULT result = E_FAIL;
    HMODULE dxgi = LoadLibraryExW(L"dxgi.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HMODULE d3d12 = LoadLibraryExW(L"d3d12.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    FactoryProc create_factory = dxgi ? (FactoryProc)GetProcAddress(dxgi, "CreateDXGIFactory1") : NULL;
    DeviceProc create_device = d3d12 ? (DeviceProc)GetProcAddress(d3d12, "D3D12CreateDevice") : NULL;
    SerializeProc serialize = d3d12 ? (SerializeProc)GetProcAddress(d3d12, "D3D12SerializeRootSignature") : NULL;
    IDXGIFactory1 *factory = NULL;
    IDXGIAdapter1 *adapter = NULL;
    ID3D12Device *device = NULL;
    ID3D12RootSignature *root = NULL;
    ID3DBlob *root_bytes = NULL;
    ID3D12PipelineState *pipeline = NULL;
    ID3D12CommandQueue *queue = NULL;
    ID3D12CommandAllocator *allocator = NULL;
    ID3D12GraphicsCommandList *list = NULL;
    ID3D12Fence *fence = NULL;
    ID3D12Resource *upload = NULL, *output = NULL, *download = NULL;
    HANDLE event = NULL;
    if (!create_factory || !create_device || !serialize)
        goto done;
    CHECK(create_factory(&IID_IDXGIFactory1, (void **)&factory));
    CHECK(select_virtio(factory, &adapter));
    CHECK(create_device((IUnknown *)adapter, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device));
    D3D12_FEATURE_DATA_SHADER_MODEL model = {D3D_SHADER_MODEL_6_0};
    CHECK(ID3D12Device_CheckFeatureSupport(device, D3D12_FEATURE_SHADER_MODEL, &model, sizeof(model)));
    report("shaderModel", model.HighestShaderModel);
    if (model.HighestShaderModel < D3D_SHADER_MODEL_6_0) {
        result = DXGI_ERROR_UNSUPPORTED;
        goto done;
    }

    D3D12_ROOT_PARAMETER parameters[2] = {0};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[0].Constants.Num32BitValues = group_count * 4;
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    D3D12_ROOT_SIGNATURE_DESC root_desc = {0};
    root_desc.NumParameters = 2;
    root_desc.pParameters = parameters;
    CHECK(serialize(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &root_bytes, NULL));
    CHECK(ID3D12Device_CreateRootSignature(device, 0, ID3D10Blob_GetBufferPointer(root_bytes),
        ID3D10Blob_GetBufferSize(root_bytes), &IID_ID3D12RootSignature, (void **)&root));
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline_desc = {0};
    pipeline_desc.pRootSignature = root;
    pipeline_desc.CS.pShaderBytecode = shader_bytecode;
    pipeline_desc.CS.BytecodeLength = shader_bytes;
    CHECK(ID3D12Device_CreateComputePipelineState(device, &pipeline_desc,
        &IID_ID3D12PipelineState, (void **)&pipeline));

    D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    CHECK(ID3D12Device_CreateCommandQueue(device, &queue_desc, &IID_ID3D12CommandQueue, (void **)&queue));
    CHECK(ID3D12Device_CreateCommandAllocator(device, queue_desc.Type,
        &IID_ID3D12CommandAllocator, (void **)&allocator));
    CHECK(ID3D12Device_CreateCommandList(device, 0, queue_desc.Type, allocator, pipeline,
        &IID_ID3D12GraphicsCommandList, (void **)&list));
    CHECK(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));
    CHECK(buffer(device, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ,
        D3D12_RESOURCE_FLAG_NONE, &upload));
    CHECK(buffer(device, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, &output));
    CHECK(buffer(device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
        D3D12_RESOURCE_FLAG_NONE, &download));

    event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!event) {
        result = HRESULT_FROM_WIN32(GetLastError());
        goto done;
    }
    uint32_t *mapped = NULL;
    D3D12_RANGE empty = {0, 0}, whole = {0, buffer_bytes};
    CHECK(ID3D12Resource_Map(upload, 0, &empty, (void **)&mapped));
    for (unsigned index = 0; index < buffer_words; index++)
        mapped[index] = 0xdeadbeef;
    ID3D12Resource_Unmap(upload, 0, &whole);
    ID3D12GraphicsCommandList_CopyBufferRegion(list, output, 0, upload, 0, buffer_bytes);
    transition(list, output, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    uint32_t constants[group_count * 4];
    for (unsigned index = 0; index < group_count; index++) {
        constants[index * 4] = expected_word(index);
        constants[index * 4 + 1] = ~expected_word(index);
        constants[index * 4 + 2] = 0xf0f0f0f0;
        constants[index * 4 + 3] = 0x0f0f0f0f;
    }
    ID3D12GraphicsCommandList_SetComputeRootSignature(list, root);
    ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(list, 0, group_count * 4, constants, 0);
    ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(list, 1, ID3D12Resource_GetGPUVirtualAddress(output));
    ID3D12GraphicsCommandList_Dispatch(list, group_count, 1, 1);
    transition(list, output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    ID3D12GraphicsCommandList_CopyBufferRegion(list, download, 0, output, 0, buffer_bytes);
    CHECK(ID3D12GraphicsCommandList_Close(list));

    ID3D12CommandList *batch[] = {(ID3D12CommandList *)list};
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, batch);
    CHECK(ID3D12CommandQueue_Signal(queue, fence, 1));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, event));
    DWORD wait = WaitForSingleObject(event, 10000);
    DWORD wait_error = wait == WAIT_FAILED ? GetLastError() : ERROR_TIMEOUT;
    report("waitResult", wait);
    if (wait != WAIT_OBJECT_0 || ID3D12Fence_GetCompletedValue(fence) != 1) {
        result = HRESULT_FROM_WIN32(wait_error);
        goto done;
    }
    CHECK(ID3D12Resource_Map(download, 0, &whole, (void **)&mapped));
    result = S_OK;
    for (unsigned index = 0; index < buffer_words; index++) {
        uint32_t expected = index < group_count ? expected_word(index) : 0xdeadbeef;
        if (mapped[index] != expected) {
            report("firstIncorrectWord", index);
            report("actualValue", mapped[index]);
            report("expectedValue", expected);
            result = E_FAIL;
            break;
        }
    }
    ID3D12Resource_Unmap(download, 0, &empty);
    if (SUCCEEDED(result))
        report("verifiedReadbackWords", buffer_words);

done:
    if (event) CloseHandle(event);
    RELEASE(download);
    RELEASE(output);
    RELEASE(upload);
    RELEASE(fence);
    RELEASE(list);
    RELEASE(allocator);
    RELEASE(queue);
    RELEASE(pipeline);
    RELEASE(root);
    RELEASE(root_bytes);
    RELEASE(device);
    RELEASE(adapter);
    RELEASE(factory);
    if (dxgi) FreeLibrary(dxgi);
    if (d3d12) FreeLibrary(d3d12);
    return result;
}

void mvo_d3d12_start(void) {
    int count = 0;
    WCHAR **arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    SIZE_T shader_bytes = arguments && count == 2 ? read_shader(arguments[1]) : 0;
    if (arguments) LocalFree(arguments);
    HRESULT result = shader_bytes ? readback(shader_bytes) : HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    report("result", (unsigned long)result);
    ExitProcess(FAILED(result) ? 1 : 0);
}
