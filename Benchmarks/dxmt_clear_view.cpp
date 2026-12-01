// SPDX-License-Identifier: Apache-2.0
#define main upstream_suite_main
#include <d3d11_test.cpp>
#undef main

static void clearTextures(Ctx &ctx, bool deferred) {
  const char *name = deferred ? "clear-uav-texture-deferred" : "clear-uav-texture";
  constexpr unsigned side = 16;
  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = desc.Height = side;
  desc.MipLevels = desc.ArraySize = 2;
  desc.SampleDesc.Count = 1;
  desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
  std::array<uint8_t, side * side * 4> initialPixels{};
  D3D11_SUBRESOURCE_DATA initial[] = {
      {initialPixels.data(), side * 4}, {initialPixels.data(), side * 2},
      {initialPixels.data(), side * 4}, {initialPixels.data(), side * 2},
  };
  Com<ID3D11Texture2D> texture;
  CHECK_HR(name, ctx.device->CreateTexture2D(&desc, initial, &texture));
  Com<ID3D11DeviceContext> deferredContext;
  if (deferred)
    CHECK_HR(name, ctx.device->CreateDeferredContext(0, &deferredContext));
  auto *recordingContext = deferred ? deferredContext.p : ctx.ctx.p;
  Com<ID3D11DeviceContext1> context;
  CHECK_HR(name, recordingContext->QueryInterface(IID_PPV_ARGS(&context)));
  D3D11_UNORDERED_ACCESS_VIEW_DESC viewDesc{};
  viewDesc.Format = desc.Format;
  viewDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
  viewDesc.Texture2DArray = {1, 1, 1};
  Com<ID3D11UnorderedAccessView> view;
  CHECK_HR(name, ctx.device->CreateUnorderedAccessView(texture, &viewDesc, &view));

  const D3D11_RECT rect{2, 3, 7, 6};
  const float red[4] = {1, 0, 0, 1};
  const float green[4] = {0, 1, 0, 1};
  auto submit = [&] {
    if (!deferred)
      return S_OK;
    Com<ID3D11CommandList> list;
    const HRESULT result = context->FinishCommandList(FALSE, &list);
    if (SUCCEEDED(result))
      ctx.ctx->ExecuteCommandList(list, FALSE);
    return result;
  };
  context->ClearView(view, red, &rect, 1);
  CHECK_HR(name, submit());
  auto mip = readback_tex2d(ctx, texture, 3, 4);
  auto untouched = readback_tex2d(ctx, texture, 0, 4);
  CHECK(name, mip.size() == side * side && untouched.size() == side * side * 4, return);
  CHECK(name, px_eq(mip, side / 2, 2, 3, 255, 0, 0, 255, 0));
  CHECK(name, px_eq(mip, side / 2, 1, 3, 0, 0, 0, 0, 0));
  CHECK(name, px_eq(untouched, side, 2, 3, 0, 0, 0, 0, 0));
  context->ClearView(view, green, nullptr, 0);
  CHECK_HR(name, submit());
  mip = readback_tex2d(ctx, texture, 3, 4);
  CHECK(name, mip.size() == side * side, return);
  CHECK(name, px_eq(mip, side / 2, 0, 0, 0, 255, 0, 255, 0));
  CHECK(name, px_eq(mip, side / 2, 7, 7, 0, 255, 0, 255, 0));
}

