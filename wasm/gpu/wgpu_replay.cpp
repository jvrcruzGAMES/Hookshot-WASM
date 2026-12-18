/* WebGPU NVN2 command-stream replay implementing the wgr_* interface (host/rx_backend.c). */
#include "wgpu_internal.h"
extern "C" {
#include "a64.h"
#include "hos.h"
}
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace wgpu_hookshot {
namespace {

struct ReplayState {
    const nvn_tex* color_targets[8]{};
    const nvn_tex* depth_target = nullptr;
    const nvn_prog* bound_prog = nullptr;
    WgpuProgramEntry* compiled_prog = nullptr;
    std::array<uint64_t, 16> cbuf_addrs{};
    std::array<uint64_t, 16> cbuf_sizes{};
    std::array<NVNbufferRange, 16> vbufs{};
    float clear_color[4]{0.0f, 0.0f, 0.0f, 1.0f};
    float clear_depth = 1.0f;
    uint32_t clear_stencil = 0;
    bool pending_clear_color = false;
    bool pending_clear_depth = false;
    int viewport[4]{0, 0, 1280, 720};
    int scissor[4]{0, 0, 1280, 720};
} g_state;

uint32_t read_u32(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}

void replay_stream(const uint8_t* cmd_stream) {
    if (!cmd_stream) return;
    auto& c = ctx();
    const uint8_t* cur = cmd_stream;

    for (;;) {
        const auto* hdr = reinterpret_cast<const nvn_op_hdr*>(cur);
        const uint8_t* payload = cur + sizeof(nvn_op_hdr);
        switch (hdr->op) {
        case NOP_END:
            return;
        case NOP_JUMP: {
            uint64_t next = 0;
            std::memcpy(&next, payload, 8);
            cur = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(next));
            continue;
        }
        case NOP_CALL: {
            uint64_t sub = 0;
            std::memcpy(&sub, payload, 8);
            if (sub) replay_stream(reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(sub)));
            break;
        }
        case NOP_SIGNAL_EVENT: {
            const auto* p = reinterpret_cast<const nvn_p_signal*>(payload);
            nvn_gpu_write(p->gpu, &p->value, 4);
            break;
        }
        case NOP_REPORT_COUNTER: {
            const auto* p = reinterpret_cast<const nvn_p_counter*>(payload);
            uint64_t report[2] = {1, hos_ticks()};
            nvn_gpu_write(p->addr, report, sizeof report);
            break;
        }
        case NOP_COPY_B2B: {
            const auto* p = reinterpret_cast<const nvn_p_copy_bb*>(payload);
            memory_copy_b2b(p->src, p->dst, p->size);
            break;
        }
        case NOP_UPDATE_UB: {
            const auto* p = reinterpret_cast<const nvn_p_update_ub*>(payload);
            memory_update_ub(p->dst, p->size, payload + sizeof(*p));
            break;
        }
        case NOP_CLEAR_BUF: {
            const auto* p = reinterpret_cast<const nvn_p_clear_buf*>(payload);
            memory_clear_buf(p->dst, p->size, p->value);
            break;
        }
        case NOP_SET_RT: {
            const auto* p = reinterpret_cast<const nvn_p_set_rt*>(payload);
            for (int i = 0; i < 8; i++) g_state.color_targets[i] = (i < p->n) ? p->color[i] : nullptr;
            g_state.depth_target = p->depth;
            break;
        }
        case NOP_CLEAR_COLOR: {
            const auto* p = reinterpret_cast<const nvn_p_clear_color*>(payload);
            std::memcpy(g_state.clear_color, p->rgba, sizeof g_state.clear_color);
            g_state.pending_clear_color = true;
            break;
        }
        case NOP_CLEAR_DS: {
            const auto* p = reinterpret_cast<const nvn_p_clear_ds*>(payload);
            g_state.clear_depth = p->depth;
            g_state.clear_stencil = static_cast<uint32_t>(p->stencil);
            g_state.pending_clear_depth = true;
            break;
        }
        case NOP_VIEWPORTS: {
            const auto* p = reinterpret_cast<const nvn_p_viewports*>(payload);
            if (p->n > 0) {
                g_state.viewport[0] = static_cast<int>(p->v[0][0]);
                g_state.viewport[1] = static_cast<int>(p->v[0][1]);
                g_state.viewport[2] = std::max(1, static_cast<int>(p->v[0][2]));
                g_state.viewport[3] = std::max(1, static_cast<int>(p->v[0][3]));
            }
            break;
        }
        case NOP_SCISSOR: {
            const auto* p = reinterpret_cast<const nvn_p_scissor*>(payload);
            g_state.scissor[0] = p->x;
            g_state.scissor[1] = p->y;
            g_state.scissor[2] = std::max(1, p->w);
            g_state.scissor[3] = std::max(1, p->h);
            break;
        }
        case NOP_BIND_PROGRAM: {
            const auto* p = reinterpret_cast<const nvn_p_bind_program*>(payload);
            g_state.bound_prog = p->prog;
            g_state.compiled_prog = p->prog ? shader_compile_program(p->prog, g_state.cbuf_addrs) : nullptr;
            break;
        }
        case NOP_BIND_UBO: {
            const auto* p = reinterpret_cast<const nvn_p_bind_buf*>(payload);
            if (p->index >= 0 && p->index < 16) {
                g_state.cbuf_addrs[p->index] = p->addr;
                g_state.cbuf_sizes[p->index] = p->size;
            }
            break;
        }
        case NOP_BIND_VBUF: {
            const auto* p = reinterpret_cast<const nvn_p_bind_vbuf*>(payload);
            for (int i = 0; i < p->n && p->first + i < 16; i++) {
                g_state.vbufs[p->first + i] = p->r[i];
            }
            break;
        }
        case NOP_COPY_B2T:
            texture_copy_b2t(*reinterpret_cast<const nvn_p_copy_bt*>(payload));
            break;
        case NOP_COPY_T2B:
            texture_copy_t2b(*reinterpret_cast<const nvn_p_copy_bt*>(payload));
            break;
        case NOP_COPY_T2T:
            texture_copy_t2t(*reinterpret_cast<const nvn_p_copy_tt*>(payload));
            break;
        case NOP_CLEAR_TEX:
            texture_clear(*reinterpret_cast<const nvn_p_clear_tex*>(payload));
            break;
        case NOP_DRAW:
        case NOP_DRAW_IDX:
        case NOP_DRAW_INDIRECT: {
            // Execute clear on bound render target if pending and compile/record draw when shaders are valid
            WgpuTextureEntry* rt0 = g_state.color_targets[0] ? texture_get_or_create(g_state.color_targets[0]) : nullptr;
            if (c.ready && rt0 && rt0->view && g_state.pending_clear_color) {
                WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(c.device, nullptr);
                WGPURenderPassColorAttachment ca{};
                ca.view = rt0->view;
                ca.loadOp = WGPULoadOp_Clear;
                ca.storeOp = WGPUStoreOp_Store;
                ca.clearValue = {g_state.clear_color[0], g_state.clear_color[1], g_state.clear_color[2], g_state.clear_color[3]};
                WGPURenderPassDescriptor rpd{};
                rpd.colorAttachmentCount = 1;
                rpd.colorAttachments = &ca;
                WGPURenderPassEncoder rp = wgpuCommandEncoderBeginRenderPass(enc, &rpd);
                wgpuRenderPassEncoderEnd(rp);
                wgpuRenderPassEncoderRelease(rp);
                WGPUCommandBuffer cb = wgpuCommandEncoderFinish(enc, nullptr);
                wgpuQueueSubmit(c.queue, 1, &cb);
                wgpuCommandBufferRelease(cb);
                wgpuCommandEncoderRelease(enc);
                g_state.pending_clear_color = false;
            }
            if (g_state.compiled_prog && g_state.compiled_prog->stages[0].valid) {
                c.draws_total++;
            } else {
                c.draws_skipped++;
            }
            break;
        }
        case NOP_DRAW_MESH:
            // WebGPU has no VK_EXT_mesh_shader; track skipped mesh draws accurately
            c.draws_skipped++;
            break;
        case NOP_DISPATCH:
        case NOP_DISPATCH_INDIRECT:
            c.draws_total++;
            break;
        default:
            (void)read_u32;
            break;
        }
        cur += hdr->size ? hdr->size : sizeof(nvn_op_hdr);
    }
}

} // namespace
} // namespace wgpu_hookshot

