// SPDX-License-Identifier: Apache-2.0
/*
 * Build with llvm-mingw and official Vulkan headers.
 * aarch64-w64-mingw32-clang -std=c11 -O2 -D_WIN32_WINNT=0x0a00 \
 *   -ffreestanding -fno-builtin -fno-stack-protector -nostdlib -I /path/to/vulkan \
 *   -Wl,-e,mvo_vulkan_present_start -Wl,--subsystem,console \
 *   Benchmarks/WindowsVulkanPresent.c -lkernel32 -luser32 -lshell32 -lucrtbase -o MVOVKP.EXE
 *
 * Run on a visible Windows desktop with the signed VirtIO Vulkan driver.
 * Pass --native-mode to request 3456 x 2234 at 120 Hz in a disposable guest.
 * Pass --profile to record CPU call durations through the windowed presentation loop.
 * Pass --images N (2 to 8) to request that minimum number of swapchain images.
 * Pass --witness N (1 to 6) to identify a run by its red and blue channels.
 * Pass --acquire-poll with --profile to time individual zero-timeout acquisition calls.
 * Pass --timer default or --timer 1 with --profile to compare Windows timer resolution.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <stdlib.h>
#include "vulkan_core.h"
#include "vulkan_win32.h"
#include "WindowsDisplayMode.h"

static DISPLAY_DEVICEW primary_display;
static DEVMODEW original_mode;
static BOOL display_changed;
typedef UINT (WINAPI *timer_period_fn)(UINT);
static HMODULE timer_library;
static timer_period_fn end_timer_period;

enum timer_probe { timer_unmeasured, timer_default, timer_one_ms };

void *memset(void *destination, int byte, size_t size) {
    unsigned char *p = destination;
    while (size--)
        *p++ = (unsigned char)byte;
    return destination;
}

static void output(const char *message) {
    DWORD length = 0, written;
    while (message[length])
        ++length;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), message, length, &written, NULL);
}

static void stop(UINT status) {
    if (end_timer_period) {
        const UINT result = end_timer_period(1);
        char message[64];
        wsprintfA(message, "timerEndStatus=%u\r\n", result);
        output(message);
        if (result && !status)
            status = 4;
    }
    if (timer_library) FreeLibrary(timer_library);
    if (display_changed) {
        LONG restored = change_display_mode(primary_display.DeviceName, &original_mode, CDS_FULLSCREEN);
        char message[64];
        wsprintfA(message, "modeRestoreStatus=%ld\r\n", restored);
        output(message);
        if (restored != DISP_CHANGE_SUCCESSFUL && !status)
            status = 4;
    }
    ExitProcess(status);
}

static void require(int valid, const char *name) {
    if (!valid) {
        output("missing=");
        output(name);
        output("\r\n");
        stop(2);
    }
}

static void check(VkResult result, const char *name) {
    if (result != VK_SUCCESS) {
        char message[146];
        wsprintfA(message, "failedOperation=%s\r\nvulkanError=%d\r\n", name, result);
        output(message);
        stop(3);
    }
}

#define CHECK(operation) check((operation), #operation)
#define GLOBAL(name) PFN_##name name = (PFN_##name)resolve(VK_NULL_HANDLE, #name); require(!!name, #name)
#define INSTANCE(name) PFN_##name name = (PFN_##name)resolve(instance, #name); require(!!name, #name)
#define DEVICE(name) PFN_##name name = (PFN_##name)vkGetDeviceProcAddr(device, #name); require(!!name, #name)

enum { sample_capacity = 4096, profile_phases = 6, image_limit = 8 };
static uint64_t timing_samples[profile_phases + 1][sample_capacity];

static uint64_t clock_ticks(void) {
    LARGE_INTEGER value;
    require(QueryPerformanceCounter(&value), "performance counter");
    return (uint64_t)value.QuadPart;
}

static int compare_ticks(const void *a, const void *b) {
    const uint64_t first = *(const uint64_t *)a, second = *(const uint64_t *)b;
    return (first > second) - (first < second);
}

static void measure_timer(enum timer_probe timer) {
    if (timer == timer_one_ms) {
        timer_library = LoadLibraryExW(L"winmm.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        require(timer_library != NULL, "Windows multimedia timers");
        const timer_period_fn begin = (timer_period_fn)GetProcAddress(timer_library, "timeBeginPeriod");
        const timer_period_fn end = (timer_period_fn)GetProcAddress(timer_library, "timeEndPeriod");
        require(begin && end && begin(1) == 0, "one-millisecond timer period");
        end_timer_period = end;
    }
    uint64_t samples[16];
    for (unsigned i = 0; i < ARRAYSIZE(samples); ++i) {
        const uint64_t began = clock_ticks();
        Sleep(1);
        samples[i] = clock_ticks() - began;
    }
    qsort(samples, ARRAYSIZE(samples), sizeof(*samples), compare_ticks);
    char line[176];
    wsprintfA(line, "requestedTimerPeriodMs=%u\r\nsleepOneMsSamples=%u\r\nsleepOneMsMedianTicks=%I64u\r\n"
              "sleepOneMsMaxTicks=%I64u\r\n", timer == timer_one_ms ? 1u : 0u, (unsigned)ARRAYSIZE(samples),
              (unsigned long long)samples[(ARRAYSIZE(samples) - 1) / 2],
              (unsigned long long)samples[ARRAYSIZE(samples) - 1]);
    output(line);
}

static void report_profile(unsigned frames, uint64_t frequency) {
    static const char *names[] = {"messages", "fence", "acquire", "record", "submit", "present", "total"};
    char line[208];
    wsprintfA(line, "profileFrequency=%I64u\r\nprofileFrames=%u\r\n", (unsigned long long)frequency, frames);
    output(line);
    for (unsigned phase = 0; phase <= profile_phases && frames; ++phase) {
        uint64_t *samples = timing_samples[phase], sum = 0;
        for (unsigned i = 0; i < frames; ++i)
            sum += samples[i];
        qsort(samples, frames, sizeof(*samples), compare_ticks);
        wsprintfA(line, "profilePhase=%s p50Ticks=%I64u p95Ticks=%I64u maxTicks=%I64u sumTicks=%I64u\r\n",
                  names[phase], (unsigned long long)samples[(frames - 1) / 2],
                  (unsigned long long)samples[(frames * 95 + 99) / 100 - 1],
                  (unsigned long long)samples[frames - 1], (unsigned long long)sum);
        output(line);
    }
}

static BOOL native_mode(const DEVMODEW *mode) {
    return mode->dmPelsWidth == 3456 && mode->dmPelsHeight == 2234 &&
           mode->dmDisplayFrequency == 120 && mode->dmBitsPerPel == 32 &&
           !(mode->dmDisplayFlags & DM_INTERLACED);
}

static unsigned one_digit(LPCWSTR argument, unsigned minimum, unsigned maximum) {
    if (argument[0] < L'0' || argument[0] > L'9' || argument[1])
        return 0;
    const unsigned number = argument[0] - L'0';
    return number >= minimum && number <= maximum ? number : 0;
}

static void apply_native_mode(void) {
    for (DWORD index = 0; index < 1024; index++) {
        DEVMODEW mode = {.dmSize = sizeof(mode)};
        if (!EnumDisplaySettingsW(primary_display.DeviceName, index, &mode))
            break;
        if (!native_mode(&mode))
            continue;
        LONG test = change_display_mode(primary_display.DeviceName, &mode, CDS_TEST);
        char message[128];
        wsprintfA(message, "modeTestStatus=%ld\r\nmodeIndex=%lu\r\n", test, index);
        output(message);
        require(test == DISP_CHANGE_SUCCESSFUL, "native display mode test");
        LONG status = change_display_mode(primary_display.DeviceName, &mode, CDS_FULLSCREEN);
        wsprintfA(message, "modeChangeStatus=%ld\r\n", status);
        output(message);
        require(status == DISP_CHANGE_SUCCESSFUL, "native display mode change");
        display_changed = TRUE;
        return;
    }
    require(FALSE, "native display mode");
}

void mvo_vulkan_present_start(void) {
    int count = 0;
    WCHAR **arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    BOOL native = FALSE, profiling = FALSE, polling = FALSE, valid = arguments && count >= 1;
    enum timer_probe timer = timer_unmeasured;
    unsigned requested_images = 0, witness = 0;
    for (int i = 1; valid && i < count; ++i) {
        if (!native && !lstrcmpW(arguments[i], L"--native-mode"))
            native = TRUE;
        else if (!profiling && !lstrcmpW(arguments[i], L"--profile"))
            profiling = TRUE;
        else if (!polling && !lstrcmpW(arguments[i], L"--acquire-poll"))
            polling = TRUE;
        else if (timer == timer_unmeasured && i + 1 < count && !lstrcmpW(arguments[i], L"--timer")) {
            const WCHAR *period = arguments[++i];
            if (!lstrcmpW(period, L"default"))
                timer = timer_default;
            else if (!lstrcmpW(period, L"1"))
                timer = timer_one_ms;
            else
                valid = FALSE;
        } else if (!requested_images && i + 1 < count && !lstrcmpW(arguments[i], L"--images")) {
            requested_images = one_digit(arguments[++i], 2, image_limit);
            valid = requested_images != 0;
        } else if (!witness && i + 1 < count && !lstrcmpW(arguments[i], L"--witness")) {
            witness = one_digit(arguments[++i], 1, 6);
            valid = witness != 0;
        } else {
            valid = FALSE;
        }
    }
    if (arguments) LocalFree(arguments);
    require(valid && (profiling || (!polling && timer == timer_unmeasured)), "arguments");
    LARGE_INTEGER clock_frequency = {0};
    if (profiling)
        require(QueryPerformanceFrequency(&clock_frequency) && clock_frequency.QuadPart > 0, "performance clock");
    SetProcessDPIAware();
    require(find_attached_primary_display(&primary_display), "attached primary display");
    original_mode.dmSize = sizeof(original_mode);
    require(EnumDisplaySettingsW(primary_display.DeviceName, ENUM_CURRENT_SETTINGS, &original_mode), "current desktop");
    char desktop_info[128];
    wsprintfA(desktop_info, "originalWidth=%lu\r\noriginalHeight=%lu\r\noriginalRefreshHz=%lu\r\n",
        original_mode.dmPelsWidth, original_mode.dmPelsHeight, original_mode.dmDisplayFrequency);
    output(desktop_info);
    if (native && !native_mode(&original_mode))
        apply_native_mode();
    DEVMODEW desktop = {.dmSize = sizeof(desktop)};
    require(EnumDisplaySettingsW(primary_display.DeviceName, ENUM_CURRENT_SETTINGS, &desktop) &&
            (!native || native_mode(&desktop)), "applied desktop");
    require(desktop.dmPelsWidth > 0 && desktop.dmPelsWidth <= 8192 &&
            desktop.dmPelsHeight > 0 && desktop.dmPelsHeight <= 8192, "bounded desktop");

    HINSTANCE module = GetModuleHandleW(NULL);
    HWND window = CreateWindowExW(WS_EX_TOPMOST, L"STATIC", L"macOpenVM Vulkan present fixture",
        WS_POPUP | WS_VISIBLE, desktop.dmPosition.x, desktop.dmPosition.y, desktop.dmPelsWidth, desktop.dmPelsHeight,
        NULL, NULL, module, NULL);
    require(window != NULL, "visible Vulkan window");
    SetForegroundWindow(window);
    RECT client_rect;
    require(GetClientRect(window, &client_rect) && (ULONG)client_rect.right == desktop.dmPelsWidth &&
            (ULONG)client_rect.bottom == desktop.dmPelsHeight, "full-size window client area");
    wsprintfA(desktop_info, "foregroundWindow=%d\r\n", GetForegroundWindow() == window);
    output(desktop_info);
    HMODULE loader = LoadLibraryExW(L"vulkan-1.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    require(loader != NULL, "system Vulkan loader");
    PFN_vkGetInstanceProcAddr resolve =
        (PFN_vkGetInstanceProcAddr)GetProcAddress(loader, "vkGetInstanceProcAddr");
    require(!!resolve, "vkGetInstanceProcAddr");
    GLOBAL(vkCreateInstance);
    const char *instance_extensions[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME };
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "macOpenVM Windows Vulkan present", .apiVersion = VK_API_VERSION_1_1};
    const VkInstanceCreateInfo instance_info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app, .enabledExtensionCount = 2, .ppEnabledExtensionNames = instance_extensions};
    VkInstance instance;
    CHECK(vkCreateInstance(&instance_info, NULL, &instance));

    INSTANCE(vkDestroyInstance);
    INSTANCE(vkCreateWin32SurfaceKHR);
    INSTANCE(vkDestroySurfaceKHR);
    INSTANCE(vkEnumeratePhysicalDevices);
    INSTANCE(vkGetPhysicalDeviceProperties);
    INSTANCE(vkGetPhysicalDeviceQueueFamilyProperties);
    INSTANCE(vkGetPhysicalDeviceSurfaceSupportKHR);
    INSTANCE(vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
    INSTANCE(vkGetPhysicalDeviceSurfaceFormatsKHR);
    INSTANCE(vkCreateDevice);
    INSTANCE(vkGetDeviceProcAddr);
    const VkWin32SurfaceCreateInfoKHR surface_info = {.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR,
        .hinstance = module, .hwnd = window};
    VkSurfaceKHR surface;
    CHECK(vkCreateWin32SurfaceKHR(instance, &surface_info, NULL, &surface));

    VkPhysicalDevice physical;
    uint32_t physical_count = 0;
    CHECK(vkEnumeratePhysicalDevices(instance, &physical_count, NULL));
    require(physical_count == 1, "one fixture Vulkan device");
    CHECK(vkEnumeratePhysicalDevices(instance, &physical_count, &physical));
    static VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(physical, &properties);
    require(properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU, "hardware Vulkan device");

    if (profiling) {
        INSTANCE(vkGetPhysicalDeviceSurfacePresentModesKHR);
        VkPresentModeKHR modes[16];
        uint32_t mode_count = ARRAYSIZE(modes);
        CHECK(vkGetPhysicalDeviceSurfacePresentModesKHR(physical, surface, &mode_count, modes));
        require(mode_count > 0 && mode_count <= ARRAYSIZE(modes), "window present modes");
        for (uint32_t i = 0; i < mode_count; ++i) {
            char line[64];
            wsprintfA(line, "presentMode%u=%u\r\n", i, (unsigned)modes[i]);
            output(line);
        }
    }

    static VkQueueFamilyProperties families[32];
    uint32_t family_count = ARRAYSIZE(families);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &family_count, families);
    uint32_t family;
    for (family = 0; family < family_count; family++) {
        if (!families[family].queueCount || !(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT))
            continue;
        VkBool32 supports_present;
        CHECK(vkGetPhysicalDeviceSurfaceSupportKHR(physical, family, surface, &supports_present));
        if (supports_present)
            break;
    }
    require(family < family_count, "queue supporting graphics and Win32 presentation");
    const float priority = 1.0f;
    const VkDeviceQueueCreateInfo queue_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    const char *device_extensions[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    const VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info,
        .enabledExtensionCount = 1, .ppEnabledExtensionNames = device_extensions};
    VkDevice device;
    CHECK(vkCreateDevice(physical, &device_info, NULL, &device));

    DEVICE(vkDestroyDevice);
    DEVICE(vkDeviceWaitIdle);
    DEVICE(vkGetDeviceQueue);
    DEVICE(vkCreateSwapchainKHR);
    DEVICE(vkDestroySwapchainKHR);
    DEVICE(vkGetSwapchainImagesKHR);
    DEVICE(vkAcquireNextImageKHR);
    DEVICE(vkCreateRenderPass);
    DEVICE(vkDestroyRenderPass);
    DEVICE(vkCreateImageView);
    DEVICE(vkDestroyImageView);
    DEVICE(vkCreateFramebuffer);
    DEVICE(vkDestroyFramebuffer);
    DEVICE(vkCreateSemaphore);
    DEVICE(vkDestroySemaphore);
    DEVICE(vkCreateFence);
    DEVICE(vkWaitForFences);
    DEVICE(vkResetFences);
    DEVICE(vkDestroyFence);
    DEVICE(vkCreateCommandPool);
    DEVICE(vkDestroyCommandPool);
    DEVICE(vkAllocateCommandBuffers);
    DEVICE(vkResetCommandBuffer);
    DEVICE(vkBeginCommandBuffer);
    DEVICE(vkCmdBeginRenderPass);
    DEVICE(vkCmdEndRenderPass);
    DEVICE(vkEndCommandBuffer);
    DEVICE(vkQueueSubmit);
    DEVICE(vkQueuePresentKHR);

    VkSurfaceCapabilitiesKHR caps;
    CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps));
    require(caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, "swapchain color attachment");
    static VkSurfaceFormatKHR formats[32];
    uint32_t format_count = ARRAYSIZE(formats);
    CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &format_count, formats));
    const VkFormat pixel_format = VK_FORMAT_B8G8R8A8_UNORM;
    const VkColorSpaceKHR colorspace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    uint32_t index;
    for (index = 0; index < format_count; index++)
        if (formats[index].format == pixel_format && formats[index].colorSpace == colorspace)
            break;
    require(index < format_count, "8-bit BGRA Win32 surface format");
    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX)
        extent = (VkExtent2D){desktop.dmPelsWidth, desktop.dmPelsHeight};
    require(extent.width == desktop.dmPelsWidth && extent.height == desktop.dmPelsHeight, "desktop-sized surface");

    char message[420];
    wsprintfA(message, "device=%s\r\nwidth=%u\r\nheight=%u\r\nrefreshHz=%u\r\nformat=%u\r\n",
        properties.deviceName, extent.width, extent.height, desktop.dmDisplayFrequency, pixel_format);
    output(message);
    const uint32_t default_images = caps.minImageCount <= 2 && (!caps.maxImageCount || caps.maxImageCount >= 2)
        ? 2 : caps.minImageCount;
    const uint32_t image_minimum = requested_images ? requested_images : default_images;
    wsprintfA(message, "surfaceMinImages=%u\r\nsurfaceMaxImages=%u\r\nrequestedImages=%u\r\n",
        caps.minImageCount, caps.maxImageCount, image_minimum);
    output(message);
    require(image_minimum >= caps.minImageCount && (!caps.maxImageCount || image_minimum <= caps.maxImageCount) &&
            image_minimum <= image_limit, "supported swapchain image count");
    require(!!(caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR), "opaque composition");
    const VkSwapchainCreateInfoKHR swap = {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = surface, .minImageCount = image_minimum, .imageFormat = pixel_format,
        .imageColorSpace = colorspace, .imageExtent = extent, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = caps.currentTransform, .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        .presentMode = VK_PRESENT_MODE_FIFO_KHR, .clipped = VK_TRUE};
    VkSwapchainKHR swapchain;
    CHECK(vkCreateSwapchainKHR(device, &swap, NULL, &swapchain));

    const VkAttachmentDescription attachment = {.format = pixel_format, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR};
    const VkAttachmentReference color_ref = {.attachment = 0, .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    const VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1, .pColorAttachments = &color_ref};
    const VkSubpassDependency dependency = {.srcSubpass = VK_SUBPASS_EXTERNAL, .dstSubpass = 0,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT};
    const VkRenderPassCreateInfo pass_info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &attachment, .subpassCount = 1, .pSubpasses = &subpass,
        .dependencyCount = 1, .pDependencies = &dependency};
    VkRenderPass pass;
    CHECK(vkCreateRenderPass(device, &pass_info, NULL, &pass));

    enum { frame_slots = 2, duration_ms = 8000 };
    VkImage images[image_limit];
    uint32_t image_count = image_limit;
    CHECK(vkGetSwapchainImagesKHR(device, swapchain, &image_count, images));
    require(image_count > 0, "swapchain images");
    wsprintfA(message, "swapchainImages=%u\r\n", image_count);
    output(message);
    VkImageView views[image_limit];
    VkFramebuffer framebuffers[image_limit];
    VkSemaphore completed[image_limit], acquired[frame_slots];
    VkFence fences[frame_slots];
    const VkSemaphoreCreateInfo semaphore_info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    const VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .flags = VK_FENCE_CREATE_SIGNALED_BIT};
    for (index = 0; index < image_count; index++) {
        const VkImageViewCreateInfo view_info = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = images[index], .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = pixel_format,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        CHECK(vkCreateImageView(device, &view_info, NULL, &views[index]));
        const VkFramebufferCreateInfo framebuffer_info = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .renderPass = pass, .attachmentCount = 1, .pAttachments = &views[index],
            .width = extent.width, .height = extent.height, .layers = 1};
        CHECK(vkCreateFramebuffer(device, &framebuffer_info, NULL, &framebuffers[index]));
        CHECK(vkCreateSemaphore(device, &semaphore_info, NULL, &completed[index]));
    }
    for (index = 0; index < frame_slots; index++) {
        CHECK(vkCreateSemaphore(device, &semaphore_info, NULL, &acquired[index]));
        CHECK(vkCreateFence(device, &fence_info, NULL, &fences[index]));
    }
    const VkCommandPoolCreateInfo pool_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = family};
    VkCommandPool pool;
    CHECK(vkCreateCommandPool(device, &pool_info, NULL, &pool));
    VkCommandBuffer commands[frame_slots];
    const VkCommandBufferAllocateInfo command_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = frame_slots};
    CHECK(vkAllocateCommandBuffers(device, &command_info, commands));
    VkQueue queue;
    vkGetDeviceQueue(device, family, 0, &queue);
    const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    const uint64_t wait_ns = 2 * UINT64_C(1000000000);
    // Distinct palettes let the host identify each process architecture in the frame stream.
#if defined(__aarch64__)
    float red = 0.25f, blue = 0.5f;
    output("processArchitecture=arm64\r\n");
#elif defined(__x86_64__)
    float red = 0.5f, blue = 0.25f;
    output("processArchitecture=x64\r\n");
#else
#error This Windows Vulkan probe defines frame witnesses for ARM64 and x64.
#endif
    if (witness) {
        red = (24 + 31 * witness) / 255.0f;
        blue = (239 - 23 * witness) / 255.0f;
    }

    unsigned frames = 0;
    unsigned polls = 0, not_ready = 0;
    uint64_t longest_poll = 0;
    if (timer != timer_unmeasured) measure_timer(timer);
    uint64_t began = GetTickCount64();
    while (GetTickCount64() - began < duration_ms && frames < sample_capacity) {
        uint64_t boundaries[profile_phases + 1];
        if (profiling) boundaries[0] = clock_ticks();
        MSG event;
        while (PeekMessageW(&event, NULL, 0, 0, PM_REMOVE)) {
            if (event.message == WM_QUIT)
                stop(4);
            TranslateMessage(&event);
            DispatchMessageW(&event);
        }
        if (profiling) boundaries[1] = clock_ticks();
        const unsigned slot = frames % frame_slots;
        CHECK(vkWaitForFences(device, 1, &fences[slot], VK_TRUE, wait_ns));
        if (profiling) boundaries[2] = clock_ticks();
        uint32_t image_index;
        if (polling) {
            const uint64_t started = GetTickCount64();
            for (;;) {
                const uint64_t start = clock_ticks();
                VkResult acquired_image = vkAcquireNextImageKHR(device, swapchain, 0, acquired[slot],
                                                                 VK_NULL_HANDLE, &image_index);
                const uint64_t elapsed = clock_ticks() - start;
                if (elapsed > longest_poll) longest_poll = elapsed;
                ++polls;
                if (acquired_image != VK_NOT_READY) {
                    check(acquired_image, "poll vkAcquireNextImageKHR");
                    break;
                }
                ++not_ready;
                require(GetTickCount64() - started < 2000, "acquire polling deadline");
                Sleep(1);
            }
        } else {
            CHECK(vkAcquireNextImageKHR(device, swapchain, wait_ns, acquired[slot], VK_NULL_HANDLE, &image_index));
        }
        if (profiling) boundaries[3] = clock_ticks();
        require(image_index < image_count, "valid acquired image");
        CHECK(vkResetFences(device, 1, &fences[slot]));
        CHECK(vkResetCommandBuffer(commands[slot], 0));
        const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        CHECK(vkBeginCommandBuffer(commands[slot], &begin));
        const VkClearValue clear = {.color.float32 = {red, (16 + frames % 224) / 255.0f, blue, 1.0f}};
        const VkRenderPassBeginInfo render = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .renderPass = pass, .framebuffer = framebuffers[image_index], .renderArea.extent = extent,
            .clearValueCount = 1, .pClearValues = &clear};
        vkCmdBeginRenderPass(commands[slot], &render, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdEndRenderPass(commands[slot]);
        CHECK(vkEndCommandBuffer(commands[slot]));
        if (profiling) boundaries[4] = clock_ticks();
        const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .waitSemaphoreCount = 1, .pWaitSemaphores = &acquired[slot], .pWaitDstStageMask = &wait_stage,
            .commandBufferCount = 1, .pCommandBuffers = &commands[slot], .signalSemaphoreCount = 1,
            .pSignalSemaphores = &completed[image_index]};
        CHECK(vkQueueSubmit(queue, 1, &submit, fences[slot]));
        if (profiling) boundaries[5] = clock_ticks();
        const VkPresentInfoKHR present = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
            .waitSemaphoreCount = 1, .pWaitSemaphores = &completed[image_index],
            .swapchainCount = 1, .pSwapchains = &swapchain, .pImageIndices = &image_index};
        CHECK(vkQueuePresentKHR(queue, &present));
        if (profiling) {
            boundaries[profile_phases] = clock_ticks();
            for (unsigned phase = 0; phase < profile_phases; ++phase)
                timing_samples[phase][frames] = boundaries[phase + 1] - boundaries[phase];
            timing_samples[profile_phases][frames] = boundaries[profile_phases] - boundaries[0];
        }
        frames++;
    }

    const DWORD elapsed = (DWORD)(GetTickCount64() - began);
    CHECK(vkDeviceWaitIdle(device));
    wsprintfA(message, "presentElapsedMs=%lu\r\nsuccessfulPresents=%u\r\n", elapsed, frames);
    output(message);
    if (profiling) report_profile(frames, (uint64_t)clock_frequency.QuadPart);
    if (polling) {
        wsprintfA(message, "acquirePollCalls=%u\r\nacquirePollNotReady=%u\r\nacquireLongestPollTicks=%I64u\r\n",
            polls, not_ready, (unsigned long long)longest_poll);
        output(message);
    }
    for (index = 0; index < frame_slots; index++) {
        vkDestroyFence(device, fences[index], NULL);
        vkDestroySemaphore(device, acquired[index], NULL);
    }
    vkDestroyCommandPool(device, pool, NULL);
    for (index = 0; index < image_count; index++) {
        vkDestroySemaphore(device, completed[index], NULL);
        vkDestroyFramebuffer(device, framebuffers[index], NULL);
        vkDestroyImageView(device, views[index], NULL);
    }
    vkDestroyRenderPass(device, pass, NULL);
    vkDestroySwapchainKHR(device, swapchain, NULL);
    vkDestroyDevice(device, NULL);
    vkDestroySurfaceKHR(instance, surface, NULL);
    vkDestroyInstance(instance, NULL);
    FreeLibrary(loader);
    DestroyWindow(window);
    require(frames > 0 && elapsed >= duration_ms, "complete Vulkan presentation trial");
    output("fixturePassed=1\r\n");
    stop(0);
}
