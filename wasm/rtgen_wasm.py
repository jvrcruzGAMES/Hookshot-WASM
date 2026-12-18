"""Generate WASM-configured a64.h and a64_rt.c from third_party/a64-kit/rt/.

Uses A64_MEM_ZERO (guest address == wasm linear memory address),
A64_WRITE_TRACK (4 MB dirty-page bitmap for 16 GiB), A64_NO_SITE_CACHE,
WASM-safe thread-local lookup cache, and inline setjmp macro for
Emscripten's -sSUPPORT_LONGJMP=wasm.
"""

from __future__ import annotations

import os
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
KIT_RT = ROOT / "third_party" / "a64-kit" / "rt"

POLL_DECL = r"""
void a64_poll(Ctx *A64_NOESC c);
void a64_poll_cur(void);
#if defined(A64_POLLING) && defined(A64_POLL_CTX)
#define A64_POLL(c) do { if (__builtin_expect(__atomic_load_n(&(c)->poll, __ATOMIC_RELAXED) != 0, 0)) a64_poll(c); } while (0)
#elif defined(A64_POLLING)
#define A64_POLL(c) do { if (__builtin_expect(__atomic_load_n(&(c)->poll, __ATOMIC_RELAXED) != 0, 0)) { \
    __atomic_store_n(&(c)->poll, 0, __ATOMIC_RELAXED); a64_poll_cur(); } } while (0)
#else
#define A64_POLL(c) ((void)0)
#endif"""

ADDR64_WASM = r"""#ifndef A64_ADDR64
#define A64_ADDR64 1
#endif
#if A64_ADDR64
#define A64_PTR(a) (A64_MEM + (uint64_t)(a))
#else
#define A64_PTR(a) (A64_MEM + (uint32_t)(a))
#endif
#define A64_DIRTY_PAGES (1ull << 22)
#define A64_DIRTY_AT(a) (((uint64_t)(a) >> 12) & (A64_DIRTY_PAGES - 1))"""

MARK_OLD = """#elif defined(A64_WRITE_TRACK)
extern uint8_t a64_dirty[1u << 20];
#define A64_MARK(a, n) (a64_dirty[(uint32_t)(a) >> 12] = 1, a64_dirty[(uint32_t)((a) + (n) - 1) >> 12] = 1)"""

MARK_NEW = """#elif defined(A64_WRITE_TRACK)
extern uint8_t a64_dirty[A64_DIRTY_PAGES];
#define A64_MARK(a, n) (__atomic_store_n(&a64_dirty[A64_DIRTY_AT(a)], 1, __ATOMIC_RELEASE), \\
                        __atomic_store_n(&a64_dirty[A64_DIRTY_AT((a) + (n) - 1)], 1, __ATOMIC_RELEASE))"""

SETJMP_OLD = "void **recomp_sj_push(Ctx *A64_NOESC c, uint64_t r0, uint64_t r1, uint64_t r2, uint64_t r3);"
SETJMP_NEW = """#ifdef __EMSCRIPTEN__
#include <setjmp.h>
extern __inline__ __attribute__((__gnu_inline__, __always_inline__, returns_twice)) int recomp_sj_setjmp(void **buf) {
    return setjmp(*(jmp_buf *)(void *)buf);
}
#endif
void **recomp_sj_push(Ctx *A64_NOESC c, uint64_t r0, uint64_t r1, uint64_t r2, uint64_t r3);"""

RET_MISMATCH = (
    "void a64_ret_mismatch(Ctx *A64_NOESC c, uint64_t pc);         "
    "/* RET to something other than the caller (debug builds) */"
)
THREAD_LINE = "    void *thread;               /* the OS layer's thread object */\n} GuestContext;"

LOOKUP_OLD = """static uint64_t lookup_cache[1 << 18];
#define A64_NO_FN 0x7FFFFFFF   /* a cached slot's offset when the address has no lifted function */"""