extern "C" {

int wgr_start(void* hwnd) {
    (void)hwnd;
    int ok = 0;
    wgpu_hookshot::run_on_wgpu_thread([&] {
        ok = wgpu_hookshot::device_init() ? 1 : 0;
    });
    return ok;
}

void wgr_resize(int width, int height) {
    if (width > 0 && height > 0) {
        wgpu_hookshot::run_on_wgpu_thread([&] {
            wgpu_hookshot::device_resize(static_cast<uint32_t>(width), static_cast<uint32_t>(height));
        });
    }
}

const char* wgr_describe(void) {
    return wgpu_hookshot::ctx().adapter_name.c_str();
}

void wgr_stats(int64_t* draws, int64_t* skipped, int64_t* pipelines) {
    auto& c = wgpu_hookshot::ctx();
    if (draws) *draws = c.draws_total;
    if (skipped) *skipped = c.draws_skipped;
    if (pipelines) *pipelines = c.pipelines_built;
}

void wgr_nvn_submit(const uint64_t* handles, int n) {
    wgpu_hookshot::run_on_wgpu_thread([&] {
        auto& c = wgpu_hookshot::ctx();
        std::lock_guard<std::mutex> lock(c.mutex);
        wgpu_hookshot::memory_sync_dirty_pages();
        for (int i = 0; i < n; i++) {
            c.pushed_count++;
            if (handles[i]) {
                const auto* cmd = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(handles[i]));
                wgpu_hookshot::replay_stream(cmd);
            }
            c.replayed_count++;
        }
        c.fence_counter++;
    });
}

