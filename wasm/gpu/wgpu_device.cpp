#include "wgpu_internal.h"
extern "C" {
#include "hos.h"
}
#include <emscripten.h>
#include <emscripten/proxying.h>
#include <emscripten/threading.h>
#include <pthread.h>
#include <algorithm>
#include <cstdio>
#include <cstring>

extern "C" {
WGPUDevice emscripten_webgpu_get_device(void);
WGPUTextureFormat emwgpuGetPreferredFormat(void);
}

namespace wgpu_hookshot {

WgpuContext& ctx() {
    static WgpuContext instance;
    return instance;
}

namespace {

constexpr const char* kPresentShaderWGSL = R"wgsl(
struct PresentUniforms {
    uv_rect : vec4<f32>,
};
@group(0) @binding(0) var u_sampler : sampler;
@group(0) @binding(1) var u_tex : texture_2d<f32>;
@group(0) @binding(2) var<uniform> u_params : PresentUniforms;

struct VsOut {
    @builtin(position) pos : vec4<f32>,
    @location(0) uv : vec2<f32>,
};

@vertex
fn vs_main(@builtin(vertex_index) vid : u32) -> VsOut {
    var positions = array<vec2<f32>, 3>(
        vec2<f32>(-1.0, -1.0),
        vec2<f32>( 3.0, -1.0),
        vec2<f32>(-1.0,  3.0)
    );
    var uvs = array<vec2<f32>, 3>(
        vec2<f32>(0.0, 1.0),
        vec2<f32>(2.0, 1.0),
        vec2<f32>(0.0, -1.0)
    );
    var out : VsOut;
    out.pos = vec4<f32>(positions[vid], 0.0, 1.0);
    out.uv = u_params.uv_rect.xy + uvs[vid] * u_params.uv_rect.zw;
    return out;
}

@fragment
fn fs_main(in : VsOut) -> @location(0) vec4<f32> {
    if (in.uv.x < 0.0 || in.uv.x > 1.0 || in.uv.y < 0.0 || in.uv.y > 1.0) {
        return vec4<f32>(0.0, 0.0, 0.0, 1.0);
    }
    return textureSample(u_tex, u_sampler, in.uv);
}
)wgsl";

WGPUStringView wgpu_str(const char* s) {
    return WGPUStringView{s, s ? std::strlen(s) : 0};
}

void create_fallbacks(WgpuContext& c) {
    WGPUTextureDescriptor td{};
    td.label = wgpu_str("fallback_1x1");
    td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst | WGPUTextureUsage_RenderAttachment;
    td.dimension = WGPUTextureDimension_2D;
    td.size = {1, 1, 1};
    td.format = WGPUTextureFormat_RGBA8Unorm;
    td.mipLevelCount = 1;
    td.sampleCount = 1;
    c.fallback_tex = wgpuDeviceCreateTexture(c.device, &td);
    c.fallback_view = wgpuTextureCreateView(c.fallback_tex, nullptr);

    const uint32_t black = 0xFF000000u;
    WGPUTexelCopyTextureInfo dst{c.fallback_tex, 0, {0, 0, 0}, WGPUTextureAspect_All};
    WGPUTexelCopyBufferLayout layout{0, 4, 1};
    WGPUExtent3D ext{1, 1, 1};
    wgpuQueueWriteTexture(c.queue, &dst, &black, sizeof black, &layout, &ext);

    WGPUSamplerDescriptor sd{};
    sd.addressModeU = WGPUAddressMode_ClampToEdge;
    sd.addressModeV = WGPUAddressMode_ClampToEdge;
    sd.addressModeW = WGPUAddressMode_ClampToEdge;
    sd.magFilter = WGPUFilterMode_Linear;
    sd.minFilter = WGPUFilterMode_Linear;
    sd.mipmapFilter = WGPUMipmapFilterMode_Linear;
    sd.maxAnisotropy = 1;
    c.fallback_sampler = wgpuDeviceCreateSampler(c.device, &sd);
    c.present_sampler = c.fallback_sampler;

    WGPUBufferDescriptor bd{};
    bd.label = wgpu_str("fallback_buf");
    bd.usage = WGPUBufferUsage_Uniform | WGPUBufferUsage_Storage | WGPUBufferUsage_Vertex | WGPUBufferUsage_Index | WGPUBufferUsage_CopyDst;
    bd.size = 4096;
    c.fallback_buf = wgpuDeviceCreateBuffer(c.device, &bd);

    WGPUBufferDescriptor rbd{};
    rbd.label = wgpu_str("ubo_ring");
    rbd.usage = WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst;
    rbd.size = c.ubo_ring_size;
    c.ubo_ring = wgpuDeviceCreateBuffer(c.device, &rbd);

    WGPUBufferDescriptor pbd{};
    pbd.label = wgpu_str("present_ubo");
    pbd.usage = WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst;
    pbd.size = 16;
    c.present_ubo = wgpuDeviceCreateBuffer(c.device, &pbd);
}

void create_present_pipeline(WgpuContext& c) {
    WGPUBindGroupLayoutEntry entries[3]{};
    entries[0].binding = 0;
    entries[0].visibility = WGPUShaderStage_Fragment;
    entries[0].sampler.type = WGPUSamplerBindingType_Filtering;

    entries[1].binding = 1;
    entries[1].visibility = WGPUShaderStage_Fragment;
    entries[1].texture.sampleType = WGPUTextureSampleType_Float;
    entries[1].texture.viewDimension = WGPUTextureViewDimension_2D;

    entries[2].binding = 2;
    entries[2].visibility = WGPUShaderStage_Vertex;
    entries[2].buffer.type = WGPUBufferBindingType_Uniform;
    entries[2].buffer.minBindingSize = 16;

    WGPUBindGroupLayoutDescriptor bgld{};
    bgld.entryCount = 3;
    bgld.entries = entries;
    c.present_bgl = wgpuDeviceCreateBindGroupLayout(c.device, &bgld);

    WGPUPipelineLayoutDescriptor pld{};
    pld.bindGroupLayoutCount = 1;
    pld.bindGroupLayouts = &c.present_bgl;
    WGPUPipelineLayout pl = wgpuDeviceCreatePipelineLayout(c.device, &pld);

    WGPUShaderSourceWGSL wgsl_src{};
    wgsl_src.chain.sType = WGPUSType_ShaderSourceWGSL;
    wgsl_src.code = wgpu_str(kPresentShaderWGSL);

    WGPUShaderModuleDescriptor smd{};
    smd.nextInChain = &wgsl_src.chain;
    WGPUShaderModule sm = wgpuDeviceCreateShaderModule(c.device, &smd);

    WGPUColorTargetState color{};
    color.format = c.surface_format;
    color.writeMask = WGPUColorWriteMask_All;

    WGPUFragmentState fs{};
    fs.module = sm;
    fs.entryPoint = wgpu_str("fs_main");
    fs.targetCount = 1;
    fs.targets = &color;

    WGPURenderPipelineDescriptor rpd{};
    rpd.label = wgpu_str("present_blit");
    rpd.layout = pl;
    rpd.vertex.module = sm;
    rpd.vertex.entryPoint = wgpu_str("vs_main");
    rpd.primitive.topology = WGPUPrimitiveTopology_TriangleList;
    rpd.multisample.count = 1;
    rpd.multisample.mask = 0xFFFFFFFFu;
    rpd.fragment = &fs;
    c.present_pipeline = wgpuDeviceCreateRenderPipeline(c.device, &rpd);

    wgpuShaderModuleRelease(sm);
    wgpuPipelineLayoutRelease(pl);
}

void configure_surface(WgpuContext& c) {
    if (!c.surface || !c.device || c.canvas_w == 0 || c.canvas_h == 0) return;
    WGPUSurfaceConfiguration cfg{};
    cfg.device = c.device;
    cfg.format = c.surface_format;
    cfg.usage = WGPUTextureUsage_RenderAttachment;
    cfg.width = c.canvas_w;
    cfg.height = c.canvas_h;
    cfg.presentMode = WGPUPresentMode_Fifo;
    cfg.alphaMode = WGPUCompositeAlphaMode_Opaque;
    wgpuSurfaceConfigure(c.surface, &cfg);
    c.surface_configured = true;
}

} // namespace

