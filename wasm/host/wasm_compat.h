/* Emscripten / WebAssembly compatibility intrinsics and forward declarations
   force-included for host C and WebGPU C++ translation units. */
#ifndef HOOKSHOT_WASM_COMPAT_H
#define HOOKSHOT_WASM_COMPAT_H

#ifdef __EMSCRIPTEN__
#include <stdint.h>
#include <emscripten/emscripten.h>

static inline uint64_t __hookshot_wasm_rdtsc(void) {
    /* Monotonic microsecond-derived counter compatible with host rdtsc diffs. */
    return (uint64_t)(emscripten_get_now() * 1000000.0);
}

#ifndef __builtin_ia32_rdtsc
#define __builtin_ia32_rdtsc() __hookshot_wasm_rdtsc()
#endif

#ifdef __cplusplus
extern "C" {
#endif
int rx_option(int id, int otherwise);
#ifdef __cplusplus
}
#endif
#endif /* __EMSCRIPTEN__ */

#endif /* HOOKSHOT_WASM_COMPAT_H */
