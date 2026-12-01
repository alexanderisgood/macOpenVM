// SPDX-License-Identifier: Apache-2.0
// Use the vertex and pixel DXBC from WindowsTextureWorkload.c's shader entry point.
#include "D3D11TextureWorkload.h"

#include <com/com_pointer.hpp>
#include <d3d11_1.h>
#include <dlfcn.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <thread>
#include <vector>

namespace {

using dxmt::Com;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr UINT points = std::size(texture_points);

std::vector<char> dxbc(const char *path) {
  std::ifstream stream(path, std::ios::binary | std::ios::ate);
  const auto size = stream.tellg();
  if (size < 32 || size > 12000)
    return {};
  stream.seekg(0);
  std::vector<char> bytes(static_cast<size_t>(size));
  stream.read(bytes.data(), size);
  if (!stream || std::memcmp(bytes.data(), "DXBC", 4) != 0)
    return {};
  return bytes;
}

bool check(HRESULT result, const char *operation) {
  if (result == S_OK)
    return true;
  std::fprintf(stderr, "%s failed (0x%08x)\n", operation, static_cast<unsigned>(result));
  return false;
}

#define DX_CHECK(call) do { if (!check((call), #call)) return false; } while (0)

struct Workload {
  Com<ID3D11Texture2D> source, target, staging;
  Com<ID3D11ShaderResourceView> input;
  Com<ID3D11RenderTargetView> output;
  Com<ID3D11Buffer> parameters;
  Com<ID3D11VertexShader> vertex;
  Com<ID3D11PixelShader> pixel;
  Com<ID3D11Query> begin, end, frequency;