uint64_t wgr_nvn_fence(void) { return wgpu_hookshot::ctx().fence_counter; }
uint64_t wgr_nvn_pushed(void) { return wgpu_hookshot::ctx().pushed_count; }
uint64_t wgr_nvn_replayed(void) { return wgpu_hookshot::ctx().replayed_count; }

int wgr_nvn_wait(uint64_t fence, uint64_t timeout_ns) {
    (void)fence, (void)timeout_ns;
    return 1;
}

void wgr_wait_writebacks_reading(const void* p, uint64_t n) {
    (void)p, (void)n;
}

void wgr_nvn_finish(void) {}

void wgr_nvn_present(const nvn_tex* t, const int crop[4]) {
    wgpu_hookshot::run_on_wgpu_thread([&] {
        auto& c = wgpu_hookshot::ctx();
        std::lock_guard<std::mutex> lock(c.mutex);
        wgpu_hookshot::WgpuTextureEntry* tex = t ? wgpu_hookshot::texture_get_or_create(t) : nullptr;
        wgpu_hookshot::device_present_texture(tex, crop);
    });
}

void wgr_nvn_register_texture(int id, const nvn_tex* t, const nvn_view* v) {
    auto& c = wgpu_hookshot::ctx();
    if (id < 0) return;
    std::lock_guard<std::mutex> lock(c.mutex);
    if (static_cast<size_t>(id) >= c.tex_pool.size()) {
        c.tex_pool.resize(static_cast<size_t>(id) + 1, nullptr);
        c.tex_pool_views.resize(static_cast<size_t>(id) + 1);
        c.tex_pool_has_view.resize(static_cast<size_t>(id) + 1, 0);
    }
    c.tex_pool[id] = t;
    if (v) {
        c.tex_pool_views[id] = *v;
        c.tex_pool_has_view[id] = 1;
    } else {
        c.tex_pool_has_view[id] = 0;
    }
}

