// SPDX-License-Identifier: Apache-2.0
/* Compare the Win32 GDI copy in Venus WSI with direct presentation from raw
 * BGRA pixels. Build with llvm-mingw and entry mvo_gdi_copy_start. Link
 * kernel32, user32 and gdi32. This probe uses memory device contexts. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>

enum { warmup_frames = 6, measured_frames = 25, trials = 5 };

typedef struct {
    HDC dc;
    HBITMAP bitmap;
    HGDIOBJ previous;
    uint32_t *pixels;
} Surface;

typedef struct {
    BITMAPINFO info;
    uint32_t *pixels;
    int width, height, pitch_pixels;
} CopyInput;

static void output(const char *text) {
    DWORD length = 0, written;
    while (text[length]) ++length;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), text, length, &written, NULL);
}

static BOOL create_surface(HDC screen, const BITMAPINFO *info, Surface *surface) {
    surface->dc = CreateCompatibleDC(screen);
    if (!surface->dc) return FALSE;
    void *bits = NULL;
    surface->bitmap = CreateDIBSection(screen, info, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!surface->bitmap || !bits) return FALSE;
    surface->previous = SelectObject(surface->dc, surface->bitmap);
    if (!surface->previous || surface->previous == HGDI_ERROR) return FALSE;
    surface->pixels = bits;
    return TRUE;
}

static void destroy_surface(Surface *surface) {
    if (surface->previous && surface->previous != HGDI_ERROR) SelectObject(surface->dc, surface->previous);
    if (surface->bitmap) DeleteObject(surface->bitmap);
    if (surface->dc) DeleteDC(surface->dc);
}

static BOOL copy_frame(BOOL direct, const CopyInput *source, const Surface *staging, const Surface *destination) {
    const int width = source->width, height = source->height;
    if (direct) {
        if (SetICMMode(destination->dc, ICM_QUERY) != ICM_OFF)
            return FALSE;
        if (StretchDIBits(destination->dc, 0, 0, width, height, 0, 0, width, height, source->pixels, &source->info,
                          DIB_RGB_COLORS, SRCCOPY) != height)
            return FALSE;
    } else {
        for (int y = 0; y < height; ++y)
            CopyMemory(staging->pixels + (size_t)y * width, source->pixels + (size_t)y * source->pitch_pixels,
                       (size_t)width * sizeof(*source->pixels));
        if (!StretchBlt(destination->dc, 0, 0, width, height, staging->dc, 0, 0, width, height, SRCCOPY))
            return FALSE;
    }
    return GdiFlush();
}

static BOOL verify_rgb(const CopyInput *source, const uint32_t *destination) {
    for (int y = 0; y < source->height; ++y) {
        const uint32_t *expected = source->pixels + (size_t)y * source->pitch_pixels;
        const uint32_t *observed = destination + (size_t)y * source->width;
        for (int x = 0; x < source->width; ++x) {
            if ((expected[x] & 0x00ffffff) != (observed[x] & 0x00ffffff)) {
                char line[112];
                wsprintfA(line, "mismatchX=%d\r\nmismatchY=%d\r\nsource=0x%08lX\r\ndestination=0x%08lX\r\n",
                          x, y, (DWORD)expected[x], (DWORD)observed[x]);
                output(line);
                return FALSE;
            }
        }
    }
    return TRUE;
}

static BOOL measure_copy(BOOL direct, const CopyInput *source, const Surface *staging,
                         const Surface *destination, unsigned trial) {
    LARGE_INTEGER begin, end;
    for (unsigned i = 0; i < warmup_frames; ++i)
        if (!copy_frame(direct, source, staging, destination)) return FALSE;
    if (!QueryPerformanceCounter(&begin)) return FALSE;
    for (unsigned i = 0; i < measured_frames; ++i) {
        source->pixels[0] ^= 0x0000ff00;
        if (!copy_frame(direct, source, staging, destination)) return FALSE;
    }
    if (!QueryPerformanceCounter(&end) || end.QuadPart <= begin.QuadPart) return FALSE;
    if (!verify_rgb(source, destination->pixels)) return FALSE;
    char line[192];
    wsprintfA(line, "width=%d height=%d pitchPixels=%d trial=%u path=%s frames=%u ticks=%I64u\r\n",
              source->width, source->height, source->pitch_pixels, trial,
              direct ? "rawDib" : "stagingDib", measured_frames, (unsigned long long)(end.QuadPart - begin.QuadPart));
    output(line);
    return TRUE;
}

static BITMAPINFO bitmap_info(int width, int height) {
    return (BITMAPINFO){.bmiHeader = {.biSize = sizeof(BITMAPINFOHEADER), .biWidth = width, .biHeight = -height,
        .biPlanes = 1, .biBitCount = 32, .biCompression = BI_RGB}};
}

static BOOL measure_size(HDC screen, int width, int height, int pitch_pixels) {
    const BITMAPINFO target_info = bitmap_info(width, height);
    Surface staging = {0}, destination = {0};
    HANDLE heap = GetProcessHeap();
    CopyInput source = {.info = bitmap_info(pitch_pixels, height), .width = width, .height = height,
        .pitch_pixels = pitch_pixels,
        .pixels = HeapAlloc(heap, 0, (size_t)pitch_pixels * height * sizeof(uint32_t))};
    BOOL result = source.pixels && create_surface(screen, &target_info, &staging) &&
                  create_surface(screen, &target_info, &destination);
    if (result) {
        for (unsigned y = 0; y < (unsigned)height; ++y) {
            uint32_t *row = source.pixels + (size_t)y * pitch_pixels;
            for (unsigned x = 0; x < (unsigned)width; ++x)
                row[x] = 0xff000000 | ((x * 19 + y * 43) & 255) << 16 |
                         ((x ^ (y * 7)) & 255) << 8 | ((x * 13 + y) & 255);
            for (int x = width; x < pitch_pixels; ++x)
                row[x] = 0xffff00ff;
        }
        for (unsigned trial = 0; trial < trials && result; ++trial) {
            const BOOL first_direct = (trial % 2) != 0;
            result = measure_copy(first_direct, &source, &staging, &destination, trial) &&
                     measure_copy(!first_direct, &source, &staging, &destination, trial);
        }
    }
    destroy_surface(&destination);
    destroy_surface(&staging);
    if (source.pixels) HeapFree(heap, 0, source.pixels);
    return result;
}

void mvo_gdi_copy_start(void) {
    HDC screen = GetDC(NULL);
    LARGE_INTEGER clock;
    BOOL valid = screen && QueryPerformanceFrequency(&clock) && clock.QuadPart > 0;
    if (valid) {
        char line[96];
        wsprintfA(line, "qpcFrequency=%I64u\r\n", (unsigned long long)clock.QuadPart);
        output(line);
        valid = measure_size(screen, 1024, 768, 1024) && measure_size(screen, 3456, 2234, 3456) &&
                measure_size(screen, 3456, 2234, 3584) && measure_size(screen, 3453, 2207, 3584);
    }
    if (screen) ReleaseDC(NULL, screen);
    output(valid ? "fixturePassed=1\r\n" : "fixturePassed=0\r\n");
    ExitProcess(valid ? 0 : 1);
}