static void clearTypedBuffers(Ctx &ctx, DXGI_FORMAT format, int channel) {
  const char *name = "clear-uav-typed-buffer";
  std::array<uint8_t, 12 * 4> initialPixels{};
  D3D11_BUFFER_DESC desc{};
  desc.ByteWidth = initialPixels.size();
  desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
  const D3D11_SUBRESOURCE_DATA initial{initialPixels.data()};
  Com<ID3D11Buffer> buffer;
  CHECK_HR(name, ctx.device->CreateBuffer(&desc, &initial, &buffer));
  D3D11_UNORDERED_ACCESS_VIEW_DESC viewDesc{};
  viewDesc.Format = format;
  viewDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
  viewDesc.Buffer = {3, 6, 0};
  Com<ID3D11UnorderedAccessView> view;
  CHECK_HR(name, ctx.device->CreateUnorderedAccessView(buffer, &viewDesc, &view));
  Com<ID3D11DeviceContext1> context;
  CHECK_HR(name, ctx.ctx->QueryInterface(IID_PPV_ARGS(&context)));
  const float values[4] = {float(channel), 300, -300, std::nanf("")};
  const std::array<uint8_t, 4> expected = format == DXGI_FORMAT_R8G8B8A8_UINT
      ? std::array<uint8_t, 4>{uint8_t(channel), 255, 0, 0}
      : std::array<uint8_t, 4>{uint8_t(channel), 127, 128, 0};
  const D3D11_RECT rect{1, 0, 4, 1};
  context->ClearView(view, values, &rect, 1);
  auto pixels = readback_buffer(ctx, buffer);
  CHECK(name, pixels.size() == initialPixels.size(), return);
  for (unsigned i = 0; i < 12; ++i) {
    const auto *pixel = &pixels[i * 4];
    const auto *result = i >= 4 && i < 7 ? expected.data() : initialPixels.data();
    CHECK(name, std::memcmp(pixel, result, expected.size()) == 0);
  }
  context->ClearView(view, values, nullptr, 0);
  pixels = readback_buffer(ctx, buffer);
  CHECK(name, pixels.size() == initialPixels.size(), return);
  for (unsigned i = 0; i < 12; ++i) {
    const auto *pixel = &pixels[i * 4];
    const auto *result = i >= 3 && i < 9 ? expected.data() : initialPixels.data();
    CHECK(name, std::memcmp(pixel, result, expected.size()) == 0);
  }
}

static void clearSignedTextures(Ctx &ctx, bool array) {
  const char *name = array ? "clear-uav-signed-texture-array" : "clear-uav-signed-texture";
  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = desc.Height = 8;
  desc.MipLevels = 1;
  desc.ArraySize = array ? 2 : 1;
  desc.SampleDesc.Count = 1;
  desc.Format = DXGI_FORMAT_R8G8B8A8_SINT;
  desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
  std::array<uint8_t, 8 * 8 * 4> zeros{};
  const D3D11_SUBRESOURCE_DATA initial[] = {{zeros.data(), 8 * 4}, {zeros.data(), 8 * 4}};
  Com<ID3D11Texture2D> texture;
  CHECK_HR(name, ctx.device->CreateTexture2D(&desc, initial, &texture));
  Com<ID3D11UnorderedAccessView> view;
  CHECK_HR(name, ctx.device->CreateUnorderedAccessView(texture, nullptr, &view));
  Com<ID3D11DeviceContext1> context;
  CHECK_HR(name, ctx.ctx->QueryInterface(IID_PPV_ARGS(&context)));
  const D3D11_RECT rect{2, 3, 7, 6};
  const float color[4] = {-70, 300, -300, std::nanf("")};
  context->ClearView(view, color, &rect, 1);
  for (unsigned slice = 0; slice < desc.ArraySize; ++slice) {
    const auto pixels = readback_tex2d(ctx, texture, slice, 4);
    CHECK(name, pixels.size() == zeros.size(), return);
    CHECK(name, px_eq(pixels, 8, 2, 3, uint8_t(-70), 127, 128, 0, 0));
    CHECK(name, px_eq(pixels, 8, 1, 3, 0, 0, 0, 0, 0));
  }
}