void run_on_wgpu_thread(void (*fn)(void*), void* arg) {
    if (pthread_equal(pthread_self(), emscripten_main_runtime_thread_id())) {
        fn(arg);
        return;
    }
    emscripten_proxy_sync(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(), fn, arg);
}

bool device_init() {
    auto& c = ctx();
    std::lock_guard<std::mutex> lock(c.mutex);
    if (c.ready) return true;

    const int has_preinit = EM_ASM_INT({
        return (typeof Module !== "undefined" && Module.preinitializedWebGPUDevice) ? 1 : 0;
    });
    if (!has_preinit) {
        hos_log("wgpu: preinitializedWebGPUDevice not provided by JS host");
        return false;
    }

    c.device = emscripten_webgpu_get_device();
    if (!c.device) {
        hos_log("wgpu: emscripten_webgpu_get_device returned null");
        return false;
    }
    c.queue = wgpuDeviceGetQueue(c.device);

    char name_buf[128] = "WebGPU";
    EM_ASM({
        var name = (typeof Module !== "undefined" && Module.webgpuAdapterName) ? String(Module.webgpuAdapterName) : "WebGPU";
        stringToUTF8(name, $0, $1);
    }, name_buf, sizeof(name_buf));
    c.adapter_name = name_buf;

    WGPUInstanceDescriptor inst_desc{};
    c.instance = wgpuCreateInstance(&inst_desc);
    if (!c.instance) {
        hos_log("wgpu: wgpuCreateInstance failed");
        return false;
    }

    WGPUEmscriptenSurfaceSourceCanvasHTMLSelector canvas_desc{};
    canvas_desc.chain.sType = WGPUSType_EmscriptenSurfaceSourceCanvasHTMLSelector;
    canvas_desc.selector = wgpu_str("#canvas");

    WGPUSurfaceDescriptor surf_desc{};
    surf_desc.nextInChain = &canvas_desc.chain;
    c.surface = wgpuInstanceCreateSurface(c.instance, &surf_desc);

    WGPUTextureFormat pref = emwgpuGetPreferredFormat();
    c.surface_format = (pref != WGPUTextureFormat_Undefined) ? pref : WGPUTextureFormat_BGRA8Unorm;
    configure_surface(c);

    create_fallbacks(c);
    create_present_pipeline(c);
    c.ready = true;
    hos_log("wgpu: initialized (%s)", c.adapter_name.c_str());
    return true;
}

