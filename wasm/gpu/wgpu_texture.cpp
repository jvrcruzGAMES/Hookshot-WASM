#include "wgpu_internal.h"
extern "C" {
#include "hos.h"
}
#include <algorithm>
#include <cstring>
#include <vector>

namespace wgpu_hookshot {

WGPUTextureFormat nvn_to_wgpu_format(int nvn_fmt) {
    switch (nvn_fmt) {
    case NVN_FORMAT_R8: return WGPUTextureFormat_R8Unorm;
    case NVN_FORMAT_R8SN: return WGPUTextureFormat_R8Snorm;
    case NVN_FORMAT_R8UI: return WGPUTextureFormat_R8Uint;
    case NVN_FORMAT_R8I: return WGPUTextureFormat_R8Sint;
    case NVN_FORMAT_R16F: return WGPUTextureFormat_R16Float;
    case NVN_FORMAT_R16UI: return WGPUTextureFormat_R16Uint;
    case NVN_FORMAT_R16I: return WGPUTextureFormat_R16Sint;
    case NVN_FORMAT_R32F: return WGPUTextureFormat_R32Float;
    case NVN_FORMAT_R32UI: return WGPUTextureFormat_R32Uint;
    case NVN_FORMAT_R32I: return WGPUTextureFormat_R32Sint;
    case NVN_FORMAT_RG8: return WGPUTextureFormat_RG8Unorm;
    case NVN_FORMAT_RG8SN: return WGPUTextureFormat_RG8Snorm;
    case NVN_FORMAT_RG8UI: return WGPUTextureFormat_RG8Uint;
    case NVN_FORMAT_RG8I: return WGPUTextureFormat_RG8Sint;
    case NVN_FORMAT_RG16F: return WGPUTextureFormat_RG16Float;
    case NVN_FORMAT_RG16UI: return WGPUTextureFormat_RG16Uint;
    case NVN_FORMAT_RG16I: return WGPUTextureFormat_RG16Sint;
    case NVN_FORMAT_RG32F: return WGPUTextureFormat_RG32Float;
    case NVN_FORMAT_RG32UI: return WGPUTextureFormat_RG32Uint;
    case NVN_FORMAT_RG32I: return WGPUTextureFormat_RG32Sint;
    case NVN_FORMAT_RGBX8:
    case NVN_FORMAT_RGBA8: return WGPUTextureFormat_RGBA8Unorm;
    case NVN_FORMAT_RGBX8SN:
    case NVN_FORMAT_RGBA8SN: return WGPUTextureFormat_RGBA8Snorm;
    case NVN_FORMAT_RGBX8UI:
    case NVN_FORMAT_RGBA8UI: return WGPUTextureFormat_RGBA8Uint;
    case NVN_FORMAT_RGBX8I:
    case NVN_FORMAT_RGBA8I: return WGPUTextureFormat_RGBA8Sint;
    case NVN_FORMAT_RGBX8_SRGB:
    case NVN_FORMAT_RGBA8_SRGB: return WGPUTextureFormat_RGBA8UnormSrgb;
    case NVN_FORMAT_BGRX8:
    case NVN_FORMAT_BGRA8: return WGPUTextureFormat_BGRA8Unorm;
    case NVN_FORMAT_BGRX8_SRGB:
    case NVN_FORMAT_BGRA8_SRGB: return WGPUTextureFormat_BGRA8UnormSrgb;
    case NVN_FORMAT_RGBX16F:
    case NVN_FORMAT_RGBA16F: return WGPUTextureFormat_RGBA16Float;
    case NVN_FORMAT_RGBX16UI:
    case NVN_FORMAT_RGBA16UI: return WGPUTextureFormat_RGBA16Uint;
    case NVN_FORMAT_RGBX16I:
    case NVN_FORMAT_RGBA16I: return WGPUTextureFormat_RGBA16Sint;
    case NVN_FORMAT_RGBX32F:
    case NVN_FORMAT_RGBA32F: return WGPUTextureFormat_RGBA32Float;
    case NVN_FORMAT_RGBX32UI:
    case NVN_FORMAT_RGBA32UI: return WGPUTextureFormat_RGBA32Uint;
    case NVN_FORMAT_RGBX32I:
    case NVN_FORMAT_RGBA32I: return WGPUTextureFormat_RGBA32Sint;
    case NVN_FORMAT_RGB10A2: return WGPUTextureFormat_RGB10A2Unorm;
    case NVN_FORMAT_RGB10A2UI: return WGPUTextureFormat_RGB10A2Uint;
    case NVN_FORMAT_R11G11B10F: return WGPUTextureFormat_RG11B10Ufloat;
    case NVN_FORMAT_RGB9E5F: return WGPUTextureFormat_RGB9E5Ufloat;
    case NVN_FORMAT_DEPTH16: return WGPUTextureFormat_Depth16Unorm;
    case NVN_FORMAT_DEPTH24: return WGPUTextureFormat_Depth24Plus;
    case NVN_FORMAT_DEPTH32F: return WGPUTextureFormat_Depth32Float;
    case NVN_FORMAT_DEPTH24_STENCIL8: return WGPUTextureFormat_Depth24PlusStencil8;
    case NVN_FORMAT_DEPTH32F_STENCIL8: return WGPUTextureFormat_Depth32FloatStencil8;
    case NVN_FORMAT_STENCIL8: return WGPUTextureFormat_Stencil8;
    case NVN_FORMAT_RGBA_DXT1: return WGPUTextureFormat_BC1RGBAUnorm;
    case NVN_FORMAT_RGBA_DXT1_SRGB: return WGPUTextureFormat_BC1RGBAUnormSrgb;
    case NVN_FORMAT_RGBA_DXT3: return WGPUTextureFormat_BC2RGBAUnorm;
    case NVN_FORMAT_RGBA_DXT3_SRGB: return WGPUTextureFormat_BC2RGBAUnormSrgb;
    case NVN_FORMAT_RGBA_DXT5: return WGPUTextureFormat_BC3RGBAUnorm;
    case NVN_FORMAT_RGBA_DXT5_SRGB: return WGPUTextureFormat_BC3RGBAUnormSrgb;
    case NVN_FORMAT_RGTC1_UNORM: return WGPUTextureFormat_BC4RUnorm;
    case NVN_FORMAT_RGTC1_SNORM: return WGPUTextureFormat_BC4RSnorm;
    case NVN_FORMAT_RGTC2_UNORM: return WGPUTextureFormat_BC5RGUnorm;
    case NVN_FORMAT_RGTC2_SNORM: return WGPUTextureFormat_BC5RGSnorm;
    case NVN_FORMAT_BPTC_UNORM: return WGPUTextureFormat_BC7RGBAUnorm;
    case NVN_FORMAT_BPTC_UNORM_SRGB: return WGPUTextureFormat_BC7RGBAUnormSrgb;
    case NVN_FORMAT_BPTC_SFLOAT: return WGPUTextureFormat_BC6HRGBFloat;
    case NVN_FORMAT_BPTC_UFLOAT: return WGPUTextureFormat_BC6HRGBUfloat;
    default: return WGPUTextureFormat_RGBA8Unorm;
    }
}

namespace {

bool is_depth_wgpu_format(WGPUTextureFormat fmt) {
    return fmt == WGPUTextureFormat_Depth16Unorm || fmt == WGPUTextureFormat_Depth24Plus ||
           fmt == WGPUTextureFormat_Depth32Float || fmt == WGPUTextureFormat_Depth24PlusStencil8 ||
           fmt == WGPUTextureFormat_Depth32FloatStencil8 || fmt == WGPUTextureFormat_Stencil8;
}

uint32_t gob_offset(uint32_t bx, uint32_t by, uint32_t bpb, uint32_t gob_h, uint32_t gobs_x) {
    const uint32_t x_bytes = bx * bpb;
    const uint32_t gob_x = x_bytes >> 6;
    const uint32_t gob_y = by / (8u * gob_h);
    const uint32_t in_gob_y = by & (8u * gob_h - 1u);
    const uint32_t sub_gob_y = in_gob_y >> 3;
    const uint32_t y_in_8 = in_gob_y & 7u;
    const uint32_t x_in_64 = x_bytes & 63u;
    const uint32_t in_gob =
        ((x_in_64 & 32u) << 3) | ((y_in_8 & 6u) << 5) | ((x_in_64 & 16u) << 1) |
        ((y_in_8 & 1u) << 4) | (x_in_64 & 15u);
    return ((gob_y * gobs_x + gob_x) * gob_h + sub_gob_y) * 512u + in_gob;
}

void upload_texture_from_guest(WgpuContext& c, WgpuTextureEntry& entry) {
    if (!entry.gpu_addr || !entry.texture) return;
    int bw = 1, bh = 1;
    const int bpb = nvn_fmt_bpb(entry.desc.format, &bw, &bh);
    if (bpb <= 0) return;

    const uint32_t w = std::max(1u, entry.desc.width);
    const uint32_t h = std::max(1u, entry.desc.height);
    const uint32_t bx_count = (w + bw - 1u) / bw;
    const uint32_t by_count = (h + bh - 1u) / bh;
    const uint32_t row_bytes = bx_count * static_cast<uint32_t>(bpb);
    const uint64_t linear_size = static_cast<uint64_t>(row_bytes) * by_count;

    const uint8_t* src = nvn_gpu_host(entry.gpu_addr);
    if (!src) return;

    std::vector<uint8_t> linear(linear_size);
    if (nvn_tex_is_linear(&entry.desc)) {
        const uint32_t stride = std::max(row_bytes, nvn_tex_linear_stride(&entry.desc));
        for (uint32_t y = 0; y < by_count; y++) {
            std::memcpy(linear.data() + y * row_bytes, src + y * stride, row_bytes);
        }
    } else {
        unsigned tile_h = entry.layout.tileH, tile_d = entry.layout.tileD;
        nvn_tex_level_tiles(&entry.desc, 0, &tile_h, &tile_d);
        const uint32_t gob_h = 1u << tile_h;
        const uint32_t gobs_x = std::max(1u, (row_bytes + 63u) >> 6);
        const uint64_t avail = nvn_gpu_contiguous(entry.gpu_addr, entry.layout.size);
        for (uint32_t by = 0; by < by_count; by++) {
            for (uint32_t bx = 0; bx < bx_count; bx++) {
                const uint32_t off = gob_offset(bx, by, static_cast<uint32_t>(bpb), gob_h, gobs_x);
                if (off + static_cast<uint32_t>(bpb) <= avail) {
                    std::memcpy(linear.data() + (by * bx_count + bx) * bpb, src + off, static_cast<size_t>(bpb));
                }
            }
        }
    }

    WGPUTexelCopyTextureInfo dst{entry.texture, 0, {0, 0, 0}, WGPUTextureAspect_All};
    WGPUTexelCopyBufferLayout lay{0, row_bytes, by_count};
    WGPUExtent3D ext{w, h, 1};
    wgpuQueueWriteTexture(c.queue, &dst, linear.data(), linear.size(), &lay, &ext);
}

WGPUAddressMode to_wgpu_addr(uint8_t m) {
    switch (m) {
    case 0: return WGPUAddressMode_Repeat;
    case 1: return WGPUAddressMode_MirrorRepeat;
    default: return WGPUAddressMode_ClampToEdge;
    }
}

} // namespace

WgpuTextureEntry* texture_get_or_create(const nvn_tex* t) {
    auto& c = ctx();
    if (!c.ready || !t) return nullptr;
    const uint64_t key = t->gpu ? t->gpu : reinterpret_cast<uintptr_t>(t);
    auto it = c.textures.find(key);
    if (it != c.textures.end() && it->second.serial == t->serial &&
        it->second.desc.width == t->d.width && it->second.desc.height == t->d.height &&
        it->second.desc.format == t->d.format) {
        return &it->second;
    }
    if (it != c.textures.end()) {
        if (it->second.view) wgpuTextureViewRelease(it->second.view);
        if (it->second.texture) wgpuTextureRelease(it->second.texture);
    }

    WgpuTextureEntry e{};
    e.desc = t->d;
    e.layout = t->L;
    e.gpu_addr = t->gpu;
    e.serial = t->serial;
    e.size_bytes = t->L.size;
    e.format = nvn_to_wgpu_format(t->d.format);

    WGPUTextureDescriptor td{};
    td.dimension = (t->d.target == NVN_TEXTURE_TARGET_3D) ? WGPUTextureDimension_3D : WGPUTextureDimension_2D;
    td.size = {std::max(1u, t->d.width), std::max(1u, t->d.height), std::max(1u, t->d.depth)};
    td.mipLevelCount = std::max(1u, t->d.levels);
    td.sampleCount = 1;
    td.format = e.format;
    td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst | WGPUTextureUsage_CopySrc;
    if (!is_depth_wgpu_format(e.format) &&
        (e.format == WGPUTextureFormat_RGBA8Unorm || e.format == WGPUTextureFormat_BGRA8Unorm ||
         e.format == WGPUTextureFormat_RGBA16Float || e.format == WGPUTextureFormat_RG11B10Ufloat ||
         e.format == WGPUTextureFormat_RGBA8UnormSrgb || e.format == WGPUTextureFormat_BGRA8UnormSrgb ||
         e.format == WGPUTextureFormat_R8Unorm || e.format == WGPUTextureFormat_RG8Unorm ||
         e.format == WGPUTextureFormat_R16Float || e.format == WGPUTextureFormat_RG16Float ||
         e.format == WGPUTextureFormat_R32Float || e.format == WGPUTextureFormat_RGBA32Float)) {
        td.usage |= WGPUTextureUsage_RenderAttachment;
    } else if (is_depth_wgpu_format(e.format)) {
        td.usage |= WGPUTextureUsage_RenderAttachment;
    }

    e.texture = wgpuDeviceCreateTexture(c.device, &td);
    e.view = e.texture ? wgpuTextureCreateView(e.texture, nullptr) : nullptr;
    if (e.texture && e.gpu_addr) {
        upload_texture_from_guest(c, e);
    }
    auto [ins, _] = c.textures.insert_or_assign(key, std::move(e));
    return &ins->second;
}

void texture_release(const nvn_tex* t) {
    if (!t) return;
    auto& c = ctx();
    const uint64_t key = t->gpu ? t->gpu : reinterpret_cast<uintptr_t>(t);
    auto it = c.textures.find(key);
    if (it != c.textures.end()) {
        if (it->second.view) wgpuTextureViewRelease(it->second.view);
        if (it->second.texture) wgpuTextureRelease(it->second.texture);
        c.textures.erase(it);
    }
}

WGPUSampler sampler_get_or_create(const nvn_samp_par& p) {
    auto& c = ctx();
    if (!c.ready) return c.fallback_sampler;
    WGPUSamplerDescriptor sd{};
    sd.addressModeU = to_wgpu_addr(p.ws);
    sd.addressModeV = to_wgpu_addr(p.wt);
    sd.addressModeW = to_wgpu_addr(p.wr);
    sd.magFilter = (p.magf == 0) ? WGPUFilterMode_Nearest : WGPUFilterMode_Linear;
    sd.minFilter = (p.minf == 0 || p.minf == 2 || p.minf == 4) ? WGPUFilterMode_Nearest : WGPUFilterMode_Linear;
    sd.mipmapFilter = (p.minf <= 1) ? WGPUMipmapFilterMode_Nearest : WGPUMipmapFilterMode_Linear;
    sd.lodMinClamp = p.lod_min;
    sd.lodMaxClamp = std::max(p.lod_min, p.lod_max);
    sd.maxAnisotropy = std::clamp<uint16_t>(static_cast<uint16_t>(p.aniso), 1, 16);
    if (p.cmp_mode) {
        sd.compare = WGPUCompareFunction_LessEqual;
    }
    WGPUSampler s = wgpuDeviceCreateSampler(c.device, &sd);
    return s ? s : c.fallback_sampler;
}

void texture_copy_b2t(const nvn_p_copy_bt& op) {
    auto& c = ctx();
    if (!c.ready || !op.tex) return;
    WgpuTextureEntry* dst = texture_get_or_create(op.tex);
    if (!dst || !dst->texture) return;
    const uint8_t* src = nvn_gpu_host(op.buf);
    if (!src) return;
    int bw = 1, bh = 1;
    const int bpb = nvn_fmt_bpb(op.tex->d.format, &bw, &bh);
    if (bpb <= 0) return;
    const uint32_t w = std::max(1, op.r.width);
    const uint32_t h = std::max(1, op.r.height);
    const uint32_t bx = (w + bw - 1) / bw;
    const uint32_t by = (h + bh - 1) / bh;
    const uint32_t row_bytes = bx * static_cast<uint32_t>(bpb);
    WGPUTexelCopyTextureInfo dst_info{dst->texture, 0, {static_cast<uint32_t>(op.r.xoffset), static_cast<uint32_t>(op.r.yoffset), 0}, WGPUTextureAspect_All};
    WGPUTexelCopyBufferLayout lay{0, row_bytes, by};
    WGPUExtent3D ext{w, h, 1};
    wgpuQueueWriteTexture(c.queue, &dst_info, src, static_cast<size_t>(row_bytes) * by, &lay, &ext);
}

void texture_copy_t2b(const nvn_p_copy_bt& op) {
    (void)op;
}

void texture_copy_t2t(const nvn_p_copy_tt& op) {
    auto& c = ctx();
    if (!c.ready || !op.src || !op.dst) return;
    WgpuTextureEntry* src = texture_get_or_create(op.src);
    WgpuTextureEntry* dst = texture_get_or_create(op.dst);
    if (!src || !dst || !src->texture || !dst->texture || src->format != dst->format) return;
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(c.device, nullptr);
    WGPUTexelCopyTextureInfo si{src->texture, 0, {static_cast<uint32_t>(op.sr.xoffset), static_cast<uint32_t>(op.sr.yoffset), 0}, WGPUTextureAspect_All};
    WGPUTexelCopyTextureInfo di{dst->texture, 0, {static_cast<uint32_t>(op.dr.xoffset), static_cast<uint32_t>(op.dr.yoffset), 0}, WGPUTextureAspect_All};
    WGPUExtent3D ext{static_cast<uint32_t>(std::max(1, op.sr.width)), static_cast<uint32_t>(std::max(1, op.sr.height)), 1};
    wgpuCommandEncoderCopyTextureToTexture(enc, &si, &di, &ext);
    WGPUCommandBuffer cb = wgpuCommandEncoderFinish(enc, nullptr);
    wgpuQueueSubmit(c.queue, 1, &cb);
    wgpuCommandBufferRelease(cb);
    wgpuCommandEncoderRelease(enc);
}

void texture_clear(const nvn_p_clear_tex& op) {
    (void)op;
}

void texture_read_texels(const nvn_tex* t, unsigned level, unsigned layer0, const NVNcopyRegion* r,
                         uint8_t* dst, uint64_t row, uint64_t img) {
    (void)level, (void)layer0, (void)img;
    if (!t || !r || !dst || !t->gpu) return;
    const uint8_t* src = nvn_gpu_host(t->gpu);
    if (!src) return;
    int bw = 1, bh = 1;
    const int bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    if (bpb <= 0) return;
    const uint64_t copy_row = std::min<uint64_t>(row, static_cast<uint64_t>((r->width + bw - 1) / bw) * bpb);
    for (int y = 0; y < r->height; y++) {
        std::memcpy(dst + y * row, src + (r->yoffset + y) * copy_row, static_cast<size_t>(copy_row));
    }
}

void texture_write_texels(const nvn_tex* t, unsigned level, unsigned layer0, const NVNcopyRegion* r,
                          const uint8_t* src, uint64_t row, uint64_t img) {
    (void)level, (void)layer0, (void)img;
    auto& c = ctx();
    if (!c.ready || !t || !r || !src) return;
    WgpuTextureEntry* dst = texture_get_or_create(t);
    if (!dst || !dst->texture) return;
    WGPUTexelCopyTextureInfo dst_info{dst->texture, level, {static_cast<uint32_t>(r->xoffset), static_cast<uint32_t>(r->yoffset), layer0}, WGPUTextureAspect_All};
    WGPUTexelCopyBufferLayout lay{0, static_cast<uint32_t>(row), static_cast<uint32_t>(std::max(1, r->height))};
    WGPUExtent3D ext{static_cast<uint32_t>(std::max(1, r->width)), static_cast<uint32_t>(std::max(1, r->height)), 1};
    wgpuQueueWriteTexture(c.queue, &dst_info, src, static_cast<size_t>(row) * std::max(1, r->height), &lay, &ext);
}

} // namespace wgpu_hookshot
