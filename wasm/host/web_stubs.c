/* Emscripten stubs for desktop-only host subsystems (Discord RPC, crash dialog,
   relaunch, multi-monitor enumeration, NFC, microphone, AV1 Media Foundation, etc.). */
#include <windows.h>
#include "hos.h"
#include "hos_crash_record.h"
#include "vk_api.h"
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <unistd.h>

/* ---- guest memfd ---- */
int hos_guest_memfd = -1;
int hos_posix_guest_discard(void *p, size_t n) { (void)p, (void)n; return 0; }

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

/* ---- audio devices & SDL ---- */
void hos_audio_devices_refresh(void) {}
int hos_audio_device_count(void) { return 1; }
const char *hos_audio_device_name(int index) { return index == 0 ? "Browser Web Audio" : ""; }
const char *hos_audio_device_id(int index) { return index == 0 ? "webaudio" : ""; }
void hos_audio_device_select(const char *id) { (void)id; }

int hos_audio_output_count(void) { return 1; }
int hos_audio_output_info(int index, char *id, int id_capacity, char *name, int name_capacity) {
    if (index != 0) return 0;
    if (id && id_capacity > 0) snprintf(id, (size_t)id_capacity, "webaudio");
    if (name && name_capacity > 0) snprintf(name, (size_t)name_capacity, "Browser Web Audio");
    return 1;
}
void hos_audio_output_select(const char *id) { (void)id; }
int hos_audio_output_state(void) { return 0; }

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

/* ---- control, profiler, crash record, audio output, SDL mic/rumble ---- */
volatile int hos_control_on = 0;
void hos_control_start(const char *version) { (void)version; }
void hos_control_log(const char *line) { (void)line; }
int hos_control_input(uint64_t *buttons, int32_t stick[4]) { (void)buttons, (void)stick; return 0; }
void hos_prof_start(void) {}

int hos_sdl_pads(uint64_t *buttons, int32_t stick[4]) { (void)buttons, (void)stick; return 0; }
void hos_sdl_pad_first(char *out, size_t cap, int *type, int *sdl) {
    if (out && cap > 0) out[0] = '\0';
    if (type) *type = 0;
    if (sdl) *sdl = 0;
}
int hos_sdl_motion_history(void *out, int max) { (void)out, (void)max; return 0; }
void hos_sdl_rumble(float low, float high) { (void)low, (void)high; }
void hos_sdl_rumble_hd(int side, const float value[4]) { (void)side, (void)value; }
void rh_push(int side, const float value[4]) { (void)side, (void)value; }

int hos_video_sync_reached(uint64_t handle) { (void)handle; return 1; }
int hos_video_sync_defer(uint64_t event, uint64_t handle) { (void)event, (void)handle; return 0; }
void hos_video_sync_cancel(uint64_t event) { (void)event; }
int hos_video_sync_waiting(uint64_t event) { (void)event; return 0; }

void hos_crash_clean_end(void) {}
void hos_crash_record_log_notes(void) {}
void hos_crash_record_start(const char *dir, const char *version, const char *log_path) {
    (void)dir, (void)version, (void)log_path;
}
int hos_crash_record_write(const HosCrashContext *context) { (void)context; return 0; }
void hos_crash_watch_start(int argc, char **argv) { (void)argc, (void)argv; }

void hos_audio_output_preference(char *id, int capacity, unsigned *generation) {
    if (id && capacity > 0) id[0] = '\0';
    if (generation) *generation = 1;
}
int hos_audio_output_resolve(const char *id) { (void)id; return 0; }
void hos_audio_output_report(int state) { (void)state; }

void hos_sdl_vibration_shutdown(void) {}
int hos_sdl_mic_list(uint32_t *ids, char (*names)[128], int max) { (void)ids, (void)names, (void)max; return 0; }
void *hos_sdl_mic_open(uint32_t id, int freq, int channels, uint16_t sdl_format) {
    (void)id, (void)freq, (void)channels, (void)sdl_format;
    return NULL;
}
int hos_sdl_mic_available(void *mic) { (void)mic; return 0; }
int hos_sdl_mic_read(void *mic, void *dst, int bytes) { (void)mic, (void)dst, (void)bytes; return 0; }
void hos_sdl_mic_clear(void *mic) { (void)mic; }
void hos_sdl_mic_close(void *mic) { (void)mic; }

