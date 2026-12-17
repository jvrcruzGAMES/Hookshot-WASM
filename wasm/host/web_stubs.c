/* Emscripten stubs for desktop-only host subsystems (Discord RPC, crash dialog,
   relaunch, multi-monitor enumeration, NFC, microphone, AV1 Media Foundation, etc.). */
#include <windows.h>
#include "../host/hos.h"
#include "../gpu/vk/vk_api.h"
#include <stddef.h>
#include <stdint.h>

/* ---- guest memfd / page tracking ---- */
int hos_guest_memfd = -1;
int hos_posix_guest_discard(void *p, size_t n) { (void)p, (void)n; return 0; }
int hos_gpu_guest_ranges(uint64_t (*out)[2], int max) { (void)out, (void)max; return 0; }
int hos_reserve_guest_pages(int write_watch) { (void)write_watch; return 0; }

/* ---- crash helper & relaunch ---- */
int hos_crash_helper_main(int argc, char **argv) { (void)argc, (void)argv; return -1; }
void hos_crash_test_arm(void) {}
void hos_crash_record_init(void) {}
void hos_crash_record_clean_end(void) {}
void hos_relaunch_keep_env(void) {}
void hos_relaunch_ask(void) {}
void hos_relaunch_now(void) {}

/* ---- discord & monitors ---- */
void hos_discord_start(void) {}
void hos_discord_stop(void) {}
void hos_discord_update(const char *map, int hearts, int max_hearts) { (void)map, (void)hearts, (void)max_hearts; }

void hos_monitor_prepare(void) {}
int hos_monitor_count(void) { return 0; }
int hos_monitor_info(int index, MkwVkMonitor *out) { (void)index, (void)out; return 0; }
void hos_monitor_select(const char *id) { (void)id; }
int hos_monitor_screen_size(int *w, int *h) { (void)w, (void)h; return 0; }

/* ---- audio devices, NFC, text focus ---- */
void hos_audio_devices_refresh(void) {}
int hos_audio_device_count(void) { return 1; }
const char *hos_audio_device_name(int index) { return index == 0 ? "Browser Web Audio" : ""; }
const char *hos_audio_device_id(int index) { return index == 0 ? "webaudio" : ""; }
void hos_audio_device_select(const char *id) { (void)id; }

int hos_text_focus(void) { return 0; }
void hos_text_put(uint32_t c) { (void)c; }
void hos_text_put_utf8(const char *s, int first_line) { (void)s, (void)first_line; }

int hos_sdl_load(void) { return 0; }
int hos_sdl_init(uint32_t subsystems) { (void)subsystems; return 0; }
void hos_sdl_hint(const char *name, const char *value) { (void)name, (void)value; }
int hos_sdl_hint_override(const char *name, const char *value) { (void)name, (void)value; return 0; }
const char *hos_sdl_error(void) { return "SDL unavailable in WebAssembly"; }
void hos_sdl_identity(const char *name, const char *app_id) { (void)name, (void)app_id; }

/* ---- Media Foundation AV1 & WebGPU-only live-input commands ---- */
typedef void (*mf_av1_picture_fn)(void *user, const uint8_t *y, const uint8_t *uv, int w, int h, int stride, int64_t pts);
void *mf_av1_open(int w, int h) { (void)w, (void)h; return NULL; }
void mf_av1_decode(void *m, const uint8_t *data, size_t n, int64_t pts, mf_av1_picture_fn fn, void *user) {
    (void)m, (void)data, (void)n, (void)pts, (void)fn, (void)user;
}
void mf_av1_flush(void *m) { (void)m; }
void mf_av1_close(void *m) { (void)m; }

void rx_request_frame_dump(void) { hos_log("wgpu: !dump not enabled in browser build"); }
void rx_set_screenshot_ms(int64_t ms) { (void)ms; }
void rx_request_rdoc_capture(int frames) { (void)frames; }
void rx_flash_dark_arm(void) {}
