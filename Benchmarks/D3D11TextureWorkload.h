// SPDX-License-Identifier: Apache-2.0
#ifndef MACOPENVM_D3D11_TEXTURE_WORKLOAD_H
#define MACOPENVM_D3D11_TEXTURE_WORKLOAD_H

#include <stdint.h>

enum { texture_edge = 256, output_width = 3456, output_height = 2234, sample_frames = 50 };
static const unsigned texture_points[][2] = {
    {0, 0}, {96, 96}, {128, 160}, {160, 240}, {1730, 1117}, {3455, 2233},
};
static const unsigned texture_tap_counts[] = {1, 4, 16};

static inline uint32_t source_texture_pixel(unsigned x, unsigned y) {
    return x | y << 8 | (x ^ y) << 16 | 0xff000000;
}

static inline uint32_t expected_texture_pixel(unsigned x, unsigned y, unsigned frame, unsigned taps) {
    unsigned result[3] = {x, y, x + y};
    for (unsigned tap = 0; tap < taps; ++tap) {
        unsigned u = (x + frame * 13 + tap * 17) & 255;
        unsigned v = (y + frame * 7 + tap * 29) & 255;
        unsigned mask = (tap * 17 + frame) ^ 167;
        result[0] += u ^ mask;
        result[1] += v ^ mask;
        result[2] += (u ^ v) ^ mask;
    }
    return (result[2] & 255) | (result[1] & 255) << 8 | (result[0] & 255) << 16 | 0xff000000;
}

#endif
