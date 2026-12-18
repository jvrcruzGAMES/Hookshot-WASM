#include "wgpu_internal.h"
extern "C" {
#include "hos.h"
}

#include <cstring>
#include <vector>

#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/backend/wgsl/emit_wgsl.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/ampere/lower_to_maxwell.h"
#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/ir_opt/passes.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/program_header.h"
#include "shader_recompiler/runtime_info.h"

namespace wgpu_hookshot {

namespace {

constexpr uint32_t kControlMagic = 0x98761234u;
constexpr uint32_t kControlSize = 0xD8u;

uint64_t hash_bytes(const void* data, size_t n, uint64_t h = 0xcbf29ce484222325ull) {
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; i++) {
        h = (h ^ p[i]) * 0x100000001b3ull;
    }
    return h;
}

class WgpuShaderEnv final : public Shader::Environment {
public:
    WgpuShaderEnv(std::vector<uint64_t> maxwell_words, const uint8_t* c1_data, size_t c1_size,
                  Shader::Stage st, const std::array<uint64_t, 16>& cbufs,
                  const std::array<uint32_t, 3>& wg, uint32_t lmem)
        : code_(std::move(maxwell_words)), c1_(c1_data), c1_size_(c1_size), cbufs_(cbufs), wg_(wg), lmem_(lmem) {
        stage = st;
        start_address = (st == Shader::Stage::Compute) ? static_cast<u32>(sizeof(Shader::ProgramHeader)) : 0;
        if (st != Shader::Stage::Compute && code_.size() * 8 >= sizeof(Shader::ProgramHeader)) {
            std::memcpy(&sph, code_.data(), sizeof sph);
            local_memory = static_cast<u32>(sph.LocalMemorySize()) + sph.common3.shader_local_memory_crs_size;
        } else {
            local_memory = lmem_;
        }
        is_proprietary_driver = false;
    }

    u64 ReadInstruction(u32 address) override {
        const u32 idx = address / 8;
        return idx < code_.size() ? code_[idx] : 0;
    }

    u32 TranslateProgramAddress(u32 address) const override {
        if (const auto t = Shader::Ampere::NativeProgramAddress(code_, address)) return *t;
        return address;
    }

    u32 ReadCbufValue(u32 cbuf_index, u32 cbuf_offset) override {
        if (cbuf_index == 1 && c1_ && cbuf_offset + 4 <= c1_size_) {
            u32 v = 0;
            std::memcpy(&v, c1_ + cbuf_offset, 4);
            return v;
        }
        if (cbuf_index >= 3 && cbuf_index < 19) {
            const uint64_t addr = cbufs_[cbuf_index - 3];
            if (addr) {
                u32 v = 0;
                if (nvn_gpu_read(addr + cbuf_offset, &v, 4)) return v;
            }
        }
        return 0;
    }

