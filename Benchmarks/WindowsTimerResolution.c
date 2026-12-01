// SPDX-License-Identifier: Apache-2.0
#define WIN32_LEAN_AND_MEAN
#include <stdint.h>
#include <windows.h>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

typedef UINT (WINAPI *timer_period_fn)(UINT);
enum { samples = 64 };

static void emit(const char *line) {
    DWORD written, size = 0;
    while (line[size]) ++size;
    if (!WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), line, size, &written, NULL) || written != size)
        ExitProcess(5);
}

static uint64_t tick(void) {
    LARGE_INTEGER value;
    if (!QueryPerformanceCounter(&value)) ExitProcess(2);
    return (uint64_t)value.QuadPart;
}

static void collect(const char *phase, HANDLE timer, unsigned micros) {
    uint64_t elapsed[samples];
    for (unsigned i = 0; i < samples; ++i) {
        const uint64_t start = tick();
        if (timer) {
            LARGE_INTEGER due;
            due.QuadPart = -(LONGLONG)micros * 10;
            if (!SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE) ||
                WaitForSingleObject(timer, 1000) != WAIT_OBJECT_0)
                ExitProcess(3);
        } else {
            Sleep(1);
        }
        elapsed[i] = tick() - start;
    }
    for (unsigned i = 0; i < samples; ++i) {
        char line[120];
        wsprintfA(line, "phase=%s sample=%u ticks=%I64u\r\n", phase, i,
            (unsigned long long)elapsed[i]);
        emit(line);
    }
}

void mvo_timer_winpe_start(void) {
    LARGE_INTEGER frequency;
    if (!QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0) ExitProcess(2);
    char line[128];
    wsprintfA(line, "frequency=%I64u\r\n", (unsigned long long)frequency.QuadPart);
    emit(line);
    collect("defaultBefore", NULL, 1000);
    HANDLE high_resolution = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
        TIMER_MODIFY_STATE | SYNCHRONIZE);
    if (!high_resolution) ExitProcess(3);
    collect("waitable160us", high_resolution, 160);
    collect("waitable1ms", high_resolution, 1000);
    if (!CloseHandle(high_resolution)) ExitProcess(3);

    HMODULE winmm = LoadLibraryExW(L"winmm.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (winmm) {
        const timer_period_fn begin = (timer_period_fn)GetProcAddress(winmm, "timeBeginPeriod");
        const timer_period_fn end = (timer_period_fn)GetProcAddress(winmm, "timeEndPeriod");
        if (begin && end) {
            UINT status = begin(1);
            wsprintfA(line, "beginPeriodStatus=%u\r\n", status);
            emit(line);
            if (!status) {
                collect("oneMsPeriod", NULL, 1000);
                status = end(1);
                wsprintfA(line, "endPeriodStatus=%u\r\n", status);
                emit(line);
                if (status) ExitProcess(4);
            }
        }
        if (!FreeLibrary(winmm)) ExitProcess(4);
    }
    collect("defaultAfter", NULL, 1000);
    emit("fixturePassed=1\r\n");
    ExitProcess(0);
}