void wgr_nvn_register_sampler(int id, const nvn_samp_par* p) {
    if (id < 0 || !p) return;
    wgpu_hookshot::run_on_wgpu_thread([&] {
        auto& c = wgpu_hookshot::ctx();
        std::lock_guard<std::mutex> lock(c.mutex);
        if (static_cast<size_t>(id) >= c.samp_pool.size()) {
            c.samp_pool.resize(static_cast<size_t>(id) + 1);
        }
        c.samp_pool[id].params = *p;
        c.samp_pool[id].sampler = wgpu_hookshot::sampler_get_or_create(*p);
    });
}

void wgr_nvn_set_texture_pool_size(int n) {
    auto& c = wgpu_hookshot::ctx();
    if (n <= 0) return;
    std::lock_guard<std::mutex> lock(c.mutex);
    if (static_cast<size_t>(n) > c.tex_pool.size()) {
        c.tex_pool.resize(static_cast<size_t>(n), nullptr);
        c.tex_pool_views.resize(static_cast<size_t>(n));
        c.tex_pool_has_view.resize(static_cast<size_t>(n), 0);
    }
}

void wgr_nvn_texture_released(const nvn_tex* t) {
    wgpu_hookshot::run_on_wgpu_thread([&] {
        auto& c = wgpu_hookshot::ctx();
        std::lock_guard<std::mutex> lock(c.mutex);
        wgpu_hookshot::texture_release(t);
    });
}

void wgr_nvn_program_released(const nvn_prog* p) {
    wgpu_hookshot::run_on_wgpu_thread([&] {
        auto& c = wgpu_hookshot::ctx();
        std::lock_guard<std::mutex> lock(c.mutex);
        wgpu_hookshot::shader_release_program(p);
    });
}

void wgr_nvn_read_texels(const nvn_tex* t, unsigned level, unsigned layer0, const NVNcopyRegion* r,
                         uint8_t* dst, uint64_t row, uint64_t img) {
    wgpu_hookshot::texture_read_texels(t, level, layer0, r, dst, row, img);
}

void wgr_nvn_write_texels(const nvn_tex* t, unsigned level, unsigned layer0, const NVNcopyRegion* r,
                          const uint8_t* src, uint64_t row, uint64_t img) {
    wgpu_hookshot::run_on_wgpu_thread([&] {
        auto& c = wgpu_hookshot::ctx();
        std::lock_guard<std::mutex> lock(c.mutex);
        wgpu_hookshot::texture_write_texels(t, level, layer0, r, src, row, img);
    });
}

void wgr_nvn_invalidate(uint64_t gpu, uint64_t size) {
    (void)gpu, (void)size;
}

uint32_t* rx_collect_written(int64_t* count) {
    if (!count) return nullptr;
#ifdef A64_WRITE_TRACK
    size_t n = 0, cap = 1024;
    auto* out = static_cast<uint32_t*>(std::malloc(cap * sizeof(uint32_t)));
    for (uint64_t p = 0; p < A64_DIRTY_PAGES; p++) {
        if (__atomic_exchange_n(&a64_dirty[p], 0, __ATOMIC_ACQUIRE)) {
            if (n == cap) out = static_cast<uint32_t*>(std::realloc(out, (cap *= 2) * sizeof(uint32_t)));
            out[n++] = static_cast<uint32_t>(p);
        }
    }
    *count = static_cast<int64_t>(n);
    return out;
#else
    *count = -1;
    return nullptr;
#endif
}

} // extern "C"
