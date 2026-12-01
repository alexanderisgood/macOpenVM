// SPDX-License-Identifier: Apache-2.0
// Run with the absolute path to an experimental native DXMT build with D3D12 enabled.
// Pass optional indexed-constants DXIL, then both vertex and pixel bytecode files.
// Pass --sampler with the vkd3d-proton sampler_border_color DXBC fixture to check sampler heaps.
// Pass --allocation-info to check resource sizing in the optional Metal placement build.
// Pass --placed-resources to check resource placement and readback through Direct3D 12.
// Pass --buffer-aliasing to check overlapping placements and an indexed GPU draw.
// Pass --texture-aliasing to check overwritten texture data at shared offsets.
// Pass --texture-copies to check whole-resource and partial texture copies.
// Pass --texture-discard to check full discard initialization and subresource selection.
// Pass --copyable-footprints to check upload and readback staging layouts.
// Pass --texture-staging to check volume uploads and partial buffer readbacks.
// Pass --compressed-staging to check BC1 mip uploads and boxed copies.
// Pass --multisample-resolve to check array and mip resolves.
// Pass --typeless-resolve to check RGBA and BGRA sRGB resolves through typeless textures.
// Pass --format-queries to check plane counts and multisample availability.
#include <d3d12.h>
#include <dxmt_native.h>
#include <com/com_pointer.hpp>
#include <shaders_dxbc.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <future>
#include <initializer_list>
#include <limits>
#include <vector>

using dxmt::Com;

namespace {

class NativeAPI {
  void *library;

public:
  decltype(&D3D12CreateDevice) createDevice;
  decltype(&D3D12SerializeRootSignature) serializeRootSignature;
  decltype(&dxmt_event_create) createEvent;
  decltype(&dxmt_event_wait) waitEvent;
  decltype(&dxmt_event_close) closeEvent;

  explicit NativeAPI(const char *path)
      : library(dlopen(path, RTLD_NOW | RTLD_LOCAL)),
        createDevice(find<decltype(createDevice)>("D3D12CreateDevice")),
        serializeRootSignature(find<decltype(serializeRootSignature)>("D3D12SerializeRootSignature")),
        createEvent(find<decltype(createEvent)>("dxmt_event_create")),
        waitEvent(find<decltype(waitEvent)>("dxmt_event_wait")),
        closeEvent(find<decltype(closeEvent)>("dxmt_event_close")) {}

  NativeAPI(const NativeAPI &) = delete;
  NativeAPI &operator=(const NativeAPI &) = delete;

  ~NativeAPI() {
    if (library)
      dlclose(library);
  }

  explicit operator bool() const {
    return createDevice && serializeRootSignature && createEvent && waitEvent && closeEvent;
  }

private:
  template <typename Function> Function find(const char *name) const {
    return library ? reinterpret_cast<Function>(dlsym(library, name)) : nullptr;
  }
};

bool succeeded(HRESULT result, const char *name) {
  if (result == S_OK)
    return true;
  std::printf("[FAIL] %s returned 0x%08x\n", name, unsigned(result));
  return false;
}

bool expect(bool result, const char *name) {
  std::printf("[%s] %s\n", result ? "PASS" : "FAIL", name);
  return result;
}

Com<ID3D12Resource> createBuffer(ID3D12Device *device, D3D12_HEAP_TYPE type, UINT64 bytes,
                                 D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
  const D3D12_HEAP_PROPERTIES heap{type, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
  const D3D12_RESOURCE_DESC description{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1,
      DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
  Com<ID3D12Resource> buffer;
  if (!succeeded(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &description, state,
          nullptr, IID_PPV_ARGS(&buffer)), "CreateCommittedResource (buffer)"))
    return nullptr;
  return buffer;
}

void transition(ID3D12GraphicsCommandList *commands, ID3D12Resource *resource,
                D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
  D3D12_RESOURCE_BARRIER barrier{};
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
  commands->ResourceBarrier(1, &barrier);
}

void aliasBarrier(ID3D12GraphicsCommandList *commands, ID3D12Resource *before, ID3D12Resource *after) {
  D3D12_RESOURCE_BARRIER barrier{};
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
  barrier.Aliasing = {before, after};
  commands->ResourceBarrier(1, &barrier);
}

bool finish(const NativeAPI &api, ID3D12CommandQueue *queue, ID3D12Fence *fence, UINT64 value) {
  void *event = api.createEvent(0, 0);
  if (!event)
    return expect(false, "create completion event");
  bool passed = succeeded(fence->SetEventOnCompletion(value, event), "SetEventOnCompletion") &&
      succeeded(queue->Signal(fence, value), "queue Signal");
  if (passed)
    passed = expect(api.waitEvent(event, 5'000'000'000) == DXN_WAIT_SIGNALED &&
                    fence->GetCompletedValue() >= value, "GPU completion event");
  if (passed) {
    passed = expect(succeeded(fence->SetEventOnCompletion(value, event), "SetEventOnCompletion (complete)") &&
                    api.waitEvent(event, 0) == DXN_WAIT_SIGNALED, "completed fence signals synchronously");
  }
  api.closeEvent(event);
  return passed;
}

bool verifyDevice(const NativeAPI &api, ID3D12Device *device) {
  auto low = api.createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), nullptr);
  auto high = api.createDevice(nullptr, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), nullptr);
  bool passed = expect(low == S_FALSE, "feature level 11.0 query succeeds");
  passed &= expect(high == DXGI_ERROR_UNSUPPORTED, "unimplemented feature level 12.0 is refused");
  passed &= expect(api.createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Fence), nullptr) == E_NOINTERFACE,
                   "probing an unrelated interface fails");
  void *invalid = device;
  passed &= expect(api.createDevice(device, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), &invalid) == E_INVALIDARG &&
                   !invalid, "non-adapter COM object is rejected and clears the output");

  const D3D_FEATURE_LEVEL wanted[]{D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_11_0};
  D3D12_FEATURE_DATA_FEATURE_LEVELS levels{2, wanted, D3D_FEATURE_LEVEL_12_0};
  passed &= expect(device->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &levels, sizeof(levels)) == S_OK &&
                   levels.MaxSupportedFeatureLevel == D3D_FEATURE_LEVEL_11_0, "feature query reports the implemented level");
  levels.NumFeatureLevels = 1;
  passed &= expect(device->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &levels, sizeof(levels)) == S_OK &&
                   levels.MaxSupportedFeatureLevel == 0, "feature query reports no match above the implemented level");
  passed &= expect(device->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, nullptr, sizeof(levels)) == E_INVALIDARG,
                   "missing feature query data is rejected");

  const D3D12_HEAP_DESC heap{0,
      {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1},
      D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT, D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS};
  void *heapOutput = device;
  passed &= expect(FAILED(device->CreateHeap(&heap, __uuidof(ID3D12Heap), &heapOutput)) && !heapOutput,
                   "an empty native heap fails and clears the output");
  return passed;
}

bool verifyAllocationInfo(ID3D12Device *device) {
  constexpr UINT64 normal = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
  constexpr UINT64 multisample = D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT;
  constexpr UINT64 invalid = std::numeric_limits<UINT64>::max();

  D3D12_RESOURCE_DESC buffer{};
  buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  buffer.Width = normal + 13;
  buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
  buffer.SampleDesc.Count = 1;
  buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  auto allocation = device->GetResourceAllocationInfo(0, 1, &buffer);
  bool passed = expect(allocation.SizeInBytes == normal * 2 && allocation.Alignment == normal,
                       "buffer size rounds up to the next 64 KiB boundary");

  D3D12_RESOURCE_DESC texture{};
  texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  texture.Width = 128;
  texture.Height = 64;
  texture.DepthOrArraySize = texture.MipLevels = 1;
  texture.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  texture.SampleDesc.Count = 1;
  allocation = device->GetResourceAllocationInfo(1, 1, &texture);
  passed &= expect(allocation.SizeInBytes == normal && allocation.Alignment == normal,
                  "shader-only texture fits one 64 KiB placement");
  texture.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  allocation = device->GetResourceAllocationInfo(0, 1, &texture);
  passed &= expect(allocation.SizeInBytes == normal && allocation.Alignment == normal,
                  "single-sample render target fits one 64 KiB placement");
  texture.Format = DXGI_FORMAT_D32_FLOAT;
  texture.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
  allocation = device->GetResourceAllocationInfo(0, 1, &texture);
  passed &= expect(allocation.SizeInBytes == normal && allocation.Alignment == normal,
                  "depth target fits one 64 KiB placement");

  texture.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  texture.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  texture.SampleDesc.Count = 4;
  allocation = device->GetResourceAllocationInfo(0, 1, &texture);
  passed &= expect(allocation.SizeInBytes == multisample && allocation.Alignment == multisample,
                  "4x multisample texture uses 4 MiB placement alignment");
  D3D12_RESOURCE_DESC mixed[]{buffer, texture, buffer};
  allocation = device->GetResourceAllocationInfo(0, 3, mixed);
  passed &= expect(allocation.SizeInBytes == multisample * 3 && allocation.Alignment == multisample,
                  "interleaved resources align the next resource and pad the final size");
  std::swap(mixed[0], mixed[1]);
  allocation = device->GetResourceAllocationInfo(0, 3, mixed);
  passed &= expect(allocation.SizeInBytes == multisample * 2 && allocation.Alignment == multisample,
                  "changing placement order removes one 4 MiB padding region");

  buffer.Width = invalid;
  passed &= expect(device->GetResourceAllocationInfo(0, 1, &buffer).SizeInBytes == invalid,
                  "unallocatable buffer size returns the documented sentinel");
  passed &= expect(device->GetResourceAllocationInfo(2, 1, &texture).SizeInBytes == invalid &&
                       device->GetResourceAllocationInfo(0, 1, nullptr).SizeInBytes == invalid &&
                       device->GetResourceAllocationInfo(0, 0, &texture).SizeInBytes == invalid,
                  "invalid node and descriptor lists return the documented sentinel");
  texture.MipLevels = 2;
  passed &= expect(device->GetResourceAllocationInfo(0, 1, &texture).SizeInBytes == invalid,
                  "multisampled textures with multiple mip levels are rejected");
  texture.Width = 0;
  texture.MipLevels = 1;
  passed &= expect(device->GetResourceAllocationInfo(0, 1, &texture).SizeInBytes == invalid,
                  "empty textures are rejected before querying Metal");
  return passed;
}

Com<ID3D12Heap> createPlacementHeap(ID3D12Device *device, D3D12_HEAP_TYPE type, D3D12_HEAP_FLAGS flags, UINT slots) {
  const D3D12_HEAP_DESC desc{UINT64(slots) * D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT,
      {type, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1}, 0, flags};
  Com<ID3D12Heap> heap;
  if (!succeeded(device->CreateHeap(&desc, IID_PPV_ARGS(&heap)), "create placement heap"))
    return nullptr;
  return heap;
}

Com<ID3D12Resource> placeResource(ID3D12Device *device, ID3D12Heap *heap, UINT slot,
                                 const D3D12_RESOURCE_DESC &desc, D3D12_RESOURCE_STATES state) {
  Com<ID3D12Resource> resource;
  const UINT64 offset = UINT64(slot) * D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
  if (!succeeded(device->CreatePlacedResource(heap, offset, &desc, state, nullptr, IID_PPV_ARGS(&resource)),
                 "place resource at the requested offset"))
    return nullptr;
  return resource;
}