ssize_t getrandom(void *buf, size_t buflen, unsigned int flags) {
    (void)flags;
    if (!buf) { errno = EFAULT; return -1; }
    uint8_t *dst = (uint8_t *)buf;
    size_t done = 0;
    while (done < buflen) {
        const size_t chunk = (buflen - done) > 256 ? 256 : (buflen - done);
        if (getentropy(dst + done, chunk) != 0) break;
        done += chunk;
    }
    return (ssize_t)done;
}

/* ---- nn::codec hardware video decoder HLE stubs (nn_video.c excluded on WASM) ---- */
#define VIDEO_HLE_OK(sym) HLE(sym) { RET(0); }
#define VIDEO_HLE_NO_OUT(sym) HLE(sym) { RET(0x2a1ca); }

VIDEO_HLE_OK(_ZN2nn5codec5video10InitializeEv)
VIDEO_HLE_OK(_ZN2nn5codec5video8FinalizeEv)
VIDEO_HLE_OK(_ZN2nn5codec25MakeDecodeImagePreferenceEttNS0_24VideoDecoderOutputFormatENS0_15ImageTilingModeE)
VIDEO_HLE_OK(_ZN2nn5codec31CalculateDecoderImagePoolBufferEPmS1_RKNS0_27VideoDecoderImagePreferenceEj)
VIDEO_HLE_OK(_ZN2nn5codec26InitializeDecoderImagePoolEPNS0_25VideoDecoderImagePoolTypeEPvmRKNS0_27VideoDecoderImagePreferenceEj)
VIDEO_HLE_OK(_ZN2nn5codec24FinalizeDecoderImagePoolEPNS0_25VideoDecoderImagePoolTypeE)
VIDEO_HLE_OK(_ZN2nn5codec26ReadDecoderOutputImageNv12EPKNS0_25VideoDecoderImagePoolTypeEjttttPvmmS4_mm)
VIDEO_HLE_OK(_ZN2nn5codec26ReadDecoderOutputImageRgbaEPKNS0_25VideoDecoderImagePoolTypeEjttttPvmm)

VIDEO_HLE_OK(_ZN2nn5codec36InitializeAv1DecoderByTransferMemoryEPNS0_14Av1DecoderTypeEPvmmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatENS0_22VideoDecoderOutputModeE)
VIDEO_HLE_OK(_ZN2nn5codec34InitializeAv1DecoderByRemoteMemoryEPNS0_14Av1DecoderTypeEmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatENS0_22VideoDecoderOutputModeE)
VIDEO_HLE_OK(_ZN2nn5codec18FinalizeAv1DecoderEPNS0_14Av1DecoderTypeE)
VIDEO_HLE_OK(_ZN2nn5codec24RegisterAv1DecoderBufferEPNS0_14Av1DecoderTypeEjPNS0_25VideoDecoderImagePoolTypeEj)
VIDEO_HLE_OK(_ZN2nn5codec15StartAv1DecoderEPNS0_14Av1DecoderTypeE)
VIDEO_HLE_OK(_ZN2nn5codec14StopAv1DecoderEPNS0_14Av1DecoderTypeE)
VIDEO_HLE_OK(_ZN2nn5codec15FlushAv1DecoderEPNS0_14Av1DecoderTypeE)
VIDEO_HLE_OK(_ZN2nn5codec33GetAv1DecoderSubmissionReadyEventEPNS0_14Av1DecoderTypeE)
VIDEO_HLE_OK(_ZN2nn5codec27SubmitAv1DecoderInputBufferEPmPNS0_14Av1DecoderTypeEPKvmNS_8TimeSpanEb)
VIDEO_HLE_NO_OUT(_ZN2nn5codec29AcquireAv1DecoderOutputBufferEPjPNS_2gs16NativeSyncHandleEPNS0_14Av1DecoderTypeE)
VIDEO_HLE_OK(_ZN2nn5codec29ReleaseAv1DecoderOutputBufferEPNS0_14Av1DecoderTypeEjNS_2gs16NativeSyncHandleE)
VIDEO_HLE_OK(_ZN2nn5codec35GetAv1DecoderOutputBufferPropertiesEPtS1_S1_S1_PNS_8TimeSpanEPbPNS0_14Av1DecoderTypeEj)

