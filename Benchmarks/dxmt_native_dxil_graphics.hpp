// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <cstdint>

struct NativeDXILGraphicsState {
  enum : uint32_t { vertex = 1, pixel = 2 };
  uint32_t stage;
  uint32_t slot_mask;
  uint32_t element_count;
  const void *elements;
  uint32_t sample_mask;
  uint32_t dual_source_blending;
  uint32_t pixel_formats[8];
};

using NativeDXILGraphicsCompiler = int (*)(
    const void *, size_t, const void *, size_t, const char *, const NativeDXILGraphicsState *,
    void **, size_t *, char *, size_t);