bool verifyPlacedResources(const NativeAPI &api, ID3D12Device *device, bool testAliases = false,
                           bool testTextureAliases = false) {
  constexpr UINT64 alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
  constexpr UINT side = 16, rowPitch = 256, bytes = side * rowPitch;
  constexpr UINT bufferPatterns[]{0x01234567, 0x76543210};
  const D3D12_RESOURCE_DESC bufferDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1,
      DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
  const D3D12_RESOURCE_DESC textureDesc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, side, side, 1, 1,
      DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};

  auto uploads = createPlacementHeap(device, D3D12_HEAP_TYPE_UPLOAD, D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS, 2);
  auto privates = createPlacementHeap(device, D3D12_HEAP_TYPE_DEFAULT, D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS, 2);
  const UINT resultCount = testTextureAliases ? 8 : testAliases ? 6 : 5;
  auto readbacks = createPlacementHeap(device, D3D12_HEAP_TYPE_READBACK, D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS, resultCount);
  auto textures = createPlacementHeap(device, D3D12_HEAP_TYPE_DEFAULT, D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES, 2);
  auto targets = createPlacementHeap(device, D3D12_HEAP_TYPE_DEFAULT, D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES, 2);
  if (!uploads || !privates || !readbacks || !textures || !targets)
    return false;
  bool passed = expect(privates->GetDesc().Alignment == alignment && privates->GetDesc().SizeInBytes == alignment * 2,
                       "heap reports its complete size and normalized alignment");
  passed &= expect(device->GetCustomHeapProperties(0, D3D12_HEAP_TYPE_READBACK).CPUPageProperty ==
                       D3D12_CPU_PAGE_PROPERTY_WRITE_BACK, "readback heaps use CPU write-back storage");
  passed &= expect(device->CreatePlacedResource(privates.ptr(), 0, &bufferDesc, D3D12_RESOURCE_STATE_COPY_DEST,
                                               nullptr, __uuidof(ID3D12Resource), nullptr) == S_FALSE,
                   "placement validation accepts a valid unused offset");
  auto invalid = [&](ID3D12Heap *heap, UINT64 offset, const D3D12_RESOURCE_DESC &desc, HRESULT error) {
    void *output = device;
    return device->CreatePlacedResource(heap, offset, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                       nullptr, __uuidof(ID3D12Resource), &output) == error && !output;
  };
  passed &= expect(invalid(privates.ptr(), 1, bufferDesc, E_INVALIDARG) &&
                       invalid(privates.ptr(), alignment * 2, bufferDesc, E_INVALIDARG),
                   "misaligned and out-of-range placements fail and clear their outputs");
  passed &= expect(invalid(textures.ptr(), 0, bufferDesc, E_INVALIDARG) &&
                       invalid(targets.ptr(), 0, textureDesc, E_INVALIDARG), "heap flags enforce resource categories");

  std::array<Com<ID3D12Resource>, 2> source, gpu;
  std::array<Com<ID3D12Resource>, 8> result;
  const D3D12_RANGE noRead{0, 0}, all{0, bytes};
  for (UINT i = 0; i < source.size(); ++i) {
    source[i] = placeResource(device, uploads.ptr(), i, bufferDesc, D3D12_RESOURCE_STATE_GENERIC_READ);
    gpu[i] = placeResource(device, privates.ptr(), i, bufferDesc, D3D12_RESOURCE_STATE_COPY_DEST);
    void *mapped = nullptr;
    if (!source[i] || !gpu[i] || !succeeded(source[i]->Map(0, &noRead, &mapped), "map placed upload") || !mapped)
      return false;
    std::fill_n(static_cast<UINT *>(mapped), bytes / sizeof(UINT), bufferPatterns[i]);
    source[i]->Unmap(0, &all);
  }
  Com<ID3D12Resource> alias;
  if (testAliases) {
    auto aliasDesc = bufferDesc;
    aliasDesc.Width = bytes * 2;
    alias = placeResource(device, privates.ptr(), 0, aliasDesc, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!alias || !expect(alias->GetGPUVirtualAddress() == gpu[0]->GetGPUVirtualAddress(),
                          "simultaneous aliases use the same GPU address"))
      return false;
  }
  gpu[0] = nullptr;
  gpu[0] = placeResource(device, privates.ptr(), 0, bufferDesc, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!gpu[0])
    return false;
  passed &= expect(gpu[0]->GetGPUVirtualAddress() && gpu[1]->GetGPUVirtualAddress() &&
                       gpu[0]->GetGPUVirtualAddress() != gpu[1]->GetGPUVirtualAddress(),
                   "recreated range and neighboring range have distinct GPU addresses");
  for (UINT i = 0; i < resultCount; ++i) {
    result[i] = placeResource(device, readbacks.ptr(), i, bufferDesc, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!result[i])
      return false;
  }
  auto shaderTexture = placeResource(device, textures.ptr(), 1, textureDesc, D3D12_RESOURCE_STATE_COPY_DEST);
  auto colorDesc = textureDesc;
  colorDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  auto color = placeResource(device, targets.ptr(), 0, colorDesc, D3D12_RESOURCE_STATE_RENDER_TARGET);
  auto depthDesc = textureDesc;
  depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
  depthDesc.Format = DXGI_FORMAT_D32_FLOAT;
  auto depth = placeResource(device, targets.ptr(), testTextureAliases ? 0 : 1, depthDesc, D3D12_RESOURCE_STATE_DEPTH_WRITE);
  if (!shaderTexture || !color || !depth)
    return false;
  Com<ID3D12Resource> shaderAlias, colorAlias;
  if (testTextureAliases) {
    shaderAlias = placeResource(device, textures.ptr(), 1, textureDesc, D3D12_RESOURCE_STATE_COPY_DEST);
    colorAlias = placeResource(device, targets.ptr(), 0, colorDesc, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (!shaderAlias || !colorAlias)
      return false;
  }
  D3D12_HEAP_FLAGS flags{};
  passed &= expect(color->GetHeapProperties(nullptr, &flags) == S_OK && flags == D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES,
                   "placed texture reports its parent heap properties");
  // Each resource owns its heap through the final GPU readback.
  uploads = nullptr;
  privates = nullptr;
  readbacks = nullptr;
  textures = nullptr;
  targets = nullptr;

  Com<ID3D12CommandQueue> queue;
  Com<ID3D12CommandAllocator> allocator;
  Com<ID3D12GraphicsCommandList> commands;
  Com<ID3D12Fence> fence;
  Com<ID3D12DescriptorHeap> rtv, dsv;
  const D3D12_COMMAND_QUEUE_DESC queueDesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
  const D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, testTextureAliases ? 2u : 1u,
                                          D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
  const D3D12_DESCRIPTOR_HEAP_DESC dsvDesc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
  if (!succeeded(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)), "create placement queue") ||
      !succeeded(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), "allocate commands") ||
      !succeeded(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.ptr(), nullptr,
                                         IID_PPV_ARGS(&commands)), "create placement command list") ||
      !succeeded(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "create placement fence") ||
      !succeeded(device->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&rtv)), "create color views") ||
      !succeeded(device->CreateDescriptorHeap(&dsvDesc, IID_PPV_ARGS(&dsv)), "create depth views"))
    return false;
  for (UINT i = 0; i < source.size(); ++i) {
    commands->CopyBufferRegion(gpu[i].ptr(), 0, source[i].ptr(), 0, bytes);
    transition(commands.ptr(), gpu[i].ptr(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    commands->CopyBufferRegion(result[i].ptr(), 0, gpu[i].ptr(), 0, bytes);
  }
  if (alias) {
    aliasBarrier(commands.ptr(), gpu[0].ptr(), alias.ptr());
    commands->CopyBufferRegion(alias.ptr(), 0, source[1].ptr(), 0, bytes);
    transition(commands.ptr(), alias.ptr(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    commands->CopyBufferRegion(result[5].ptr(), 0, alias.ptr(), 0, bytes);
  }
  auto bufferLocation = [&](ID3D12Resource *resource, DXGI_FORMAT format) {
    D3D12_TEXTURE_COPY_LOCATION location{resource, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    location.PlacedFootprint = {0, {format, side, side, 1, rowPitch}};
    return location;
  };
  auto readTexture = [&](ID3D12Resource *texture, UINT index, D3D12_RESOURCE_STATES initial) {
    transition(commands.ptr(), texture, initial, D3D12_RESOURCE_STATE_COPY_SOURCE);
    const D3D12_TEXTURE_COPY_LOCATION location{texture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    auto destination = bufferLocation(result[index].ptr(), texture->GetDesc().Format);
    commands->CopyTextureRegion(&destination, 0, 0, 0, &location, nullptr);
  };
  auto writeTexture = [&](ID3D12Resource *texture, ID3D12Resource *uploadBuffer) {
    const auto upload = bufferLocation(uploadBuffer, textureDesc.Format);
    const D3D12_TEXTURE_COPY_LOCATION location{texture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    commands->CopyTextureRegion(&location, 0, 0, 0, &upload, nullptr);
  };
  writeTexture(shaderTexture.ptr(), source[0].ptr());
  readTexture(shaderTexture.ptr(), 2, D3D12_RESOURCE_STATE_COPY_DEST);
  if (shaderAlias) {
    aliasBarrier(commands.ptr(), shaderTexture.ptr(), shaderAlias.ptr());
    writeTexture(shaderAlias.ptr(), source[1].ptr());
    readTexture(shaderAlias.ptr(), 7, D3D12_RESOURCE_STATE_COPY_DEST);
  }
  const auto colorView = rtv->GetCPUDescriptorHandleForHeapStart(), depthView = dsv->GetCPUDescriptorHandleForHeapStart();
  const FLOAT green[]{0, 1, 0, 1};
  constexpr FLOAT expectedDepth = 0.625f;
  device->CreateRenderTargetView(color.ptr(), nullptr, colorView);
  device->CreateDepthStencilView(depth.ptr(), nullptr, depthView);
  commands->ClearRenderTargetView(colorView, green, 0, nullptr);
  readTexture(color.ptr(), 3, D3D12_RESOURCE_STATE_RENDER_TARGET);
  if (colorAlias) {
    auto aliasView = colorView;
    aliasView.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    const FLOAT red[]{1, 0, 0, 1};
    device->CreateRenderTargetView(colorAlias.ptr(), nullptr, aliasView);
    aliasBarrier(commands.ptr(), color.ptr(), colorAlias.ptr());
    commands->ClearRenderTargetView(aliasView, red, 0, nullptr);
    readTexture(colorAlias.ptr(), 6, D3D12_RESOURCE_STATE_RENDER_TARGET);
    aliasBarrier(commands.ptr(), colorAlias.ptr(), depth.ptr());
  }
  commands->ClearDepthStencilView(depthView, D3D12_CLEAR_FLAG_DEPTH, expectedDepth, 0, 0, nullptr);
  readTexture(depth.ptr(), 4, D3D12_RESOURCE_STATE_DEPTH_WRITE);
  if (!succeeded(commands->Close(), "finish placement commands"))
    return false;
  ID3D12CommandList *lists[]{commands.ptr()};
  queue->ExecuteCommandLists(1, lists);
  if (!finish(api, queue.ptr(), fence.ptr(), 1))
    return false;
  constexpr UINT expected[]{bufferPatterns[0], bufferPatterns[1], bufferPatterns[0], 0xff00ff00,
                            std::bit_cast<UINT>(expectedDepth), bufferPatterns[1], 0xff0000ff, bufferPatterns[1]};
  const char *checks[]{"first placed buffer", "second placed buffer", "placed shader-only texture",
                       "placed color target", "placed depth target", "overlapping buffer after the alias barrier",
                       "overlapping color target after the alias barrier", "overlapping shader texture after the alias barrier"};
  for (UINT i = 0; i < resultCount; ++i) {
    void *mapped = nullptr;
    if (!succeeded(result[i]->Map(0, &all, &mapped), "map placed readback") || !mapped)
      return false;
    const auto *words = static_cast<const UINT *>(mapped);
    const UINT width = (i < 2 || i == 5) ? rowPitch / sizeof(UINT) : side;
    bool matches = true;
    for (UINT y = 0; y < side; ++y) {
      const auto *row = words + y * rowPitch / sizeof(UINT);
      const auto *mismatch = std::find_if(row, row + width, [&](UINT word) { return word != expected[i]; });
      if (mismatch != row + width) {
        std::fprintf(stderr, "%s at (%td, %u) read 0x%08x, expected 0x%08x\n",
                     checks[i], mismatch - row, y, *mismatch, expected[i]);
        matches = false;
        break;
      }
    }
    result[i]->Unmap(0, &noRead);
    passed &= expect(matches, checks[i]);
  }
  return passed;
}

struct GraphicsShaders {
  D3D12_SHADER_BYTECODE vertex;
  D3D12_SHADER_BYTECODE pixel;
};

bool verifyFormatQueries(ID3D12Device *device) {
  auto matchesPlanes = [&](DXGI_FORMAT format, UINT count, const char *name) {
    D3D12_FEATURE_DATA_FORMAT_INFO info{format, 99};
    return expect(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &info, sizeof(info)) == S_OK &&
                  info.Format == format && info.PlaneCount == count, name);
  };
  bool passed = matchesPlanes(DXGI_FORMAT_UNKNOWN, 1, "buffer footprint has one plane");
  passed &= matchesPlanes(DXGI_FORMAT_R8G8B8A8_UNORM, 1, "RGBA8 has one plane");
  passed &= matchesPlanes(DXGI_FORMAT_BC1_UNORM, 1, "BC1 blocks have one plane");
  passed &= matchesPlanes(DXGI_FORMAT_D32_FLOAT, 1, "D32_FLOAT has one plane");
  passed &= matchesPlanes(DXGI_FORMAT_D24_UNORM_S8_UINT, 2, "D24S8 exposes depth and stencil planes");
  passed &= matchesPlanes(DXGI_FORMAT_D32_FLOAT_S8X24_UINT, 2, "D32S8 exposes depth and stencil planes");
  passed &= matchesPlanes(DXGI_FORMAT_X32_TYPELESS_G8X24_UINT, 2, "stencil view retains its parent format planes");
  D3D12_FEATURE_DATA_FORMAT_INFO invalid{DXGI_FORMAT_FORCE_UINT, 99};
  passed &= expect(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &invalid, sizeof(invalid)) == E_INVALIDARG &&
                   invalid.PlaneCount == 0, "invalid format clears the plane count");

  auto matchesQuality = [&](DXGI_FORMAT format, UINT count, D3D12_MULTISAMPLE_QUALITY_LEVEL_FLAGS flags,
                            HRESULT status, UINT quality, const char *name) {
    D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS info{format, count, flags, 99};
    return expect(device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &info, sizeof(info)) == status &&
                  info.Format == format && info.SampleCount == count && info.Flags == flags &&
                  info.NumQualityLevels == quality, name);
  };
  constexpr auto rgba = DXGI_FORMAT_R8G8B8A8_UNORM;
  constexpr auto standard = D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE;
  passed &= matchesQuality(rgba, 4, standard, S_OK, 1, "four samples for RGBA8 use standard quality");
  passed &= matchesQuality(rgba, 1, standard, S_OK, 1, "one ordinary RGBA8 sample has standard quality");
  passed &= matchesQuality(DXGI_FORMAT_BC1_UNORM, 4, standard, S_OK, 0, "BC1 does not advertise unsupported multisampling");
  passed &= matchesQuality(rgba, 257, standard, S_OK, 0, "large sample counts are validated before conversion");
  passed &= matchesQuality(rgba, 4, D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_TILED_RESOURCE, S_OK, 0,
                           "tiled multisampling preserves the input flags and reports unavailable");
  passed &= matchesQuality(rgba, 0, standard, E_FAIL, 0, "zero samples fail with zero quality levels");
  return passed;
}

bool verifyCopyableFootprints(ID3D12Device *device) {
  const D3D12_RESOURCE_DESC texture{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 19, 9, 2, 0,
      DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
  struct Layout {
    UINT64 offset;
    DXGI_FORMAT format;
    UINT width, height, depth, pitch, rows;
    UINT64 rowBytes;
  };
  constexpr UINT64 base = 4096;
  auto matches = [&](const D3D12_RESOURCE_DESC &desc, UINT first, std::initializer_list<Layout> expected,
                     UINT64 size, const char *name) {
    std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, 3> layouts{};
    std::array<UINT, 3> rows{};
    std::array<UINT64, 3> rowBytes{};
    UINT64 bytes = 0;
    device->GetCopyableFootprints(&desc, first, UINT(expected.size()), base,
                                  layouts.data(), rows.data(), rowBytes.data(), &bytes);
    bool passed = bytes == size;
    for (UINT i = 0; const auto &want : expected) {
      const auto &got = layouts[i].Footprint;
      passed &= layouts[i].Offset == base + want.offset && got.Format == want.format &&
                got.Width == want.width && got.Height == want.height && got.Depth == want.depth &&
                got.RowPitch == want.pitch && rows[i] == want.rows && rowBytes[i] == want.rowBytes;
      ++i;
    }
    return expect(passed, name);
  };

  const auto rgba = texture.Format;
  bool passed = matches(texture, 3, {{0, rgba, 2, 1, 1, 256, 1, 8},
      {512, rgba, 1, 1, 1, 256, 1, 4}, {1024, rgba, 19, 9, 1, 256, 9, 76}},
      3148, "default mip count and subresource range across array slices");
  auto volume = texture;
  volume.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
  volume.Width = 9;
  volume.Height = 5;
  volume.DepthOrArraySize = 3;
  volume.MipLevels = 2;
  passed &= matches(volume, 0, {{0, rgba, 9, 5, 3, 256, 5, 36}, {4096, rgba, 4, 2, 1, 256, 2, 16}},
                    4368, "volume slices use aligned pitches with no padding after the final row");

  auto compressed = texture;
  compressed.Width = 12;
  compressed.Height = 8;
  compressed.DepthOrArraySize = 1;
  compressed.MipLevels = 3;
  const auto bc = compressed.Format = DXGI_FORMAT_BC1_UNORM;
  passed &= matches(compressed, 0, {{0, bc, 12, 8, 1, 256, 2, 24}, {512, bc, 8, 4, 1, 256, 1, 16},
      {1024, bc, 4, 4, 1, 256, 1, 8}}, 1032, "BC1 mip layouts preserve compressed block dimensions");

  auto depth = texture;
  depth.Width = 17;
  depth.Height = 7;
  depth.DepthOrArraySize = 1;
  depth.MipLevels = 1;
  depth.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
  depth.Format = DXGI_FORMAT_D32_FLOAT;
  passed &= matches(depth, 0, {{0, DXGI_FORMAT_D32_FLOAT, 17, 7, 1, 256, 7, 68}}, 1604,
                    "single-plane depth retains its format and 256-byte pitch");
  for (const auto format : {DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_D32_FLOAT_S8X24_UINT}) {
    depth.Format = format;
    passed &= matches(depth, 0, {{0, DXGI_FORMAT_R32_TYPELESS, 17, 7, 1, 512, 7, 68},
        {3584, DXGI_FORMAT_R8_TYPELESS, 17, 7, 1, 512, 7, 17}}, 6673,
        format == DXGI_FORMAT_D24_UNORM_S8_UINT ? "D24S8 has independently placed depth and stencil planes"
                                              : "D32S8 has independently placed depth and stencil planes");
  }

  const D3D12_RESOURCE_DESC buffer{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 511, 1, 1, 1,
      DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
  passed &= matches(buffer, 0, {{0, DXGI_FORMAT_UNKNOWN, 511, 1, 1, 512, 1, 511}}, 511,
                    "buffer layout preserves the unpadded data size");
  UINT64 total = 123;
  device->GetCopyableFootprints(&texture, 10, 0, base, nullptr, nullptr, nullptr, &total);
  passed &= expect(total == 0, "empty subresource range accepts omitted output arrays");

  auto rejects = [&](const D3D12_RESOURCE_DESC *desc, UINT first, UINT64 offset, const char *name) {
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
    UINT rows = 0;
    UINT64 rowBytes = 0;
    total = 0;
    device->GetCopyableFootprints(desc, first, 1, offset, &layout, &rows, &rowBytes, &total);
    return expect(total == UINT64_MAX && layout.Offset == UINT64_MAX && layout.Footprint.RowPitch == UINT32_MAX &&
                  rows == UINT32_MAX && rowBytes == UINT64_MAX, name);
  };
  passed &= rejects(nullptr, 0, 0, "null descriptions invalidate all outputs");
  passed &= rejects(&compressed, 3, 0, "out-of-range subresource is rejected");
  passed &= rejects(&compressed, UINT32_MAX, 0, "subresource index cannot wrap");
  passed &= rejects(&buffer, 0, UINT64_MAX - 200, "absolute footprint end cannot wrap");
  auto oversized = buffer;
  oversized.Width = UINT64_C(1) << 32;
  passed &= rejects(&oversized, 0, 0, "unrepresentable buffer widths are rejected");
  compressed.MipLevels = 5;
  passed &= rejects(&compressed, 0, 0, "mip counts beyond the resource dimensions are rejected");
  return passed;
}

bool verifyTextureCopies(const NativeAPI &api, ID3D12Device *device, bool testDiscard = false) {
  constexpr UINT side = 16, rowPitch = 256, sliceBytes = side * rowPitch, subresources = 4;
  constexpr UINT bufferBytes = (subresources + 1) * sliceBytes;
  constexpr std::array<UINT, subresources + 1> patterns{0x01234567, 0x13579bdf, 0x76543210, 0xf1359a7c, 0x330088ff};
  const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
  const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, side, side, 2, 2,
      DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
      testDiscard ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE};
  std::array<Com<ID3D12Resource>, 3> textures;
  for (auto &texture : textures) {
    if (!succeeded(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture)), "create texture array"))
      return false;
  }
  Com<ID3D12Resource> alias, discardReadback;
  if (testDiscard) {
    const auto layout = device->GetResourceAllocationInfo(0, 1, &desc);
    constexpr UINT64 alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    if (!expect(layout.Alignment == alignment && layout.SizeInBytes > 0 && layout.SizeInBytes % alignment == 0,
                "discard texture can be placed in a render-target heap"))
      return false;
    auto placement = createPlacementHeap(device, D3D12_HEAP_TYPE_DEFAULT, D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES,
                                         UINT(layout.SizeInBytes / alignment));
    if (!placement)
      return false;
    textures[1] = placeResource(device, placement.ptr(), 0, desc, D3D12_RESOURCE_STATE_COPY_DEST);
    alias = placeResource(device, placement.ptr(), 0, desc, D3D12_RESOURCE_STATE_RENDER_TARGET);
    discardReadback = createBuffer(device, D3D12_HEAP_TYPE_READBACK, bufferBytes, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!textures[1] || !alias || !discardReadback)
      return false;
  }
  auto *source = textures[0].ptr(), *whole = textures[1].ptr(), *regions = textures[2].ptr();
  auto upload = createBuffer(device, D3D12_HEAP_TYPE_UPLOAD, bufferBytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto readback = createBuffer(device, D3D12_HEAP_TYPE_READBACK, bufferBytes, D3D12_RESOURCE_STATE_COPY_DEST);
  auto bufferCopy = createBuffer(device, D3D12_HEAP_TYPE_READBACK, bufferBytes, D3D12_RESOURCE_STATE_COPY_DEST);
  const D3D12_RANGE empty{0, 0}, all{0, bufferBytes};
  void *cpu = nullptr;
  if (!upload || !readback || !bufferCopy || !succeeded(upload->Map(0, &empty, &cpu), "map texture source") || !cpu)
    return false;
  auto *words = static_cast<UINT *>(cpu);
  for (UINT i = 0; i < patterns.size(); ++i)
    std::fill_n(words + i * sliceBytes / sizeof(UINT), sliceBytes / sizeof(UINT), patterns[i]);
  upload->Unmap(0, &all);

  Com<ID3D12CommandQueue> queue;
  Com<ID3D12CommandAllocator> allocator;
  Com<ID3D12GraphicsCommandList> commands;
  Com<ID3D12Fence> fence;
  const D3D12_COMMAND_QUEUE_DESC queueDesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
  if (!succeeded(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)), "create texture copy queue") ||
      !succeeded(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), "create copy allocator") ||
      !succeeded(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.ptr(), nullptr,
                                         IID_PPV_ARGS(&commands)), "create texture copy commands") ||
      !succeeded(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "create texture copy fence"))
    return false;

  auto textureLocation = [](ID3D12Resource *resource, UINT subresource) {
    D3D12_TEXTURE_COPY_LOCATION location{resource, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    location.SubresourceIndex = subresource;
    return location;
  };
  auto bufferLocation = [&](ID3D12Resource *resource, UINT subresource) {
    D3D12_TEXTURE_COPY_LOCATION location{resource, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    device->GetCopyableFootprints(&desc, subresource % subresources, 1, UINT64(subresource) * sliceBytes,
                                  &location.PlacedFootprint, nullptr, nullptr, nullptr);
    return location;
  };
  for (UINT i = 0; i < subresources; ++i) {
    const auto from = bufferLocation(upload.ptr(), i), to = textureLocation(source, i);
    commands->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
  }
  const auto initial = bufferLocation(upload.ptr(), subresources), region = textureLocation(regions, 0);
  commands->CopyTextureRegion(&region, 0, 0, 0, &initial, nullptr);
  transition(commands.ptr(), source, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
  commands->CopyResource(whole, source);
  commands->CopyResource(bufferCopy.ptr(), upload.ptr());

  const auto upperMip = textureLocation(source, 3), baseMip = textureLocation(source, 0);
  commands->CopyTextureRegion(&region, 4, 3, 0, &upperMip, nullptr);
  const D3D12_BOX box{2, 1, 0, 5, 3, 1};
  commands->CopyTextureRegion(&region, 0, 0, 0, &baseMip, &box);

  if (testDiscard) {
    transition(commands.ptr(), whole, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const D3D12_DISCARD_REGION selected{0, nullptr, 1, 1};
    commands->DiscardResource(whole, &selected);
    transition(commands.ptr(), whole, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  } else {
    transition(commands.ptr(), whole, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
  }
  transition(commands.ptr(), regions, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
  for (UINT i = 0; i < subresources; ++i) {
    const auto from = textureLocation(whole, i), to = bufferLocation(readback.ptr(), i);
    commands->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
  }
  const auto copyRegions = bufferLocation(readback.ptr(), subresources);
  commands->CopyTextureRegion(&copyRegions, 0, 0, 0, &region, nullptr);
  if (alias) {
    aliasBarrier(commands.ptr(), whole, alias.ptr());
    commands->DiscardResource(alias.ptr(), nullptr);
    transition(commands.ptr(), alias.ptr(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    for (UINT i = 0; i < subresources; ++i) {
      const auto from = textureLocation(alias.ptr(), i), to = bufferLocation(discardReadback.ptr(), i);
      commands->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    }
  }
  if (!succeeded(commands->Close(), "close texture copy commands"))
    return false;
  ID3D12CommandList *lists[]{commands.ptr()};
  queue->ExecuteCommandLists(1, lists);
  if (!finish(api, queue.ptr(), fence.ptr(), 1) || !succeeded(readback->Map(0, &all, &cpu), "map copied textures") || !cpu)
    return false;

  words = static_cast<UINT *>(cpu);
  bool allMips = true;
  for (UINT i = 0; i < subresources; ++i) {
    const UINT extent = side >> (i % desc.MipLevels);
    const UINT expected = testDiscard && i == 1 ? 0 : patterns[i];
    for (UINT y = 0; y < extent; ++y) {
      const auto *row = words + (i * sliceBytes + y * rowPitch) / sizeof(UINT);
      allMips &= std::all_of(row, row + extent, [&](UINT value) { return value == expected; });
    }
  }
  bool bothRegions = true;
  for (UINT y = 0; y < side; ++y) {
    const auto *row = words + (subresources * sliceBytes + y * rowPitch) / sizeof(UINT);
    for (UINT x = 0; x < side; ++x) {
      UINT value = patterns.back();
      if (x < 3 && y < 2)
        value = patterns[0];
      if (x >= 4 && x < 12 && y >= 3 && y < 11)
        value = patterns[3];
      bothRegions &= row[x] == value;
    }
  }
  readback->Unmap(0, &empty);
  bool passed = expect(allMips, testDiscard ? "discard initializes only the selected mip and slice"
                                           : "whole texture copy matches both mips in each array slice");
  passed &= expect(bothRegions, "implicit full-mip and explicit-box copies preserve surrounding pixels");
  if (!succeeded(bufferCopy->Map(0, &all, &cpu), "map whole buffer copy") || !cpu)
    return false;
  words = static_cast<UINT *>(cpu);
  bool wholeBuffer = true;
  for (UINT i = 0; i < patterns.size(); ++i) {
    const auto *row = words + i * sliceBytes / sizeof(UINT);
    wholeBuffer &= std::all_of(row, row + sliceBytes / sizeof(UINT), [&](UINT value) { return value == patterns[i]; });
  }
  bufferCopy->Unmap(0, &empty);
  passed &= expect(wholeBuffer, "whole buffer copy matches all 20,480 bytes");
  if (discardReadback) {
    if (!succeeded(discardReadback->Map(0, &all, &cpu), "map discarded alias") || !cpu)
      return false;
    words = static_cast<UINT *>(cpu);
    bool initialized = true;
    for (UINT i = 0; i < subresources; ++i) {
      const UINT extent = side >> (i % desc.MipLevels);
      for (UINT y = 0; y < extent; ++y) {
        const auto *row = words + (i * sliceBytes + y * rowPitch) / sizeof(UINT);
        initialized &= std::all_of(row, row + extent, [](UINT value) { return value == 0; });
      }
    }
    discardReadback->Unmap(0, &empty);
    passed &= expect(initialized, "full discard initializes both mips and slices of a placed alias");
  }

  for (const bool wrongSlice : {false, true}) {
    Com<ID3D12GraphicsCommandList> invalid;
    if (!succeeded(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.ptr(), nullptr,
                                            IID_PPV_ARGS(&invalid)), "create invalid copy control"))
      return false;
    const auto from = textureLocation(source, wrongSlice ? subresources : 0);
    invalid->CopyTextureRegion(&region, wrongSlice ? 0 : side, 0, 0, &from, nullptr);
    passed &= expect(invalid->Close() == E_INVALIDARG, wrongSlice ? "invalid source subresource is rejected"
                                                                 : "out-of-bounds destination is rejected");
  }
  return passed;
}

bool verifyTextureStaging(const NativeAPI &api, ID3D12Device *device) {
  constexpr UINT width = 8, height = 6, depth = 4;
  constexpr UINT bytes = 16 * 1024, seed = 0xbadba5e;
  constexpr UINT firstOffset = 512, lastOffset = 8192;
  const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
      D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
  const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE3D, 0, width, height, depth, 1,
      DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
  Com<ID3D12Resource> volume;
  auto upload = createBuffer(device, D3D12_HEAP_TYPE_UPLOAD, 2 * bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto readback = createBuffer(device, D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!upload || !readback ||
      !succeeded(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
          D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&volume)), "create staging volume texture"))
    return false;

  D3D12_TEXTURE_COPY_LOCATION staging{upload.ptr(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  device->GetCopyableFootprints(&desc, 0, 1, firstOffset, &staging.PlacedFootprint, nullptr, nullptr, nullptr);
  D3D12_TEXTURE_COPY_LOCATION partial = staging;
  partial.PlacedFootprint.Offset = lastOffset;
  const auto pitch = staging.PlacedFootprint.Footprint.RowPitch;
  const auto index = [pitch](UINT offset, UINT x, UINT y, UINT z) {
    return (offset + (z * height + y) * pitch) / sizeof(UINT) + x;
  };
  const auto payload = [](UINT prefix, UINT x, UINT y, UINT z) { return prefix | (z << 16) | (y << 8) | x; };
  constexpr UINT original = 0xaf000000, replacement = 0xba000000;
  const D3D12_RANGE empty{0, 0}, uploadRange{0, 2 * bytes}, readRange{0, bytes};
  void *mapped = nullptr;
  if (!succeeded(upload->Map(0, &empty, &mapped), "map volume staging data") || !mapped)
    return false;
  auto *source = static_cast<UINT *>(mapped);
  std::fill_n(source, 2 * bytes / sizeof(UINT), seed);
  for (UINT z = 0; z < depth; ++z)
    for (UINT y = 0; y < height; ++y)
      for (UINT x = 0; x < width; ++x) {
        source[index(firstOffset, x, y, z)] = payload(original, x, y, z);
        source[index(lastOffset, x, y, z)] = payload(replacement, x, y, z);
      }
  upload->Unmap(0, &uploadRange);

  Com<ID3D12CommandQueue> queue;
  Com<ID3D12CommandAllocator> allocator;
  Com<ID3D12GraphicsCommandList> commands;
  Com<ID3D12Fence> fence;
  const D3D12_COMMAND_QUEUE_DESC queueDesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
  if (!succeeded(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)), "create staging queue") ||
      !succeeded(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)),
                 "create staging allocator") ||
      !succeeded(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.ptr(), nullptr,
                                         IID_PPV_ARGS(&commands)), "create staging commands") ||
      !succeeded(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "create staging fence"))
    return false;

  D3D12_TEXTURE_COPY_LOCATION texture{volume.ptr(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  texture.SubresourceIndex = 0;
  commands->CopyBufferRegion(readback.ptr(), 0, upload.ptr(), bytes, bytes);
  commands->CopyTextureRegion(&texture, 0, 0, 0, &staging, nullptr);
  const D3D12_BOX uploadBox{1, 2, 0, 4, 4, 2};
  commands->CopyTextureRegion(&texture, 3, 1, 1, &partial, &uploadBox);
  transition(commands.ptr(), volume.ptr(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
  staging.pResource = readback.ptr();
  partial.pResource = readback.ptr();
  commands->CopyTextureRegion(&staging, 0, 0, 0, &texture, nullptr);
  const D3D12_BOX readBox{3, 1, 1, 6, 3, 3};
  commands->CopyTextureRegion(&partial, 2, 3, 0, &texture, &readBox);
  if (!succeeded(commands->Close(), "close staging commands"))
    return false;
  ID3D12CommandList *lists[]{commands.ptr()};
  queue->ExecuteCommandLists(1, lists);
  if (!finish(api, queue.ptr(), fence.ptr(), 1) ||
      !succeeded(readback->Map(0, &readRange, &mapped), "map staging readback") || !mapped)
    return false;
  std::vector<UINT> expected(bytes / sizeof(UINT), seed);
  for (UINT z = 0; z < depth; ++z)
    for (UINT y = 0; y < height; ++y)
      for (UINT x = 0; x < width; ++x) {
        const bool changed = x >= 3 && x < 6 && y >= 1 && y < 3 && z >= 1 && z < 3;
        expected[index(firstOffset, x, y, z)] = changed ? payload(replacement, x - 2, y + 1, z - 1)
                                                        : payload(original, x, y, z);
      }
  for (UINT z = 0; z < 2; ++z)
    for (UINT y = 3; y < 5; ++y)
      for (UINT x = 2; x < 5; ++x)
        expected[index(lastOffset, x, y, z)] = payload(replacement, x - 1, y - 1, z);
  bool passed = expect(std::equal(expected.begin(), expected.end(), static_cast<const UINT *>(mapped)),
      "384 volume pixels and all buffer padding match after full and partial uploads and readbacks");
  readback->Unmap(0, &empty);

  for (const bool shortBuffer : {false, true}) {
    Com<ID3D12GraphicsCommandList> invalid;
    if (!succeeded(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.ptr(), nullptr,
                                            IID_PPV_ARGS(&invalid)), "create invalid staging control"))
      return false;
    if (shortBuffer)
      partial.PlacedFootprint.Offset = bytes - 512;
    invalid->CopyTextureRegion(&partial, shortBuffer ? 0 : width, 0, 0, &texture, &readBox);
    passed &= expect(invalid->Close() == E_INVALIDARG, shortBuffer ? "copy cannot overrun the placed buffer"
                                                                   : "invalid staged destination origin is rejected");
  }
  return passed;
}

bool verifyCompressedStaging(const NativeAPI &api, ID3D12Device *device) {
  constexpr UINT bytes = 4096, firstOffset = 512, partialOffset = 2048;
  constexpr UINT blockWidth = 4, blockBytes = 8, levels = 3;
  constexpr std::byte guard{0xa1};
  constexpr UINT64 replacement = 0x34567890f80007e0ULL;
  const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
      D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
  const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 12, 8, 1, levels,
      DXGI_FORMAT_BC1_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
  Com<ID3D12Resource> texture;
  auto upload = createBuffer(device, D3D12_HEAP_TYPE_UPLOAD, 2 * bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto readback = createBuffer(device, D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!upload || !readback ||
      !succeeded(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
          D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture)), "create BC1 texture"))
    return false;

  std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, levels> layouts{};
  device->GetCopyableFootprints(&desc, 0, levels, firstOffset, layouts.data(), nullptr, nullptr, nullptr);
  D3D12_TEXTURE_COPY_LOCATION partial{upload.ptr(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  partial.PlacedFootprint = {partialOffset, layouts.front().Footprint};
  const auto pitch = layouts.front().Footprint.RowPitch;
  const auto blockOffset = [](const D3D12_PLACED_SUBRESOURCE_FOOTPRINT &layout, UINT x, UINT y) {
    return layout.Offset + x * blockBytes + y * layout.Footprint.RowPitch;
  };

  const D3D12_RANGE empty{0, 0}, fillRange{0, 2 * bytes}, readRange{0, bytes};
  void *mapped = nullptr;
  if (!succeeded(upload->Map(0, &empty, &mapped), "map compressed staging data") || !mapped)
    return false;
  auto *data = static_cast<std::byte *>(mapped);
  std::fill_n(data, 2 * bytes, guard);
  std::vector<std::byte> expected(bytes, guard);
  for (UINT level = 0; level < levels; ++level) {
    const auto &layout = layouts[level];
    for (UINT y = 0; y < layout.Footprint.Height / blockWidth; ++y)
      for (UINT x = 0; x < layout.Footprint.Width / blockWidth; ++x) {
        const UINT64 packed = 0xa5a5a5a5f80007e0ULL + x + (y << 24) + (UINT64(level) << 32);
        const auto offset = blockOffset(layout, x, y);
        std::memcpy(data + offset, &packed, blockBytes);
        std::memcpy(expected.data() + offset, &packed, blockBytes);
      }
  }
  std::memcpy(data + partialOffset + blockBytes, &replacement, blockBytes);
  std::memcpy(expected.data() + blockOffset(layouts.front(), 0, 1), &replacement, blockBytes);
  std::memcpy(expected.data() + partialOffset + pitch + 2 * blockBytes, &replacement, blockBytes);
  upload->Unmap(0, &fillRange);

  Com<ID3D12CommandQueue> queue;
  Com<ID3D12CommandAllocator> allocator;
  Com<ID3D12GraphicsCommandList> commands;
  Com<ID3D12Fence> fence;
  const D3D12_COMMAND_QUEUE_DESC queueDesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
  if (!succeeded(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)), "create compressed staging queue") ||
      !succeeded(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)),
                 "create compressed staging allocator") ||
      !succeeded(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.ptr(), nullptr,
                                         IID_PPV_ARGS(&commands)), "create compressed staging commands") ||
      !succeeded(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "create compressed staging fence"))
    return false;

  auto textureAt = [&](UINT level) {
    D3D12_TEXTURE_COPY_LOCATION location{texture.ptr(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    location.SubresourceIndex = level;
    return location;
  };
  auto linearAt = [&](ID3D12Resource *buffer, UINT level) {
    D3D12_TEXTURE_COPY_LOCATION location{buffer, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    location.PlacedFootprint = layouts[level];
    return location;
  };
  const auto base = textureAt(0);
  commands->CopyBufferRegion(readback.ptr(), 0, upload.ptr(), bytes, bytes);
  for (UINT level = 0; level < levels; ++level) {
    const auto from = linearAt(upload.ptr(), level), to = textureAt(level);
    commands->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
  }
  const D3D12_BOX uploadBox{4, 0, 0, 8, 4, 1};
  commands->CopyTextureRegion(&base, 0, 4, 0, &partial, &uploadBox);
  transition(commands.ptr(), texture.ptr(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
  for (UINT level = 0; level < levels; ++level) {
    const auto from = textureAt(level), to = linearAt(readback.ptr(), level);
    commands->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
  }
  partial.pResource = readback.ptr();
  const D3D12_BOX readBox{0, 4, 0, 4, 8, 1};
  commands->CopyTextureRegion(&partial, 8, 4, 0, &base, &readBox);
  if (!succeeded(commands->Close(), "close compressed staging commands"))
    return false;
  ID3D12CommandList *lists[]{commands.ptr()};
  queue->ExecuteCommandLists(1, lists);
  if (!finish(api, queue.ptr(), fence.ptr(), 1) ||
      !succeeded(readback->Map(0, &readRange, &mapped), "map compressed staging readback") || !mapped)
    return false;
  bool passed = expect(std::equal(expected.begin(), expected.end(), static_cast<const std::byte *>(mapped)),
      "10 BC1 blocks and all padding match after three mip copies and boxed staging");
  readback->Unmap(0, &empty);

  Com<ID3D12GraphicsCommandList> invalid;
  if (!succeeded(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.ptr(), nullptr,
                                          IID_PPV_ARGS(&invalid)), "create compressed alignment control"))
    return false;
  invalid->CopyTextureRegion(&partial, 1, 0, 0, &base, &readBox);
  passed &= expect(invalid->Close() == E_INVALIDARG, "unaligned compressed destination is rejected");
  return passed;
}

struct GraphicsSamplerBindings {
  ID3D12DescriptorHeap *resources;
  ID3D12DescriptorHeap *samplers;
  D3D12_GPU_DESCRIPTOR_HANDLE sampler;
};

struct GraphicsIndexBinding {
  D3D12_INDEX_BUFFER_VIEW view;
  UINT firstIndex;
};

bool recordDraw(const NativeAPI &api, ID3D12Device *device, ID3D12GraphicsCommandList *commands,
                ID3D12Resource *target, D3D12_CPU_DESCRIPTOR_HANDLE view, UINT size,
                Com<ID3D12RootSignature> &root, Com<ID3D12PipelineState> &pipeline, Com<ID3D12Resource> &vertices,
                const GraphicsShaders *shaders, const GraphicsSamplerBindings *bindings = nullptr,
                const GraphicsIndexBinding *indices = nullptr, UINT sampleMask = UINT32_MAX,
                DXGI_FORMAT targetViewFormat = DXGI_FORMAT_UNKNOWN) {
  const D3D12_DESCRIPTOR_RANGE ranges[]{
      {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
      {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 0, 0, 0},
  };
  D3D12_ROOT_PARAMETER parameters[2]{};
  for (UINT index = 0; index < 2; ++index) {
    parameters[index].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[index].DescriptorTable = {1, &ranges[index]};
    parameters[index].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  }
  const D3D12_ROOT_SIGNATURE_DESC rootDescription{bindings ? 2u : 0u, bindings ? parameters : nullptr, 0, nullptr,
      D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
  Com<ID3DBlob> bytecode;
  if (!succeeded(api.serializeRootSignature(&rootDescription, D3D_ROOT_SIGNATURE_VERSION_1, &bytecode, nullptr),
                 "SerializeRootSignature") ||
      !succeeded(device->CreateRootSignature(0, bytecode->GetBufferPointer(), bytecode->GetBufferSize(),
                 IID_PPV_ARGS(&root)), "CreateRootSignature"))
    return false;

  struct Vertex { float position[4], uv[2], color[4]; };
  const Vertex lowerLeft{{-1, -1, 0, 1}, {0, 1}, {0, 1, 0, 1}};
  const Vertex upperLeft{{-1, 1, 0, 1}, {0, 0}, {0, 1, 0, 1}};
  const Vertex upperRight{{0, 1, 0, 1}, {1, 0}, {0, 1, 0, 1}};
  const Vertex lowerRight{{0, -1, 0, 1}, {1, 1}, {0, 1, 0, 1}};
  const std::array points{lowerLeft, upperLeft, upperRight, lowerLeft, upperRight, lowerRight};
  const D3D12_INPUT_ELEMENT_DESC layout[]{
      {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
      {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
      {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
  };
  D3D12_GRAPHICS_PIPELINE_STATE_DESC render{};
  render.pRootSignature = root.ptr();
  render.VS = shaders ? shaders->vertex : D3D12_SHADER_BYTECODE{dxbc_vs_pass, sizeof(dxbc_vs_pass)};
  render.PS = shaders ? shaders->pixel : D3D12_SHADER_BYTECODE{dxbc_ps_color, sizeof(dxbc_ps_color)};
  render.BlendState.RenderTarget[0] = {FALSE, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD,
      D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP, D3D12_COLOR_WRITE_ENABLE_ALL};
  render.SampleMask = sampleMask;
  render.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  render.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  render.RasterizerState.DepthClipEnable = TRUE;
  render.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
  render.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
  render.InputLayout = {layout, 3};
  render.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  render.NumRenderTargets = 1;
  render.RTVFormats[0] = targetViewFormat == DXGI_FORMAT_UNKNOWN ? target->GetDesc().Format : targetViewFormat;
  render.SampleDesc = target->GetDesc().SampleDesc;
  render.RasterizerState.MultisampleEnable = render.SampleDesc.Count > 1;
  if (!succeeded(device->CreateGraphicsPipelineState(&render, IID_PPV_ARGS(&pipeline)), "CreateGraphicsPipelineState"))
    return false;
  vertices = createBuffer(device, D3D12_HEAP_TYPE_UPLOAD, sizeof(points), D3D12_RESOURCE_STATE_GENERIC_READ);
  void *vertexData = nullptr;
  const D3D12_RANGE noRead{0, 0}, written{0, sizeof(points)};
  if (!vertices || !succeeded(vertices->Map(0, &noRead, &vertexData), "Map vertex upload") || !vertexData)
    return false;
  std::copy(points.begin(), points.end(), static_cast<Vertex *>(vertexData));
  vertices->Unmap(0, &written);

  constexpr char marker[]{"fixture draw"};
  commands->BeginEvent(0, marker, sizeof(marker));
  commands->SetMarker(0, marker, sizeof(marker));
  commands->SetPipelineState(pipeline.ptr());
  commands->SetGraphicsRootSignature(root.ptr());
  if (bindings) {
    ID3D12DescriptorHeap *heaps[]{bindings->resources, bindings->samplers};
    commands->SetDescriptorHeaps(2, heaps);
    commands->SetGraphicsRootDescriptorTable(0, bindings->resources->GetGPUDescriptorHandleForHeapStart());
    commands->SetGraphicsRootDescriptorTable(1, bindings->sampler);
  }
  commands->OMSetRenderTargets(1, &view, FALSE, nullptr);
  const D3D12_VIEWPORT viewport{0, 0, float(size), float(size), 0, 1};
  const D3D12_RECT scissor{0, 0, LONG(size), LONG(size)};
  commands->RSSetViewports(1, &viewport);
  commands->RSSetScissorRects(1, &scissor);
  commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  const D3D12_VERTEX_BUFFER_VIEW vertexView{vertices->GetGPUVirtualAddress(), sizeof(points), sizeof(Vertex)};
  commands->IASetVertexBuffers(0, 1, &vertexView);
  if (indices) {
    commands->IASetIndexBuffer(&indices->view);
    commands->DrawIndexedInstanced(UINT(points.size()), 1, indices->firstIndex, 0, 0);
  } else {
    commands->DrawInstanced(UINT(points.size()), 1, 0, 0);
  }
  commands->EndEvent();
  return true;
}

bool verifyMultisampleResolve(const NativeAPI &api, ID3D12Device *device,
                              DXGI_FORMAT typeless = DXGI_FORMAT_UNKNOWN, bool typedSource = false) {
  constexpr UINT side = 8, mips = 2, slices = 2, bytes = 32 * 1024;
  constexpr UINT unmodified = 0xff112233, green = 0xff00ff00;
  const bool srgb = typeless != DXGI_FORMAT_UNKNOWN;
  const bool bgra = typeless == DXGI_FORMAT_B8G8R8A8_TYPELESS;
  const UINT red = bgra ? 0xffff0000 : 0xff0000ff;
  const DXGI_FORMAT format = bgra ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
                                 : srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
  const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
      D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
  const D3D12_RESOURCE_DESC samples{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, side, side, slices, 1,
      srgb && !typedSource ? typeless : format,
      {4, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  const D3D12_RESOURCE_DESC output{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 2 * side, 2 * side, slices, mips,
      srgb ? typeless : format, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
  auto single = output;
  single.Width = single.Height = side;
  single.DepthOrArraySize = single.MipLevels = 1;
  single.Format = format;
  Com<ID3D12Resource> source, destination, repeated;
  if (!succeeded(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &samples,
          D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&source)), "create 4-sample array") ||
      !succeeded(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &output,
          D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&destination)), "create mipmapped resolve array") ||
      !succeeded(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &single,
          D3D12_RESOURCE_STATE_RESOLVE_DEST, nullptr, IID_PPV_ARGS(&repeated)), "create repeated resolve target"))
    return false;

  const D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, slices,
      D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
  Com<ID3D12DescriptorHeap> targets;
  if (!succeeded(device->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&targets)), "create multisample views"))
    return false;
  const auto first = targets->GetCPUDescriptorHandleForHeapStart();
  const auto step = device->GetDescriptorHandleIncrementSize(rtvDesc.Type);
  std::array<D3D12_CPU_DESCRIPTOR_HANDLE, slices> views{};
  for (UINT layer = 0; layer < slices; ++layer) {
    D3D12_RENDER_TARGET_VIEW_DESC view{format, D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY};
    view.Texture2DMSArray = {layer, 1};
    views[layer] = {first.ptr + SIZE_T(layer) * step};
    device->CreateRenderTargetView(source.ptr(), &view, views[layer]);
  }

  auto upload = createBuffer(device, D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto readback = createBuffer(device, D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  const D3D12_RANGE empty{0, 0}, all{0, bytes};
  void *mapping = nullptr;
  if (!upload || !readback || !succeeded(upload->Map(0, &empty, &mapping), "map resolve witness upload") || !mapping)
    return false;
  std::fill_n(static_cast<UINT *>(mapping), bytes / sizeof(UINT), unmodified);
  upload->Unmap(0, &all);

  std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, mips * slices + 1> layouts{};
  device->GetCopyableFootprints(&output, 0, mips * slices, 0, layouts.data(), nullptr, nullptr, nullptr);
  device->GetCopyableFootprints(&single, 0, 1, 24 * 1024, &layouts.back(), nullptr, nullptr, nullptr);
  auto onTexture = [](ID3D12Resource *resource, UINT index) {
    D3D12_TEXTURE_COPY_LOCATION place{resource, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    place.SubresourceIndex = index;
    return place;
  };
  auto onBuffer = [&](ID3D12Resource *resource, UINT index) {
    D3D12_TEXTURE_COPY_LOCATION place{resource, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    place.PlacedFootprint = layouts[index];
    return place;
  };

  Com<ID3D12CommandQueue> queue;
  Com<ID3D12CommandAllocator> allocator;
  Com<ID3D12GraphicsCommandList> commands;
  Com<ID3D12Fence> fence;
  const D3D12_COMMAND_QUEUE_DESC queueDesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
  if (!succeeded(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)), "create resolve queue") ||
      !succeeded(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)),
                 "create resolve allocator") ||
      !succeeded(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.ptr(), nullptr,
                                         IID_PPV_ARGS(&commands)), "create resolve commands") ||
      !succeeded(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "create resolve fence"))
    return false;

  for (UINT i = 0; i < mips * slices; ++i) {
    const auto from = onBuffer(upload.ptr(), i), to = onTexture(destination.ptr(), i);
    commands->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
  }
  const float redClear[]{1, 0, 0, 1}, greenClear[]{0, 1, 0, 1};
  commands->ClearRenderTargetView(views[0], redClear, 0, nullptr);
  commands->ClearRenderTargetView(views[1], greenClear, 0, nullptr);
  Com<ID3D12RootSignature> root;
  Com<ID3D12PipelineState> pipeline;
  Com<ID3D12Resource> vertices;
  if (!recordDraw(api, device, commands.ptr(), source.ptr(), views[0], side, root, pipeline, vertices,
                  nullptr, nullptr, nullptr, 0x5, format))
    return false;
  transition(commands.ptr(), source.ptr(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
  transition(commands.ptr(), destination.ptr(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RESOLVE_DEST);
  commands->ResolveSubresource(destination.ptr(), 1, source.ptr(), 1, format);
  commands->ResolveSubresource(destination.ptr(), 3, source.ptr(), 0, format);
  commands->ResolveSubresource(repeated.ptr(), 0, source.ptr(), 1, format);
  transition(commands.ptr(), destination.ptr(), D3D12_RESOURCE_STATE_RESOLVE_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
  transition(commands.ptr(), repeated.ptr(), D3D12_RESOURCE_STATE_RESOLVE_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
  for (UINT i = 0; i < mips * slices; ++i) {
    const auto from = onTexture(destination.ptr(), i), to = onBuffer(readback.ptr(), i);
    commands->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
  }
  const auto from = onTexture(repeated.ptr(), 0), to = onBuffer(readback.ptr(), mips * slices);
  commands->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
  if (!succeeded(commands->Close(), "close multisample resolve commands"))
    return false;
  ID3D12CommandList *lists[]{commands.ptr()};
  queue->ExecuteCommandLists(1, lists);
  if (!finish(api, queue.ptr(), fence.ptr(), 1) ||
      !succeeded(readback->Map(0, &all, &mapping), "map multisample resolve readback") || !mapping)
    return false;

  const UINT expected[]{unmodified, green, unmodified, red, green};
  bool pixels = true, averaged = true;
  for (UINT i = 0; i < layouts.size(); ++i) {
    const auto &layout = layouts[i];
    const auto *base = static_cast<const std::byte *>(mapping) + layout.Offset;
    for (UINT y = 0; y < layout.Footprint.Height; ++y) {
      const auto *row = reinterpret_cast<const UINT *>(base + y * layout.Footprint.RowPitch);
      for (UINT x = 0; x < layout.Footprint.Width; ++x) {
        const UINT value = row[x];
        if (i == 3 && x < side / 2) {
          const UINT r = (value >> (bgra ? 16 : 0)) & 255;
          const UINT g = (value >> 8) & 255;
          const UINT b = (value >> (bgra ? 0 : 16)) & 255;
          const UINT low = srgb ? 187 : 127;
          const bool matches = (value >> 24) == 255 && b == 0 && r >= low && r <= low + 1 && g >= low && g <= low + 1;
          if (averaged && !matches)
            std::fprintf(stderr, "unexpected mixed sample at (%u, %u): %08x\n", x, y, value);
          averaged &= matches;
        } else {
          pixels &= value == expected[i];
        }
      }
    }
  }
  readback->Unmap(0, &empty);
  if (srgb)
    std::printf("resolveFormat=%s source=%s\n", bgra ? "BGRA8_sRGB" : "RGBA8_sRGB",
                typedSource ? "typed" : "typeless");
  bool passed = expect(pixels, "672 exact pixels match across resolved slices, untouched mips and a repeated resolve");
  passed &= expect(averaged, srgb ? "32 pixels match the sRGB-encoded linear sample average"
                                 : "32 resolved pixels average two red and two green samples");
  for (const bool outOfBounds : {false, true}) {
    Com<ID3D12GraphicsCommandList> invalid;
    if (!succeeded(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.ptr(), nullptr,
                                         IID_PPV_ARGS(&invalid)), "create invalid resolve control"))
      return false;
    invalid->ResolveSubresource(destination.ptr(), outOfBounds ? 1 : 0, source.ptr(), outOfBounds ? slices : 0, format);
    passed &= expect(invalid->Close() == E_INVALIDARG, outOfBounds ? "invalid multisample array slice is rejected"
                                                                   : "resolve rejects unequal source and destination extents");
  }
  if (srgb) {
    const DXGI_FORMAT mismatches[]{typeless,
        bgra ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,
        bgra ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM};
    const char *rejections[]{"typeless resolve interpretation is rejected", "unrelated format family is rejected",
                             "typed destination cannot be reinterpreted by resolve"};
    for (UINT index = 0; index < std::size(mismatches); ++index) {
      Com<ID3D12GraphicsCommandList> invalid;
      if (!succeeded(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.ptr(), nullptr,
                                             IID_PPV_ARGS(&invalid)), "create format mismatch control"))
        return false;
      auto *target = index == 2 ? repeated.ptr() : destination.ptr();
      invalid->ResolveSubresource(target, index == 2 ? 0 : 1, source.ptr(), 0, mismatches[index]);
      passed &= expect(invalid->Close() == E_NOTIMPL, rejections[index]);
    }
  }
  return passed;
}

bool verifyGPU(const NativeAPI &api, ID3D12Device *device, const GraphicsShaders *shaders = nullptr,
               bool testAliasedIndices = false) {
  Com<ID3D12CommandQueue> queue;
  Com<ID3D12CommandAllocator> allocator;
  Com<ID3D12GraphicsCommandList> commands;
  Com<ID3D12Fence> fence;
  const D3D12_COMMAND_QUEUE_DESC queueDescription{D3D12_COMMAND_LIST_TYPE_DIRECT,
      D3D12_COMMAND_QUEUE_PRIORITY_NORMAL, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
  if (!succeeded(device->CreateCommandQueue(&queueDescription, IID_PPV_ARGS(&queue)), "CreateCommandQueue") ||
      !succeeded(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)),
                 "CreateCommandAllocator") ||
      !succeeded(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.ptr(), nullptr,
                 IID_PPV_ARGS(&commands)), "CreateCommandList") ||
      !succeeded(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "CreateFence"))
    return false;

  constexpr UINT rowPitch = 256, size = 16;
  constexpr UINT64 bufferBytes = size * rowPitch;
  auto upload = createBuffer(device, D3D12_HEAP_TYPE_UPLOAD, bufferBytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto persistent = createBuffer(device, D3D12_HEAP_TYPE_DEFAULT, bufferBytes, D3D12_RESOURCE_STATE_COPY_DEST);
  auto readback = createBuffer(device, D3D12_HEAP_TYPE_READBACK, bufferBytes, D3D12_RESOURCE_STATE_COPY_DEST);
  auto colorReadback = createBuffer(device, D3D12_HEAP_TYPE_READBACK, bufferBytes, D3D12_RESOURCE_STATE_COPY_DEST);
  auto drawReadback = createBuffer(device, D3D12_HEAP_TYPE_READBACK, bufferBytes, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!upload || !persistent || !readback || !colorReadback || !drawReadback)
    return false;
  if (!expect(persistent->GetDesc().Width == bufferBytes && queue->GetDesc().Type == queueDescription.Type,
              "native COM descriptors return the matching values"))
    return false;

  std::array<UINT, bufferBytes / sizeof(UINT)> expected;
  for (UINT i = 0; i < expected.size(); ++i)
    expected[i] = 0xd3d12001u * i;
  const D3D12_RANGE noRead{0, 0};
  const D3D12_RANGE wholeBuffer{0, bufferBytes};
  void *data = nullptr;
  if (!succeeded(upload->Map(0, &noRead, &data), "Map upload") || !data)
    return false;
  std::copy(expected.begin(), expected.end(), static_cast<UINT *>(data));
  upload->Unmap(0, &wholeBuffer);
  commands->CopyBufferRegion(persistent.ptr(), 0, upload.ptr(), 0, bufferBytes);
  transition(commands.ptr(), persistent.ptr(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
  commands->CopyBufferRegion(readback.ptr(), 0, persistent.ptr(), 0, bufferBytes);
  constexpr UINT sourceOffset = 512, targetOffset = 128, copyBytes = 64;
  commands->CopyBufferRegion(readback.ptr(), targetOffset, persistent.ptr(), sourceOffset, copyBytes);
  std::copy_n(expected.begin() + sourceOffset / sizeof(UINT), copyBytes / sizeof(UINT),
              expected.begin() + targetOffset / sizeof(UINT));

  const D3D12_HEAP_PROPERTIES textureHeap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
      D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
  const D3D12_RESOURCE_DESC description{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, size, size, 1, 1,
      DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  Com<ID3D12Resource> color;
  if (!succeeded(device->CreateCommittedResource(&textureHeap, D3D12_HEAP_FLAG_NONE, &description,
          D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&color)), "CreateCommittedResource (color)"))
    return false;
  Com<ID3D12DescriptorHeap> targets;
  const D3D12_DESCRIPTOR_HEAP_DESC targetHeap{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
  if (!succeeded(device->CreateDescriptorHeap(&targetHeap, IID_PPV_ARGS(&targets)), "CreateDescriptorHeap"))
    return false;
  auto target = targets->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(color.ptr(), nullptr, target);
  const FLOAT clear[]{1, 0, 1, 1};
  commands->ClearRenderTargetView(target, clear, 0, nullptr);
  transition(commands.ptr(), color.ptr(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION colorSource{}, colorDestination{};
  colorSource.pResource = color.ptr();
  colorSource.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  colorDestination.pResource = colorReadback.ptr();
  colorDestination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  colorDestination.PlacedFootprint = {0, {description.Format, size, size, 1, rowPitch}};
  commands->CopyTextureRegion(&colorDestination, 0, 0, 0, &colorSource, nullptr);

  Com<ID3D12RootSignature> root;
  Com<ID3D12PipelineState> pipeline;
  Com<ID3D12Resource> vertices;
  Com<ID3D12Resource> indexBuffer, narrowAlias, indexUpload;
  GraphicsIndexBinding indices{};
  if (testAliasedIndices) {
    constexpr UINT placement = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    constexpr UINT aliasBytes = 4096;
    constexpr UINT16 data[]{0, 1, 2, 3, 4, 5};
    auto heap = createPlacementHeap(device, D3D12_HEAP_TYPE_DEFAULT, D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS, 2);
    if (!heap)
      return false;
    D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, placement * 2, 1, 1, 1,
        DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    indexBuffer = placeResource(device, heap.ptr(), 0, desc, D3D12_RESOURCE_STATE_COPY_DEST);
    desc.Width = aliasBytes;
    narrowAlias = placeResource(device, heap.ptr(), 1, desc, D3D12_RESOURCE_STATE_COPY_DEST);
    indexUpload = createBuffer(device, D3D12_HEAP_TYPE_UPLOAD, sizeof(data), D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!indexBuffer || !narrowAlias || !indexUpload)
      return false;
    const auto sharedAddress = indexBuffer->GetGPUVirtualAddress() + placement;
    if (!expect(sharedAddress == narrowAlias->GetGPUVirtualAddress(), "neighboring ranges overlap in GPU memory"))
      return false;
    void *indexData = nullptr;
    const D3D12_RANGE written{0, sizeof(data)};
    if (!succeeded(indexUpload->Map(0, &noRead, &indexData), "map source indices") || !indexData)
      return false;
    std::memcpy(indexData, data, sizeof(data));
    indexUpload->Unmap(0, &written);
    aliasBarrier(commands.ptr(), narrowAlias.ptr(), indexBuffer.ptr());
    commands->CopyBufferRegion(indexBuffer.ptr(), placement + aliasBytes, indexUpload.ptr(), 0, sizeof(data));
    transition(commands.ptr(), indexBuffer.ptr(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDEX_BUFFER);
    // The view starts inside both buffers, but its indices lie just beyond the shorter alias.
    indices = {{sharedAddress, aliasBytes + sizeof(data), DXGI_FORMAT_R16_UINT}, aliasBytes / sizeof(UINT16)};
  }
  transition(commands.ptr(), color.ptr(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
  if (!recordDraw(api, device, commands.ptr(), color.ptr(), target, size, root, pipeline, vertices, shaders,
                  nullptr, testAliasedIndices ? &indices : nullptr))
    return false;
  transition(commands.ptr(), color.ptr(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  colorDestination.pResource = drawReadback.ptr();
  commands->CopyTextureRegion(&colorDestination, 0, 0, 0, &colorSource, nullptr);

  if (!succeeded(commands->Close(), "Close command list"))
    return false;
  ID3D12CommandList *lists[]{commands.ptr()};
  queue->ExecuteCommandLists(1, lists);
  if (!finish(api, queue.ptr(), fence.ptr(), 1))
    return false;

  if (!succeeded(readback->Map(0, &wholeBuffer, &data), "Map readback") || !data)
    return false;
  bool passed = expect(std::equal(expected.begin(), expected.end(), static_cast<UINT *>(data)),
                       "GPU buffer round trip matches 4096 bytes");
  readback->Unmap(0, &noRead);
  const D3D12_RANGE partial{targetOffset, targetOffset + copyBytes};
  if (!succeeded(readback->Map(0, &partial, &data), "Map nonzero range"))
    return false;
  passed &= expect(data && std::equal(expected.begin() + targetOffset / sizeof(UINT),
                     expected.begin() + (targetOffset + copyBytes) / sizeof(UINT),
                     static_cast<const UINT *>(data) + targetOffset / sizeof(UINT)),
                   "nonzero mapping range returns the buffer base and correct data");
  readback->Unmap(0, &noRead);
  const D3D12_RANGE beyond{bufferBytes, bufferBytes + 4};
  passed &= expect(readback->Map(0, &beyond, &data) == E_INVALIDARG && !data, "out-of-range map is rejected");
  if (!succeeded(colorReadback->Map(0, &wholeBuffer, &data), "Map color readback") || !data)
    return false;
  bool matches = true;
  for (UINT y = 0; y < size; ++y) {
    auto row = reinterpret_cast<const UINT *>(static_cast<const BYTE *>(data) + y * rowPitch);
    matches &= std::all_of(row, row + size, [](UINT pixel) { return pixel == 0xffff00ffu; });
  }
  colorReadback->Unmap(0, &noRead);
  passed &= expect(matches, "Metal color clear matches all 256 pixels");
  if (!succeeded(drawReadback->Map(0, &wholeBuffer, &data), "Map draw readback") || !data)
    return false;
  matches = true;
  for (UINT y = 0; y < size; ++y) {
    auto row = reinterpret_cast<const UINT *>(static_cast<const BYTE *>(data) + y * rowPitch);
    for (UINT x = 0; x < size; ++x)
      matches &= row[x] == (x < size / 2 ? 0xff00ff00u : 0xffff00ffu);
  }
  drawReadback->Unmap(0, &noRead);
  if (testAliasedIndices)
    return expect(matches, "indexed draw reads all 256 pixels through the buffer covering the complete view") && passed;
  return expect(matches, shaders ? "Graphics pipeline with DXIL draws the exact 256 pixels"
                                  : "DXBC shaders draw green over the left half of the clear") && passed;
}

bool verifyCompute(const NativeAPI &api, ID3D12Device *device, D3D12_COMMAND_LIST_TYPE type) {
  void *invalid = device;
  bool passed = expect(device->CreateComputePipelineState(nullptr, __uuidof(ID3D12PipelineState), &invalid) == E_INVALIDARG &&
                       !invalid, "empty compute pipeline description is rejected");

  D3D12_ROOT_PARAMETER parameters[3]{};
  parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
  parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  parameters[2].Descriptor.ShaderRegister = 1;
  const bool descriptorTable = type == D3D12_COMMAND_LIST_TYPE_DIRECT;
  const D3D12_DESCRIPTOR_RANGE ranges[]{{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                         {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 1}};
  D3D12_ROOT_PARAMETER table{};
  table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  table.DescriptorTable = {2, ranges};
  const D3D12_ROOT_SIGNATURE_DESC rootDescription{descriptorTable ? 1u : 3u, descriptorTable ? &table : parameters,
                                                  0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  Com<ID3DBlob> bytecode;
  Com<ID3D12RootSignature> root;
  if (!succeeded(api.serializeRootSignature(&rootDescription, D3D_ROOT_SIGNATURE_VERSION_1, &bytecode, nullptr),
                 "serialize compute root signature") ||
      !succeeded(device->CreateRootSignature(0, bytecode->GetBufferPointer(), bytecode->GetBufferSize(),
                 IID_PPV_ARGS(&root)), "create compute root signature"))
    return false;

  D3D12_COMPUTE_PIPELINE_STATE_DESC compute{};
  compute.pRootSignature = root.ptr();
  compute.CS = {dxbc_cs_main, sizeof(dxbc_cs_main)};
  Com<ID3D12PipelineState> pipeline;
  Com<ID3D12CommandQueue> queue;
  Com<ID3D12CommandAllocator> allocator;
  Com<ID3D12GraphicsCommandList> commands;
  Com<ID3D12Fence> fence, gate;
  const D3D12_COMMAND_QUEUE_DESC queueDescription{type,
      D3D12_COMMAND_QUEUE_PRIORITY_NORMAL, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
  if (!succeeded(device->CreateComputePipelineState(&compute, IID_PPV_ARGS(&pipeline)), "compile DXBC compute pipeline") ||
      !succeeded(device->CreateCommandQueue(&queueDescription, IID_PPV_ARGS(&queue)), "create compute queue") ||
      !succeeded(device->CreateCommandAllocator(type, IID_PPV_ARGS(&allocator)),
                 "create compute allocator") ||
      !succeeded(device->CreateCommandList(0, type, allocator.ptr(), nullptr,
                 IID_PPV_ARGS(&commands)), "create compute command list") ||
      !succeeded(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "create compute fence") ||
      !succeeded(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)), "create queue gate"))
    return false;
  passed &= expect(commands->GetType() == type, "command list reports the requested type");

  constexpr UINT wordsPerDispatch = 128, dispatches = 2, counterStride = 16;
  constexpr UINT dataBytes = wordsPerDispatch * dispatches * sizeof(UINT);
  constexpr UINT counterBytes = dispatches * counterStride;
  auto input = createBuffer(device, D3D12_HEAP_TYPE_UPLOAD, dataBytes + counterBytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto output = createBuffer(device, D3D12_HEAP_TYPE_DEFAULT, dataBytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto counters = createBuffer(device, D3D12_HEAP_TYPE_DEFAULT, counterBytes, D3D12_RESOURCE_STATE_COPY_DEST,
                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto readback = createBuffer(device, D3D12_HEAP_TYPE_READBACK, dataBytes + counterBytes, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!input || !output || !counters || !readback)
    return false;

  Com<ID3D12DescriptorHeap> sourceHeap, shaderHeap;
  const auto heapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  const UINT descriptorIncrement = device->GetDescriptorHandleIncrementSize(heapType);
  constexpr UINT descriptorsPerDispatch = 3;
  if (descriptorTable) {
    D3D12_DESCRIPTOR_HEAP_DESC description{heapType, dispatches * descriptorsPerDispatch,
                                           D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    if (!succeeded(device->CreateDescriptorHeap(&description, IID_PPV_ARGS(&sourceHeap)), "create CPU descriptor heap"))
      return false;
    description.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (!succeeded(device->CreateDescriptorHeap(&description, IID_PPV_ARGS(&shaderHeap)), "create shader descriptor heap"))
      return false;
    const auto start = sourceHeap->GetCPUDescriptorHandleForHeapStart().ptr;
    for (UINT index = 0; index < dispatches; ++index) {
      const auto handle = start + index * descriptorsPerDispatch * descriptorIncrement;
      D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
      srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
      srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      srv.Buffer.FirstElement = index * wordsPerDispatch;
      srv.Buffer.NumElements = wordsPerDispatch;
      srv.Buffer.StructureByteStride = sizeof(UINT);
      device->CreateShaderResourceView(nullptr, &srv, {handle});
      device->CreateShaderResourceView(input.ptr(), &srv, {handle});

      D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
      uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
      uav.Buffer.FirstElement = index * wordsPerDispatch;
      uav.Buffer.NumElements = wordsPerDispatch;
      uav.Buffer.StructureByteStride = sizeof(UINT);
      device->CreateUnorderedAccessView(output.ptr(), nullptr, &uav, {handle + descriptorIncrement});

      uav.Format = DXGI_FORMAT_R32_TYPELESS;
      uav.Buffer.FirstElement = index * counterStride / sizeof(UINT);
      uav.Buffer.NumElements = 1;
      uav.Buffer.StructureByteStride = 0;
      uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
      device->CreateUnorderedAccessView(counters.ptr(), nullptr, &uav, {handle + 2 * descriptorIncrement});
    }
    auto destination = shaderHeap->GetCPUDescriptorHandleForHeapStart();
    device->CopyDescriptorsSimple(descriptorsPerDispatch, destination, {start}, heapType);
    destination.ptr += descriptorsPerDispatch * descriptorIncrement;
    const D3D12_CPU_DESCRIPTOR_HANDLE sources[]{{start + descriptorsPerDispatch * descriptorIncrement},
                                                 {start + (descriptorsPerDispatch + 1) * descriptorIncrement}};
    const UINT sourceSizes[]{1, 2};
    device->CopyDescriptors(1, &destination, &descriptorsPerDispatch, 2, sources, sourceSizes, heapType);
  }

  std::array<UINT, (dataBytes + counterBytes) / sizeof(UINT)> initial{};
  for (UINT i = 0; i < dataBytes / sizeof(UINT); ++i)
    initial[i] = 4099 + i * 13;
  const D3D12_RANGE emptyRange{0, 0};
  const D3D12_RANGE wholeRange{0, dataBytes + counterBytes};
  void *memory = nullptr;
  if (!succeeded(input->Map(0, &emptyRange, &memory), "map compute input") || !memory)
    return false;
  std::memcpy(memory, initial.data(), dataBytes + counterBytes);
  input->Unmap(0, &wholeRange);

  commands->CopyBufferRegion(counters.ptr(), 0, input.ptr(), dataBytes, counterBytes);
  transition(commands.ptr(), counters.ptr(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  commands->SetPipelineState(pipeline.ptr());
  commands->SetComputeRootSignature(root.ptr());
  if (descriptorTable) {
    ID3D12DescriptorHeap *heaps[]{shaderHeap.ptr()};
    commands->SetDescriptorHeaps(1, heaps);
  }
  // Both dispatches share a Metal pass. Each must retain the addresses set for it.
  for (UINT i = 0; i < dispatches; ++i) {
    if (descriptorTable) {
      const auto tableHandle = shaderHeap->GetGPUDescriptorHandleForHeapStart().ptr;
      commands->SetComputeRootDescriptorTable(0, {tableHandle + i * descriptorsPerDispatch * descriptorIncrement});
    } else {
      const UINT offset = i * wordsPerDispatch * sizeof(UINT);
      commands->SetComputeRootShaderResourceView(0, input->GetGPUVirtualAddress() + offset);
      commands->SetComputeRootUnorderedAccessView(1, output->GetGPUVirtualAddress() + offset);
      commands->SetComputeRootUnorderedAccessView(2, counters->GetGPUVirtualAddress() + i * counterStride);
    }
    commands->SetComputeRoot32BitConstant(0, 0, 0); // Wrong parameter type must leave the SRV bound.
    commands->SetComputeRootUnorderedAccessView(3, 0); // One past the last parameter.
    commands->Dispatch(wordsPerDispatch / 64, 1, 1);
    commands->Dispatch(0, 1, 1);
  }
  transition(commands.ptr(), output.ptr(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  transition(commands.ptr(), counters.ptr(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  commands->CopyBufferRegion(readback.ptr(), 0, output.ptr(), 0, dataBytes);
  commands->CopyBufferRegion(readback.ptr(), dataBytes, counters.ptr(), 0, counterBytes);
  if (!succeeded(commands->Close(), "close compute command list") ||
      !succeeded(queue->Wait(gate.ptr(), 1), "enqueue an unsignaled GPU wait"))
    return false;
  ID3D12CommandList *lists[]{commands.ptr()};
  auto submission = std::async(std::launch::async, [&] {
    queue->ExecuteCommandLists(1, lists);
    return queue->Signal(fence.ptr(), 1);
  });
  const bool queued = submission.wait_for(std::chrono::milliseconds(500)) == std::future_status::ready;
  passed &= expect(queued, "CPU submission returns while the GPU queue is gated");
  passed &= expect(fence->GetCompletedValue() == 0, "GPU completion stays pending behind the queue gate");
  if (queued) {
    // Metal must keep the recorded argument storage alive after encoding.
    commands = nullptr;
    allocator = nullptr;
  }
  const HRESULT release = gate->Signal(1);
  if (!succeeded(submission.get(), "queue completion signal") || !succeeded(release, "release the GPU queue gate"))
    return false;
  if (!finish(api, queue.ptr(), fence.ptr(), 1) ||
      !succeeded(readback->Map(0, &wholeRange, &memory), "map compute results") || !memory)
    return false;

  auto words = static_cast<const UINT *>(memory);
  bool matches = true;
  for (UINT i = 0; i < dataBytes / sizeof(UINT); ++i)
    matches &= words[i] == initial[i] * 3 + i % wordsPerDispatch;
  passed &= expect(matches, descriptorTable ? "copied descriptor tables produce all 256 GPU output words" :
                                              "GPU compute dispatches use separate root arguments for all 256 output words");
  for (UINT i = 0; i < dispatches; ++i) {
    matches = words[(dataBytes + i * counterStride) / sizeof(UINT)] == wordsPerDispatch * (wordsPerDispatch - 1) / 2;
    passed &= expect(matches, i ? "second dispatch preserves its atomic sum" : "first dispatch preserves its atomic sum");
  }
  readback->Unmap(0, &emptyRange);
  return passed;
}

bool verifyRejectedReset(ID3D12Device *device) {
  constexpr auto direct = D3D12_COMMAND_LIST_TYPE_DIRECT;
  Com<ID3D12CommandAllocator> allocator, busyAllocator, computeAllocator;
  Com<ID3D12GraphicsCommandList> commands, busy;
  if (!succeeded(device->CreateCommandAllocator(direct, IID_PPV_ARGS(&allocator)), "create reset allocator") ||
      !succeeded(device->CreateCommandAllocator(direct, IID_PPV_ARGS(&busyAllocator)), "create busy allocator") ||
      !succeeded(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&computeAllocator)),
                 "create incompatible allocator") ||
      !succeeded(device->CreateCommandList(0, direct, allocator.ptr(), nullptr, IID_PPV_ARGS(&commands)),
                 "create reset command list") ||
      !succeeded(device->CreateCommandList(0, direct, busyAllocator.ptr(), nullptr, IID_PPV_ARGS(&busy)),
                 "start recording on second allocator"))
    return false;
  bool passed = expect(commands->Reset(allocator.ptr(), nullptr) == E_FAIL, "an open command list cannot be reset");
  if (!succeeded(commands->Close(), "close reset command list"))
    return false;
  passed &= expect(commands->Reset(busyAllocator.ptr(), nullptr) == E_INVALIDARG, "reset rejects a busy allocator");
  if (!succeeded(busy->Close(), "close busy command list"))
    return false;
  if (!expect(commands->Reset(busyAllocator.ptr(), nullptr) == S_OK, "rejected reset leaves the command list reusable") ||
      !succeeded(commands->Close(), "close after successful retry"))
    return false;
  passed &= expect(commands->Reset(computeAllocator.ptr(), nullptr) == E_INVALIDARG,
                   "reset rejects an allocator of the wrong type");
  return expect(commands->GetType() == direct && commands->Reset(allocator.ptr(), nullptr) == S_OK &&
                    commands->Close() == S_OK,
                "allocator validation preserves command list type and reset eligibility") && passed;
}

bool verifyRecordingBatch(const NativeAPI &api, ID3D12Device *device) {
  constexpr UINT copies = 160;
  constexpr SIZE_T byteCount = copies * sizeof(UINT);
  constexpr auto direct = D3D12_COMMAND_LIST_TYPE_DIRECT;
  const D3D12_COMMAND_QUEUE_DESC queueDescription{direct, D3D12_COMMAND_QUEUE_PRIORITY_NORMAL,
                                                 D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
  Com<ID3D12CommandQueue> queue;
  Com<ID3D12CommandAllocator> allocator, busyAllocator;
  Com<ID3D12GraphicsCommandList> busy;
  Com<ID3D12Fence> fence;
  auto input = createBuffer(device, D3D12_HEAP_TYPE_UPLOAD, byteCount, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto readback = createBuffer(device, D3D12_HEAP_TYPE_READBACK, byteCount, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!input || !readback ||
      !succeeded(device->CreateCommandQueue(&queueDescription, IID_PPV_ARGS(&queue)), "create recording batch queue") ||
      !succeeded(device->CreateCommandAllocator(direct, IID_PPV_ARGS(&allocator)), "create recording batch allocator") ||
      !succeeded(device->CreateCommandAllocator(direct, IID_PPV_ARGS(&busyAllocator)), "create second batch allocator") ||
      !succeeded(device->CreateCommandList(0, direct, busyAllocator.ptr(), nullptr, IID_PPV_ARGS(&busy)),
                 "start recording on second batch allocator") ||
      !succeeded(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "create recording batch fence"))
    return false;
  std::array<UINT, copies> data;
  for (UINT index = 0; index < copies; ++index)
    data[index] = 0x1000 + index * 17;
  const D3D12_RANGE empty{0, 0}, full{0, byteCount};
  void *mapped = nullptr;
  if (!succeeded(input->Map(0, &empty, &mapped), "map recording batch source") || !mapped)
    return false;
  std::memcpy(mapped, data.data(), byteCount);
  input->Unmap(0, &full);

  std::array<Com<ID3D12GraphicsCommandList>, copies> commands;
  std::array<ID3D12CommandList *, copies> lists;
  for (UINT index = 0; index < copies; ++index) {
    if (!succeeded(device->CreateCommandList(0, direct, allocator.ptr(), nullptr, IID_PPV_ARGS(&commands[index])),
                   "create command list on shared allocator"))
      return false;
    const UINT offset = index * sizeof(UINT);
    commands[index]->CopyBufferRegion(readback.ptr(), offset, input.ptr(), offset, sizeof(UINT));
    if (!succeeded(commands[index]->Close(), "close command list on shared allocator"))
      return false;
    lists[index] = commands[index].ptr();
  }
  if (!expect(commands[0]->Reset(busyAllocator.ptr(), nullptr) == E_INVALIDARG,
              "reset of the first recorded list rejects the busy allocator") ||
      !succeeded(busy->Close(), "close second batch recorder"))
    return false;
  queue->ExecuteCommandLists(copies, lists.data());
  if (!finish(api, queue.ptr(), fence.ptr(), 1) ||
      !succeeded(readback->Map(0, &full, &mapped), "map recording batch results") || !mapped)
    return false;
  const bool matched = std::memcmp(mapped, data.data(), byteCount) == 0;
  readback->Unmap(0, &empty);
  return expect(matched, "all 160 recorded GPU copies survive allocator growth and a rejected reset");
}

std::vector<char> readBytecode(const char *file) {
  std::ifstream stream(file, std::ios::binary | std::ios::ate);
  auto length = stream.tellg();
  if (!expect(length > 32 && length <= 32768, "bounded shader fixture"))
    return {};
  std::vector<char> shader(static_cast<size_t>(length));
  stream.seekg(0);
  if (!expect(bool(stream.read(shader.data(), length)), "read shader fixture"))
    return {};
  return shader;
}

bool verifyDynamicSamplers(const NativeAPI &api, ID3D12Device *device, const char *file) {
  const auto shader = readBytecode(file);
  if (shader.empty())
    return false;
  const GraphicsShaders shaders{{dxbc_vs_pass, sizeof(dxbc_vs_pass)}, {shader.data(), shader.size()}};
  constexpr UINT size = 16, rowPitch = 256, cases = 4;
  constexpr UINT64 bytes = size * rowPitch;
  const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
  const D3D12_DESCRIPTOR_HEAP_DESC stagingDescription{
      D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, cases, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
  D3D12_DESCRIPTOR_HEAP_DESC gpuDescription = stagingDescription;
  gpuDescription.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  Com<ID3D12DescriptorHeap> staging, samplers, resources, renderTargets;
  if (!succeeded(device->CreateDescriptorHeap(&stagingDescription, IID_PPV_ARGS(&staging)), "CPU sampler heap") ||
      !succeeded(device->CreateDescriptorHeap(&gpuDescription, IID_PPV_ARGS(&samplers)), "shader-visible sampler heap"))
    return false;
  const auto stagingStart = staging->GetCPUDescriptorHandleForHeapStart();
  const auto gpuCPUStart = samplers->GetCPUDescriptorHandleForHeapStart();
  const auto gpuStart = samplers->GetGPUDescriptorHandleForHeapStart();
  if (!expect(stride && stagingStart.ptr && gpuCPUStart.ptr && gpuStart.ptr &&
                  !staging->GetGPUDescriptorHandleForHeapStart().ptr,
              "both sampler heaps expose CPU handles and only the shader-visible heap exposes a GPU handle"))
    return false;
  void *invalid = device;
  gpuDescription.NumDescriptors = 2049;
  if (!expect(device->CreateDescriptorHeap(&gpuDescription, __uuidof(ID3D12DescriptorHeap), &invalid) == E_INVALIDARG &&
                  !invalid, "a shader-visible sampler heap rejects more than 2048 slots"))
    return false;
  const auto cpuHandle = [stride](D3D12_CPU_DESCRIPTOR_HANDLE base, UINT index) {
    return D3D12_CPU_DESCRIPTOR_HANDLE{base.ptr + stride * index};
  };
  D3D12_SAMPLER_DESC description{};
  description.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
  description.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
  description.MaxAnisotropy = 1;
  description.MaxLOD = 16.0f;
  constexpr UINT expected[]{0xff000000u, 0xff0000ffu, 0xffffffffu, 0x00000000u};
  for (UINT index = 0; index < cases; ++index) {
    description.AddressU = description.AddressV = description.AddressW =
        index == 1 ? D3D12_TEXTURE_ADDRESS_MODE_CLAMP : D3D12_TEXTURE_ADDRESS_MODE_BORDER;
    for (UINT component = 0; component < 4; ++component)
      description.BorderColor[component] = (expected[index] >> (8 * component)) & 1u;
    device->CreateSampler(&description, cpuHandle(stagingStart, index));
  }
  description.BorderColor[0] = 0.25f;
  device->CreateSampler(&description, stagingStart);
  description.Filter = D3D12_FILTER_MINIMUM_MIN_MAG_MIP_POINT;
  description.AddressU = description.AddressV = description.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  device->CreateSampler(&description, cpuHandle(stagingStart, 2));
  device->CopyDescriptorsSimple(1, gpuCPUStart, stagingStart, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
  const D3D12_CPU_DESCRIPTOR_HANDLE destinations[]{
      cpuHandle(gpuCPUStart, 1), cpuHandle(gpuCPUStart, 2), cpuHandle(gpuCPUStart, 3),
  };
  const auto tail = cpuHandle(stagingStart, 1);
  const UINT tailCount = 3;
  device->CopyDescriptors(3, destinations, nullptr, 1, &tail, &tailCount, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
  device->CopyDescriptorsSimple(2, destinations[2], stagingStart, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
  device->CopyDescriptorsSimple(1, destinations[0], gpuCPUStart, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
  staging = nullptr;

  const D3D12_DESCRIPTOR_HEAP_DESC resourcesDescription{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  const D3D12_DESCRIPTOR_HEAP_DESC targetsDescription{
      D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
  if (!succeeded(device->CreateDescriptorHeap(&resourcesDescription, IID_PPV_ARGS(&resources)), "texture descriptor heap") ||
      !succeeded(device->CreateDescriptorHeap(&targetsDescription, IID_PPV_ARGS(&renderTargets)), "target descriptor heap"))
    return false;
  const D3D12_HEAP_PROPERTIES textureHeap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
      D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
  const D3D12_RESOURCE_DESC textureDescription{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, size, size, 1, 1,
      DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  Com<ID3D12Resource> texture, target;
  if (!succeeded(device->CreateCommittedResource(&textureHeap, D3D12_HEAP_FLAG_NONE, &textureDescription,
                     D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&texture)), "sampled texture") ||
      !succeeded(device->CreateCommittedResource(&textureHeap, D3D12_HEAP_FLAG_NONE, &textureDescription,
                     D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)), "sampler output texture"))
    return false;
  const auto inputRTV = renderTargets->GetCPUDescriptorHandleForHeapStart();
  const D3D12_CPU_DESCRIPTOR_HANDLE outputRTV{
      inputRTV.ptr + device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV)};
  device->CreateRenderTargetView(texture.ptr(), nullptr, inputRTV);
  device->CreateRenderTargetView(target.ptr(), nullptr, outputRTV);
  device->CreateShaderResourceView(texture.ptr(), nullptr, resources->GetCPUDescriptorHandleForHeapStart());

  Com<ID3D12CommandQueue> queue;
  Com<ID3D12CommandAllocator> allocator;
  Com<ID3D12GraphicsCommandList> commands;
  Com<ID3D12Fence> fence;
  const D3D12_COMMAND_QUEUE_DESC queueDescription{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
  if (!succeeded(device->CreateCommandQueue(&queueDescription, IID_PPV_ARGS(&queue)), "sampler queue") ||
      !succeeded(device->CreateCommandAllocator(queueDescription.Type, IID_PPV_ARGS(&allocator)), "sampler allocator") ||
      !succeeded(device->CreateCommandList(0, queueDescription.Type, allocator.ptr(), nullptr,
                                           IID_PPV_ARGS(&commands)), "sampler command list") ||
      !succeeded(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "sampler fence"))
    return false;
  const FLOAT red[]{1, 0, 0, 1}, magenta[]{1, 0, 1, 1};
  commands->ClearRenderTargetView(inputRTV, red, 0, nullptr);
  transition(commands.ptr(), texture.ptr(), D3D12_RESOURCE_STATE_RENDER_TARGET,
             D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

  std::array<Com<ID3D12Resource>, cases> readback, vertices;
  std::array<Com<ID3D12RootSignature>, cases> signatures;
  std::array<Com<ID3D12PipelineState>, cases> pipelines;
  for (UINT index = 0; index < cases; ++index) {
    const GraphicsSamplerBindings bindings{resources.ptr(), samplers.ptr(), {gpuStart.ptr + stride * index}};
    commands->ClearRenderTargetView(outputRTV, magenta, 0, nullptr);
    if (!recordDraw(api, device, commands.ptr(), target.ptr(), outputRTV, size, signatures[index],
                    pipelines[index], vertices[index], &shaders, &bindings))
      return false;
    readback[index] = createBuffer(device, D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!readback[index])
      return false;
    transition(commands.ptr(), target.ptr(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION source{}, destination{};
    source.pResource = target.ptr();
    source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    destination.pResource = readback[index].ptr();
    destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    destination.PlacedFootprint = {0, {textureDescription.Format, size, size, 1, rowPitch}};
    commands->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    transition(commands.ptr(), target.ptr(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
  }
  if (!succeeded(commands->Close(), "close sampler command list"))
    return false;
  ID3D12CommandList *lists[]{commands.ptr()};
  queue->ExecuteCommandLists(1, lists);
  if (!finish(api, queue.ptr(), fence.ptr(), 1))
    return false;
  const D3D12_RANGE range{0, bytes}, empty{0, 0};
  const char *labels[]{"opaque black border", "red texture with edge clamping",
                       "opaque white border", "transparent black border"};
  bool passed = true;
  for (UINT index = 0; index < cases; ++index) {
    void *mapped = nullptr;
    if (!succeeded(readback[index]->Map(0, &range, &mapped), "map sampled image") || !mapped)
      return false;
    bool matched = true;
    for (UINT y = 0; y < size; ++y) {
      const auto *row = reinterpret_cast<const UINT *>(static_cast<const BYTE *>(mapped) + y * rowPitch);
      for (UINT x = 0; x < size; ++x)
        matched &= row[x] == (x < size / 2 ? expected[index] : 0xffff00ffu);
    }
    readback[index]->Unmap(0, &empty);
    passed &= expect(matched, labels[index]);
  }
  return passed;
}

bool verifyDxilGraphics(const NativeAPI &api, ID3D12Device *device, const char *vertex, const char *pixel) {
  auto vertex_code = readBytecode(vertex);
  auto pixel_code = readBytecode(pixel);
  if (vertex_code.empty() || pixel_code.empty())
    return false;
  GraphicsShaders shaders{
      {vertex_code.data(), vertex_code.size()},
      {pixel_code.data(), pixel_code.size()},
  };
  return verifyGPU(api, device, &shaders);
}

bool verifyDxil(const NativeAPI &api, ID3D12Device *device, const char *file) {
  const auto shader = readBytecode(file);
  if (shader.empty())
    return false;

  constexpr UINT groups = 12, words = groups + 2, bytes = words * sizeof(UINT);
  const auto value = [](UINT i) { return 0x10203040u ^ ((i + 1) * 0x01020103u); };
  D3D12_ROOT_PARAMETER parameters[2]{};
  parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  parameters[0].Constants.Num32BitValues = groups * 4;
  parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  D3D12_ROOT_SIGNATURE_DESC signature{2, parameters, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  Com<ID3DBlob> serialized;
  Com<ID3D12RootSignature> root;
  if (!succeeded(api.serializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr),
                 "serialize DXIL root signature") ||
      !succeeded(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
                 IID_PPV_ARGS(&root)), "create DXIL root signature"))
    return false;
  D3D12_COMPUTE_PIPELINE_STATE_DESC description{};
  description.pRootSignature = root.ptr();
  description.CS = {shader.data(), shader.size()};
  Com<ID3D12PipelineState> pipeline;
  if (!succeeded(device->CreateComputePipelineState(&description, IID_PPV_ARGS(&pipeline)),
                 "create native Direct3D 12 DXIL pipeline"))
    return false;

  const D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
  D3D12_COMMAND_QUEUE_DESC queueDescription{type, D3D12_COMMAND_QUEUE_PRIORITY_NORMAL, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
  Com<ID3D12CommandQueue> queue;
  Com<ID3D12CommandAllocator> allocator;
  Com<ID3D12GraphicsCommandList> commands;
  Com<ID3D12Fence> fence;
  if (!succeeded(device->CreateCommandQueue(&queueDescription, IID_PPV_ARGS(&queue)), "create DXIL compute queue") ||
      !succeeded(device->CreateCommandAllocator(type, IID_PPV_ARGS(&allocator)), "create DXIL allocator") ||
      !succeeded(device->CreateCommandList(0, type, allocator.ptr(), pipeline.ptr(),
                 IID_PPV_ARGS(&commands)), "create DXIL command list") ||
      !succeeded(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "create DXIL fence"))
    return false;

  auto initial = createBuffer(device, D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto output = createBuffer(device, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COPY_DEST,
                             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto readback = createBuffer(device, D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!initial || !output || !readback)
    return false;
  void *mapped = nullptr;
  const D3D12_RANGE empty{0, 0}, range{0, bytes};
  if (!succeeded(initial->Map(0, &empty, &mapped), "map DXIL seed buffer") || !mapped)
    return false;
  std::fill_n(static_cast<UINT *>(mapped), words, 0xdeadbeefu);
  initial->Unmap(0, &range);

  std::array<UINT, groups * 4> constants;
  for (UINT i = 0; i < groups; i++) {
    constants[i * 4] = value(i);
    constants[i * 4 + 1] = ~value(i);
    constants[i * 4 + 2] = 0xf0f0f0f0u;
    constants[i * 4 + 3] = 0x0f0f0f0fu;
  }
  commands->CopyBufferRegion(output.ptr(), 0, initial.ptr(), 0, bytes);
  transition(commands.ptr(), output.ptr(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  commands->SetComputeRootSignature(root.ptr());
  commands->SetComputeRoot32BitConstants(0, constants.size(), constants.data(), 0);
  commands->SetComputeRootUnorderedAccessView(1, output->GetGPUVirtualAddress());
  commands->Dispatch(groups, 1, 1);
  transition(commands.ptr(), output.ptr(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  commands->CopyBufferRegion(readback.ptr(), 0, output.ptr(), 0, bytes);
  if (!succeeded(commands->Close(), "finish writing DXIL compute commands"))
    return false;
  ID3D12CommandList *lists[]{commands.ptr()};
  queue->ExecuteCommandLists(1, lists);
  if (!finish(api, queue.ptr(), fence.ptr(), 1) ||
      !succeeded(readback->Map(0, &range, &mapped), "map DXIL compute output") || !mapped)
    return false;
  const auto *data = static_cast<const UINT *>(mapped);
  bool matches = true;
  for (UINT i = 0; i < words; i++)
    matches &= data[i] == (i < groups ? value(i) : 0xdeadbeefu);
  readback->Unmap(0, &empty);
  return expect(matches, "Direct3D 12 DXIL root constants and both guard words read back exactly");
}

} // namespace

int main(int argc, char **argv) {
  std::setvbuf(stdout, nullptr, _IOLBF, 0);
  const bool sampler = argc == 4 && std::strcmp(argv[2], "--sampler") == 0;
  const bool allocationInfo = argc == 3 && std::strcmp(argv[2], "--allocation-info") == 0;
  const bool placedResources = argc == 3 && std::strcmp(argv[2], "--placed-resources") == 0;
  const bool bufferAliasing = argc == 3 && std::strcmp(argv[2], "--buffer-aliasing") == 0;
  const bool textureAliasing = argc == 3 && std::strcmp(argv[2], "--texture-aliasing") == 0;
  const bool textureCopies = argc == 3 && std::strcmp(argv[2], "--texture-copies") == 0;
  const bool textureDiscard = argc == 3 && std::strcmp(argv[2], "--texture-discard") == 0;
  const bool copyableFootprints = argc == 3 && std::strcmp(argv[2], "--copyable-footprints") == 0;
  const bool textureStaging = argc == 3 && std::strcmp(argv[2], "--texture-staging") == 0;
  const bool compressedStaging = argc == 3 && std::strcmp(argv[2], "--compressed-staging") == 0;
  const bool multisampleResolve = argc == 3 && std::strcmp(argv[2], "--multisample-resolve") == 0;
  const bool typelessResolve = argc == 3 && std::strcmp(argv[2], "--typeless-resolve") == 0;
  const bool formatQueries = argc == 3 && std::strcmp(argv[2], "--format-queries") == 0;
  if ((argc != 2 && argc != 3 && argc != 5 && !sampler) || argv[1][0] != '/') {
    std::fputs("Usage: dxmt_d3d12 /path/to/libdxmt-native.dylib [indexed-constants.dxil [vertex-shader pixel-shader]]\n"
               "       dxmt_d3d12 /path/to/libdxmt-native.dylib --sampler pixel-shader.dxbc\n"
               "       dxmt_d3d12 /path/to/libdxmt-native.dylib --allocation-info\n"
               "       dxmt_d3d12 /path/to/libdxmt-native.dylib --placed-resources\n"
               "       dxmt_d3d12 /path/to/libdxmt-native.dylib --buffer-aliasing\n"
               "       dxmt_d3d12 /path/to/libdxmt-native.dylib --texture-aliasing\n"
               "       dxmt_d3d12 /path/to/libdxmt-native.dylib --texture-copies\n"
               "       dxmt_d3d12 /path/to/libdxmt-native.dylib --texture-discard\n"
               "       dxmt_d3d12 /path/to/libdxmt-native.dylib --copyable-footprints\n"
               "       dxmt_d3d12 /path/to/libdxmt-native.dylib --texture-staging\n"
               "       dxmt_d3d12 /path/to/libdxmt-native.dylib --compressed-staging\n"
               "       dxmt_d3d12 /path/to/libdxmt-native.dylib --multisample-resolve\n"
               "       dxmt_d3d12 /path/to/libdxmt-native.dylib --typeless-resolve\n"
               "       dxmt_d3d12 /path/to/libdxmt-native.dylib --format-queries\n", stderr);
    return 2;
  }
  const NativeAPI api(argv[1]);
  if (!api) {
    std::fputs("The native library did not load or lacks the requested exports.\n", stderr);
    return 2;
  }
  Com<ID3D12Device> device;
  if (!succeeded(api.createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "D3D12CreateDevice"))
    return 1;
  if (sampler)
    return verifyDynamicSamplers(api, device.ptr(), argv[3]) ? 0 : 1;
  if (allocationInfo)
    return verifyAllocationInfo(device.ptr()) ? 0 : 1;
  if (placedResources)
    return verifyPlacedResources(api, device.ptr()) ? 0 : 1;
  if (bufferAliasing)
    return verifyPlacedResources(api, device.ptr(), true) && verifyGPU(api, device.ptr(), nullptr, true) ? 0 : 1;
  if (textureAliasing)
    return verifyPlacedResources(api, device.ptr(), true, true) ? 0 : 1;
  if (textureCopies)
    return verifyTextureCopies(api, device.ptr()) ? 0 : 1;
  if (textureDiscard)
    return verifyTextureCopies(api, device.ptr(), true) ? 0 : 1;
  if (copyableFootprints)
    return verifyCopyableFootprints(device.ptr()) ? 0 : 1;
  if (textureStaging)
    return verifyTextureStaging(api, device.ptr()) ? 0 : 1;
  if (compressedStaging)
    return verifyCompressedStaging(api, device.ptr()) ? 0 : 1;
  if (multisampleResolve)
    return verifyMultisampleResolve(api, device.ptr()) ? 0 : 1;
  if (typelessResolve) {
    bool passed = true;
    for (const auto format : {DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_TYPELESS})
      for (const bool typed : {false, true})
        passed &= verifyMultisampleResolve(api, device.ptr(), format, typed);
    return passed ? 0 : 1;
  }
  if (formatQueries)
    return verifyFormatQueries(device.ptr()) ? 0 : 1;
  const bool deviceContract = verifyDevice(api, device.ptr());
  const bool gpu = verifyGPU(api, device.ptr());
  const bool compute = verifyCompute(api, device.ptr(), D3D12_COMMAND_LIST_TYPE_COMPUTE);
  const bool direct = verifyCompute(api, device.ptr(), D3D12_COMMAND_LIST_TYPE_DIRECT);
  const bool reset = verifyRejectedReset(device.ptr());
  const bool recordingBatch = verifyRecordingBatch(api, device.ptr());
  const bool dxil = argc == 2 || verifyDxil(api, device.ptr(), argv[2]);
  const bool graphics = argc != 5 || verifyDxilGraphics(api, device.ptr(), argv[3], argv[4]);
  return graphics && dxil && gpu && compute && direct && deviceContract && reset && recordingBatch ? 0 : 1;
}