  bool initialize(ID3D11Device *device, const std::vector<char> &vs, const std::vector<char> &ps) {
    DX_CHECK(device->CreateVertexShader(vs.data(), vs.size(), nullptr, &vertex));
    DX_CHECK(device->CreatePixelShader(ps.data(), ps.size(), nullptr, &pixel));
    std::vector<uint32_t> data(texture_edge * texture_edge);
    for (unsigned y = 0; y < texture_edge; ++y)
      for (unsigned x = 0; x < texture_edge; ++x)
        data[y * texture_edge + x] = source_texture_pixel(x, y);
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = texture_edge;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UINT;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const D3D11_SUBRESOURCE_DATA initial{data.data(), texture_edge * 4, 0};
    DX_CHECK(device->CreateTexture2D(&desc, &initial, &source));
    DX_CHECK(device->CreateShaderResourceView(source.ptr(), nullptr, &input));
    desc.Width = output_width;
    desc.Height = output_height;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    DX_CHECK(device->CreateTexture2D(&desc, nullptr, &target));
    DX_CHECK(device->CreateRenderTargetView(target.ptr(), nullptr, &output));
    desc.Width = points;
    desc.Height = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    DX_CHECK(device->CreateTexture2D(&desc, nullptr, &staging));
    const D3D11_BUFFER_DESC constants{16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    DX_CHECK(device->CreateBuffer(&constants, nullptr, &parameters));
    const D3D11_QUERY_DESC timestamp{D3D11_QUERY_TIMESTAMP, 0};
    const D3D11_QUERY_DESC disjoint{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    DX_CHECK(device->CreateQuery(&timestamp, &begin));
    DX_CHECK(device->CreateQuery(&timestamp, &end));
    DX_CHECK(device->CreateQuery(&disjoint, &frequency));
    return true;
  }

  void update(ID3D11DeviceContext *context, unsigned frame, unsigned taps) const {
    const UINT words[]{frame, taps, 0, 0};
    context->UpdateSubresource(parameters.ptr(), 0, nullptr, words, 0, 0);
  }

  bool verify(ID3D11DeviceContext *context, unsigned frame, unsigned taps) const {
    auto *view = output.ptr();
    context->OMSetRenderTargets(1, &view, nullptr);
    update(context, frame, taps);
    context->Draw(3, 0);
    context->OMSetRenderTargets(0, nullptr, nullptr);
    for (UINT i = 0; i < points; ++i) {
      const auto [x, y] = texture_points[i];
      const D3D11_BOX sample{x, y, 0, x + 1, y + 1, 1};
      context->CopySubresourceRegion(staging.ptr(), 0, i, 0, 0, target.ptr(), 0, &sample);
    }
    D3D11_MAPPED_SUBRESOURCE mapped{};
    DX_CHECK(context->Map(staging.ptr(), 0, D3D11_MAP_READ, 0, &mapped));
    const auto *pixels = static_cast<const uint32_t *>(mapped.pData);
    bool matches = true;
    for (UINT i = 0; i < points; ++i) {
      const uint32_t expected = expected_texture_pixel(texture_points[i][0], texture_points[i][1], frame, taps);
      if (pixels[i] != expected) {
        std::fprintf(stderr, "Frame %u, %u reads, pixel %u expected %08x, received %08x\n",
                     frame, taps, i, expected, pixels[i]);
        matches = false;
      }
    }
    context->Unmap(staging.ptr(), 0);
    return matches;
  }

  template <typename T>
  static bool read_query(ID3D11DeviceContext *context, ID3D11Query *query, T &out) {
    const auto deadline = Clock::now() + 5s;
    do {
      const HRESULT result = context->GetData(query, &out, sizeof(out), D3D11_ASYNC_GETDATA_DONOTFLUSH);
      if (result != S_FALSE)
        return check(result, "GetData");
      std::this_thread::sleep_for(1ms);
    } while (Clock::now() < deadline);
    std::fputs("Timestamp query timed out.\n", stderr);
    return false;
  }

  bool measure(ID3D11DeviceContext *context, unsigned taps) const {
    auto *view = output.ptr();
    context->OMSetRenderTargets(1, &view, nullptr);
    UINT64 expected_frequency = 0;
    for (unsigned frame = 0; frame < 12 + sample_frames; ++frame) {
      update(context, frame, taps);
      context->Begin(frequency.ptr());
      context->End(begin.ptr());
      context->Draw(3, 0);
      context->End(end.ptr());
      context->End(frequency.ptr());
      context->Flush();
      D3D11_QUERY_DATA_TIMESTAMP_DISJOINT clock{};
      UINT64 first = 0, last = 0;
      if (!read_query(context, frequency.ptr(), clock) || !read_query(context, begin.ptr(), first) ||
          !read_query(context, end.ptr(), last))
        return false;
      if (!expected_frequency)
        expected_frequency = clock.Frequency;
      if (clock.Disjoint || !clock.Frequency || clock.Frequency != expected_frequency || last < first) {
        std::fputs("Invalid timestamp interval.\n", stderr);
        return false;
      }
      if (frame >= 12)
        std::printf("taps=%u frame=%u ticks=%llu frequency=%llu\n", taps, frame,
                    static_cast<unsigned long long>(last - first), static_cast<unsigned long long>(clock.Frequency));
    }
    context->OMSetRenderTargets(0, nullptr, nullptr);
    return true;
  }

  bool run(ID3D11DeviceContext *context) const {
    const D3D11_VIEWPORT viewport{0, 0, output_width, output_height, 0, 1};
    context->RSSetViewports(1, &viewport);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(vertex.ptr(), nullptr, 0);
    context->PSSetShader(pixel.ptr(), nullptr, 0);
    auto *resource = input.ptr();
    auto *constants = parameters.ptr();
    context->PSSetShaderResources(0, 1, &resource);
    context->PSSetConstantBuffers(0, 1, &constants);
    for (unsigned taps : texture_tap_counts) {
      if (!verify(context, 3, taps) || !verify(context, 19, taps) || !measure(context, taps))
        return false;
    }
    std::printf("verifiedPixels=%u\n", 2u * points * static_cast<unsigned>(std::size(texture_tap_counts)));
    return true;
  }
};

} // namespace

int main(int argc, char **argv) {
  if (argc != 4 || argv[1][0] != '/') {
    std::fputs("Usage: dxmt_texture_workload /absolute/libdxmt-native.dylib vertex.dxbc pixel.dxbc\n", stderr);
    return 2;
  }
  const auto vertex = dxbc(argv[2]), pixel = dxbc(argv[3]);
  if (vertex.empty() || pixel.empty()) {
    std::fputs("Both compiled shaders must be DXBC files.\n", stderr);
    return 2;
  }
  const std::unique_ptr<void, decltype(&dlclose)> library(dlopen(argv[1], RTLD_NOW | RTLD_LOCAL), dlclose);
  if (!library) {
    std::fprintf(stderr, "%s\n", dlerror());
    return 2;
  }
  const auto create = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(dlsym(library.get(), "D3D11CreateDevice"));
  const D3D_FEATURE_LEVEL levels[]{D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
  Com<ID3D11Device> device;
  Com<ID3D11DeviceContext> context;
  D3D_FEATURE_LEVEL level{};
  if (!create || !check(create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                             levels, std::size(levels), D3D11_SDK_VERSION, &device, &level, &context),
                        "D3D11CreateDevice"))
    return 2;
  Workload workload;
  const bool verified = workload.initialize(device.ptr(), vertex, pixel) && workload.run(context.ptr());
  context->ClearState();
  return verified ? 0 : 1;
}
