#include "wgpu_internal.h"
#include "a64.h"
#include "../host/hos.h"
#include <algorithm>
#include <cstring>
#include <vector>

namespace wgpu_hookshot {

namespace {

uint64_t align_up(uint64_t v, uint64_t a) {
    return (v + a - 1) & ~(a - 1);
}

} // namespace

WGPUBuffer memory_get_or_create_buffer(uint64_t gpu_addr, uint64_t min_size) {
    auto& c = ctx();
    if (!c.ready || !gpu_addr) return c.fallback_buf;

    // Look up by pool range or exact address
    uint64_t pools[128][2]{};
    const int npools = nvn_gpu_pools(pools, 128);
    uint64_t base = gpu_addr;
    uint64_t size = align_up(std::max<uint64_t>(min_size, 4096), 256);

    for (int i = 0; i < npools; i++) {
        const uint64_t p_lo = pools[i][0];
        const uint64_t p_hi = p_lo + pools[i][1];
        if (gpu_addr >= p_lo && gpu_addr < p_hi) {
            base = p_lo;
            size = std::max<uint64_t>(pools[i][1], align_up(min_size, 256));
            break;
        }
    }

    auto it = c.pool_buffers.find(base);
    if (it != c.pool_buffers.end()) {
        return it->second;
    }

    WGPUBufferDescriptor bd{};
    bd.usage = WGPUBufferUsage_Uniform | WGPUBufferUsage_Storage | WGPUBufferUsage_Vertex |
               WGPUBufferUsage_Index | WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst;
    bd.size = align_up(size, 256);
    WGPUBuffer buf = wgpuDeviceCreateBuffer(c.device, &bd);
    if (!buf) return c.fallback_buf;

    // Seed initial contents from guest memory
    const uint64_t guest = nvn_gpu_guest(base);
    if (guest) {
        const uint8_t* ptr = nvn_gpu_host(base);
        if (ptr) {
            const uint64_t copy_sz = std::min<uint64_t>(bd.size, nvn_gpu_contiguous(base, bd.size));
            if (copy_sz > 0) {
                wgpuQueueWriteBuffer(c.queue, buf, 0, ptr, copy_sz & ~3ULL);
            }
        }
    }
    c.pool_buffers[base] = buf;
    return buf;
}

void memory_sync_dirty_pages() {
    auto& c = ctx();
    if (!c.ready) return;

    uint64_t pools[128][2]{};
    const int npools = nvn_gpu_pools(pools, 128);
    for (int i = 0; i < npools; i++) {
        const uint64_t gpu_lo = pools[i][0];
        const uint64_t sz = pools[i][1];
        const uint64_t guest_lo = nvn_gpu_guest(gpu_lo);
        if (!guest_lo || !sz) continue;

        auto it = c.pool_buffers.find(gpu_lo);
        if (it == c.pool_buffers.end()) continue;
        WGPUBuffer buf = it->second;

#ifdef A64_WRITE_TRACK
        const uint64_t p0 = guest_lo >> 12;
        const uint64_t p1 = std::min<uint64_t>((guest_lo + sz + 4095ULL) >> 12, A64_DIRTY_PAGES);
        for (uint64_t p = p0; p < p1; p++) {
            if (__atomic_exchange_n(&a64_dirty[p], 0, __ATOMIC_ACQUIRE)) {
                const uint64_t page_guest = p << 12;
                const uint64_t off = page_guest - guest_lo;
                const uint64_t len = std::min<uint64_t>(4096ULL, sz - off);
                if (len >= 4) {
                    wgpuQueueWriteBuffer(c.queue, buf, off, A64_PTR(page_guest), len & ~3ULL);
                }
            }
        }
#endif
    }
}

uint64_t memory_upload_dynamic(const void* data, uint64_t size, WGPUBuffer* out_buf) {
    auto& c = ctx();
    const uint64_t aligned = align_up(std::max<uint64_t>(size, 16), 256);
    if (c.ubo_ring_offset + aligned > c.ubo_ring_size) {
        c.ubo_ring_offset = 0;
    }
    const uint64_t off = c.ubo_ring_offset;
    c.ubo_ring_offset += aligned;
    if (data && size > 0) {
        wgpuQueueWriteBuffer(c.queue, c.ubo_ring, off, data, align_up(size, 4));
    }
    if (out_buf) *out_buf = c.ubo_ring;
    return off;
}

void memory_copy_b2b(uint64_t src, uint64_t dst, uint64_t size) {
    if (!size) return;
    std::vector<uint8_t> tmp(size);
    if (nvn_gpu_read(src, tmp.data(), size)) {
        nvn_gpu_write(dst, tmp.data(), size);
    }
    auto& c = ctx();
    if (!c.ready) return;
    WGPUBuffer dst_buf = memory_get_or_create_buffer(dst, size);
    if (dst_buf && dst_buf != c.fallback_buf) {
        wgpuQueueWriteBuffer(c.queue, dst_buf, 0, tmp.data(), align_up(size, 4));
    }
}

void memory_clear_buf(uint64_t dst, uint64_t size, uint32_t value) {
    if (!size) return;
    std::vector<uint32_t> fill((size + 3) / 4, value);
    nvn_gpu_write(dst, fill.data(), size);
    auto& c = ctx();
    if (!c.ready) return;
    WGPUBuffer dst_buf = memory_get_or_create_buffer(dst, size);
    if (dst_buf && dst_buf != c.fallback_buf) {
        wgpuQueueWriteBuffer(c.queue, dst_buf, 0, fill.data(), align_up(size, 4));
    }
}

void memory_update_ub(uint64_t dst, uint64_t size, const void* data) {
    if (!data || !size) return;
    nvn_gpu_write(dst, data, size);
    auto& c = ctx();
    if (!c.ready) return;
    WGPUBuffer dst_buf = memory_get_or_create_buffer(dst, size);
    if (dst_buf && dst_buf != c.fallback_buf) {
        wgpuQueueWriteBuffer(c.queue, dst_buf, 0, data, align_up(size, 4));
    }
}

} // namespace wgpu_hookshot