void device_resize(uint32_t w, uint32_t h) {
    auto& c = ctx();
    std::lock_guard<std::mutex> lock(c.mutex);
    c.canvas_w = w;
    c.canvas_h = h;
    if (c.ready) configure_surface(c);
}

void device_present_texture(WgpuTextureEntry* tex, const int crop[4]) {
    auto& c = ctx();
    if (!c.ready || !c.surface || !c.surface_configured) return;

    WGPUSurfaceTexture st{};
    wgpuSurfaceGetCurrentTexture(c.surface, &st);
    if (st.status != WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal &&
        st.status != WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal) {
        if (st.texture) wgpuTextureRelease(st.texture);
        configure_surface(c);
        return;
    }

    WGPUTextureView backbuffer = wgpuTextureCreateView(st.texture, nullptr);
    WGPUTextureView src_view = (tex && tex->view) ? tex->view : c.fallback_view;

    float uv_rect[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    if (tex && tex->desc.width > 0 && tex->desc.height > 0 && crop && crop[2] > 0 && crop[3] > 0) {
        uv_rect[0] = static_cast<float>(crop[0]) / tex->desc.width;
        uv_rect[1] = static_cast<float>(crop[1]) / tex->desc.height;
        uv_rect[2] = static_cast<float>(crop[2]) / tex->desc.width;
        uv_rect[3] = static_cast<float>(crop[3]) / tex->desc.height;
    }
    wgpuQueueWriteBuffer(c.queue, c.present_ubo, 0, uv_rect, sizeof uv_rect);

    WGPUBindGroupEntry bge[3]{};
    bge[0].binding = 0;
    bge[0].sampler = c.present_sampler;
    bge[1].binding = 1;
    bge[1].textureView = src_view;
    bge[2].binding = 2;
    bge[2].buffer = c.present_ubo;
    bge[2].size = 16;

    WGPUBindGroupDescriptor bgd{};
    bgd.layout = c.present_bgl;
    bgd.entryCount = 3;
    bgd.entries = bge;
    WGPUBindGroup bg = wgpuDeviceCreateBindGroup(c.device, &bgd);

    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(c.device, nullptr);
    WGPURenderPassColorAttachment ca{};
    ca.view = backbuffer;
    ca.loadOp = WGPULoadOp_Clear;
    ca.storeOp = WGPUStoreOp_Store;
    ca.clearValue = {0.0, 0.0, 0.0, 1.0};

    WGPURenderPassDescriptor rpd{};
    rpd.colorAttachmentCount = 1;
    rpd.colorAttachments = &ca;
    WGPURenderPassEncoder rp = wgpuCommandEncoderBeginRenderPass(enc, &rpd);
    wgpuRenderPassEncoderSetPipeline(rp, c.present_pipeline);
    wgpuRenderPassEncoderSetBindGroup(rp, 0, bg, 0, nullptr);
    wgpuRenderPassEncoderDraw(rp, 3, 1, 0, 0);
    wgpuRenderPassEncoderEnd(rp);
    wgpuRenderPassEncoderRelease(rp);

    WGPUCommandBuffer cb = wgpuCommandEncoderFinish(enc, nullptr);
    wgpuQueueSubmit(c.queue, 1, &cb);

    wgpuCommandBufferRelease(cb);
    wgpuCommandEncoderRelease(enc);
    wgpuBindGroupRelease(bg);
    wgpuTextureViewRelease(backbuffer);
    wgpuTextureRelease(st.texture);
}

} // namespace wgpu_hookshot
