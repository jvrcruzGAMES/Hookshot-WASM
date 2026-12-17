/* Emscripten Web Audio ring-buffer output for Hookshot (nn_audio.c).
   Implements both hos_sdl_audio_* (used by nn_audio.c when !_WIN32) and waveOut*
   so either path streams 48 kHz stereo PCM to the browser AudioWorklet. */
#include <windows.h>
#include <mmsystem.h>
#include "../host/hos.h"
#include "../host/hos_sdl.h"
#include <emscripten.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define WEB_AUDIO_RING_FRAMES 8192u

typedef struct {
    volatile uint32_t write_pos;
    volatile uint32_t read_pos;
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t capacity_frames;
    float volume;
    float samples[WEB_AUDIO_RING_FRAMES * 2];
} WebAudioRing;

static WebAudioRing audio_ring = {
    .write_pos = 0,
    .read_pos = 0,
    .sample_rate = 48000,
    .channels = 2,
    .capacity_frames = WEB_AUDIO_RING_FRAMES,
    .volume = 1.0f,
};

extern void web_js_notify_audio(void *ring_ptr);

EMSCRIPTEN_KEEPALIVE void *hookshot_web_audio_ptr(void) {
    return &audio_ring;
}

static void push_pcm_samples(const void *data, int bytes, int channels, int is_s16) {
    if (!data || bytes <= 0 || channels <= 0) return;
    const int frame_bytes = channels * (is_s16 ? 2 : 4);
    const uint32_t frames = (uint32_t)(bytes / frame_bytes);
    if (frames == 0) return;

    uint32_t w = __atomic_load_n(&audio_ring.write_pos, __ATOMIC_RELAXED);
    const uint32_t r = __atomic_load_n(&audio_ring.read_pos, __ATOMIC_ACQUIRE);
    const uint32_t free_frames = WEB_AUDIO_RING_FRAMES - (w - r);
    const uint32_t to_write = frames < free_frames ? frames : free_frames;

    for (uint32_t i = 0; i < to_write; i++) {
        const uint32_t idx = ((w + i) % WEB_AUDIO_RING_FRAMES) * 2u;
        float l = 0.0f, rch = 0.0f;
        if (is_s16) {
            const int16_t *s = (const int16_t *)data + i * channels;
            l = s[0] / 32768.0f;
            rch = (channels > 1 ? s[1] : s[0]) / 32768.0f;
        } else {
            const float *f = (const float *)data + i * channels;
            l = f[0];
            rch = channels > 1 ? f[1] : f[0];
        }
        audio_ring.samples[idx] = l * audio_ring.volume;
        audio_ring.samples[idx + 1] = rch * audio_ring.volume;
    }
    __atomic_store_n(&audio_ring.write_pos, w + to_write, __ATOMIC_RELEASE);
}

/* ---- hos_sdl_audio_* (used by nn_audio.c on non-Windows) ---- */
typedef struct {
    int freq;
    int channels;
    int s16;
    void (*pull)(void *user, uint8_t *out, int len);
    void *user;
    volatile int stop;
    pthread_t pt;
} WebSdlAudio;

static void *audio_pump_thread(void *p) {
    WebSdlAudio *a = (WebSdlAudio *)p;
    const int frames_per_tick = 240; /* 5 ms at 48 kHz */
    const int bytes_per_tick = frames_per_tick * a->channels * (a->s16 ? 2 : 4);
    uint8_t *buf = (uint8_t *)calloc(1, (size_t)bytes_per_tick);
    while (!__atomic_load_n(&a->stop, __ATOMIC_ACQUIRE)) {
        memset(buf, 0, (size_t)bytes_per_tick);
        if (a->pull) a->pull(a->user, buf, bytes_per_tick);
        push_pcm_samples(buf, bytes_per_tick, a->channels, a->s16);
        Sleep(5);
    }
    free(buf);
    return NULL;
}

