// SPDX-License-Identifier: Apache-2.0
#define main upstream_suite_main
#include <d3d11_test.cpp>
#undef main

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <thread>

using Clock = std::chrono::steady_clock;
constexpr UINT kNoFlush = D3D11_ASYNC_GETDATA_DONOTFLUSH;

static bool ready(Ctx &context, ID3D11Query *query) {
  const auto deadline = Clock::now() + std::chrono::seconds(5);
  do {
    const auto result = context.ctx->GetData(query, nullptr, 0, kNoFlush);
    if (result != S_FALSE)
      return result == S_OK;
    std::this_thread::yield();
  } while (Clock::now() < deadline);
  return false;
}

template <typename Value>
static void checkPolling(Ctx &context, const char *name, ID3D11Query *query, Value expected) {
  Value sentinel = ~Value(0);
  CHECK(name, context.ctx->GetData(query, &sentinel, 0, kNoFlush) == S_OK);
  CHECK(name, sentinel == Value(~Value(0)));
  Value result = 0;
  CHECK(name, context.ctx->GetData(query, &result, sizeof(result), kNoFlush) == S_OK);
  CHECK(name, result == expected);

  constexpr unsigned polls = 250'000;
  std::array<double, 7> samples{};
  bool allReady = true;
  for (auto &sample : samples) {
    const auto start = Clock::now();
    for (unsigned i = 0; i < polls; ++i)
      allReady &= context.ctx->GetData(query, nullptr, 0, kNoFlush) == S_OK;
    sample = std::chrono::duration<double, std::nano>(Clock::now() - start).count() / polls;
  }
  CHECK(name, allReady);
  std::sort(samples.begin(), samples.end());
  emit("[MEDIAN_NS] %s %.2f", name, samples[samples.size() / 2]);
}

static void checkTimestampIntervals(Ctx &context, const D3D11_QUERY_DESC &descriptor) {
  const char *name = "timestamp-intervals";
  Com<ID3D11Query> beginProbe, endProbe;
  CHECK_HR(name, context.device->CreateQuery(&descriptor, &beginProbe));
  CHECK_HR(name, context.device->CreateQuery(&descriptor, &endProbe));
  for (unsigned attempt = 0; attempt < 8; ++attempt) {
    context.ctx->End(beginProbe);
    for (unsigned draw = 0; draw < 64; ++draw)
      context.ctx->Draw(6, 0);
    context.ctx->End(endProbe);
    context.ctx->Flush();
    CHECK(name, ready(context, beginProbe), return);
    CHECK(name, ready(context, endProbe), return);
    UINT64 begin = 0, end = 0;
    CHECK_HR(name, context.ctx->GetData(beginProbe, &begin, sizeof(begin), kNoFlush));
    CHECK_HR(name, context.ctx->GetData(endProbe, &end, sizeof(end), kNoFlush));
    CHECK(name, begin > 0 && end >= begin);
    emit("[GPU_TIMESTAMP_PAIR] %llu %llu", (unsigned long long)begin, (unsigned long long)end);
  }
}