static void clearRawAndStructuredBuffers(Ctx &ctx, bool structured) {
  const char *name = structured ? "clear-uav-structured-buffer" : "clear-uav-raw-buffer";
  const unsigned wordsPerElement = structured ? 2 : 1;
  std::vector<uint32_t> initialWords(8 * wordsPerElement);
  D3D11_BUFFER_DESC desc{};
  desc.ByteWidth = initialWords.size() * sizeof(uint32_t);
  desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
  desc.MiscFlags = structured ? D3D11_RESOURCE_MISC_BUFFER_STRUCTURED : D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
  desc.StructureByteStride = structured ? wordsPerElement * sizeof(uint32_t) : 0;
  D3D11_SUBRESOURCE_DATA initial{initialWords.data()};
  Com<ID3D11Buffer> buffer;
  CHECK_HR(name, ctx.device->CreateBuffer(&desc, &initial, &buffer));
  D3D11_UNORDERED_ACCESS_VIEW_DESC viewDesc{};
  viewDesc.Format = structured ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_TYPELESS;
  viewDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
  viewDesc.Buffer = {2, 4, structured ? 0u : D3D11_BUFFER_UAV_FLAG_RAW};
  Com<ID3D11UnorderedAccessView> view;
  CHECK_HR(name, ctx.device->CreateUnorderedAccessView(buffer, &viewDesc, &view));
  Com<ID3D11DeviceContext1> context;
  CHECK_HR(name, ctx.ctx->QueryInterface(IID_PPV_ARGS(&context)));
  const float color[4] = {42, 9, 7, 5};
  const D3D11_RECT rect{1, 0, 3, 1};
  context->ClearView(view, color, &rect, 1);
  const auto pixels = readback_buffer(ctx, buffer);
  CHECK(name, pixels.size() == desc.ByteWidth, return);
  for (unsigned i = 0; i < initialWords.size(); ++i) {
    uint32_t word;
    std::memcpy(&word, &pixels[i * sizeof(word)], sizeof(word));
    const unsigned element = i / wordsPerElement;
    CHECK(name, word == (element >= 3 && element < 5 ? 42u : 0u));
  }
}

static void clearRenderTargets(Ctx &ctx) {
  const char *name = "clear-render-target-sample-count";
  Com<ID3D11DeviceContext1> context;
  CHECK_HR(name, ctx.ctx->QueryInterface(IID_PPV_ARGS(&context)));
  for (unsigned samples : {1u, 4u, 1u}) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = 16;
    desc.MipLevels = desc.ArraySize = 1;
    desc.SampleDesc.Count = samples;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    Com<ID3D11Texture2D> texture;
    Com<ID3D11RenderTargetView> view;
    CHECK_HR(name, ctx.device->CreateTexture2D(&desc, nullptr, &texture));
    CHECK_HR(name, ctx.device->CreateRenderTargetView(texture, nullptr, &view));
    const float blue[4] = {0, 0, 1, 1};
    const float red[4] = {1, 0, 0, 1};
    const D3D11_RECT rect{3, 4, 11, 9};
    context->ClearView(view, blue, nullptr, 0);
    context->ClearView(view, red, &rect, 1);
    Com<ID3D11Texture2D> resolved;
    if (samples > 1) {
      desc.SampleDesc.Count = 1;
      CHECK_HR(name, ctx.device->CreateTexture2D(&desc, nullptr, &resolved));
      ctx.ctx->ResolveSubresource(resolved, 0, texture, 0, desc.Format);
    }
    const auto pixels = readback_tex2d(ctx, samples > 1 ? resolved.p : texture.p, 0, 4);
    CHECK(name, pixels.size() == 16 * 16 * 4, return);
    CHECK(name, px_eq(pixels, 16, 3, 4, 255, 0, 0, 255, 0));
    CHECK(name, px_eq(pixels, 16, 10, 8, 255, 0, 0, 255, 0));
    CHECK(name, px_eq(pixels, 16, 2, 4, 0, 0, 255, 255, 0));
    CHECK(name, px_eq(pixels, 16, 11, 8, 0, 0, 255, 255, 0));
  }
}

int main() {
  g_out = stdout;
  Ctx ctx;
  if (!create_device(ctx))
    return 2;
  clearTextures(ctx, false);
  clearTextures(ctx, true);
  clearTypedBuffers(ctx, DXGI_FORMAT_R8G8B8A8_UINT, 235);
  clearTypedBuffers(ctx, DXGI_FORMAT_R8G8B8A8_SINT, -70);
  clearSignedTextures(ctx, false);
  clearSignedTextures(ctx, true);
  clearRawAndStructuredBuffers(ctx, false);
  clearRawAndStructuredBuffers(ctx, true);
  clearRenderTargets(ctx);
  emit("[SUMMARY] passed=%d failed=%d", g_passes, g_fails);
  return g_fails != 0;
}
