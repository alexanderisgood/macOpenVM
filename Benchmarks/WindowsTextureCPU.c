// SPDX-License-Identifier: Apache-2.0
// Single-thread ARM64 throughput of the repository's integer reference shader.
// llvm-mingw: aarch64-w64-mingw32-clang -O2 -ffreestanding -nostdlib
//   -Wl,-e,mvo_texture_cpu_start WindowsTextureCPU.c -lkernel32 -luser32 -o CPU.EXE
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "D3D11TextureWorkload.h"

void mvo_texture_cpu_start(void) {
    LARGE_INTEGER frequency, begin, end;
    if (!QueryPerformanceFrequency(&frequency) || !QueryPerformanceCounter(&begin))
        ExitProcess(1);
    uint64_t checksum = 0;
    for (unsigned frame = 0; frame < sample_frames; ++frame)
        for (unsigned y = 0; y < output_height; ++y)
            for (unsigned x = 0; x < output_width; ++x)
                checksum += expected_texture_pixel(x, y, frame, 16);

    if (!QueryPerformanceCounter(&end) || end.QuadPart <= begin.QuadPart)
        ExitProcess(1);
    char line[160];
    DWORD written;
    int length = wsprintfA(line, "pixels=%u frequency=%I64u ticks=%I64u checksum=%I64u\r\n",
        output_width * output_height * sample_frames, frequency.QuadPart,
        end.QuadPart - begin.QuadPart, checksum);
    ExitProcess(WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), line, length, &written, NULL)
        && written == (DWORD)length ? 0 : 2);
}
