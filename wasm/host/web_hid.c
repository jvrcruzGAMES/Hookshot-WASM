/* Emscripten HID shim: shared atomic browser keyboard, mouse, pointer lock, and Gamepad API input. */
#include <windows.h>
#include <xinput.h>
#include "../host/hos.h"
#include "../gpu/vk/vk_api.h"
#include <emscripten.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    uint8_t keys[256];       /* Windows VK_* state: 1 if down */
    int32_t mouse_dx;        /* accumulated relative pointer movement */
    int32_t mouse_dy;
    int32_t mouse_captured;  /* 1 when browser pointer lock is active */
    int32_t ptr_x;           /* free cursor in canvas pixels */
    int32_t ptr_y;
    int32_t ptr_w;
    int32_t ptr_h;
    uint32_t ptr_held;       /* HOS_MOUSE_* bitmask */
    uint32_t ptr_pressed;    /* edge-triggered bitmask */
    int32_t ptr_wheel;       /* wheel notches */
    int32_t ptr_valid;       /* 1 if cursor is inside canvas & unlocked */
    uint32_t pad_connected;
    uint32_t pad_buttons;    /* XINPUT_GAMEPAD_* bitmask */
    int32_t pad_lt;          /* 0..255 */
    int32_t pad_rt;          /* 0..255 */
    int32_t pad_lx;          /* -32767..32767 */
    int32_t pad_ly;
    int32_t pad_rx;
    int32_t pad_ry;
    float gyro[3];           /* rad/s */
    float accel[3];          /* m/s^2 */
    uint32_t has_gyro;
} WebInputState;

static WebInputState web_input;

EMSCRIPTEN_KEEPALIVE void *hookshot_web_input_ptr(void) {
    return &web_input;
}

SHORT GetAsyncKeyState(int vk) {
    if (vk < 0 || vk >= 256) return 0;
    return __atomic_load_n(&web_input.keys[vk], __ATOMIC_RELAXED) ? (SHORT)0x8000 : 0;
}

SHORT GetKeyState(int vk) { return GetAsyncKeyState(vk); }