VIDEO_HLE_OK(_ZN2nn5codec36InitializeVp8DecoderByTransferMemoryEPNS0_14Vp8DecoderTypeEPvmmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatENS0_22VideoDecoderOutputModeE)
VIDEO_HLE_OK(_ZN2nn5codec34InitializeVp8DecoderByRemoteMemoryEPNS0_14Vp8DecoderTypeEmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatENS0_22VideoDecoderOutputModeE)
VIDEO_HLE_OK(_ZN2nn5codec18FinalizeVp8DecoderEPNS0_14Vp8DecoderTypeE)
VIDEO_HLE_OK(_ZN2nn5codec24RegisterVp8DecoderBufferEPNS0_14Vp8DecoderTypeEjPNS0_25VideoDecoderImagePoolTypeEj)
VIDEO_HLE_OK(_ZN2nn5codec26UnregisterVp8DecoderBufferEPNS0_14Vp8DecoderTypeEj)
VIDEO_HLE_OK(_ZN2nn5codec15StartVp8DecoderEPNS0_14Vp8DecoderTypeE)
VIDEO_HLE_OK(_ZN2nn5codec14StopVp8DecoderEPNS0_14Vp8DecoderTypeE)
VIDEO_HLE_OK(_ZN2nn5codec15FlushVp8DecoderEPNS0_14Vp8DecoderTypeE)
VIDEO_HLE_OK(_ZN2nn5codec33GetVp8DecoderSubmissionReadyEventEPNS0_14Vp8DecoderTypeE)
VIDEO_HLE_OK(_ZN2nn5codec27SubmitVp8DecoderInputBufferEPmPNS0_14Vp8DecoderTypeEPKvmNS_8TimeSpanEb)
VIDEO_HLE_NO_OUT(_ZN2nn5codec29AcquireVp8DecoderOutputBufferEPjPNS_2gs16NativeSyncHandleEPNS0_14Vp8DecoderTypeE)
VIDEO_HLE_OK(_ZN2nn5codec29ReleaseVp8DecoderOutputBufferEPNS0_14Vp8DecoderTypeEjNS_2gs16NativeSyncHandleE)
VIDEO_HLE_OK(_ZN2nn5codec35GetVp8DecoderOutputBufferPropertiesEPtS1_S1_S1_PNS_8TimeSpanEPbPNS0_14Vp8DecoderTypeEj)

VIDEO_HLE_OK(_ZN2nn5codec36InitializeVp9DecoderByTransferMemoryEPNS0_14Vp9DecoderTypeEPvmmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatENS0_22VideoDecoderOutputModeE)
VIDEO_HLE_OK(_ZN2nn5codec34InitializeVp9DecoderByRemoteMemoryEPNS0_14Vp9DecoderTypeEmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatENS0_22VideoDecoderOutputModeE)
VIDEO_HLE_OK(_ZN2nn5codec18FinalizeVp9DecoderEPNS0_14Vp9DecoderTypeE)
VIDEO_HLE_OK(_ZN2nn5codec24RegisterVp9DecoderBufferEPNS0_14Vp9DecoderTypeEjPNS0_25VideoDecoderImagePoolTypeEj)
VIDEO_HLE_OK(_ZN2nn5codec26UnregisterVp9DecoderBufferEPNS0_14Vp9DecoderTypeEj)
VIDEO_HLE_OK(_ZN2nn5codec15StartVp9DecoderEPNS0_14Vp9DecoderTypeE)
VIDEO_HLE_OK(_ZN2nn5codec14StopVp9DecoderEPNS0_14Vp9DecoderTypeE)
VIDEO_HLE_OK(_ZN2nn5codec15FlushVp9DecoderEPNS0_14Vp9DecoderTypeE)
VIDEO_HLE_OK(_ZN2nn5codec33GetVp9DecoderSubmissionReadyEventEPNS0_14Vp9DecoderTypeE)
VIDEO_HLE_OK(_ZN2nn5codec27SubmitVp9DecoderInputBufferEPmPNS0_14Vp9DecoderTypeEPKvmNS_8TimeSpanEb)
VIDEO_HLE_OK(_ZN2nn5codec36SubmitEncryptedVp9DecoderInputBufferEPmPNS0_14Vp9DecoderTypeEPKNS0_18EncryptionPropertyEPKvmNS_8TimeSpanEb)
VIDEO_HLE_NO_OUT(_ZN2nn5codec29AcquireVp9DecoderOutputBufferEPjPNS_2gs16NativeSyncHandleEPNS0_14Vp9DecoderTypeE)
VIDEO_HLE_OK(_ZN2nn5codec29ReleaseVp9DecoderOutputBufferEPNS0_14Vp9DecoderTypeEjNS_2gs16NativeSyncHandleE)
VIDEO_HLE_OK(_ZN2nn5codec35GetVp9DecoderOutputBufferPropertiesEPtS1_S1_S1_PNS_8TimeSpanEPbPNS0_14Vp9DecoderTypeEj)