void *hos_sdl_audio_open(unsigned device, int freq, int channels, int s16,
                         void (*pull)(void *user, uint8_t *out, int len), void *user) {
    (void)device;
    WebSdlAudio *a = (WebSdlAudio *)calloc(1, sizeof *a);
    a->freq = freq > 0 ? freq : 48000;
    a->channels = channels > 0 ? channels : 2;
    a->s16 = s16;
    a->pull = pull;
    a->user = user;
    audio_ring.sample_rate = (uint32_t)a->freq;
    audio_ring.channels = 2;
    web_js_notify_audio(&audio_ring);
    if (pthread_create(&a->pt, NULL, audio_pump_thread, a) != 0) {
        free(a);
        return NULL;
    }
    return a;
}

void hos_sdl_audio_close(void *audio) {
    WebSdlAudio *a = (WebSdlAudio *)audio;
    if (!a) return;
    __atomic_store_n(&a->stop, 1, __ATOMIC_RELEASE);
    pthread_join(a->pt, NULL);
    free(a);
}

int hos_sdl_audio_alive(void *audio) { return audio != NULL; }
int hos_sdl_audio_channels(void) { return 2; }
int hos_sdl_output_count(void) { return 1; }
int hos_sdl_output_info(int index, char *id, int id_cap, char *name, int name_cap) {
    if (index != 0) return 0;
    if (id && id_cap > 0) snprintf(id, (size_t)id_cap, "webaudio");
    if (name && name_cap > 0) snprintf(name, (size_t)name_cap, "Browser Web Audio");
    return 1;
}
int hos_sdl_output_resolve(const char *id) { (void)id; return 0; }
int hos_sdl_output_channels(int index) { return index == 0 ? 2 : 0; }

/* ---- waveOut* fallback ---- */
typedef struct {
    int channels;
    int s16;
} WebWaveOut;

UINT waveOutGetNumDevs(void) { return 1; }

MMRESULT waveOutOpen(HWAVEOUT *out, UINT device, const WAVEFORMATEX *f, DWORD_PTR cb, DWORD_PTR inst, DWORD flags) {
    (void)device, (void)cb, (void)inst, (void)flags;
    if (!out || !f) return MMSYSERR_ERROR;
    WebWaveOut *w = (WebWaveOut *)calloc(1, sizeof *w);
    w->channels = f->nChannels ? f->nChannels : 2;
    w->s16 = f->wBitsPerSample == 16;
    audio_ring.sample_rate = f->nSamplesPerSec ? f->nSamplesPerSec : 48000;
    *out = (HWAVEOUT)w;
    web_js_notify_audio(&audio_ring);
    return MMSYSERR_NOERROR;
}

MMRESULT waveOutPrepareHeader(HWAVEOUT w, WAVEHDR *h, UINT size) {
    (void)w, (void)size;
    if (h) h->dwFlags |= WHDR_PREPARED;
    return MMSYSERR_NOERROR;
}

MMRESULT waveOutUnprepareHeader(HWAVEOUT w, WAVEHDR *h, UINT size) {
    (void)w, (void)size;
    if (h) h->dwFlags &= ~(DWORD)WHDR_PREPARED;
    return MMSYSERR_NOERROR;
}

MMRESULT waveOutWrite(HWAVEOUT w, WAVEHDR *h, UINT size) {
    (void)size;
    WebWaveOut *wo = (WebWaveOut *)w;
    if (!wo || !h) return MMSYSERR_ERROR;
    push_pcm_samples(h->lpData, (int)h->dwBufferLength, wo->channels, wo->s16);
    h->dwFlags = (h->dwFlags & ~(DWORD)WHDR_INQUEUE) | WHDR_DONE;
    return MMSYSERR_NOERROR;
}

MMRESULT waveOutReset(HWAVEOUT w) { (void)w; return MMSYSERR_NOERROR; }

MMRESULT waveOutClose(HWAVEOUT w) {
    free(w);
    return MMSYSERR_NOERROR;
}

MMRESULT waveOutSetVolume(HWAVEOUT w, DWORD vol) {
    (void)w;
    audio_ring.volume = (float)(vol & 0xFFFFu) / 65535.0f;
    return MMSYSERR_NOERROR;
}
