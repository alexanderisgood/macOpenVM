// SPDX-License-Identifier: Apache-2.0
#ifndef MACOPENVM_BENCHMARK_WINDOWS_DISPLAY_MODE_H
#define MACOPENVM_BENCHMARK_WINDOWS_DISPLAY_MODE_H

#include <windows.h>
#include <string.h>

static BOOL find_attached_primary_display(DISPLAY_DEVICEW *display) {
    const DWORD required = DISPLAY_DEVICE_PRIMARY_DEVICE | DISPLAY_DEVICE_ATTACHED_TO_DESKTOP;
    for (DWORD index = 0; index < 32; ++index) {
        memset(display, 0, sizeof(*display));
        display->cb = sizeof(*display);
        if (!EnumDisplayDevicesW(NULL, index, display, 0)) break;
        if ((display->StateFlags & required) == required) return TRUE;
    }
    return FALSE;
}

static LONG change_display_mode(LPCWSTR display, DEVMODEW *mode, DWORD flags) {
    mode->dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL | DM_DISPLAYFREQUENCY;
    return ChangeDisplaySettingsExW(display, mode, NULL, flags, NULL);
}

#endif