int hos_key_down(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

int hos_mouse_take(int32_t *dx, int32_t *dy) {
    if (dx) *dx = __atomic_exchange_n(&web_input.mouse_dx, 0, __ATOMIC_ACQ_REL);
    if (dy) *dy = __atomic_exchange_n(&web_input.mouse_dy, 0, __ATOMIC_ACQ_REL);
    return __atomic_load_n(&web_input.mouse_captured, __ATOMIC_RELAXED) ? 1 : 0;
}

void hos_mouse_give_back(int32_t dx, int32_t dy) {
    __atomic_fetch_add(&web_input.mouse_dx, dx, __ATOMIC_RELAXED);
    __atomic_fetch_add(&web_input.mouse_dy, dy, __ATOMIC_RELAXED);
}

int hos_mouse_test_on(void) { return 0; }
int hos_mouse_in_game_menu(void) { return 0; }

int hos_mouse_pointer(MkwVkPointer *out) {
    if (!out) return 0;
    memset(out, 0, sizeof *out);
    out->x = __atomic_load_n(&web_input.ptr_x, __ATOMIC_RELAXED);
    out->y = __atomic_load_n(&web_input.ptr_y, __ATOMIC_RELAXED);
    out->width = __atomic_load_n(&web_input.ptr_w, __ATOMIC_RELAXED);
    out->height = __atomic_load_n(&web_input.ptr_h, __ATOMIC_RELAXED);
    out->held = __atomic_load_n(&web_input.ptr_held, __ATOMIC_RELAXED);
    out->pressed = __atomic_exchange_n(&web_input.ptr_pressed, 0, __ATOMIC_ACQ_REL);
    out->wheel = __atomic_exchange_n(&web_input.ptr_wheel, 0, __ATOMIC_ACQ_REL);
    return __atomic_load_n(&web_input.ptr_valid, __ATOMIC_RELAXED) &&
           !__atomic_load_n(&web_input.mouse_captured, __ATOMIC_RELAXED);
}

DWORD XInputGetState(DWORD user, XINPUT_STATE *s) {
    if (user != 0 || !s) return ERROR_DEVICE_NOT_CONNECTED;
    if (!__atomic_load_n(&web_input.pad_connected, __ATOMIC_RELAXED)) return ERROR_DEVICE_NOT_CONNECTED;
    static DWORD pkt = 1;
    s->dwPacketNumber = pkt++;
    s->Gamepad.wButtons = (WORD)__atomic_load_n(&web_input.pad_buttons, __ATOMIC_RELAXED);
    s->Gamepad.bLeftTrigger = (BYTE)__atomic_load_n(&web_input.pad_lt, __ATOMIC_RELAXED);
    s->Gamepad.bRightTrigger = (BYTE)__atomic_load_n(&web_input.pad_rt, __ATOMIC_RELAXED);
    s->Gamepad.sThumbLX = (SHORT)__atomic_load_n(&web_input.pad_lx, __ATOMIC_RELAXED);
    s->Gamepad.sThumbLY = (SHORT)__atomic_load_n(&web_input.pad_ly, __ATOMIC_RELAXED);
    s->Gamepad.sThumbRX = (SHORT)__atomic_load_n(&web_input.pad_rx, __ATOMIC_RELAXED);
    s->Gamepad.sThumbRY = (SHORT)__atomic_load_n(&web_input.pad_ry, __ATOMIC_RELAXED);
    return ERROR_SUCCESS;
}

DWORD XInputSetState(DWORD user, XINPUT_VIBRATION *v) {
    (void)user, (void)v;
    return __atomic_load_n(&web_input.pad_connected, __ATOMIC_RELAXED) ? ERROR_SUCCESS : ERROR_DEVICE_NOT_CONNECTED;
}

/* ---- SDL gamepad / gyro hooks expected by host/nn_hid.c & rx_backend.c ---- */
void hos_sdl_pads_pump(void) {}
void hos_sdl_pads_init(void) {}
int hos_sdl_pads_count(void) { return __atomic_load_n(&web_input.pad_connected, __ATOMIC_RELAXED) ? 1 : 0; }
int hos_sdl_pads_state(uint64_t *buttons, int32_t stick[4]) {
    if (!__atomic_load_n(&web_input.pad_connected, __ATOMIC_RELAXED)) return 0;
    if (buttons) *buttons = 0;
    if (stick) memset(stick, 0, sizeof(int32_t) * 4);
    return 1;
}
void hos_sdl_pads_rumble(uint16_t lo, uint16_t hi) { (void)lo, (void)hi; }
void hos_sdl_pads_hd_rumble(int side, float amp_lo, float freq_lo, float amp_hi, float freq_hi) {
    (void)side, (void)amp_lo, (void)freq_lo, (void)amp_hi, (void)freq_hi;
}
int hos_sdl_gyro_status(void) {
    if (!__atomic_load_n(&web_input.pad_connected, __ATOMIC_RELAXED)) return 0;
    return __atomic_load_n(&web_input.has_gyro, __ATOMIC_RELAXED) ? 2 : 1;
}
void hos_sdl_rumble_test(void) {}
int hos_sdl_motion_read(float gyro[3], float accel[3]) {
    if (!__atomic_load_n(&web_input.has_gyro, __ATOMIC_RELAXED)) return 0;
    if (gyro) memcpy(gyro, web_input.gyro, sizeof(float) * 3);
    if (accel) memcpy(accel, web_input.accel, sizeof(float) * 3);
    return 1;
}
int hos_sdl_pad_prompt_face(void) { return -1; }
const char *hos_sdl_pad_name_first(void) {
    return __atomic_load_n(&web_input.pad_connected, __ATOMIC_RELAXED) ? "Browser Gamepad" : "";
}
