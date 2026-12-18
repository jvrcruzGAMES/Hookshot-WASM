/* Emscripten browser canvas display bridge for Hookshot. */
#include <windows.h>
#include "hos.h"
#include "hos_sdl.h"
#include <emscripten.h>
#include <stdint.h>

int rx_start(void *hwnd);
void rx_resize(int width, int height);
void wgr_resize(int width, int height);

volatile LONG64 hos_present_count = 0;

static volatile int canvas_w = 1280;
static volatile int canvas_h = 720;
static volatile int display_quit = 0;

EMSCRIPTEN_KEEPALIVE void hookshot_web_resize(int width, int height) {
    if (width <= 0 || height <= 0) return;
    __atomic_store_n(&canvas_w, width, __ATOMIC_RELAXED);
    __atomic_store_n(&canvas_h, height, __ATOMIC_RELAXED);
    wgr_resize(width, height);
    rx_resize(width, height);
}

EMSCRIPTEN_KEEPALIVE void hookshot_web_quit(void) {
    __atomic_store_n(&display_quit, 1, __ATOMIC_RELEASE);
}

int GetSystemMetrics(int index) {
    if (index == SM_CXSCREEN) return __atomic_load_n(&canvas_w, __ATOMIC_RELAXED);
    if (index == SM_CYSCREEN) return __atomic_load_n(&canvas_h, __ATOMIC_RELAXED);
    return 0;
}

HWND GetForegroundWindow(void) { return (HWND)(intptr_t)1; }
LONG GetWindowLongA(HWND w, int index) { (void)w, (void)index; return WS_CAPTION; }
DWORD GetWindowThreadProcessId(HWND w, DWORD *pid) { (void)w; if (pid) *pid = 1; return 1; }
BOOL PostMessageA(HWND w, UINT msg, WPARAM wp, LPARAM lp) { (void)w, (void)msg, (void)wp, (void)lp; return TRUE; }
int MessageBoxA(HWND w, LPCSTR text, LPCSTR caption, UINT type) {
    (void)w, (void)type;
    hos_log("dialog [%s]: %s", caption ? caption : "", text ? text : "");
    return 1;
}

int hos_display_init(void) {
    rx_start((void *)(intptr_t)1);
    return 1;
}

void hos_display_start(void) {}

void hos_display_loop(void) {
    /* Unwind _main() cleanly back to the browser event loop while keeping game_thread and WebGPU proxy calls alive. */
    emscripten_exit_with_live_runtime();
}

void hos_window_closed_exit(void) {
    __atomic_store_n(&display_quit, 1, __ATOMIC_RELEASE);
}

int hos_display_owns_sdl(void) { return 0; }
void hos_display_paste(void) {}
void hos_renderer_wait(void) {}
int hos_wheel_notches_take(void) { return 0; }
void hos_wheel_mouse_open(int open) { (void)open; }
int hos_wheel_pointer(int32_t *x, int32_t *y, int32_t *w, int32_t *h, int *clicked, int32_t *click_x, int32_t *click_y) {
    (void)x, (void)y, (void)w, (void)h, (void)clicked, (void)click_x, (void)click_y;
    return 0;
}

int hos_sdl_desktop_size(int *width, int *height) {
    if (width) *width = __atomic_load_n(&canvas_w, __ATOMIC_RELAXED);
    if (height) *height = __atomic_load_n(&canvas_h, __ATOMIC_RELAXED);
    return 1;
}

void hos_sdl_window_size(void *window, int *width, int *height) {
    (void)window;
    hos_sdl_desktop_size(width, height);
}

void hos_sdl_pixel_size(void *window, int *width, int *height) {
    (void)window;
    hos_sdl_desktop_size(width, height);
}

int hos_sdl_refresh_mhz(void *window) { (void)window; return 60000; }
int hos_sdl_desktop_hz(void) { return 60; }
const uint8_t *hos_sdl_keys(int *count) { if (count) *count = 0; return NULL; }
void hos_sdl_mouse_position(float *x, float *y) { if (x) *x = 0; if (y) *y = 0; }