    Shader::TextureType ReadTextureType(u32) override { return Shader::TextureType::Color2D; }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override { return Shader::TexturePixelFormat::A8B8G8R8_UNORM; }
    bool IsTexturePixelFormatInteger(u32) override { return false; }
    u32 ReadViewportTransformState() override { return 1; }
    u32 TextureBoundBuffer() const override { return 0; }
    u32 LocalMemorySize() const override { return local_memory; }
    u32 SharedMemorySize() const override { return 0; }
    std::array<u32, 3> WorkgroupSize() const override { return wg_; }
    bool HasHLEMacroState() const override { return false; }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override { return std::nullopt; }
    void Dump(u64, u64) override {}

private:
    std::vector<u64> code_;
    const uint8_t* c1_;
    size_t c1_size_;
    std::array<uint64_t, 16> cbufs_;
    std::array<u32, 3> wg_;
    u32 lmem_;
    u32 local_memory{};
};

Shader::Stage map_nvn_stage(int nvn_stage) {
    switch (nvn_stage) {
    case 0: return Shader::Stage::VertexA;
    case 1: return Shader::Stage::Fragment;
    case 2: return Shader::Stage::Geometry;
    case 3: return Shader::Stage::TessellationControl;
    case 4: return Shader::Stage::TessellationEval;
    case 5: return Shader::Stage::Compute;
    default: return Shader::Stage::Fragment;
    }
}

Shader::Profile webgpu_profile() {
    Shader::Profile p{};
    p.unified_descriptor_binding = false;
    p.support_descriptor_aliasing = false;
    p.support_int8 = false;
    p.support_int16 = false;
    p.support_int64 = false;
    p.support_vertex_instance_id = true;
    p.min_ssbo_alignment = 256;
    p.max_user_clip_distances = 0;
    return p;
}

Shader::HostTranslateInfo webgpu_host_info() {
    Shader::HostTranslateInfo h{};
    h.min_ssbo_alignment = 256;
    h.support_float64 = false;
    h.support_float16 = false;
    h.support_int64 = false;
    h.needs_demote_reorder = true;
    h.support_snorm_render_buffer = false;
    h.support_viewport_index_layer = false;
    h.support_geometry_shader_passthrough = false;
    h.support_conditional_barrier = true;
    h.ApplyDescriptorLimitPolicy();
    return h;
}

void compile_stage(WgpuContext& c, const nvn_stage_data& sd, const std::array<uint64_t, 16>& cbuf_addrs,
                   WgpuShaderModuleEntry& out) {
    if (!sd.control || !sd.data) return;
    const auto* ctrl = static_cast<const uint8_t*>(GP(sd.control));
    uint32_t magic = 0;
    std::memcpy(&magic, ctrl, 4);
    if (magic != kControlMagic) return;

    uint32_t code_len = 0, c1_off = 0, c1_sz = 0, lmem = 0;
    uint8_t st_byte = 0;
    uint32_t wg[3]{1, 1, 1};
    std::memcpy(&code_len, ctrl + 0x38, 4);
    std::memcpy(&c1_off, ctrl + 0x40, 4);
    std::memcpy(&c1_sz, ctrl + 0x44, 4);
    st_byte = ctrl[0x56];
    std::memcpy(wg, ctrl + 0x58, 12);
    std::memcpy(&lmem, ctrl + 0x70, 4);

    if (code_len < 128 || code_len > (16u << 20)) return;
    std::vector<uint8_t> raw(code_len);
    if (!nvn_gpu_read(sd.data, raw.data(), code_len)) return;

    out.stage = st_byte;
    out.workgroup_size = {std::max(1u, wg[0]), std::max(1u, wg[1]), std::max(1u, wg[2])};
    out.key = hash_bytes(raw.data(), raw.size(), hash_bytes(ctrl, kControlSize));

    // Convert Ampere SM86 instructions (after 128-byte header) into Maxwell words
    const size_t body_bytes = raw.size() - 128;
    const size_t n_insns = body_bytes / sizeof(Shader::Ampere::Instruction);
    std::vector<Shader::Ampere::Instruction> native(n_insns);
    std::memcpy(native.data(), raw.data() + 128, n_insns * sizeof(Shader::Ampere::Instruction));

    const auto lowered = Shader::Ampere::LowerToMaxwell(native);
    if (!lowered || lowered.instructions.empty()) {
        hos_log("wgpu_shader: Ampere->Maxwell lowering failed for key %016llx (stage %d)",
                (unsigned long long)out.key, st_byte);
        return;
    }

    const Shader::Stage stage = map_nvn_stage(st_byte);
    const uint8_t* c1_ptr = (c1_off + c1_sz <= raw.size()) ? (raw.data() + c1_off) : nullptr;
    WgpuShaderEnv env(lowered.instructions, c1_ptr, c1_sz, stage, cbuf_addrs, out.workgroup_size, lmem);

    try {
        Shader::ObjectPool<Shader::IR::Inst> inst_pool;
        Shader::ObjectPool<Shader::IR::Block> block_pool;
        Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_block_pool;
        Shader::Maxwell::Flow::CFG cfg(env, flow_block_pool, env.StartAddress());
        const auto host_info = webgpu_host_info();
        auto program = Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg, host_info);

        Shader::Optimization::LowerFp64ToFp32(program);
        Shader::Optimization::LowerFp16ToFp32(program);
        Shader::Optimization::LowerInt64ToInt32(program);
        Shader::Optimization::ConstantPropagationPass(env, program);
        Shader::Optimization::DeadCodeEliminationPass(program);
        Shader::Optimization::CollectShaderInfoPass(env, program);
        Shader::Optimization::GlobalMemoryToStorageBufferPass(program, host_info);
        Shader::Optimization::TexturePass(env, program, host_info);
        Shader::Optimization::PositionPass(env, program);
        Shader::Optimization::SsaRewritePass(program);

        Shader::Backend::Bindings bindings{};
        Shader::RuntimeInfo rt_info{};
        const auto profile = webgpu_profile();
        out.wgsl = Shader::Backend::WGSL::EmitWGSL(profile, rt_info, program, bindings);

        WGPUShaderSourceWGSL src{};
        src.chain.sType = WGPUSType_ShaderSourceWGSL;
        src.code = {out.wgsl.c_str(), out.wgsl.size()};
        WGPUShaderModuleDescriptor md{};
        md.nextInChain = &src.chain;
        out.module = wgpuDeviceCreateShaderModule(c.device, &md);
        out.valid = (out.module != nullptr);
    } catch (const std::exception& ex) {
        hos_log("wgpu_shader: WGSL emit failed for %016llx (stage %d): %s",
                (unsigned long long)out.key, st_byte, ex.what());
        out.valid = false;
    }
}

} // namespace

WgpuProgramEntry* shader_compile_program(const nvn_prog* prog, const std::array<uint64_t, 16>& cbuf_addrs) {
    auto& c = ctx();
    if (!c.ready || !prog) return nullptr;
    const uint64_t key = prog->serial ? prog->serial : reinterpret_cast<uintptr_t>(prog);
    auto it = c.programs.find(key);
    if (it != c.programs.end()) return &it->second;

    WgpuProgramEntry entry{};
    entry.serial = prog->serial;
    const uint32_t n = std::min<uint32_t>(prog->nstage, 6);
    for (uint32_t i = 0; i < n; i++) {
        compile_stage(c, prog->sd[i], cbuf_addrs, entry.stages[i]);
    }
    auto [ins, _] = c.programs.insert_or_assign(key, std::move(entry));
    return &ins->second;
}

void shader_release_program(const nvn_prog* prog) {
    if (!prog) return;
    auto& c = ctx();
    const uint64_t key = prog->serial ? prog->serial : reinterpret_cast<uintptr_t>(prog);
    auto it = c.programs.find(key);
    if (it != c.programs.end()) {
        for (auto& st : it->second.stages) {
            if (st.module) wgpuShaderModuleRelease(st.module);
        }
        c.programs.erase(it);
    }
}

} // namespace wgpu_hookshot
