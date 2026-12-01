// SPDX-License-Identifier: Apache-2.0
#define main upstream_suite_main
#include <d3d11_test.cpp>
#undef main

#include <algorithm>
#include <array>
#include <chrono>
#include <string_view>
#include <thread>

using Clock = std::chrono::steady_clock;

static bool finish(Ctx &c, ID3D11Query *query) {
  c.ctx->End(query);
  c.ctx->Flush();
  const auto deadline = Clock::now() + std::chrono::seconds(5);
  do {
    const auto result = c.ctx->GetData(query, nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
    if (result != S_FALSE)
      return result == S_OK;
    std::this_thread::yield();
  } while (Clock::now() < deadline);
  return false;
}

static void renderPasses(Ctx &c, bool profile) {
  const char *name = "render-passes";
  Com<ID3D11VertexShader> vs;
  Com<ID3D11PixelShader> ps;
  Com<ID3D11InputLayout> layout;
  Com<ID3D11Buffer> vb;
  Com<ID3D11Query> query;
  CHECK_HR(name, c.device->CreateVertexShader(dxbc_vs_pass, sizeof(dxbc_vs_pass), nullptr, &vs));
  CHECK_HR(name, c.device->CreatePixelShader(dxbc_ps_color, sizeof(dxbc_ps_color), nullptr, &ps));
  CHECK_HR(name, c.device->CreateInputLayout(kLayout, 3, dxbc_vs_pass, sizeof(dxbc_vs_pass), &layout));
  const D3D11_BUFFER_DESC vertexDesc{sizeof(kQuadLeft), D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER};
  const D3D11_SUBRESOURCE_DATA vertexData{kQuadLeft};
  CHECK_HR(name, c.device->CreateBuffer(&vertexDesc, &vertexData, &vb));
  const D3D11_QUERY_DESC queryDesc{D3D11_QUERY_EVENT, 0};
  CHECK_HR(name, c.device->CreateQuery(&queryDesc, &query));
  const UINT stride = sizeof(Vertex), offset = 0;
  c.ctx->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
  c.ctx->IASetInputLayout(layout);
  c.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  c.ctx->VSSetShader(vs, nullptr, 0);
  c.ctx->PSSetShader(ps, nullptr, 0);

  constexpr unsigned passes = 24;
  for (const bool reuse : {false, true}) {
    const UINT width = reuse ? 1920 : 128, height = reuse ? 1080 : 128;
    const unsigned targets = reuse ? 1 : passes;
    D3D11_TEXTURE2D_DESC description{};
    description.Width = width;
    description.Height = height;
    description.MipLevels = description.ArraySize = description.SampleDesc.Count = 1;
    description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.BindFlags = D3D11_BIND_RENDER_TARGET;
    std::array<Com<ID3D11Texture2D>, passes> textures;
    std::array<Com<ID3D11RenderTargetView>, passes> views;
    Com<ID3D11Texture2D> beforeOverwrite;
    CHECK_HR(name, c.device->CreateTexture2D(&description, nullptr, &beforeOverwrite));
    for (unsigned i = 0; i < targets; ++i) {
      CHECK_HR(name, c.device->CreateTexture2D(&description, nullptr, &textures[i]));
      CHECK_HR(name, c.device->CreateRenderTargetView(textures[i], nullptr, &views[i]));
    }
    const D3D11_VIEWPORT viewport{0, 0, float(width), float(height), 0, 1};
    c.ctx->RSSetViewports(1, &viewport);
    const float red[4] = {1, 0, 0, 1}, blue[4] = {0, 0, 1, 1}, green[4] = {0, 1, 0, 1};
    auto batch = [&](unsigned frames) {
      for (unsigned frame = 0; frame < frames; ++frame) {
        for (unsigned i = 0; i < passes; ++i) {
          auto &view = views[i % targets];
          if (reuse)
            c.ctx->ClearRenderTargetView(view, red);
          c.ctx->ClearRenderTargetView(view, blue);
          c.ctx->OMSetRenderTargets(1, &view, nullptr);
          c.ctx->Draw(6, 0);
        }
        c.ctx->Flush();
      }
      return finish(c, query);
    };

    CHECK(name, batch(3), return);
    if (profile) {
      const auto end = Clock::now() + std::chrono::seconds(4);
      do {
        CHECK(name, batch(32), return);
      } while (Clock::now() < end);
    } else {
      std::array<double, 9> samples;
      for (auto &sample : samples) {
        const auto begin = Clock::now();
        CHECK(name, batch(32), return);
        sample = std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
      }
      std::sort(samples.begin(), samples.end());
      emit("[PASS_TIME] %s %.3f ms per 32 frames, p90 %.3f",
           reuse ? "overwritten" : "independent", samples[4], samples[8]);
    }

    c.ctx->ClearRenderTargetView(views[0], blue);
    c.ctx->OMSetRenderTargets(1, &views[0], nullptr);
    c.ctx->Draw(6, 0);
    c.ctx->CopyResource(beforeOverwrite, textures[0]);
    c.ctx->ClearRenderTargetView(views[0], green);
    c.ctx->Draw(6, 0);
    auto old = readback_tex2d(c, beforeOverwrite, 0, 4);
    auto replacement = readback_tex2d(c, textures[0], 0, 4);
    CHECK(name, old.size() == size_t(width) * height * 4 && replacement.size() == old.size(), return);
    CHECK(name, px_eq(old, width, width / 4, height / 2, 255, 128, 64, 255, 1));
    CHECK(name, px_eq(old, width, 3 * width / 4, height / 2, 0, 0, 255, 255, 0));
    CHECK(name, px_eq(replacement, width, width / 4, height / 2, 255, 128, 64, 255, 1));
    CHECK(name, px_eq(replacement, width, 3 * width / 4, height / 2, 0, 255, 0, 255, 0));

    // The old draw's color may be superseded while its sample count is still observable.
    Com<ID3D11Query> visibility;
    const D3D11_QUERY_DESC visibilityDesc{D3D11_QUERY_OCCLUSION, 0};
    CHECK_HR(name, c.device->CreateQuery(&visibilityDesc, &visibility));
    c.ctx->ClearRenderTargetView(views[0], blue);
    c.ctx->Begin(visibility);
    c.ctx->Draw(6, 0);
    c.ctx->End(visibility);
    c.ctx->ClearRenderTargetView(views[0], green);
    c.ctx->Draw(6, 0);
    CHECK(name, finish(c, query), return);
    UINT64 samples = 0;
    HRESULT ready = S_FALSE;
    const auto deadline = Clock::now() + std::chrono::seconds(5);
    do {
      ready = c.ctx->GetData(visibility, &samples, sizeof(samples), D3D11_ASYNC_GETDATA_DONOTFLUSH);
      if (ready == S_FALSE)
        std::this_thread::yield();
    } while (ready == S_FALSE && Clock::now() < deadline);
    CHECK(name, ready == S_OK);
    CHECK(name, samples == UINT64(width / 2) * height);
  }
}

int main(int argc, char **argv) {
  bool profile = argc == 2 && std::string_view(argv[1]) == "--profile";
  if (argc != (profile ? 2 : 1))
    return 2;
  g_out = stdout;
  Ctx c;
  if (!create_device(c))
    return 2;
  renderPasses(c, profile);
  emit("[SUMMARY] passed=%d failed=%d", g_passes, g_fails);
  return g_fails != 0;
}