LOOKUP_FN_OLD = """A64Fn a64_lookup(uint64_t addr) {
    if (addr >> 32 || !addr) return NULL;
    uint32_t a = (uint32_t)addr, lo = 0, hi = a64_fn_count;
    uint64_t *slot = &lookup_cache[(a >> 2 ^ a >> 20) & 0x3FFFF];
    const uint64_t e = __atomic_load_n(slot, __ATOMIC_RELAXED);
    const intptr_t anchor = (intptr_t)&a64_lookup;
    if ((uint32_t)(e >> 32) == a) return (int32_t)(uint32_t)e == A64_NO_FN ? NULL : (A64Fn)(anchor + (int32_t)(uint32_t)e);
    while (lo < hi) {
        uint32_t mid = (lo + hi) >> 1;
        if (a64_fn_addr[mid] < a) lo = mid + 1;
        else hi = mid;
    }
    if (lo < a64_fn_count && a64_fn_addr[lo] == a) {
        const intptr_t delta = (intptr_t)a64_fn_ptr[lo] - anchor;
        if (delta == (int32_t)delta) __atomic_store_n(slot, (uint64_t)a << 32 | (uint32_t)(int32_t)delta, __ATOMIC_RELAXED);
        return a64_fn_ptr[lo];
    }
    A64Fn h = a64_lookup_host(addr);
    if (h) {
        const intptr_t delta = (intptr_t)h - anchor;
        if (delta == (int32_t)delta && (int32_t)delta != A64_NO_FN)
            __atomic_store_n(slot, (uint64_t)a << 32 | (uint32_t)(int32_t)delta, __ATOMIC_RELAXED);
        return h;
    }
    /* (remembered too: calls into the OS layer's other host calls searched the whole table each time) */
    __atomic_store_n(slot, (uint64_t)a << 32 | (uint32_t)A64_NO_FN, __ATOMIC_RELAXED);
    return NULL;
}"""

LOOKUP_NEW = """static _Thread_local struct { uint32_t addr; int valid; A64Fn fn; } tls_lookup_cache[4096];"""

LOOKUP_FN_NEW = """A64Fn a64_lookup(uint64_t addr) {
    if (addr >> 32 || !addr) return NULL;
    uint32_t a = (uint32_t)addr, lo = 0, hi = a64_fn_count;
    const uint32_t ix = (a >> 2 ^ a >> 14) & 4095u;
    if (tls_lookup_cache[ix].valid && tls_lookup_cache[ix].addr == a) {
        return tls_lookup_cache[ix].fn;
    }
    while (lo < hi) {
        uint32_t mid = (lo + hi) >> 1;
        if (a64_fn_addr[mid] < a) lo = mid + 1;
        else hi = mid;
    }
    A64Fn res = NULL;
    if (lo < a64_fn_count && a64_fn_addr[lo] == a) {
        res = a64_fn_ptr[lo];
    } else {
        res = a64_lookup_host(addr);
    }
    tls_lookup_cache[ix].addr = a;
    tls_lookup_cache[ix].fn = res;
    tls_lookup_cache[ix].valid = 1;
    return res;
}"""

SUBS = {
    "a64.h": [
        (
            "#include <string.h>",
            "#include <string.h>\n#ifdef __cplusplus\nextern \"C\" {\n#endif",
        ),
        (
            "#define A64_INLINE static inline __attribute__((always_inline))",
            "#ifdef __cplusplus\n#define A64_INLINE inline __attribute__((always_inline))\n#else\n#define A64_INLINE static inline __attribute__((always_inline))\n#endif",
        ),
        (
            THREAD_LINE,
            THREAD_LINE.replace(
                "\n} GuestContext;",
                "\n    uint32_t poll;\n} GuestContext;",
            ),
        ),
        (RET_MISMATCH, RET_MISMATCH + POLL_DECL),
        ("#define A64_PTR(a) (A64_MEM + (uint32_t)(a))", ADDR64_WASM),
        (MARK_OLD, MARK_NEW),
        (SETJMP_OLD, SETJMP_NEW),
        (
            "#define recomp_clrex a64_i_clrex\n#define recomp_barrier a64_i_barrier\n#endif\n#endif",
            "#define recomp_clrex a64_i_clrex\n#define recomp_barrier a64_i_barrier\n#endif\n#ifdef __cplusplus\n}\n#endif\n#endif",
        ),
    ],
    "a64_rt.c": [
        (LOOKUP_OLD, LOOKUP_NEW),
        (LOOKUP_FN_OLD, LOOKUP_FN_NEW),
        ("uint8_t a64_dirty[1u << 20];", "uint8_t a64_dirty[A64_DIRTY_PAGES];"),
    ],
}


def generate(out_dir: str | Path) -> Path:
    """Write WASM-adapted a64.h and a64_rt.c into out_dir."""
    out = Path(out_dir)
    out.mkdir(parents=True, exist_ok=True)
    for name, pairs in SUBS.items():
        text = (KIT_RT / name).read_text(encoding="utf-8")
        for old, new in pairs:
            cnt = text.count(old)
            if cnt != 1:
                raise RuntimeError(f"rtgen_wasm: expected 1 match for {old[:48]!r} in {name}, got {cnt}")
            text = text.replace(old, new)
        header = f"/* Generated by wasm/rtgen_wasm.py from a64-kit rt/{name}. Do not edit. */\n"
        (out / name).write_text(header + text, encoding="utf-8", newline="\n")
    return out
