#pragma once

#include <array>
#include <cstdint>
#include <mutex>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include <webgpu/webgpu.h>
#include "rx_nvn.h"

namespace wgpu_hookshot {

struct WgpuTextureEntry {
    WGPUTexture texture = nullptr;
    WGPUTextureView view = nullptr;
    WGPUTextureFormat format = WGPUTextureFormat_RGBA8Unorm;
    nvn_texdesc desc{};
    nvn_texlayout layout{};
    uint64_t gpu_addr = 0;
    uint64_t serial = 0;
    uint64_t size_bytes = 0;
};

struct WgpuSamplerEntry {
    WGPUSampler sampler = nullptr;
    nvn_samp_par params{};
};

struct WgpuShaderModuleEntry {
    uint64_t key = 0;
    int stage = 0;
    WGPUShaderModule module = nullptr;
    std::string wgsl;
    std::array<uint32_t, 3> workgroup_size{1, 1, 1};
    std::vector<uint32_t> cbuf_bindings;
    std::vector<uint32_t> ssbo_bindings;
    std::vector<uint32_t> tex_bindings;
    std::vector<uint32_t> img_bindings;
    bool valid = false;
};

struct WgpuProgramEntry {
    uint64_t serial = 0;
    WgpuShaderModuleEntry stages[6]{};
};

struct WgpuContext {
    std::mutex mutex;
    WGPUInstance instance = nullptr;
    WGPUAdapter adapter = nullptr;
    WGPUDevice device = nullptr;
    WGPUQueue queue = nullptr;
    WGPUSurface surface = nullptr;
    WGPUTextureFormat surface_format = WGPUTextureFormat_BGRA8Unorm;
    uint32_t canvas_w = 1280;
    uint32_t canvas_h = 720;
    bool surface_configured = false;
    bool ready = false;

    // Present blit pipeline
    WGPURenderPipeline present_pipeline = nullptr;
    WGPUBindGroupLayout present_bgl = nullptr;
    WGPUSampler present_sampler = nullptr;
    WGPUBuffer present_ubo = nullptr;

    // Upload scratch / dynamic uniform ring
    WGPUBuffer ubo_ring = nullptr;
    uint64_t ubo_ring_size = 4ull << 20;
    uint64_t ubo_ring_offset = 0;

    // Default fallback 1x1 texture & empty buffer
    WGPUTexture fallback_tex = nullptr;
    WGPUTextureView fallback_view = nullptr;
    WGPUSampler fallback_sampler = nullptr;
    WGPUBuffer fallback_buf = nullptr;

    // Registered descriptors
    std::vector<const nvn_tex*> tex_pool;
    std::vector<nvn_view> tex_pool_views;
    std::vector<uint8_t> tex_pool_has_view;
    std::vector<WgpuSamplerEntry> samp_pool;

    // GPU resource caches
    std::unordered_map<uint64_t, WGPUBuffer> pool_buffers;
    std::unordered_map<uint64_t, uint64_t> pool_sizes;
    std::unordered_map<uint64_t, WgpuTextureEntry> textures;
    std::unordered_map<uint64_t, WgpuProgramEntry> programs;
    std::unordered_map<uint64_t, WGPURenderPipeline> render_pipelines;
    std::unordered_map<uint64_t, WGPUComputePipeline> compute_pipelines;

    // Counters
    uint64_t fence_counter = 0;
    uint64_t pushed_count = 0;
    uint64_t replayed_count = 0;
    int64_t draws_total = 0;
    int64_t draws_skipped = 0;
    int64_t pipelines_built = 0;
    std::string adapter_name = "WebGPU";
};

WgpuContext& ctx();
void run_on_wgpu_thread(void (*fn)(void*), void* arg);

template <typename F>
void run_on_wgpu_thread(F&& fn) {
    auto* f = &fn;
    run_on_wgpu_thread([](void* p) { (*static_cast<std::remove_reference_t<F>*>(p))(); }, f);
}

// Device & swapchain
bool device_init();
void device_resize(uint32_t w, uint32_t h);
void device_present_texture(WgpuTextureEntry* tex, const int crop[4]);

// Memory & dirty tracking
WGPUBuffer memory_get_or_create_buffer(uint64_t gpu_addr, uint64_t min_size);
void memory_sync_dirty_pages();
uint64_t memory_upload_dynamic(const void* data, uint64_t size, WGPUBuffer* out_buf);
void memory_copy_b2b(uint64_t src, uint64_t dst, uint64_t size);
void memory_clear_buf(uint64_t dst, uint64_t size, uint32_t value);
void memory_update_ub(uint64_t dst, uint64_t size, const void* data);

// Textures & samplers
WGPUTextureFormat nvn_to_wgpu_format(int nvn_fmt);
WgpuTextureEntry* texture_get_or_create(const nvn_tex* t);
void texture_release(const nvn_tex* t);
WGPUSampler sampler_get_or_create(const nvn_samp_par& p);
void texture_copy_b2t(const nvn_p_copy_bt& op);
void texture_copy_t2b(const nvn_p_copy_bt& op);
void texture_copy_t2t(const nvn_p_copy_tt& op);
void texture_clear(const nvn_p_clear_tex& op);
void texture_read_texels(const nvn_tex* t, unsigned level, unsigned layer0, const NVNcopyRegion* r,
                         uint8_t* dst, uint64_t row, uint64_t img);
void texture_write_texels(const nvn_tex* t, unsigned level, unsigned layer0, const NVNcopyRegion* r,
                          const uint8_t* src, uint64_t row, uint64_t img);

// Shaders (Ampere -> Maxwell -> IR -> WGSL)
WgpuProgramEntry* shader_compile_program(const nvn_prog* prog, const std::array<uint64_t, 16>& cbuf_addrs);
void shader_release_program(const nvn_prog* prog);

} // namespace wgpu_hookshot