static void checkQueries(Ctx &context, bool measureIntervals) {
  const char *name = "query-readback";
  constexpr UINT size = 32;
  constexpr UINT64 coveredSamples = (size / 2) * size;
  const D3D11_QUERY_DESC eventDesc{D3D11_QUERY_EVENT, 0};
  const D3D11_QUERY_DESC timestampDesc{D3D11_QUERY_TIMESTAMP, 0};
  const D3D11_QUERY_DESC occlusionDesc{D3D11_QUERY_OCCLUSION, 0};
  const D3D11_QUERY_DESC predicateDesc{D3D11_QUERY_OCCLUSION_PREDICATE, 0};
  Com<ID3D11Query> event, timestamp, occlusion;
  Com<ID3D11Predicate> predicate;
  CHECK_HR(name, context.device->CreateQuery(&eventDesc, &event));
  CHECK_HR(name, context.device->CreateQuery(&timestampDesc, &timestamp));
  CHECK_HR(name, context.device->CreateQuery(&occlusionDesc, &occlusion));
  CHECK_HR(name, context.device->CreatePredicate(&predicateDesc, &predicate));

  D3D11_TEXTURE2D_DESC targetDesc{};
  targetDesc.Width = targetDesc.Height = size;
  targetDesc.MipLevels = targetDesc.ArraySize = 1;
  targetDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  targetDesc.SampleDesc.Count = 1;
  targetDesc.BindFlags = D3D11_BIND_RENDER_TARGET;
  Com<ID3D11Texture2D> texture;
  Com<ID3D11RenderTargetView> target;
  Com<ID3D11VertexShader> vertex;
  Com<ID3D11PixelShader> pixel;
  Com<ID3D11InputLayout> layout;
  Com<ID3D11Buffer> vertices;
  const D3D11_BUFFER_DESC vertexDesc{sizeof(kQuadLeft), D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER};
  const D3D11_SUBRESOURCE_DATA vertexData{kQuadLeft};
  CHECK_HR(name, context.device->CreateTexture2D(&targetDesc, nullptr, &texture));
  CHECK_HR(name, context.device->CreateRenderTargetView(texture, nullptr, &target));
  CHECK_HR(name, context.device->CreateVertexShader(dxbc_vs_pass, sizeof(dxbc_vs_pass), nullptr, &vertex));
  CHECK_HR(name, context.device->CreatePixelShader(dxbc_ps_color, sizeof(dxbc_ps_color), nullptr, &pixel));
  CHECK_HR(name, context.device->CreateInputLayout(kLayout, 3, dxbc_vs_pass, sizeof(dxbc_vs_pass), &layout));
  CHECK_HR(name, context.device->CreateBuffer(&vertexDesc, &vertexData, &vertices));

  const auto bind = [&](ID3D11DeviceContext *ctx) {
    const UINT stride = sizeof(Vertex), offset = 0;
    const D3D11_VIEWPORT viewport{0, 0, size, size, 0, 1};
    ctx->OMSetRenderTargets(1, &target, nullptr);
    ctx->RSSetViewports(1, &viewport);
    ctx->IASetVertexBuffers(0, 1, &vertices, &stride, &offset);
    ctx->IASetInputLayout(layout);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vertex, nullptr, 0);
    ctx->PSSetShader(pixel, nullptr, 0);
  };
  bind(context.ctx);
  if (measureIntervals)
    checkTimestampIntervals(context, timestampDesc);

  // The count spans two GPU chunks and ends in a chunk with no visibility samples.
  context.ctx->Begin(occlusion);
  CHECK(name, context.ctx->GetData(occlusion, nullptr, 0, kNoFlush) == DXGI_ERROR_INVALID_CALL);
  context.ctx->Draw(6, 0);
  context.ctx->Flush();
  context.ctx->Begin(predicate);
  context.ctx->Draw(6, 0);
  context.ctx->End(predicate);
  context.ctx->Flush();
  context.ctx->End(occlusion);
  context.ctx->End(timestamp);
  context.ctx->End(event);
  context.ctx->Flush();
  CHECK(name, ready(context, occlusion), return);
  CHECK(name, ready(context, predicate), return);
  CHECK(name, ready(context, timestamp), return);
  CHECK(name, ready(context, event), return);
  UINT64 firstTime = 0;
  CHECK(name, context.ctx->GetData(timestamp, nullptr, sizeof(firstTime), kNoFlush) == E_INVALIDARG);
  CHECK(name, context.ctx->GetData(timestamp, &firstTime, sizeof(BOOL), kNoFlush) == E_INVALIDARG);
  CHECK(name, context.ctx->GetData(timestamp, &firstTime, sizeof(firstTime), kNoFlush) == S_OK);
  CHECK(name, firstTime > 0);
  checkPolling(context, "occlusion", occlusion, 2 * coveredSamples);
  checkPolling(context, "predicate", predicate, TRUE);
  checkPolling(context, "timestamp", timestamp, firstTime);
  checkPolling(context, "event", event, TRUE);

  // Reissue a completed query and replace an issued query before its result is read.
  context.ctx->Begin(occlusion);
  context.ctx->Draw(6, 0);
  context.ctx->End(occlusion);
  context.ctx->Begin(occlusion);
  context.ctx->End(occlusion);
  context.ctx->Begin(predicate);
  context.ctx->End(predicate);
  context.ctx->End(timestamp);
  context.ctx->End(timestamp);
  context.ctx->Flush();
  CHECK(name, ready(context, occlusion), return);
  CHECK(name, ready(context, predicate), return);
  CHECK(name, ready(context, timestamp), return);
  UINT64 count = ~UINT64(0), secondTime = 0;
  BOOL visible = TRUE;
  CHECK(name, context.ctx->GetData(occlusion, &count, sizeof(count), kNoFlush) == S_OK && count == 0);
  CHECK(name, context.ctx->GetData(predicate, &visible, sizeof(visible), kNoFlush) == S_OK && visible == FALSE);
  CHECK(name, context.ctx->GetData(timestamp, &secondTime, sizeof(secondTime), kNoFlush) == S_OK &&
                  secondTime >= firstTime);

  Com<ID3D11DeviceContext> deferred;
  Com<ID3D11CommandList> commands;
  CHECK_HR(name, context.device->CreateDeferredContext(0, &deferred));
  bind(deferred);
  deferred->Begin(occlusion);
  deferred->Draw(6, 0);
  deferred->End(occlusion);
  CHECK_HR(name, deferred->FinishCommandList(FALSE, &commands));
  for (unsigned replay = 0; replay < 3; ++replay) {
    context.ctx->ExecuteCommandList(commands, FALSE);
    context.ctx->Flush();
    CHECK(name, ready(context, occlusion), return);
    CHECK(name, context.ctx->GetData(occlusion, &count, sizeof(count), kNoFlush) == S_OK && count == coveredSamples);
  }
}

int main(int argc, char **argv) {
  const bool measureIntervals = argc == 2 && std::strcmp(argv[1], "--timestamp-intervals") == 0;
  if (argc != 1 && !measureIntervals)
    return 2;
  g_out = stdout;
  Ctx context;
  if (!create_device(context))
    return 2;
  checkQueries(context, measureIntervals);
  emit("[SUMMARY] passed=%d failed=%d", g_passes, g_fails);
  return g_fails != 0;
}
