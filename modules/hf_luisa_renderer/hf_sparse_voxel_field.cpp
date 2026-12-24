#include "hf_sparse_voxel_field.h"
#include "hf_scene_manager.h"
#include "hf_sdf_ir_dsl.h"
#include "hf_voxel_gpu_resources.h"

#ifdef HF_LUISA_RENDERER_ENABLED

#include <luisa/dsl/dispatch_indirect.h>
#include <luisa/dsl/shared.h>
#include <luisa/dsl/sugar.h>
#include <luisa/dsl/syntax.h>
#include <luisa/runtime/buffer.h>
#include <luisa/runtime/command_list.h>
#include <luisa/runtime/device.h>
#include <luisa/runtime/dispatch_buffer.h>
#include <luisa/runtime/shader.h>
#include <luisa/runtime/stream.h>
#include <luisa/runtime/volume.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <mutex>
#include <optional>
#include <vector>

using namespace luisa;
using namespace luisa::compute;
using namespace hf;

namespace {

static constexpr float kPi = 3.14159265359f;
static constexpr uint32_t kStressBrushCount = 12u;

static inline float3 compute_cascade_origin(uint32_t p_c, const HFSpike2Params &p_params) {
	// Align clipmap center to cascade brick size so cascade grids remain stable.
	auto snap = [](float v, float step) {
		return std::floor(v / step + 0.5f) * step;
	};
	if (p_c == 0u) {
		float cx = snap(p_params.clip_center_x, 0.25f);
		float cy = snap(p_params.clip_center_y, 0.25f);
		float cz = snap(p_params.clip_center_z, 0.25f);
		return make_float3(cx - 12.0f, cy - 2.0f, cz - 12.0f);
	}
	if (p_c == 1u) {
		float cx = snap(p_params.clip_center_x, 1.0f);
		float cy = snap(p_params.clip_center_y, 1.0f);
		float cz = snap(p_params.clip_center_z, 1.0f);
		return make_float3(cx - 32.0f, cy - 6.0f, cz - 32.0f);
	}
	float cx = snap(p_params.clip_center_x, 4.0f);
	float cy = snap(p_params.clip_center_y, 4.0f);
	float cz = snap(p_params.clip_center_z, 4.0f);
	return make_float3(cx - 96.0f, cy - 16.0f, cz - 96.0f);
}

static inline float cascade_voxel_size(uint32_t p_c) {
	if (p_c == 0u) {
		return 0.03125f;
	}
	if (p_c == 1u) {
		return 0.125f;
	}
	return 0.50f;
}

static inline HFGpuVoxelBrush pack_brush_gpu(const HFVoxelBrushPod &b, uint32_t seq) {
	HFGpuVoxelBrush g = {};
	g.pos_radius = make_float4(b.px, b.py, b.pz, std::clamp(b.radius, 0.10f, 12.0f));
	g.pos_b_smooth = make_float4(b.bx, b.by, b.bz, std::clamp(b.smooth_k, 0.02f, 4.0f));
	uint32_t mat_enc = (b.mat_id >= 0) ? (uint32_t(b.mat_id) + 1u) : 0u;
	uint32_t pal_enc = b.paint_palette_idx & 0xFFu;
	g.shape_op_seq = make_uint4(b.shape, b.op, (mat_enc & 0xFFu) | (pal_enc << 8u), seq);
	g.strength_aux = make_float4(std::clamp(b.strength, 0.0f, 1.0f), 0.0f, 0.0f, 0.0f);
	return g;
}

static inline void brush_world_aabb(const HFGpuVoxelBrush &b, float3 &r_min, float3 &r_max) {
	float rad = b.pos_radius.w + std::max(b.pos_b_smooth.w, 0.15f) + 0.35f;
	float3 p0 = make_float3(b.pos_radius.x, b.pos_radius.y, b.pos_radius.z);
	if (b.shape_op_seq.x == HF_VBRUSH_SHAPE_CAPSULE) {
		float3 p1 = make_float3(b.pos_b_smooth.x, b.pos_b_smooth.y, b.pos_b_smooth.z);
		r_min = min(p0, p1) - make_float3(rad);
		r_max = max(p0, p1) + make_float3(rad);
	} else if (b.shape_op_seq.x == HF_VBRUSH_SHAPE_CONE) {
		float h = std::max(b.pos_b_smooth.y, b.pos_radius.w);
		float r = b.pos_radius.w + std::max(b.pos_b_smooth.w, 0.15f) + 0.35f;
		r_min = p0 - make_float3(r, h + r, r);
		r_max = p0 + make_float3(r, h + r, r);
	} else {
		float extra = (b.shape_op_seq.x == HF_VBRUSH_SHAPE_NOISE_BLOB) ? (b.pos_radius.w * 0.30f) : 0.0f;
		r_min = p0 - make_float3(rad + extra);
		r_max = p0 + make_float3(rad + extra);
	}
}

static inline HFSpike2Uniforms build_field_uniforms(
		const HFSpike2Params &p_params,
		uint32_t p_screen_w,
		uint32_t p_screen_h,
		uint32_t p_first_new_seq,
		uint32_t p_latest_seq,
		uint32_t p_stress_curr_count,
		uint32_t p_mark_brush_count,
		const float3 &p_union_min,
		const float3 &p_union_max) {
	HFSpike2Uniforms u = {};
	float3 o0 = compute_cascade_origin(0u, p_params);
	float3 o1 = compute_cascade_origin(1u, p_params);
	float3 o2 = compute_cascade_origin(2u, p_params);
	u.c0_origin_vs = make_float4(o0.x, o0.y, o0.z, cascade_voxel_size(0u));
	u.c1_origin_vs = make_float4(o1.x, o1.y, o1.z, cascade_voxel_size(1u));
	u.c2_origin_vs = make_float4(o2.x, o2.y, o2.z, cascade_voxel_size(2u));

	// Camera basis (matches HFGBufferPipeline identically)
	const float pitch_deg = std::clamp(p_params.camera_pitch_deg, 6.0f, 84.0f);
	const float pitch_rad = pitch_deg * (kPi / 180.0f);
	const float dist = std::clamp(p_params.camera_dist, 2.0f, 135.0f);
	const float cp = std::cos(pitch_rad);
	const float sp = std::sin(pitch_rad);
	const float sy = std::sin(p_params.camera_yaw);
	const float cy = std::cos(p_params.camera_yaw);

	const float tx = p_params.camera_target_x;
	const float ty = p_params.camera_target_y;
	const float tz = p_params.camera_target_z;
	const float rox = tx + sy * cp * dist;
	const float roy = ty + sp * dist;
	const float roz = tz + cy * cp * dist;

	float wwx = tx - rox;
	float wwy = ty - roy;
	float wwz = tz - roz;
	float ww_len = std::sqrt(wwx * wwx + wwy * wwy + wwz * wwz);
	if (ww_len < 1e-6f) {
		ww_len = 1.0f;
	}
	wwx /= ww_len;
	wwy /= ww_len;
	wwz /= ww_len;

	float uux = -wwz;
	float uuy = 0.0f;
	float uuz = wwx;
	float uu_len = std::sqrt(uux * uux + uuz * uuz);
	if (uu_len < 1e-6f) {
		uux = 1.0f;
		uuz = 0.0f;
	} else {
		uux /= uu_len;
		uuz /= uu_len;
	}
	const float vvx = uuy * wwz - uuz * wwy;
	const float vvy = uuz * wwx - uux * wwz;
	const float vvz = uux * wwy - uuy * wwx;

	const float aspect = float(std::max(p_screen_w, 1u)) / float(std::max(p_screen_h, 1u));
	u.cam_ro_focal = make_float4(rox, roy, roz, 1.85f);
	u.cam_right_aspect = make_float4(uux, uuy, uuz, aspect);
	u.cam_up_tmax = make_float4(vvx, vvy, vvz, 260.0f);
	u.cam_fwd_time = make_float4(wwx, wwy, wwz, p_params.time_sec);

	// Compute clipped brick box per cascade for dirty marking
	auto compute_box = [&](float3 orig, float vs, uint32_t gx, uint32_t gy, uint32_t gz, uint4 &r_out, uint32_t &r_vol) {
		if (p_mark_brush_count == 0u || p_union_min.x > p_union_max.x) {
			r_out = make_uint4(0u, 0u, 0u, 0u);
			r_vol = 0u;
			return;
		}
		float bw = vs * float(kBrickDim);
		float pad = bw + vs * 5.0f;
		int x0 = int(std::floor((p_union_min.x - pad - orig.x) / bw));
		int y0 = int(std::floor((p_union_min.y - pad - orig.y) / bw));
		int z0 = int(std::floor((p_union_min.z - pad - orig.z) / bw));
		int x1 = int(std::floor((p_union_max.x + pad - orig.x) / bw));
		int y1 = int(std::floor((p_union_max.y + pad - orig.y) / bw));
		int z1 = int(std::floor((p_union_max.z + pad - orig.z) / bw));
		if (x1 < 0 || y1 < 0 || z1 < 0 || x0 >= int(gx) || y0 >= int(gy) || z0 >= int(gz)) {
			r_out = make_uint4(0u, 0u, 0u, 0u);
			r_vol = 0u;
			return;
		}
		x0 = std::clamp(x0, 0, int(gx) - 1);
		y0 = std::clamp(y0, 0, int(gy) - 1);
		z0 = std::clamp(z0, 0, int(gz) - 1);
		x1 = std::clamp(x1, 0, int(gx) - 1);
		y1 = std::clamp(y1, 0, int(gy) - 1);
		z1 = std::clamp(z1, 0, int(gz) - 1);
		uint32_t dx = uint32_t(x1 - x0 + 1);
		uint32_t dy = uint32_t(y1 - y0 + 1);
		uint32_t dz = uint32_t(z1 - z0 + 1);
		r_out = make_uint4(uint32_t(x0), uint32_t(y0), uint32_t(z0), (dx & 0x3FFu) | ((dy & 0x3FFu) << 10u) | ((dz & 0x3FFu) << 20u));
		r_vol = dx * dy * dz;
	};

	uint32_t v0 = 0u, v1 = 0u, v2 = 0u;
	compute_box(o0, cascade_voxel_size(0u), kC0BX, kC0BY, kC0BZ, u.mark_c0_min_dims, v0);
	compute_box(o1, cascade_voxel_size(1u), kC1BX, kC1BY, kC1BZ, u.mark_c1_min_dims, v1);
	compute_box(o2, cascade_voxel_size(2u), kC2BX, kC2BY, kC2BZ, u.mark_c2_min_dims, v2);

	u.mark_offsets_cnt = make_uint4(v0, v0 + v1, v0 + v1 + v2, p_mark_brush_count);
	u.seq_budget = make_uint4(
			p_first_new_seq,
			p_latest_seq,
			std::clamp(p_params.dirty_budget_per_frame, 64u, kPoolCapacity),
			p_stress_curr_count);
	u.view_screen = make_uint4(p_params.debug_view, p_screen_w, p_screen_h, p_params.scene_variant);
	return u;
}

} // namespace

// ============================================================================
// Private GPU Resources & Strict-XIR Pass 0 Shaders
// ============================================================================

struct HFSparseVoxelField::Impl {
	// Shared 3D Brick Pool Atlases (98,304 bricks @ 10x10x10 padded)
	Volume<float> sdf_atlas;    // HALF1 (187.5 MiB)
	Volume<float> attr_a_atlas; // BYTE4 (375.0 MiB): mat_id, wetness, snow_frost, paint_cover
	Volume<float> attr_b_atlas; // BYTE4 (375.0 MiB): thermal, dry_crack_scorch, paint_palette_idx, flags

	// 3-Cascade Spatial Index & Dirty Queue
	Buffer<uint> indirection_grid;    // 628,736 uints (2.51 MB)
	Buffer<uint> top_grid_lo;         // 9,824 uints (39 KB)
	Buffer<uint> top_grid_hi;         // 9,824 uints (39 KB)
	Buffer<uint> top_coarse_dist;     // 9,824 uints (39 KB, Chebyshev distance 0..255)
	Buffer<uint> top_coarse_dist_tmp; // 9,824 uints (39 KB, ping-pong relaxation)
	Buffer<uint> free_brick_stack;    // 98,304 uints (393 KB)
	Buffer<uint> dirty_marks;         // 628,736 uints (2.51 MB)
	Buffer<uint> brick_edit_seq;      // 628,736 uints (2.51 MB)

	Buffer<uint> pending_dirty_a;     // 131,072 uints (524 KB)
	Buffer<uint> pending_dirty_b;     // 131,072 uints (524 KB)
	Buffer<uint> dispatch_dirty_q;    // 98,304 uints (393 KB)
	Buffer<uint> bucket_counts;       // 32 uints
	Buffer<uint> bucket_offsets;      // 32 uints
	Buffer<uint> bucket_cursors;      // 32 uints
	Buffer<uint> counters;            // 32 uints

	Buffer<HFGpuVoxelBrush> edit_log_buf;     // 512 ring buffer
	Buffer<HFGpuVoxelBrush> mark_brush_buf;   // 64 per-frame mark descriptors
	Buffer<HFGpuVoxelBrush> stress_brush_buf; // 32 moving stress brushes

	IndirectDispatchBuffer pending_indirect;
	IndirectDispatchBuffer dirty_indirect;

	// Strict-XIR Kernels
	std::optional<Shader1D<Buffer<uint>, Buffer<uint>, Buffer<uint>>> sh_reset_indirection;
	std::optional<Shader1D<Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>>> sh_reset_pool;
	std::optional<Shader1D<
			Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>,
			HFSpike2Uniforms>>
			sh_classify_world;
	std::optional<Shader1D<Buffer<uint>, IndirectDispatchBuffer>> sh_prep_full_rebuild_indirect;

	std::optional<Shader1D<
			Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>,
			Buffer<HFGpuVoxelBrush>, HFSpike2Uniforms>>
			sh_mark_dirty_aabb;
	std::optional<Shader1D<Buffer<uint>, Buffer<uint>, IndirectDispatchBuffer>> sh_prep_pending_indirect;
	std::optional<Shader1D<Buffer<uint>, Buffer<uint>, Buffer<uint>, HFSpike2Uniforms>> sh_bucket_count;
	std::optional<Shader1D<Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>, IndirectDispatchBuffer, HFSpike2Uniforms>> sh_bucket_prefix;
	std::optional<Shader1D<
			Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>,
			Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>,
			HFSpike2Uniforms>>
			sh_bucket_partition_alloc;

	std::optional<Shader1D<
			Volume<float>, Volume<float>, Volume<float>,
			Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>,
			Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>,
			Buffer<HFGpuVoxelBrush>, Buffer<HFGpuVoxelBrush>, HFSpike2Uniforms>>
			sh_rebuild_dirty_bricks;

	std::optional<Shader1D<Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>>> sh_finalize_top_counts;
	std::optional<Shader1D<Buffer<uint>, Buffer<uint>>> sh_relax_coarse_dist;

	// Spike 3 Static-World DSL Blueprint Stamping Kernels
	std::optional<Shader1D<
			Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>,
			Buffer<HFGpuSdfOp>, HFGpuStampDesc, HFSpike2Uniforms>>
			sh_stamp_collect_bricks;
	std::optional<Shader1D<
			Volume<float>, Volume<float>, Volume<float>,
			Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>,
			Buffer<uint>, Buffer<uint>, Buffer<uint>,
			Buffer<HFGpuSdfOp>, HFGpuStampDesc, HFSpike2Uniforms>>
			sh_stamp_rebuild_bricks;

	// Persistent host staging storage (kept alive across async GPU commits!)
	std::array<HFGpuVoxelBrush, kEditLogCapacity> host_edit_log = {};
	std::array<HFGpuVoxelBrush, kMaxMarkBrushesPerFrame> host_mark_brushes = {};
	std::array<HFGpuVoxelBrush, 32u> host_stress_brushes = {};
	std::array<HFGpuVoxelBrush, kStressBrushCount> prev_stress_brushes = {};
	uint32_t prev_stress_count = 0u;

	std::mutex queue_mtx;
	std::vector<HFVoxelBrushPod> queued_brushes;
	uint32_t latest_edit_seq = 0u;
	uint32_t pending_ping_pong = 0u; // 0: curr=A,next=B ; 1: curr=B,next=A
	uint32_t deferred_drain_frames = 0u;

	bool ready = false;
	bool world_initialized = false;
	uint32_t current_scene_variant = 0xFFFFFFFFu;
	double compile_ms = 0.0;

	// Cached host counter snapshot
	std::array<uint32_t, 32u> cached_cnt = {};

	uint32_t vram_sdf_mb() const noexcept {
		const uint64_t texels = uint64_t(kAtlasW) * uint64_t(kAtlasH) * uint64_t(kAtlasD);
		const uint64_t bytes = texels * 2ull;
		return static_cast<uint32_t>((bytes + (1024ull * 1024ull - 1ull)) / (1024ull * 1024ull));
	}
	uint32_t vram_attr_mb() const noexcept {
		const uint64_t texels = uint64_t(kAtlasW) * uint64_t(kAtlasH) * uint64_t(kAtlasD);
		const uint64_t bytes = texels * 8ull; // AttrA (4B) + AttrB (4B)
		return static_cast<uint32_t>((bytes + (1024ull * 1024ull - 1ull)) / (1024ull * 1024ull));
	}
	uint32_t vram_index_mb() const noexcept {
		// indirection + dirty_marks + edit_seq + pending A/B + dispatch + free_stack + top grids
		const uint64_t bytes = (uint64_t(kTotalLogicalBricks) * 3ull + uint64_t(kMaxPendingDirty) * 2ull + uint64_t(kPoolCapacity) * 2ull + uint64_t(kTotalTopCells) * 4ull) * 4ull + 128ull * 1024ull;
		return static_cast<uint32_t>((bytes + (1024ull * 1024ull - 1ull)) / (1024ull * 1024ull));
	}
};

HFSparseVoxelField::HFSparseVoxelField() :
		impl(std::make_unique<Impl>()) {}

HFSparseVoxelField::~HFSparseVoxelField() {
	release();
}

bool HFSparseVoxelField::initialize(Device &p_device, Stream &p_stream, double *r_compile_ms) {
	using Clock = std::chrono::steady_clock;
	auto t0 = Clock::now();

	// 1. Allocate 3-Cascade Brick Pool Atlases & Index Buffers
	impl->sdf_atlas = p_device.create_volume<float>(PixelStorage::HALF1, kAtlasW, kAtlasH, kAtlasD);
	impl->attr_a_atlas = p_device.create_volume<float>(PixelStorage::BYTE4, kAtlasW, kAtlasH, kAtlasD);
	impl->attr_b_atlas = p_device.create_volume<float>(PixelStorage::BYTE4, kAtlasW, kAtlasH, kAtlasD);

	impl->indirection_grid = p_device.create_buffer<uint>(kTotalLogicalBricks);
	impl->top_grid_lo = p_device.create_buffer<uint>(kTotalTopCells);
	impl->top_grid_hi = p_device.create_buffer<uint>(kTotalTopCells);
	impl->top_coarse_dist = p_device.create_buffer<uint>(kTotalTopCells);
	impl->top_coarse_dist_tmp = p_device.create_buffer<uint>(kTotalTopCells);
	impl->free_brick_stack = p_device.create_buffer<uint>(kPoolCapacity);
	impl->dirty_marks = p_device.create_buffer<uint>(kTotalLogicalBricks);
	impl->brick_edit_seq = p_device.create_buffer<uint>(kTotalLogicalBricks);

	impl->pending_dirty_a = p_device.create_buffer<uint>(kMaxPendingDirty);
	impl->pending_dirty_b = p_device.create_buffer<uint>(kMaxPendingDirty);
	impl->dispatch_dirty_q = p_device.create_buffer<uint>(kPoolCapacity);
	impl->bucket_counts = p_device.create_buffer<uint>(32u);
	impl->bucket_offsets = p_device.create_buffer<uint>(32u);
	impl->bucket_cursors = p_device.create_buffer<uint>(32u);
	impl->counters = p_device.create_buffer<uint>(32u);

	impl->edit_log_buf = p_device.create_buffer<HFGpuVoxelBrush>(kEditLogCapacity);
	impl->mark_brush_buf = p_device.create_buffer<HFGpuVoxelBrush>(kMaxMarkBrushesPerFrame);
	impl->stress_brush_buf = p_device.create_buffer<HFGpuVoxelBrush>(32u);

	impl->pending_indirect = p_device.create_indirect_dispatch_buffer(1u);
	impl->dirty_indirect = p_device.create_indirect_dispatch_buffer(1u);

	// ========================================================================
	// 2. Shared 3-Cascade Indexing & Procedural TS-02 World SDF Callables
	// ========================================================================

	Callable decode_brick_global = [](UInt b_idx) noexcept {
		UInt c = def(0u);
		UInt local = def(b_idx);
		UInt gx = def(kC0BX);
		UInt gz = def(kC0BZ);
		$if (b_idx >= kC2BrickOffset) {
			c = 2u;
			local = b_idx - kC2BrickOffset;
			gx = kC2BX;
			gz = kC2BZ;
		}
		$elif (b_idx >= kC1BrickOffset) {
			c = 1u;
			local = b_idx - kC1BrickOffset;
			gx = kC1BX;
			gz = kC1BZ;
		};
		UInt slice = gx * gz;
		UInt by = local / slice;
		UInt rem = local - by * slice;
		UInt bz = rem / gx;
		UInt bx = rem - bz * gx;
		return make_uint4(bx, by, bz, c);
	};

	Callable encode_brick_global = [](UInt c, UInt3 ub) noexcept {
		UInt out = def(0u);
		$if (c == 0u) {
			out = kC0BrickOffset + ub.x + ub.z * kC0BX + ub.y * (kC0BX * kC0BZ);
		}
		$elif (c == 1u) {
			out = kC1BrickOffset + ub.x + ub.z * kC1BX + ub.y * (kC1BX * kC1BZ);
		}
		$else {
			out = kC2BrickOffset + ub.x + ub.z * kC2BX + ub.y * (kC2BX * kC2BZ);
		};
		return out;
	};

	Callable top_linear_idx = [](UInt c, UInt3 m) noexcept {
		UInt out = def(0u);
		$if (c == 0u) {
			out = kC0TopOffset + m.x + m.z * kC0TX + m.y * (kC0TX * kC0TZ);
		}
		$elif (c == 1u) {
			out = kC1TopOffset + m.x + m.z * kC1TX + m.y * (kC1TX * kC1TZ);
		}
		$else {
			out = kC2TopOffset + m.x + m.z * kC2TX + m.y * (kC2TX * kC2TZ);
		};
		return out;
	};

	Callable cascade_origin_vs_dsl = [](UInt c, Var<HFSpike2Uniforms> u) noexcept {
		return ite(c == 0u, u.c0_origin_vs, ite(c == 1u, u.c1_origin_vs, u.c2_origin_vs));
	};

	Callable slot_to_atlas_origin = [](UInt slot) noexcept {
		UInt slice = kPoolBX * kPoolBZ;
		UInt py = slot / slice;
		UInt rem = slot - py * slice;
		UInt pz = rem / kPoolBX;
		UInt px = rem - pz * kPoolBX;
		return make_uint3(px * kBrickPad, py * kBrickPad, pz * kBrickPad);
	};

	Callable smin = [](Float a, Float b, Float k) noexcept {
		Float h = clamp(0.5f + 0.5f * (b - a) / max(k, 1e-4f), 0.0f, 1.0f);
		return lerp(b, a, h) - k * h * (1.0f - h);
	};
	Callable smax = [](Float a, Float b, Float k) noexcept {
		Float h = clamp(0.5f - 0.5f * (b - a) / max(k, 1e-4f), 0.0f, 1.0f);
		return lerp(b, a, h) + k * h * (1.0f - h);
	};
	Callable sd_round_box = [](Float3 p, Float3 b, Float r) noexcept {
		Float3 q = abs(p) - b;
		return length(max(q, make_float3(0.0f))) + min(max(q.x, max(q.y, q.z)), 0.0f) - r;
	};
	Callable sd_capsule = [](Float3 p, Float3 a, Float3 b, Float r) noexcept {
		Float3 pa = p - a;
		Float3 ba = b - a;
		Float h = clamp(dot(pa, ba) / max(dot(ba, ba), 1e-6f), 0.0f, 1.0f);
		return length(pa - ba * h) - r;
	};
	Callable sd_torus = [](Float3 p, Float major_r, Float minor_r) noexcept {
		Float2 q = make_float2(length(p.xz()) - major_r, p.y);
		return length(q) - minor_r;
	};
	Callable sd_capped_cone = [](Float3 p, Float h, Float r1, Float r2) noexcept {
		Float2 q = make_float2(length(p.xz()), p.y);
		Float2 k1 = make_float2(r2, h);
		Float2 k2 = make_float2(r2 - r1, 2.0f * h);
		Float ca_x = q.x - min(q.x, ite(q.y < 0.0f, r1, r2));
		Float ca_y = abs(q.y) - h;
		Float2 ca = make_float2(ca_x, ca_y);
		Float2 cb = q - k1 + k2 * clamp(dot(k1 - q, k2) / max(dot(k2, k2), 1e-6f), 0.0f, 1.0f);
		Float s = ite(cb.x < 0.0f & ca.y < 0.0f, -1.0f, 1.0f);
		return s * sqrt(min(dot(ca, ca), dot(cb, cb)));
	};

	// TS-02 160m x 160m 3-Scale Wasteland + Mud Pit + Broken Porcelain Slope +
	// Elevated Drainage Iron Trough + Far Giant Steam Factory Curtain Wall & Babel Tower.
	//
	// Smoothly feathers fine C0-scale details inside |x|,|z| < 10.4m (well inside C0's +-12m border)
	// so Cascade 0 -> Cascade 1 transitions have ZERO frequency jump or seam cracks!
	//
	// Returns signed distance; writes initial AttrA & AttrB via out refs.
	Callable eval_static_world = [&](Float3 p, UInt scene_variant, Float4 &r_attr_a, Float4 &r_attr_b) noexcept {
		Float out_d = def(p.y);
		r_attr_a = make_float4(float(HF_WMAT_WASTELAND_EARTH) * (1.0f / 255.0f), 0.12f, 0.0f, 0.0f);
		r_attr_b = make_float4(0.50f, 0.08f, 0.0f, 0.0f);

		$if (scene_variant == 1u) {
			// TS-03 Mode A (ART-BENCH-02) & TS-04 Zone A (ART-BENCH-01): clean neutral kiln-atelier studio stage at y = 0!
			out_d = p.y;
			r_attr_a = make_float4(float(HF_WMAT_FACTORY_STONE) * (1.0f / 255.0f), 0.0f, 0.0f, 0.0f);
			r_attr_b = make_float4(0.50f, 0.02f, 0.0f, 0.0f);
		}
		$elif (scene_variant == 2u) {
			// TS-03 Mode B (Mini Act 1 Waste-Clay Slope): gentle 40m x 40m sculpted hillside base ONLY.
			// All buildings (old brick kiln, broken porcelain mounds, drainage trough, wood boardwalk)
			// are 100% pure-code DSL stamped via stamp_blueprint_to_world()!
			Float r_xz = length(p.xz());
			Float slope_z = smoothstep(14.0f, -18.0f, p.z) * 2.4f;
			Float h_roll = 0.22f * sin(p.x * 0.17f) * cos(p.z * 0.15f) + 0.09f * sin(p.x * 0.38f + p.z * 0.31f);
			Float h_basin = -0.32f * exp(-((p.x + 2.5f) * (p.x + 2.5f) + (p.z - 4.5f) * (p.z - 4.5f)) * 0.055f);
			Float h_rim = smoothstep(22.0f, 58.0f, r_xz) * 5.2f;
			Float ty = 0.08f + slope_z + h_roll + h_basin + h_rim;
			out_d = (p.y - ty) * 0.94f;
			Float wet_b = clamp(exp(-((p.x + 2.5f) * (p.x + 2.5f) + (p.z - 4.5f) * (p.z - 4.5f)) * 0.06f) * 0.72f, 0.08f, 0.78f);
			r_attr_a = make_float4(float(HF_WMAT_WASTELAND_EARTH) * (1.0f / 255.0f), wet_b, 0.0f, 0.0f);
			r_attr_b = make_float4(0.50f, 0.22f, 0.0f, 0.0f);
		}
		$elif (scene_variant == 3u) {
			// TS-04 Zone B (ART-BENCH-03 · 3-Act + Finale Miniature Narrative Stage):
			// Foreground kiln terrace + carved shallow water puddle + midground brick plinth +
			// dramatic 120m far Babel Tower / Steam Factory curtain wall & cliff kiln rim overlooking starsea!
			Float r_xz = length(p.xz());
			Float puddle = -0.38f * exp(-((p.x + 3.4f) * (p.x + 3.4f) + (p.z - 2.2f) * (p.z - 2.2f)) * 0.16f);
			Float terr_h = 0.06f * sin(p.x * 0.22f) * cos(p.z * 0.20f) + puddle;
			// Cliff kiln rim drop-off past z < -18m so Finale Starsea cloud sea & 120m Babel tower read dramatically!
			Float cliff_drop = -smoothstep(-16.0f, -26.0f, p.z) * 5.5f;
			Float d = def((p.y - (terr_h + cliff_drop)) * 0.92f);
			Float mat_id = def(float(HF_WMAT_WASTELAND_EARTH));

			// Foreground sculpted clay showcase plinth
			Float d_plinth = sd_capped_cone(p - make_float3(0.0f, -0.04f, 0.4f), 0.16f, 3.6f, 3.3f) - 0.04f;
			Float d_b1 = d;
			d = smin(d, d_plinth, 0.18f);
			$if (d_plinth < d_b1 + 0.06f) {
				mat_id = float(HF_WMAT_LIVE_CLAY);
			};

			// Midground brick industrial ruin arch framing the far Babel silhouette
			Float d_pil_l = sd_round_box(p - make_float3(-6.2f, 2.2f, -10.5f), make_float3(0.85f, 2.3f, 0.90f), 0.12f);
			Float d_pil_r = sd_round_box(p - make_float3(6.2f, 2.2f, -10.5f), make_float3(0.85f, 2.3f, 0.90f), 0.12f);
			Float d_beam = sd_round_box(p - make_float3(0.0f, 4.45f, -10.5f), make_float3(7.4f, 0.48f, 0.95f), 0.12f);
			Float d_arch = smin(min(d_pil_l, d_pil_r), d_beam, 0.22f);
			Float d_b2 = d;
			d = smin(d, d_arch, 0.22f);
			$if (d_arch < d_b2 + 0.14f) {
				mat_id = float(HF_WMAT_KILN_BRICK);
			};

			// Far 80-120m Monumental Steam Factory Wings, Smokestacks & Babel Hat-Colossus Silhouette!
			// Open central gap between left/right factory wings frames the towering Babel spire & deep Starsea!
			Float d_wall_l = sd_round_box(p - make_float3(-44.0f, 7.5f, -76.0f), make_float3(26.0f, 9.5f, 4.5f), 0.7f);
			Float d_wall_r = sd_round_box(p - make_float3(44.0f, 7.5f, -76.0f), make_float3(26.0f, 9.5f, 4.5f), 0.7f);
			Float d_stk_l = sd_capped_cone(p - make_float3(-28.0f, 18.0f, -78.0f), 17.5f, 3.8f, 1.9f) - 0.35f;
			Float d_stk_r = sd_capped_cone(p - make_float3(28.0f, 18.0f, -78.0f), 17.5f, 3.8f, 1.9f) - 0.35f;
			Float d_bab0 = sd_capped_cone(p - make_float3(0.0f, 11.5f, -82.0f), 13.0f, 9.5f, 4.8f) - 0.5f;
			Float d_bab1 = sd_capped_cone(p - make_float3(0.0f, 26.5f, -82.0f), 10.5f, 5.2f, 1.4f) - 0.45f;
			Float d_bab_b = sd_torus(p - make_float3(0.0f, 21.0f, -82.0f), 8.8f, 1.45f);
			Float d_far = min(min(min(d_wall_l, d_wall_r), min(d_stk_l, d_stk_r)), smin(smin(d_bab0, d_bab1, 1.4f), d_bab_b, 1.1f));
			Float d_b3 = d;
			d = min(d, d_far);
			$if (d_far < d_b3 + 0.5f) {
				mat_id = float(HF_WMAT_FACTORY_STONE);
			};

			Float wet0 = clamp(exp(-((p.x + 3.4f) * (p.x + 3.4f) + (p.z - 2.2f) * (p.z - 2.2f)) * 0.14f) * 0.72f, 0.06f, 0.80f);
			r_attr_a = make_float4(mat_id * (1.0f / 255.0f), wet0, 0.0f, 0.0f);
			r_attr_b = make_float4(0.50f, 0.08f, 0.0f, 0.0f);
			out_d = d;
		}
		$elif (scene_variant == 4u) {
			// TS-04 Zone C (ART-BENCH-04 · Weather x Day/Night x Water/Fire Reaction Lab):
			// Clean horizontal lab terrace (y=0) with:
			//   - Left carved shallow water basin (x in [-6.8..-2.2], z in [-2.6..+2.6], floor y=-0.42m)
			//   - Center open & sheltered kiln shed roof slab (x in [-1.5..+1.5], z in [-1.8..+1.8], roof y=2.15m)
			//   - Right open mud/snow/fire hearth testing pad (x in [+2.2..+7.5])
			Float2 wb = abs(p.xz() - make_float2(-4.5f, 0.0f)) - make_float2(2.35f, 2.55f);
			Float d_basin_xz = max(wb.x, wb.y);
			Float basin_mask = 1.0f - smoothstep(-0.28f, 0.22f, d_basin_xz);
			Float floor_y = -0.44f * basin_mask;
			Float d = def((p.y - floor_y) * 0.94f);
			Float mat_id = def(float(HF_WMAT_WASTELAND_EARTH));

			// Left basin brick curb rim
			Float d_curb_out = sd_round_box(p - make_float3(-4.5f, 0.10f, 0.0f), make_float3(2.65f, 0.22f, 2.85f), 0.06f);
			Float d_curb_in = sd_round_box(p - make_float3(-4.5f, 0.16f, 0.0f), make_float3(2.22f, 0.35f, 2.42f), 0.05f);
			Float d_curb = max(d_curb_out, -d_curb_in);
			Float d_b1 = d;
			d = smin(d, d_curb, 0.08f);
			$if (d_curb < d_b1 + 0.04f) {
				mat_id = float(HF_WMAT_KILN_BRICK);
			};

			// Center half-sheltered Old Kiln Shed (back wall + 2 side pillars + exposed top roof at y=2.25m!)
			Float d_roof = sd_round_box(p - make_float3(0.0f, 2.30f, 0.0f), make_float3(1.85f, 0.16f, 1.85f), 0.06f);
			Float d_back = sd_round_box(p - make_float3(0.0f, 1.15f, -1.68f), make_float3(1.75f, 1.18f, 0.18f), 0.06f);
			Float d_pl = sd_round_box(p - make_float3(-1.60f, 1.15f, 1.50f), make_float3(0.18f, 1.18f, 0.18f), 0.05f);
			Float d_pr = sd_round_box(p - make_float3(1.60f, 1.15f, 1.50f), make_float3(0.18f, 1.18f, 0.18f), 0.05f);
			Float d_shed = min(min(d_roof, d_back), min(d_pl, d_pr));
			Float d_b2 = d;
			d = min(d, d_shed);
			$if (d_shed < d_b2 + 0.04f) {
				mat_id = float(HF_WMAT_KILN_BRICK);
			};

			r_attr_a = make_float4(mat_id * (1.0f / 255.0f), 0.04f, 0.0f, 0.0f);
			r_attr_b = make_float4(0.50f, 0.04f, 0.0f, 0.0f);
			out_d = d;
		}
		$elif (scene_variant == 5u) {
			// TS-05 Semantic Deformation & Water/Fire Skill Sandbox Theater (all 9 booths inside C0 +-12m @ 3.125cm!):
			//   - Central Booth 9 (0, 0): Left shallow water basin (-2.5, 0) + Right kiln hearth pad (+2.5, 0)
			//   - Booth 3 (7.2, 4.8): Wet bubbling mud sludge pit (ready for SEM-03 heat bake & crust shatter!)
			//   - Outer ring R=8.5m: Clean plaza pads for Booths 1..8 + distant 75m Steam Factory & Babel silhouette
			Float2 wb9 = abs(p.xz() - make_float2(-2.5f, 0.0f)) - make_float2(1.45f, 1.55f);
			Float d_wb9 = max(wb9.x, wb9.y);
			Float water_pit = 1.0f - smoothstep(-0.22f, 0.18f, d_wb9);

			Float d_sludge_r = length(p.xz() - make_float2(7.2f, 4.8f));
			Float sludge_pit = 1.0f - smoothstep(1.35f, 2.35f, d_sludge_r);
			Float sludge_ripple = (0.045f * sin(p.x * 3.2f + p.z * 2.7f) + 0.03f * cos(p.x * 5.4f - p.z * 4.8f)) * sludge_pit;

			Float floor_y = -0.38f * water_pit - 0.14f * sludge_pit + sludge_ripple;
			Float d = def((p.y - floor_y) * 0.94f);
			Float mat_id = def(float(HF_WMAT_WASTELAND_EARTH));

			// Central Booth 9 shallow water basin brick curb
			Float d_c9_out = sd_round_box(p - make_float3(-2.5f, 0.08f, 0.0f), make_float3(1.68f, 0.18f, 1.78f), 0.05f);
			Float d_c9_in = sd_round_box(p - make_float3(-2.5f, 0.14f, 0.0f), make_float3(1.36f, 0.30f, 1.46f), 0.04f);
			Float d_c9 = max(d_c9_out, -d_c9_in);
			Float d_b1 = d;
			d = smin(d, d_c9, 0.06f);
			$if (d_c9 < d_b1 + 0.04f) {
				mat_id = float(HF_WMAT_KILN_BRICK);
			};

			// Subtle kiln brick plaza curb ring around outer perimeter (R=11.4m)
			Float ring_d = abs(length(p.xz()) - 11.4f) - 0.24f;
			Float d_ring = max(ring_d, abs(p.y - 0.08f) - 0.14f);
			Float d_b2 = d;
			d = smin(d, d_ring, 0.06f);
			$if (d_ring < d_b2 + 0.03f) {
				mat_id = float(HF_WMAT_KILN_BRICK);
			};

			// Far 75m Steam Factory silhouette + Babel spire so 24h ToD & Starsea vistas look cinematic
			Float d_wl = sd_round_box(p - make_float3(-44.0f, 8.5f, -74.0f), make_float3(26.0f, 10.0f, 4.5f), 0.7f);
			Float d_wr = sd_round_box(p - make_float3(44.0f, 8.5f, -74.0f), make_float3(26.0f, 10.0f, 4.5f), 0.7f);
			Float d_sl = sd_capped_cone(p - make_float3(-28.0f, 19.0f, -76.0f), 18.0f, 3.8f, 1.9f) - 0.35f;
			Float d_sr = sd_capped_cone(p - make_float3(28.0f, 19.0f, -76.0f), 18.0f, 3.8f, 1.9f) - 0.35f;
			Float d_b0 = sd_capped_cone(p - make_float3(0.0f, 12.0f, -80.0f), 13.0f, 9.2f, 4.6f) - 0.5f;
			Float d_b_sp = sd_capped_cone(p - make_float3(0.0f, 26.5f, -80.0f), 10.5f, 5.0f, 1.5f) - 0.45f;
			Float d_far = min(min(min(d_wl, d_wr), min(d_sl, d_sr)), smin(d_b0, d_b_sp, 1.4f));
			Float d_b3 = d;
			d = min(d, d_far);
			$if (d_far < d_b3 + 0.45f) {
				mat_id = float(HF_WMAT_FACTORY_STONE);
			};

			// Booth 3 mud sludge pit starts glossy wet (0.88), rest of plaza clean & dry (0.04)
			Float wet0 = clamp(0.04f + sludge_pit * 0.84f + water_pit * 0.90f, 0.0f, 0.96f);
			r_attr_a = make_float4(mat_id * (1.0f / 255.0f), wet0, 0.0f, 0.0f);
			r_attr_b = make_float4(0.50f, 0.04f, 0.0f, 0.0f);
			out_d = d;
		}
		$elif (scene_variant == 6u) {
			// TS-06 Playable Bridge Arena & Combat v2.0 Feel Sandbox (all core zones inside C0 +-12m @ 3.125cm!):
			//   - Central Courtyard (0, 0, +1.5): clean ground for hats, pure-white primer coverage & combat relay
			//   - NW Broken Porcelain Climbable Slope (x in [-9.2..-3.0], z in [-7.2..-1.2]): smooth ramp to y=1.55m terrace!
			//   - SW Dynamic Wet Mud Sludge Basin (center (-5.2, 0, +4.8), r=3.0m): wet porous mud for dig/pile/bake
			//   - SE Shallow Water Clay-Replenish Pool (center (+5.2, 0, +4.5), floor y=-0.40m, open W entry ramp!)
			//   - NE Sheltered Old Brick Kiln (center (+5.8, 0, -5.2), roof y=2.35m, hearth inside!)
			//   - N-Center Recessed Gear Pit (center (0.0, 0, -6.4), r=3.5m, floor y=-0.20m) hosting 120fps brass gear!

			// 1. NW Climbable Porcelain Slope rising gently (~20 deg) from BOTH East (x=-2.4..-7.2) and South (z=+0.6..-3.2) to y=1.55m terrace!
			Float ramp_u = smoothstep(-2.4f, -7.2f, p.x);
			Float ramp_z_mask = smoothstep(-8.2f, -6.2f, p.z) * smoothstep(0.6f, -3.2f, p.z);
			Float ramp_x_mask = smoothstep(-10.4f, -8.8f, p.x) * smoothstep(-2.0f, -3.4f, p.x);
			Float slope_y = 1.55f * ramp_u * ramp_z_mask * ramp_x_mask;

			// 2. SW Wet Mud Sludge Pit
			Float d_mud_r = length(p.xz() - make_float2(-5.2f, 4.8f));
			Float mud_mask = 1.0f - smoothstep(1.8f, 3.1f, d_mud_r);
			Float mud_y = -0.10f * mud_mask + (0.025f * sin(p.x * 2.8f + p.z * 2.4f)) * mud_mask;

			// 3. SE Shallow Water Pool (center +5.2, +4.5, inner 3.2m x 3.2m, floor y=-0.40m, gentle W ramp!)
			Float2 wp_d = abs(p.xz() - make_float2(5.2f, 4.5f)) - make_float2(1.55f, 1.55f);
			Float pool_mask = 1.0f - smoothstep(-0.28f, 0.28f, max(wp_d.x, wp_d.y));
			Float pool_y = -0.40f * pool_mask;

			// 4. N-Center Shallow Gear Pit (center 0, -6.4, r=3.45m, recessed -0.18m so gear deck sits at y=+0.12m)
			Float d_gear_r = length(p.xz() - make_float2(0.0f, -6.4f));
			Float gear_pit = 1.0f - smoothstep(2.95f, 3.65f, d_gear_r);
			Float gear_pit_y = -0.18f * gear_pit;

			Float floor_y = slope_y + mud_y + pool_y + gear_pit_y;
			Float d = def((p.y - floor_y) * 0.88f);
			Float mat_id = def(float(HF_WMAT_WASTELAND_EARTH));
			$if (slope_y > 0.10f) {
				mat_id = float(HF_WMAT_PORCELAIN_SHARD);
			};

			// SE Water Pool Brick Curb on N, E, S sides ONLY (West side open for smooth walk-in entry!)
			Float d_pc_out = sd_round_box(p - make_float3(5.2f, 0.08f, 4.5f), make_float3(1.88f, 0.16f, 1.88f), 0.05f);
			Float d_pc_in = sd_round_box(p - make_float3(5.2f, 0.14f, 4.5f), make_float3(1.52f, 0.30f, 1.52f), 0.04f);
			Float d_pc_gap = sd_round_box(p - make_float3(3.45f, 0.10f, 4.5f), make_float3(0.45f, 0.36f, 1.15f), 0.04f);
			Float d_pcurb = max(max(d_pc_out, -d_pc_in), -d_pc_gap);
			Float d_b1 = d;
			d = smin(d, d_pcurb, 0.06f);
			$if (d_pcurb < d_b1 + 0.04f) {
				mat_id = float(HF_WMAT_KILN_BRICK);
			};

			// NE Sheltered Old Brick Kiln (center +5.8, -5.2; clear 2.2m interior height, open SW front!)
			Float3 kp = p - make_float3(5.8f, 0.0f, -5.2f);
			Float d_k_roof = sd_round_box(kp - make_float3(0.0f, 2.38f, 0.0f), make_float3(2.15f, 0.16f, 2.05f), 0.06f);
			Float d_k_back = sd_round_box(kp - make_float3(0.0f, 1.18f, -1.88f), make_float3(2.05f, 1.22f, 0.18f), 0.06f);
			Float d_k_east = sd_round_box(kp - make_float3(1.92f, 1.18f, -0.15f), make_float3(0.18f, 1.22f, 1.72f), 0.06f);
			Float d_k_pl = sd_round_box(kp - make_float3(-1.90f, 1.18f, 1.68f), make_float3(0.20f, 1.22f, 0.20f), 0.05f);
			Float d_k_pr = sd_round_box(kp - make_float3(1.90f, 1.18f, 1.68f), make_float3(0.20f, 1.22f, 0.20f), 0.05f);
			Float d_kiln = min(min(d_k_roof, d_k_back), min(d_k_east, min(d_k_pl, d_k_pr)));
			Float d_b2 = d;
			d = min(d, d_kiln);
			$if (d_kiln < d_b2 + 0.04f) {
				mat_id = float(HF_WMAT_KILN_BRICK);
			};

			// Outer Arena Perimeter Brick Curb (R = 11.4m, height 0.42m acts as crisp arena wall!)
			Float ring_d = abs(length(p.xz()) - 11.4f) - 0.26f;
			Float d_ring = max(ring_d, abs(p.y - 0.22f) - 0.28f);
			Float d_b3 = d;
			d = smin(d, d_ring, 0.06f);
			$if (d_ring < d_b3 + 0.03f) {
				mat_id = float(HF_WMAT_KILN_BRICK);
			};

			// Distant 75m Steam Factory & Babel Tower Silhouette
			Float d_wl = sd_round_box(p - make_float3(-44.0f, 8.5f, -74.0f), make_float3(26.0f, 10.0f, 4.5f), 0.7f);
			Float d_wr = sd_round_box(p - make_float3(44.0f, 8.5f, -74.0f), make_float3(26.0f, 10.0f, 4.5f), 0.7f);
			Float d_sl = sd_capped_cone(p - make_float3(-28.0f, 19.0f, -76.0f), 18.0f, 3.8f, 1.9f) - 0.35f;
			Float d_sr = sd_capped_cone(p - make_float3(28.0f, 19.0f, -76.0f), 18.0f, 3.8f, 1.9f) - 0.35f;
			Float d_b0 = sd_capped_cone(p - make_float3(0.0f, 12.0f, -80.0f), 13.0f, 9.2f, 4.6f) - 0.5f;
			Float d_b_sp = sd_capped_cone(p - make_float3(0.0f, 26.5f, -80.0f), 10.5f, 5.0f, 1.5f) - 0.45f;
			Float d_far = min(min(min(d_wl, d_wr), min(d_sl, d_sr)), smin(d_b0, d_b_sp, 1.4f));
			Float d_b4 = d;
			d = min(d, d_far);
			$if (d_far < d_b4 + 0.45f) {
				mat_id = float(HF_WMAT_FACTORY_STONE);
			};

			Float wet0 = clamp(0.04f + mud_mask * 0.76f + pool_mask * 0.92f, 0.0f, 0.96f);
			r_attr_a = make_float4(mat_id * (1.0f / 255.0f), wet0, 0.0f, 0.0f);
			r_attr_b = make_float4(0.50f, 0.04f, 0.0f, 0.0f);
			out_d = d;
		}
		$else {
			// TS-02 Default: 160m x 160m 3-Scale Wasteland + Mud Pit + Broken Porcelain Slope + Drainage Trough + Far Factory
			Float r_xz = length(p.xz());
			Float max_xz = max(abs(p.x), abs(p.z));

			// 1. Continuous macro terrain across all 192m x 192m
			Float h_pit = -0.58f * exp(-r_xz * r_xz * 0.036f);
			Float h_undul = 0.24f * sin(p.x * 0.11f) * cos(p.z * 0.10f) + 0.12f * sin(p.x * 0.23f - p.z * 0.19f);
			Float h_slope = smoothstep(10.5f, 44.0f, r_xz) * 3.6f + smoothstep(42.0f, 82.0f, r_xz) * 6.8f;
			Float h_terrace = 0.22f * sin(h_slope * 2.1f) * smoothstep(11.0f, 17.0f, r_xz);

			// C0 fine mud-pit surface ripples (strictly feathered to 0 by |x|,|z|=10.2m for seamless C0->C1!)
			Float c0_fade = 1.0f - smoothstep(7.8f, 10.2f, max_xz);
			Float h_c0_ripple = (0.045f * sin(p.x * 1.6f + p.z * 1.1f) + 0.028f * cos(p.x * 2.9f - p.z * 2.5f)) * c0_fade;

			Float terrain_y = 0.12f + h_pit + h_undul + h_slope + h_terrace + h_c0_ripple;
			Float slope_grad = smoothstep(9.0f, 36.0f, r_xz) * 0.24f + 0.05f;
			Float d_terrain = (p.y - terrain_y) * rsqrt(1.0f + slope_grad * slope_grad);

			Float d = def(d_terrain);
			Float mat_id = def(float(HF_WMAT_WASTELAND_EARTH));

			// 2. Cascade 0 near-field clay basin plinth & sculpted mounds (inside |x|,|z| < 9m)
			Float d_plinth = sd_capped_cone(p - make_float3(0.0f, -0.05f, 0.0f), 0.22f, 2.35f, 2.05f) - 0.05f;
			Float d_hearth = sd_capped_cone(p - make_float3(-5.2f, 0.25f, 3.4f), 0.55f, 1.35f, 0.72f) - 0.12f;
			Float d_mound = sd_round_box(p - make_float3(5.0f, 0.18f, -3.2f), make_float3(1.15f, 0.42f, 0.95f), 0.24f);
			Float d_c0_props = min(d_plinth, min(d_hearth, d_mound));
			Float d_with_c0 = smin(d, d_c0_props, 0.22f);
			$if (d_c0_props < d + 0.12f) {
				mat_id = ite(d_hearth < d_plinth & d_hearth < d_mound, float(HF_WMAT_KILN_BRICK), float(HF_WMAT_LIVE_CLAY));
			};
			d = d_with_c0;

			// 3. Cascade 1 mid-field: Broken Porcelain Terraced Slope (left bank) & Kiln Brick Ruins (right bank)
			Float d_porc_1 = sd_round_box(p - make_float3(-18.5f, 1.85f, -4.0f), make_float3(4.2f, 1.45f, 9.5f), 0.45f);
			Float d_porc_2 = sd_round_box(p - make_float3(-22.5f, 3.45f, -5.5f), make_float3(3.4f, 1.75f, 7.2f), 0.45f);
			Float d_porc = smin(d_porc_1, d_porc_2, 0.55f);
			Float d_before_porc = d;
			d = smin(d, d_porc, 0.45f);
			$if (d_porc < d_before_porc + 0.25f) {
				mat_id = float(HF_WMAT_PORCELAIN_SHARD);
			};

			Float d_ruin_a = sd_round_box(p - make_float3(18.5f, 2.5f, -4.5f), make_float3(1.1f, 2.4f, 1.2f), 0.18f);
			Float d_ruin_b = sd_round_box(p - make_float3(18.5f, 2.5f, 3.5f), make_float3(1.1f, 2.4f, 1.2f), 0.18f);
			Float d_ruin_lintel = sd_round_box(p - make_float3(18.5f, 4.9f, -0.5f), make_float3(1.25f, 0.65f, 5.4f), 0.16f);
			Float d_ruins = smin(min(d_ruin_a, d_ruin_b), d_ruin_lintel, 0.28f);
			Float d_before_ruin = d;
			d = smin(d, d_ruins, 0.30f);
			$if (d_ruins < d_before_ruin + 0.20f) {
				mat_id = float(HF_WMAT_KILN_BRICK);
			};

			// 4. Cascade 1 Elevated Industrial Drainage Iron Trough (z = -18m, x in [-26..+26], y = 5.2m)
			Float d_trough_outer = sd_round_box(p - make_float3(0.0f, 5.2f, -18.0f), make_float3(26.0f, 1.05f, 1.45f), 0.16f);
			Float d_trough_cut = sd_round_box(p - make_float3(0.0f, 5.75f, -18.0f), make_float3(26.6f, 0.85f, 0.88f), 0.10f);
			Float d_trough_beam = max(d_trough_outer, -d_trough_cut);
			Float px_rep = p.x - clamp(floor(p.x / 10.0f + 0.5f), -2.0f, 2.0f) * 10.0f;
			Float d_piers = sd_round_box(make_float3(px_rep, p.y - 2.3f, p.z + 18.0f), make_float3(0.85f, 2.95f, 1.05f), 0.14f);
			Float d_trough = smin(d_trough_beam, d_piers, 0.22f);
			Float d_before_tr = d;
			d = min(d, d_trough);
			$if (d_trough < d_before_tr + 0.05f) {
				mat_id = float(HF_WMAT_IRON_TROUGH);
			};

			// 5. Cascade 2 Far Giant Steam Factory Curtain Wall, Smokestacks & Babel Hat-Colossus
			Float d_wall = sd_round_box(p - make_float3(0.0f, 15.0f, -68.0f), make_float3(74.0f, 18.0f, 4.2f), 0.65f);
			Float bx_rep = p.x - clamp(floor(p.x / 16.0f + 0.5f), -4.0f, 4.0f) * 16.0f;
			Float d_buttress = sd_round_box(make_float3(bx_rep, p.y - 17.5f, p.z + 64.5f), make_float3(2.2f, 20.5f, 2.8f), 0.5f);
			Float d_stack_l = sd_capped_cone(p - make_float3(-42.0f, 29.0f, -71.0f), 27.0f, 5.2f, 2.8f) - 0.4f;
			Float d_stack_r = sd_capped_cone(p - make_float3(42.0f, 29.0f, -71.0f), 27.0f, 5.2f, 2.8f) - 0.4f;
			Float d_babel_base = sd_capped_cone(p - make_float3(0.0f, 24.0f, -74.0f), 24.0f, 14.5f, 7.5f) - 0.6f;
			Float d_babel_spire = sd_capped_cone(p - make_float3(0.0f, 49.0f, -74.0f), 16.0f, 7.8f, 2.8f) - 0.5f;
			Float d_babel_brim = sd_torus(p - make_float3(0.0f, 45.0f, -74.0f), 11.5f, 1.85f);
			Float d_babel = smin(smin(d_babel_base, d_babel_spire, 1.8f), d_babel_brim, 1.4f);

			Float d_cliff_l = sd_round_box(p - make_float3(-76.0f, 11.0f, -18.0f), make_float3(6.5f, 14.0f, 54.0f), 1.5f);
			Float d_cliff_r = sd_round_box(p - make_float3(76.0f, 11.0f, -18.0f), make_float3(6.5f, 14.0f, 54.0f), 1.5f);

			Float d_far = min(min(d_wall, d_buttress), min(min(d_stack_l, d_stack_r), d_babel));
			d_far = min(d_far, min(d_cliff_l, d_cliff_r));

			Float d_before_far = d;
			d = smin(d, d_far, 1.2f);
			$if (d_far < d_before_far + 0.6f) {
				mat_id = float(HF_WMAT_FACTORY_STONE);
			};

			Float pit_wet = clamp(exp(-r_xz * r_xz * 0.045f) * 0.78f * smoothstep(0.6f, -0.35f, p.y), 0.0f, 0.85f);
			Float hearth_d = length(p - make_float3(-5.2f, 0.45f, 3.4f));
			Float heat_w = clamp(exp(-hearth_d * hearth_d * 0.22f) * 0.92f, 0.0f, 1.0f);
			Float frost_d = length(p.xz() - make_float2(6.5f, -5.5f));
			Float snow_w = clamp(exp(-frost_d * frost_d * 0.08f) * 0.75f, 0.0f, 0.9f);
			Float dry_w = clamp(smoothstep(4.5f, 10.0f, r_xz) * (1.0f - smoothstep(14.0f, 24.0f, r_xz)) * 0.48f + heat_w * 0.55f, 0.0f, 0.9f);

			Float thermal = clamp(0.50f + heat_w * 0.46f - snow_w * 0.42f, 0.0f, 1.0f);
			Float wetness = clamp(pit_wet * (1.0f - heat_w * 0.8f) * (1.0f - snow_w * 0.6f), 0.0f, 1.0f);

			r_attr_a = make_float4(mat_id * (1.0f / 255.0f), wetness, snow_w, 0.0f);
			r_attr_b = make_float4(thermal, dry_w, 0.0f, 0.0f);
			out_d = d;
		};
		return out_d;
	};

	// Evaluate brush signed distance for all 4 shapes (SPHERE, CAPSULE, CONE, NOISE_BLOB).
	Callable eval_brush_sdf = [&](Float3 wp, Var<HFGpuVoxelBrush> br) noexcept {
		UInt shape = br.shape_op_seq.x;
		Float3 pA = br.pos_radius.xyz();
		Float rad = br.pos_radius.w;
		Float db = def(length(wp - pA) - rad);
		$if (shape == uint(HF_VBRUSH_SHAPE_CAPSULE)) {
			db = sd_capsule(wp, pA, br.pos_b_smooth.xyz(), rad);
		}
		$elif (shape == uint(HF_VBRUSH_SHAPE_CONE)) {
			Float h = max(br.pos_b_smooth.y, rad);
			db = sd_capped_cone(wp - pA, h, rad, max(rad * 0.22f, 0.05f));
		}
		$elif (shape == uint(HF_VBRUSH_SHAPE_NOISE_BLOB)) {
			Float disp = (sin(wp.x * 4.7f + 0.3f) * cos(wp.y * 4.3f - 0.5f) * sin(wp.z * 5.1f + 0.8f) * 0.16f +
								 sin((wp.x + wp.z) * 9.5f) * cos((wp.y - wp.x) * 8.7f) * 0.06f) *
					rad;
			db = length(wp - pA) - rad + disp;
		};
		return db;
	};

	// Apply one brush operation (ADD / SUB / SMIN / PAINT / WET / HEAT / FREEZE / WATER / REVERT)
	// in-place to voxel (d, attr_a, attr_b).
	Callable apply_brush_to_voxel = [&](Float3 wp, Float vs, UInt scene_variant, Var<HFGpuVoxelBrush> br, Bool mark_user_flag,
											Float &io_d, Float4 &io_attr_a, Float4 &io_attr_b) noexcept {
		UInt op = br.shape_op_seq.y;
		$if (op == uint(HF_VBRUSH_OP_ERASE_MARK)) {
			$return();
		};
		Float db = eval_brush_sdf(wp, br);
		Float k = max(br.pos_b_smooth.w, 0.02f);
		Float str = br.strength_aux.x;
		UInt packed_mp = br.shape_op_seq.z;
		UInt mat_enc = packed_mp & 0xFFu;
		UInt pal_enc = (packed_mp >> 8u) & 0xFFu;

		Float flag_bit = ite(mark_user_flag, float(kFlagUserEdited) * (1.0f / 255.0f), 0.0f);

		$if (op == uint(HF_VBRUSH_OP_ADD)) {
			Float prev_d = io_d;
			io_d = min(io_d, db);
			$if (db < prev_d + vs * 2.0f) {
				Float new_mat = ite(mat_enc > 0u, cast<float>(mat_enc - 1u) * (1.0f / 255.0f), float(HF_WMAT_LIVE_CLAY) * (1.0f / 255.0f));
				io_attr_a.x = new_mat;
				io_attr_a.y = max(io_attr_a.y, 0.55f * str);
				io_attr_b.w = max(io_attr_b.w, flag_bit);
			};
		}
		$elif (op == uint(HF_VBRUSH_OP_SUB)) {
			Float prev_d = io_d;
			io_d = smax(io_d, -db, k);
			$if (abs(db) < k * 1.5f + vs * 3.0f & prev_d < k + vs * 3.0f) {
				io_attr_a.y = max(io_attr_a.y, 0.65f * str); // freshly carved damp inner mud
				io_attr_a.z *= 0.25f;                        // clears surface snow where carved
				io_attr_a.w *= 0.25f;                        // breaks surface paint where carved
				io_attr_b.w = max(io_attr_b.w, flag_bit);
			};
		}
		$elif (op == uint(HF_VBRUSH_OP_SMIN)) {
			Float prev_d = io_d;
			io_d = smin(io_d, db, k);
			$if (db < prev_d + k * 0.70f + vs * 2.0f) {
				Float new_mat = ite(mat_enc > 0u, cast<float>(mat_enc - 1u) * (1.0f / 255.0f), float(HF_WMAT_LIVE_CLAY) * (1.0f / 255.0f));
				io_attr_a.x = new_mat;
				io_attr_a.y = max(io_attr_a.y, 0.80f * str);
				io_attr_a.z *= 0.20f;
				io_attr_b.x = lerp(io_attr_b.x, 0.48f, 0.5f * str);
				io_attr_b.y *= 0.25f;
				io_attr_b.w = max(io_attr_b.w, flag_bit);
			};
		}
		$elif (op == uint(HF_VBRUSH_OP_PAINT)) {
			Float w = clamp(1.0f - max(db, 0.0f) / max(k, 0.08f), 0.0f, 1.0f) * str;
			$if (db <= k & w > 0.005f) {
				io_attr_a.w = clamp(lerp(io_attr_a.w, 1.0f, w), 0.0f, 1.0f);
				io_attr_b.z = cast<float>(pal_enc) * (1.0f / 255.0f);
				io_attr_b.y *= (1.0f - w * 0.7f);
				io_attr_b.w = max(io_attr_b.w, flag_bit);
			};
		}
		$elif (op == uint(HF_VBRUSH_OP_WET)) {
			Float w = clamp(1.0f - max(db, 0.0f) / max(k, 0.08f), 0.0f, 1.0f) * str;
			$if (db <= k & w > 0.005f) {
				io_attr_a.y = clamp(lerp(io_attr_a.y, 1.0f, w), 0.0f, 1.0f);
				io_attr_a.z *= (1.0f - w * 0.75f);
				io_attr_b.x = lerp(io_attr_b.x, 0.42f, w * 0.6f);
				io_attr_b.y *= (1.0f - w * 0.85f);
				io_attr_b.w = max(io_attr_b.w, flag_bit);
			};
		}
		$elif (op == uint(HF_VBRUSH_OP_HEAT)) {
			Float w = clamp(1.0f - max(db, 0.0f) / max(k, 0.08f), 0.0f, 1.0f) * str;
			$if (db <= k & w > 0.005f) {
				io_attr_b.x = clamp(lerp(io_attr_b.x, 1.0f, w), 0.0f, 1.0f);
				io_attr_b.y = clamp(lerp(io_attr_b.y, 0.95f, w * 0.85f), 0.0f, 1.0f);
				io_attr_a.y *= (1.0f - w * 0.92f);
				io_attr_a.z *= (1.0f - w);
				io_attr_b.w = max(io_attr_b.w, flag_bit);
			};
		}
		$elif (op == uint(HF_VBRUSH_OP_FREEZE)) {
			Float w = clamp(1.0f - max(db, 0.0f) / max(k, 0.08f), 0.0f, 1.0f) * str;
			$if (db <= k & w > 0.005f) {
				io_attr_b.x = clamp(lerp(io_attr_b.x, 0.02f, w), 0.0f, 1.0f);
				io_attr_a.z = clamp(lerp(io_attr_a.z, 1.0f, w), 0.0f, 1.0f);
				io_attr_a.y *= (1.0f - w * 0.70f);
				io_attr_b.w = max(io_attr_b.w, flag_bit);
			};
		}
		$elif (op == uint(HF_VBRUSH_OP_WATER)) {
			Float w = clamp(1.0f - max(db, 0.0f) / max(k, 0.08f), 0.0f, 1.0f) * str;
			$if (db <= k & w > 0.005f) {
				io_attr_a.y = clamp(lerp(io_attr_a.y, 1.0f, w), 0.0f, 1.0f);
				io_attr_a.z *= (1.0f - w * 0.9f);
				io_attr_a.w *= (1.0f - w * 0.45f);
				io_attr_b.x = lerp(io_attr_b.x, 0.35f, w * 0.85f);
				io_attr_b.y *= (1.0f - w);
				io_attr_b.w = max(io_attr_b.w, flag_bit);
			};
		}
		$elif (op == uint(HF_VBRUSH_OP_REVERT)) {
			$if (db <= k) {
				Float4 st_a = make_float4(0.0f);
				Float4 st_b = make_float4(0.0f);
				Float st_d = eval_static_world(wp, scene_variant, st_a, st_b);
				io_d = st_d;
				io_attr_a = st_a;
				io_attr_b = st_b;
			};
		};
	};

	// Lock-free atomic pop from GPU FreeBrickStack.
	Callable pop_free_slot = [](BufferUInt cnt, BufferUInt free_stack) noexcept {
		UInt slot = def(0xFFFFFFFFu);
		$loop {
			UInt cur = cnt.read(kS2CntFreeTop);
			$if (cur == 0u) {
				$break;
			};
			UInt prev = cnt.atomic(kS2CntFreeTop).compare_exchange(cur, cur - 1u);
			$if (prev == cur) {
				slot = free_stack.read(cur - 1u);
				$break;
			};
		};
		return slot;
	};

	// ========================================================================
	// 3. Compile All Strict-XIR Pass 0 & World Init Kernels
	// ========================================================================

	Kernel1D k_reset_indirection = [&](BufferUInt ind_grid, BufferUInt d_marks, BufferUInt edit_seq) noexcept {
		set_block_size(256u);
		UInt i = dispatch_id().x;
		$if (i < kTotalLogicalBricks) {
			ind_grid.write(i, kIndEmptyOutside);
			d_marks.write(i, 0u);
			edit_seq.write(i, 0u);
		};
	};

	Kernel1D k_reset_pool = [&](BufferUInt free_stack, BufferUInt top_lo, BufferUInt top_hi, BufferUInt top_dist, BufferUInt cnt) noexcept {
		set_block_size(256u);
		UInt i = dispatch_id().x;
		$if (i < kPoolCapacity) {
			free_stack.write(i, kPoolCapacity - 1u - i);
		};
		$if (i < kTotalTopCells) {
			top_lo.write(i, 0u);
			top_hi.write(i, 0u);
			top_dist.write(i, 3u);
		};
		$if (i < 32u) {
			cnt.write(i, ite(i == kS2CntFreeTop, kPoolCapacity, 0u));
		};
	};

	Kernel1D k_classify_world = [&](BufferUInt ind_grid,
										BufferUInt free_stack,
										BufferUInt dispatch_q,
										BufferUInt d_marks,
										BufferUInt cnt,
										Var<HFSpike2Uniforms> u) noexcept {
		set_block_size(256u);
		UInt b_idx = dispatch_id().x;
		$if (b_idx >= kTotalLogicalBricks) {
			$return();
		};
		UInt4 dec = decode_brick_global(b_idx);
		UInt c = dec.w;
		Float4 ovs = cascade_origin_vs_dsl(c, u);
		Float3 wmin = ovs.xyz();
		Float vs = ovs.w;
		Float bw = vs * float(kBrickDim);
		Float3 b_center = wmin + (make_float3(dec.xyz()) + 0.5f) * bw;

		Float4 dummy_a = make_float4(0.0f);
		Float4 dummy_b = make_float4(0.0f);
		Float d_center = eval_static_world(b_center, u.view_screen.w, dummy_a, dummy_b);
		// Conservative Lipschitz culling threshold: padded half-diagonal (8.66*vs) + narrow band (2.5*vs)
		Float cull_thresh = vs * 11.2f;

		$if (abs(d_center) <= cull_thresh) {
			UInt slot = pop_free_slot(cnt, free_stack);
			$if (slot != 0xFFFFFFFFu) {
				ind_grid.write(b_idx, kIndAllocatedBit | slot);
				d_marks.write(b_idx, 1u | 256u); // bit 8 = init from static world
				UInt q_idx = cnt.atomic(kS2CntDispatch).fetch_add(1u);
				$if (q_idx < kPoolCapacity) {
					dispatch_q.write(q_idx, b_idx);
				};
			};
		}
		$elif (d_center < -cull_thresh) {
			ind_grid.write(b_idx, kIndEmptyInside);
		};
	};

	Kernel1D k_prep_full_rebuild_indirect = [&](BufferUInt cnt, IndirectDispatchBufferVar ind_buf) noexcept {
		set_block_size(32u);
		$if (dispatch_id().x == 0u) {
			UInt n = min(cnt.read(kS2CntDispatch), kPoolCapacity);
			cnt.write(kS2CntLastRebuilt, n);
			cnt.write(kS2CntActiveTotal, 0u);
			cnt.write(kS2CntActiveC0, 0u);
			cnt.write(kS2CntActiveC1, 0u);
			cnt.write(kS2CntActiveC2, 0u);
			$if (n == 0u) {
				ind_buf->set_dispatch_count(0u);
			}
			$else {
				ind_buf->set_dispatch_count(1u);
				ind_buf->set_kernel(0u, make_uint3(256u, 1u, 1u), make_uint3(n * 256u, 1u, 1u));
			};
		};
	};

	// Pass 0.1: Mark ONLY bricks inside the clipped union AABB across all 3 cascades!
	Kernel1D k_mark_dirty_aabb = [&](BufferUInt ind_grid,
										 BufferUInt dirty_m,
										 BufferUInt edit_seq,
										 BufferUInt pending_q,
										 BufferUInt cnt,
										 BufferVar<HFGpuVoxelBrush> mark_brushes,
										 Var<HFSpike2Uniforms> u) noexcept {
		set_block_size(256u);
		UInt tid = dispatch_id().x;
		UInt v0 = u.mark_offsets_cnt.x;
		UInt v01 = u.mark_offsets_cnt.y;
		UInt v_tot = u.mark_offsets_cnt.z;
		UInt n_brushes = u.mark_offsets_cnt.w;
		$if (tid >= v_tot | n_brushes == 0u) {
			$return();
		};

		UInt c = def(0u);
		UInt local = def(tid);
		UInt4 box = def(u.mark_c0_min_dims);
		$if (tid >= v01) {
			c = 2u;
			local = tid - v01;
			box = u.mark_c2_min_dims;
		}
		$elif (tid >= v0) {
			c = 1u;
			local = tid - v0;
			box = u.mark_c1_min_dims;
		};

		UInt dx = box.w & 0x3FFu;
		UInt dy = (box.w >> 10u) & 0x3FFu;
		UInt dz = (box.w >> 20u) & 0x3FFu;
		$if (dx == 0u | dy == 0u | dz == 0u) {
			$return();
		};

		UInt slice = dx * dz;
		UInt oy = local / slice;
		UInt rem = local - oy * slice;
		UInt oz = rem / dx;
		UInt ox = rem - oz * dx;
		UInt3 ub = make_uint3(box.x + ox, box.y + oy, box.z + oz);
		UInt b_idx = encode_brick_global(c, ub);

		Float4 ovs = cascade_origin_vs_dsl(c, u);
		Float vs = ovs.w;
		Float bw = vs * float(kBrickDim);
		Float3 b_center = ovs.xyz() + (make_float3(ub) + 0.5f) * bw;
		Float b_half_diag = bw * 0.87f;
		Float band = vs * 4.8f;

		UInt cur_ind = ind_grid.read(b_idx);
		Bool is_allocated = (cur_ind & kIndAllocatedBit) != 0u;
		Bool is_empty_out = cur_ind == kIndEmptyOutside;
		Bool is_empty_in = cur_ind == kIndEmptyInside;

		Bool touch_edit = def(false);
		Bool touch_stress = def(false);

		$for (bi, n_brushes) {
			Var<HFGpuVoxelBrush> br = mark_brushes.read(bi);
			UInt op = br.shape_op_seq.y;
			UInt seq = br.shape_op_seq.w; // seq > 0 => persistent edit; seq == 0 => moving stress brush

			// Quick AABB / SDF intersection test against this brick
			Float k = max(br.pos_b_smooth.w, 0.08f);
			Float infl = b_half_diag + k + band;
			Float db_c = eval_brush_sdf(b_center, br);

			$if (db_c <= infl) {
				Bool is_attr_only = (op == uint(HF_VBRUSH_OP_PAINT)) | (op == uint(HF_VBRUSH_OP_WET)) |
						(op == uint(HF_VBRUSH_OP_HEAT)) | (op == uint(HF_VBRUSH_OP_FREEZE)) | (op == uint(HF_VBRUSH_OP_WATER));
				Bool skip = def(false);
				$if (!is_allocated) {
					// Attribute-only brushes never move the SDF surface -> skip unallocated bricks!
					$if (is_attr_only) {
						skip = true;
					}
					$elif (is_empty_out & op == uint(HF_VBRUSH_OP_SUB)) {
						// Carving empty air cannot create a surface!
						skip = true;
					}
					$elif (is_empty_in & (op == uint(HF_VBRUSH_OP_ADD) | op == uint(HF_VBRUSH_OP_SMIN))) {
						// Adding mud inside deep solid cannot create a surface!
						skip = true;
					}
					$elif (op == uint(HF_VBRUSH_OP_ERASE_MARK)) {
						// Moving brush prev footprint: only skip unallocated bricks if static terrain is also far away.
						Float4 tmp_a = make_float4(0.0f);
						Float4 tmp_b = make_float4(0.0f);
						Float d_st = eval_static_world(b_center, u.view_screen.w, tmp_a, tmp_b);
						$if (abs(d_st) > vs * 11.2f) {
							skip = true;
						};
					};
				};
				$if (!skip) {
					$if (seq > 0u) {
						touch_edit = true;
					}
					$else {
						touch_stress = true;
					};
				};
			};
		};

		$if (!touch_edit & !touch_stress) {
			$return();
		};

		UInt add_mask = 1u | ite(touch_stress, 2u, 0u) | ite(touch_edit, 4u, 0u);
		UInt prev_mask = dirty_m.atomic(b_idx).fetch_or(add_mask);

		// If this brick had NO pending unapplied persistent edits prior to this frame,
		// advance its brick_edit_seq right up to (first_new_seq - 1) so rebuild only applies new edits!
		$if (touch_edit & ((prev_mask & 4u) == 0u)) {
			UInt first_seq = u.seq_budget.x;
			$if (first_seq > 0u) {
				edit_seq.write(b_idx, first_seq - 1u);
			};
		};

		// Push once into pending_dirty queue.
		$if ((prev_mask & 1u) == 0u) {
			UInt q_idx = cnt.atomic(kS2CntPending).fetch_add(1u);
			$if (q_idx < kMaxPendingDirty) {
				pending_q.write(q_idx, b_idx);
			};
		};
	};

	// Pass 0.2a: Prepare indirect dispatch over pending_dirty_curr and zero bucket histograms.
	Kernel1D k_prep_pending_indirect = [&](BufferUInt cnt, BufferUInt b_counts, IndirectDispatchBufferVar ind_buf) noexcept {
		set_block_size(32u);
		UInt tid = dispatch_id().x;
		$if (tid < kNumPriorityBuckets) {
			b_counts.write(tid, 0u);
		};
		$if (tid == 0u) {
			UInt n = min(cnt.read(kS2CntPending), kMaxPendingDirty);
			cnt.write(kS2CntDispatch, 0u);
			cnt.write(kS2CntDeferred, 0u);
			$if (n == 0u) {
				ind_buf->set_dispatch_count(0u);
			}
			$else {
				UInt groups = (n + 255u) / 256u;
				ind_buf->set_dispatch_count(1u);
				ind_buf->set_kernel(0u, make_uint3(256u, 1u, 1u), make_uint3(groups * 256u, 1u, 1u));
			};
		};
	};

	// Helper: map brick center distance from camera into 16 priority buckets (0=closest, 15=farthest).
	Callable brick_priority_bucket = [&](UInt b_idx, Var<HFSpike2Uniforms> u) noexcept {
		UInt4 dec = decode_brick_global(b_idx);
		Float4 ovs = cascade_origin_vs_dsl(dec.w, u);
		Float bw = ovs.w * float(kBrickDim);
		Float3 bc = ovs.xyz() + (make_float3(dec.xyz()) + 0.5f) * bw;
		Float dist = length(bc - u.cam_ro_focal.xyz());
		// Prioritize near-camera bricks finely (sqrt mapping covers 0m .. 130m+ across 16 bins)
		UInt bk = cast<uint>(clamp(sqrt(max(dist, 0.0f)) * 1.4f, 0.0f, float(kNumPriorityBuckets - 1u)));
		return bk;
	};

	// Pass 0.2b: Histogram pending dirty bricks by camera distance bucket.
	Kernel1D k_bucket_count = [&](BufferUInt pending_curr, BufferUInt cnt, BufferUInt b_counts, Var<HFSpike2Uniforms> u) noexcept {
		set_block_size(256u);
		UInt tid = dispatch_id().x;
		UInt n = min(cnt.read(kS2CntPending), kMaxPendingDirty);
		$if (tid >= n) {
			$return();
		};
		UInt b_idx = pending_curr.read(tid);
		UInt bk = brick_priority_bucket(b_idx, u);
		b_counts.atomic(bk).fetch_add(1u);
	};

	// Pass 0.2c: Exclusive prefix sum over 16 buckets + enforce frame dirty budget (default 2,048).
	Kernel1D k_bucket_prefix = [&](BufferUInt b_counts,
									   BufferUInt b_offsets,
									   BufferUInt b_cursors,
									   BufferUInt cnt,
									   IndirectDispatchBufferVar dirty_ind,
									   Var<HFSpike2Uniforms> u) noexcept {
		set_block_size(32u);
		$if (dispatch_id().x == 0u) {
			UInt running = def(0u);
			$for (i, kNumPriorityBuckets) {
				b_offsets.write(i, running);
				b_cursors.write(i, 0u);
				running += b_counts.read(i);
			};
			UInt budget = min(u.seq_budget.z, kPoolCapacity);
			UInt dispatch_n = min(running, budget);
			UInt deferred_n = ite(running > dispatch_n, running - dispatch_n, 0u);
			cnt.write(kS2CntDispatch, dispatch_n);
			cnt.write(kS2CntLastRebuilt, dispatch_n);
			cnt.write(kS2CntDeferred, deferred_n);
			// Zero active brick counters so k_finalize_top_counts recomputes exact totals after rebuild.
			cnt.write(kS2CntActiveTotal, 0u);
			cnt.write(kS2CntActiveC0, 0u);
			cnt.write(kS2CntActiveC1, 0u);
			cnt.write(kS2CntActiveC2, 0u);

			$if (dispatch_n == 0u) {
				dirty_ind->set_dispatch_count(0u);
			}
			$else {
				dirty_ind->set_dispatch_count(1u);
				dirty_ind->set_kernel(0u, make_uint3(256u, 1u, 1u), make_uint3(dispatch_n * 256u, 1u, 1u));
			};
		};
	};

	// Pass 0.2d: Partition pending bricks into THIS frame's camera-closest dispatch_dirty_q (<= budget)
	// and NEXT frame's pending_dirty_next, allocating brick slots ONLY for bricks rebuilt this frame!
	Kernel1D k_bucket_partition_alloc = [&](BufferUInt pending_curr,
												BufferUInt pending_next,
												BufferUInt dispatch_q,
												BufferUInt b_offsets,
												BufferUInt b_cursors,
												BufferUInt ind_grid,
												BufferUInt free_stack,
												BufferUInt dirty_m,
												BufferUInt cnt,
												BufferUInt unused_pad,
												Var<HFSpike2Uniforms> u) noexcept {
		(void)unused_pad;
		set_block_size(256u);
		UInt tid = dispatch_id().x;
		UInt n = min(cnt.read(kS2CntPending), kMaxPendingDirty);
		$if (tid >= n) {
			$return();
		};
		UInt b_idx = pending_curr.read(tid);
		UInt bk = brick_priority_bucket(b_idx, u);
		UInt rank = b_offsets.read(bk) + b_cursors.atomic(bk).fetch_add(1u);
		UInt dispatch_n = cnt.read(kS2CntDispatch);

		$if (rank < dispatch_n) {
			UInt cur_ind = ind_grid.read(b_idx);
			$if ((cur_ind & kIndAllocatedBit) == 0u) {
				UInt slot = pop_free_slot(cnt, free_stack);
				$if (slot == 0xFFFFFFFFu) {
					// Pool exhausted defensively -> skip rebuild
					dirty_m.write(b_idx, 0u);
					dispatch_q.write(rank, 0xFFFFFFFFu);
					$return();
				};
				// Encode prior empty state so k_rebuild_dirty_bricks initializes cleanly!
				UInt prior_bit = ite(cur_ind == kIndEmptyInside, 512u, 256u);
				dirty_m.atomic(b_idx).fetch_or(prior_bit);
				ind_grid.write(b_idx, kIndAllocatedBit | slot);
				cnt.atomic(kS2CntAllocatedTotal).fetch_add(1u);
			};
			dispatch_q.write(rank, b_idx);
		}
		$else {
			// Deferred to next frame (retain dirty_marks intact!)
			UInt def_idx = rank - dispatch_n;
			$if (def_idx < kMaxPendingDirty) {
				pending_next.write(def_idx, b_idx);
			};
		};
	};

	// Pass 0.3: Rebuild ONLY selected dirty bricks (1 workgroup = 256 threads = 10x10x10 padded brick).
	// Updates SDF Atlas + AttrA/AttrB Atlas + TopGrid 64-bit occupancy, and auto-recycles empty bricks!
	Kernel1D k_rebuild_dirty_bricks = [&](VolumeFloat sdf_tex,
											  VolumeFloat attr_a_tex,
											  VolumeFloat attr_b_tex,
											  BufferUInt ind_grid,
											  BufferUInt top_lo,
											  BufferUInt top_hi,
											  BufferUInt free_stack,
											  BufferUInt dispatch_q,
											  BufferUInt dirty_m,
											  BufferUInt edit_seq,
											  BufferUInt cnt,
											  BufferVar<HFGpuVoxelBrush> edit_log,
											  BufferVar<HFGpuVoxelBrush> stress_brushes,
											  Var<HFSpike2Uniforms> u) noexcept {
		set_block_size(256u);
		UInt q_idx = block_id().x;
		UInt tid = thread_id().x;

		Shared<uint> s_flags{ 4u }; // [0]=has_pos, [1]=has_neg, [2]=has_near
		$if (tid < 4u) {
			s_flags[tid] = 0u;
		};
		sync_block();

		UInt b_idx = dispatch_q.read(q_idx);
		$if (b_idx >= kTotalLogicalBricks) {
			$return();
		};
		UInt ind = ind_grid.read(b_idx);
		$if ((ind & kIndAllocatedBit) == 0u) {
			$if (tid == 0u) {
				dirty_m.write(b_idx, 0u);
			};
			$return();
		};

		UInt slot = ind & kIndSlotMask;
		UInt4 dec = decode_brick_global(b_idx);
		UInt3 ub = dec.xyz();
		UInt c = dec.w;
		UInt3 atlas_orig = slot_to_atlas_origin(slot);
		Float4 ovs = cascade_origin_vs_dsl(c, u);
		Float3 wmin = ovs.xyz();
		Float vs = ovs.w;
		Float bw = vs * float(kBrickDim);
		Float band = vs * 4.5f;
		Float3 b_center = wmin + (make_float3(ub) + 0.5f) * bw;
		Float b_half_diag = bw * 0.87f;

		UInt dmark = dirty_m.read(b_idx);
		Bool was_empty_out = (dmark & 256u) != 0u;
		Bool was_empty_in = (dmark & 512u) != 0u;
		Bool touch_stress = (dmark & 2u) != 0u;
		Bool touch_edit = (dmark & 4u) != 0u;

		UInt prev_seq = edit_seq.read(b_idx);
		UInt latest_seq = u.seq_budget.y;
		UInt min_avail = ite(latest_seq > (kEditLogCapacity - 1u), latest_seq - (kEditLogCapacity - 1u), 1u);
		UInt start_seq = max(prev_seq + 1u, min_avail);
		UInt stress_cnt = u.seq_budget.w;

		UInt local_pos = def(0u);
		UInt local_neg = def(0u);
		UInt local_near = def(0u);

		// Cooperatively evaluate all 10x10x10 = 1000 padded texels (4 iterations x 256 threads).
		$for (k, 4u) {
			UInt linear = tid + k * 256u;
			$if (linear < 1000u) {
				UInt lz = linear / 100u;
				UInt rem = linear - lz * 100u;
				UInt ly = rem / 10u;
				UInt lx = rem - ly * 10u;

				// Texel (1,1,1) maps to core voxel (0,0,0) center at +0.5; texel (0,0,0) is halo (-1,-1,-1) at -0.5.
				Float3 v_coord = make_float3(ub * kBrickDim) + make_float3(cast<float>(lx) - 0.5f, cast<float>(ly) - 0.5f, cast<float>(lz) - 0.5f);
				Float3 wp = wmin + v_coord * vs;
				UInt3 tex_coord = atlas_orig + make_uint3(lx, ly, lz);

				Float d_val = def(0.0f);
				Float4 a_val = def(make_float4(0.0f));
				Float4 b_val = def(make_float4(0.5f, 0.0f, 0.0f, 0.0f));

				// Step A: Initialize voxel from static world or existing brick atlas.
				$if (was_empty_out | was_empty_in) {
					d_val = eval_static_world(wp, u.view_screen.w, a_val, b_val);
					$if (was_empty_out & !touch_stress & touch_edit) {
						// Preserve previously carved cavities if this empty brick was carved away earlier!
						d_val = max(d_val, band);
					}
					$elif (was_empty_in & !touch_stress & touch_edit) {
						d_val = min(d_val, -band);
					};
				}
				$else {
					d_val = sdf_tex.read(tex_coord).x;
					a_val = attr_a_tex.read(tex_coord);
					b_val = attr_b_tex.read(tex_coord);
					// If refreshed by moving stress brushes and NOT user-edited, reset cleanly to static base
					// so moving stress spheres erase cleanly and recycle air bricks!
					Bool is_user_edited = (b_val.w * 255.0f) >= 0.5f;
					$if (touch_stress & !is_user_edited) {
						d_val = eval_static_world(wp, u.view_screen.w, a_val, b_val);
					};
				};

				// Step B: Apply any pending persistent edits from edit_log ring buffer.
				$if (touch_edit & latest_seq >= start_seq) {
					UInt s = def(start_seq);
					$while (s <= latest_seq) {
						Var<HFGpuVoxelBrush> br = edit_log.read(s & (kEditLogCapacity - 1u));
						// Fast brick-level reject before evaluating voxel brush
						Float infl = b_half_diag + max(br.pos_b_smooth.w, 0.08f) + band * 1.2f;
						$if (eval_brush_sdf(b_center, br) <= infl) {
							apply_brush_to_voxel(wp, vs, u.view_screen.w, br, true, d_val, a_val, b_val);
						};
						s += 1u;
					};
				};

				// Step C: Apply current moving dynamic stress brushes if in stress footprint.
				$if (touch_stress & stress_cnt > 0u) {
					$for (si, stress_cnt) {
						Var<HFGpuVoxelBrush> sbr = stress_brushes.read(si);
						Float infl = b_half_diag + max(sbr.pos_b_smooth.w, 0.08f) + band * 1.2f;
						$if (eval_brush_sdf(b_center, sbr) <= infl) {
							apply_brush_to_voxel(wp, vs, u.view_screen.w, sbr, false, d_val, a_val, b_val);
						};
					};
				};

				// Step D: Write clamped SDF & Dual Attributes to 3D Brick Pool Atlases.
				Float d_clamped = clamp(d_val, -band * 1.25f, band * 1.25f);
				sdf_tex.write(tex_coord, make_float4(d_clamped, 0.0f, 0.0f, 0.0f));
				attr_a_tex.write(tex_coord, clamp(a_val, 0.0f, 1.0f));
				attr_b_tex.write(tex_coord, clamp(b_val, 0.0f, 1.0f));

				// Track sign crossings across entire padded brick (guarantees zero face cracks!)
				$if (d_val >= 0.0f) {
					local_pos = 1u;
				}
				$else {
					local_neg = 1u;
				};
				$if (lx >= 1u & lx <= 8u & ly >= 1u & ly <= 8u & lz >= 1u & lz <= 8u) {
					$if (abs(d_val) <= vs * 2.2f) {
						local_near = 1u;
					};
				};
			};
		};

		$if (local_pos != 0u) {
			s_flags.atomic(0u).fetch_or(1u);
		};
		$if (local_neg != 0u) {
			s_flags.atomic(1u).fetch_or(1u);
		};
		$if (local_near != 0u) {
			s_flags.atomic(2u).fetch_or(1u);
		};
		sync_block();

		$if (tid == 0u) {
			dirty_m.write(b_idx, 0u);
			edit_seq.write(b_idx, latest_seq);

			UInt has_pos = s_flags[0u];
			UInt has_neg = s_flags[1u];
			UInt has_near = s_flags[2u];
			Bool keep_surface = ((has_pos != 0u) & (has_neg != 0u)) | (has_near != 0u);

			UInt3 m = ub >> 2u;
			UInt3 sub = ub & 3u;
			UInt m_idx = top_linear_idx(c, m);
			UInt bit = sub.x + (sub.y << 2u) + (sub.z << 4u);

			$if (keep_surface) {
				$if (bit < 32u) {
					top_lo.atomic(m_idx).fetch_or(1u << bit);
				}
				$else {
					top_hi.atomic(m_idx).fetch_or(1u << (bit - 32u));
				};
			}
			$else {
				// No surface remains -> clear TopGrid bit and recycle slot back to GPU FreeBrickStack!
				$if (bit < 32u) {
					top_lo.atomic(m_idx).fetch_and(~(1u << bit));
				}
				$else {
					top_hi.atomic(m_idx).fetch_and(~(1u << (bit - 32u)));
				};
				ind_grid.write(b_idx, ite(has_neg != 0u, kIndEmptyInside, kIndEmptyOutside));
				UInt push_idx = cnt.atomic(kS2CntFreeTop).fetch_add(1u);
				$if (push_idx < kPoolCapacity) {
					free_stack.write(push_idx, slot);
				};
				cnt.atomic(kS2CntReclaimedTotal).fetch_add(1u);
			};
		};
	};

	// Pass 0.4a: Compute exact active brick counts per cascade + seed TopGrid coarse distance (0=occupied, 4=empty).
	Kernel1D k_finalize_top_counts = [&](BufferUInt top_lo, BufferUInt top_hi, BufferUInt top_dist, BufferUInt cnt) noexcept {
		set_block_size(256u);
		UInt m_idx = dispatch_id().x;
		$if (m_idx >= kTotalTopCells) {
			$return();
		};
		UInt lo = top_lo.read(m_idx);
		UInt hi = top_hi.read(m_idx);
		UInt n = popcount(lo) + popcount(hi);
		// Strictly conservative upper bound matching 2 relaxation passes (0=occ, 1=1-away, 2=2-away, 3=>=3-away).
		top_dist.write(m_idx, ite(n > 0u, 0u, 3u));

		$if (n > 0u) {
			cnt.atomic(kS2CntActiveTotal).fetch_add(n);
			$if (m_idx < kC1TopOffset) {
				cnt.atomic(kS2CntActiveC0).fetch_add(n);
			}
			$elif (m_idx < kC2TopOffset) {
				cnt.atomic(kS2CntActiveC1).fetch_add(n);
			}
			$else {
				cnt.atomic(kS2CntActiveC2).fetch_add(n);
			};
		};
		$if (m_idx == 0u) {
			// Promote deferred count into next frame's pending count!
			cnt.write(kS2CntPending, cnt.read(kS2CntDeferred));
		};
	};

	// Pass 0.4b: 3x3x3 Chebyshev distance relaxation on TopGrid (run twice -> exact conservative skip up to 4 macro cells!).
	Kernel1D k_relax_coarse_dist = [&](BufferUInt dist_in, BufferUInt dist_out) noexcept {
		set_block_size(256u);
		UInt m_idx = dispatch_id().x;
		$if (m_idx >= kTotalTopCells) {
			$return();
		};
		UInt cur = dist_in.read(m_idx);
		$if (cur == 0u) {
			dist_out.write(m_idx, 0u);
			$return();
		};

		UInt tx = def(kC0TX);
		UInt ty = def(kC0TY);
		UInt tz = def(kC0TZ);
		UInt base = def(kC0TopOffset);
		UInt local = def(m_idx);
		$if (m_idx >= kC2TopOffset) {
			tx = kC2TX; ty = kC2TY; tz = kC2TZ; base = kC2TopOffset; local = m_idx - kC2TopOffset;
		}
		$elif (m_idx >= kC1TopOffset) {
			tx = kC1TX; ty = kC1TY; tz = kC1TZ; base = kC1TopOffset; local = m_idx - kC1TopOffset;
		};

		UInt slice = tx * tz;
		Int my = cast<int>(local / slice);
		UInt rem = local - cast<uint>(my) * slice;
		Int mz = cast<int>(rem / tx);
		Int mx = cast<int>(rem - cast<uint>(mz) * tx);

		UInt best = def(cur);
		$for (dy, 3u) {
			Int ny = my + cast<int>(dy) - 1;
			$if (ny >= 0 & ny < cast<int>(ty)) {
				$for (dz, 3u) {
					Int nz = mz + cast<int>(dz) - 1;
					$if (nz >= 0 & nz < cast<int>(tz)) {
						$for (dx, 3u) {
							Int nx = mx + cast<int>(dx) - 1;
							$if (nx >= 0 & nx < cast<int>(tx)) {
								UInt n_idx = base + cast<uint>(nx) + cast<uint>(nz) * tx + cast<uint>(ny) * slice;
								UInt nd = dist_in.read(n_idx) + 1u;
								best = min(best, nd);
							};
						};
					};
				};
			};
		};
		dist_out.write(m_idx, min(best, 3u));
	};

	// Spike 3 Static-World DSL Blueprint Stamping Kernels:
	// Shared evaluator for both 1-Lipschitz brick pre-culling and 10^3 cooperative brick stamping!
	Callable eval_ir_stamp = dsl_ir::make_eval_sdf_ir_callable();

	// 1) Collect ONLY bricks near the stamped surface inside clipped C0/C1/C2 AABB
	//    (1-Lipschitz brick-center pre-culling prevents pool overflow on large courtyard floors!)
	Kernel1D k_stamp_collect_bricks = [&](BufferUInt ind_grid,
											  BufferUInt free_stack,
											  BufferUInt dispatch_q,
											  BufferUInt dirty_m,
											  BufferUInt cnt,
											  BufferVar<HFGpuSdfOp> ops_buf,
											  Var<HFGpuStampDesc> stamp,
											  Var<HFSpike2Uniforms> u) noexcept {
		set_block_size(256u);
		UInt tid = dispatch_id().x;
		UInt v0 = u.mark_offsets_cnt.x;
		UInt v01 = u.mark_offsets_cnt.y;
		UInt v_tot = u.mark_offsets_cnt.z;
		$if (tid >= v_tot) {
			$return();
		};

		UInt c = def(0u);
		UInt local = def(tid);
		UInt4 box = def(u.mark_c0_min_dims);
		$if (tid >= v01) {
			c = 2u;
			local = tid - v01;
			box = u.mark_c2_min_dims;
		}
		$elif (tid >= v0) {
			c = 1u;
			local = tid - v0;
			box = u.mark_c1_min_dims;
		};

		UInt dx = box.w & 0x3FFu;
		UInt dy = (box.w >> 10u) & 0x3FFu;
		UInt dz = (box.w >> 20u) & 0x3FFu;
		$if (dx == 0u | dy == 0u | dz == 0u) {
			$return();
		};

		UInt slice = dx * dz;
		UInt oy = local / slice;
		UInt rem = local - oy * slice;
		UInt oz = rem / dx;
		UInt ox = rem - oz * dx;
		UInt3 ub = make_uint3(box.x + ox, box.y + oy, box.z + oz);
		UInt b_idx = encode_brick_global(c, ub);

		UInt cur_ind = ind_grid.read(b_idx);
		Bool is_alloc = (cur_ind & kIndAllocatedBit) != 0u;
		Bool revert_only = ((stamp.op_meta.w >> 16u) != 0u);
		UInt comb = stamp.op_meta.z;

		$if (!is_alloc) {
			Float4 ovs = cascade_origin_vs_dsl(c, u);
			Float vs = ovs.w;
			Float bw = vs * float(kBrickDim);
			Float3 b_center = ovs.xyz() + (make_float3(ub) + 0.5f) * bw;

			$if (revert_only) {
				// Only reallocate unallocated bricks during revert if base static terrain passes nearby.
				Float4 tmp_a = make_float4(0.0f);
				Float4 tmp_b = make_float4(0.0f);
				Float d_st = eval_static_world(b_center, u.view_screen.w, tmp_a, tmp_b);
				$if (abs(d_st) > vs * 11.2f) {
					$return();
				};
			}
			$else {
				Bool is_sub = (comb == uint(HF_CSG_SUBTRACT)) | (comb == uint(HF_CSG_SMAX));
				$if (is_sub & cur_ind == kIndEmptyOutside) {
					// Subtracting from empty air cannot create a surface.
					$return();
				};
				$if (!is_sub & cur_ind == kIndEmptyInside) {
					// Adding solid inside already-solid underground interior cannot create a surface!
					$return();
				};
				// Conservative 1-Lipschitz brick-center culling against stamped DSL blueprint
				UInt op_off = stamp.op_meta.x;
				UInt op_cnt = stamp.op_meta.y;
				Float scale_u = stamp.aabb_min_scale.w;
				Float k_val = max(stamp.aabb_max_k.w, 0.04f);
				Float3 lp_c = make_float3(
						dot(stamp.inv_row0.xyz(), b_center) + stamp.inv_row0.w,
						dot(stamp.inv_row1.xyz(), b_center) + stamp.inv_row1.w,
						dot(stamp.inv_row2.xyz(), b_center) + stamp.inv_row2.w);
				Float d_bp_c = eval_ir_stamp(lp_c, ops_buf, op_off, op_cnt).x * scale_u;
				Float cull_r = (bw * 0.87f + vs * 4.5f + k_val) * 1.45f + 0.18f;
				$if (d_bp_c > cull_r) {
					$return();
				};
			};

			UInt slot = pop_free_slot(cnt, free_stack);
			$if (slot == 0xFFFFFFFFu) {
				$return();
			};
			UInt prior_bit = ite(cur_ind == kIndEmptyInside, 512u, 256u);
			dirty_m.write(b_idx, prior_bit);
			ind_grid.write(b_idx, kIndAllocatedBit | slot);
			cnt.atomic(kS2CntAllocatedTotal).fetch_add(1u);
		}
		$else {
			dirty_m.write(b_idx, 0u);
		};

		UInt q_idx = cnt.atomic(kS2CntDispatch).fetch_add(1u);
		$if (q_idx < kPoolCapacity) {
			dispatch_q.write(q_idx, b_idx);
		};
	};

	// 2) Cooperatively evaluate stamped HF-DSL v1 blueprint across 10x10x10 padded brick & update TopGrid/Recycle!
	Kernel1D k_stamp_rebuild_bricks = [&](VolumeFloat sdf_tex,
											  VolumeFloat attr_a_tex,
											  VolumeFloat attr_b_tex,
											  BufferUInt ind_grid,
											  BufferUInt top_lo,
											  BufferUInt top_hi,
											  BufferUInt free_stack,
											  BufferUInt dispatch_q,
											  BufferUInt dirty_m,
											  BufferUInt cnt,
											  BufferVar<HFGpuSdfOp> ops_buf,
											  Var<HFGpuStampDesc> stamp,
											  Var<HFSpike2Uniforms> u) noexcept {
		set_block_size(256u);
		UInt q_idx = block_id().x;
		UInt tid = thread_id().x;

		Shared<uint> s_flags{ 4u }; // [0]=has_pos, [1]=has_neg, [2]=has_near
		$if (tid < 4u) {
			s_flags[tid] = 0u;
		};
		sync_block();

		UInt b_idx = dispatch_q.read(q_idx);
		$if (b_idx >= kTotalLogicalBricks) {
			$return();
		};
		UInt ind = ind_grid.read(b_idx);
		$if ((ind & kIndAllocatedBit) == 0u) {
			$if (tid == 0u) {
				dirty_m.write(b_idx, 0u);
			};
			$return();
		};

		UInt slot = ind & kIndSlotMask;
		UInt4 dec = decode_brick_global(b_idx);
		UInt3 ub = dec.xyz();
		UInt c = dec.w;
		UInt3 atlas_orig = slot_to_atlas_origin(slot);
		Float4 ovs = cascade_origin_vs_dsl(c, u);
		Float3 wmin = ovs.xyz();
		Float vs = ovs.w;
		Float band = vs * 4.5f;

		UInt dmark = dirty_m.read(b_idx);
		Bool was_empty_out = (dmark & 256u) != 0u;
		Bool was_empty_in = (dmark & 512u) != 0u;

		Bool revert_only = ((stamp.op_meta.w >> 16u) != 0u);
		UInt op_off = stamp.op_meta.x;
		UInt op_cnt = stamp.op_meta.y;
		UInt comb = stamp.op_meta.z;
		UInt mat_ov_enc = stamp.op_meta.w & 0xFFu;
		Float scale_u = stamp.aabb_min_scale.w;
		Float k_val = max(stamp.aabb_max_k.w, 0.01f);

		UInt local_pos = def(0u);
		UInt local_neg = def(0u);
		UInt local_near = def(0u);

		$for (k, 4u) {
			UInt linear = tid + k * 256u;
			$if (linear < 1000u) {
				UInt lz = linear / 100u;
				UInt rem = linear - lz * 100u;
				UInt ly = rem / 10u;
				UInt lx = rem - ly * 10u;

				Float3 v_coord = make_float3(ub * kBrickDim) + make_float3(cast<float>(lx) - 0.5f, cast<float>(ly) - 0.5f, cast<float>(lz) - 0.5f);
				Float3 wp = wmin + v_coord * vs;
				UInt3 tex_coord = atlas_orig + make_uint3(lx, ly, lz);

				Float d_val = def(0.0f);
				Float4 a_val = def(make_float4(0.0f));
				Float4 b_val = def(make_float4(0.5f, 0.0f, 0.0f, 0.0f));

				$if (revert_only) {
					// Restore clean procedural base terrain (used before hot-reload static re-stamp!)
					d_val = eval_static_world(wp, u.view_screen.w, a_val, b_val);
				}
				$else {
					$if (was_empty_out | was_empty_in) {
						d_val = eval_static_world(wp, u.view_screen.w, a_val, b_val);
						$if (was_empty_out) {
							d_val = max(d_val, band);
						}
						$else {
							d_val = min(d_val, -band);
						};
					}
					$else {
						d_val = sdf_tex.read(tex_coord).x;
						a_val = attr_a_tex.read(tex_coord);
						b_val = attr_b_tex.read(tex_coord);
					};

					Float3 lp = make_float3(
							dot(stamp.inv_row0.xyz(), wp) + stamp.inv_row0.w,
							dot(stamp.inv_row1.xyz(), wp) + stamp.inv_row1.w,
							dot(stamp.inv_row2.xyz(), wp) + stamp.inv_row2.w);
					Float2 ir = eval_ir_stamp(lp, ops_buf, op_off, op_cnt);
					Float d_bp = ir.x * scale_u;
					Float ir_pure_mat = cast<float>(cast<uint>(floor(ir.y + 0.5f)) & 0xFFu);
					Float bp_mat = ite(mat_ov_enc > 0u, cast<float>(mat_ov_enc - 1u), ir_pure_mat);
					Float prev_d = d_val;

					$if (comb == uint(HF_CSG_UNION)) {
						$if (d_bp < d_val) {
							d_val = d_bp;
							a_val.x = bp_mat * (1.0f / 255.0f);
							a_val.y = min(a_val.y, 0.25f);
						};
					}
					$elif (comb == uint(HF_CSG_SMIN)) {
						d_val = smin(d_val, d_bp, k_val);
						$if (d_bp < prev_d + k_val * 0.35f) {
							a_val.x = bp_mat * (1.0f / 255.0f);
							a_val.y = min(a_val.y, 0.25f);
						};
					}
					$elif (comb == uint(HF_CSG_SUBTRACT)) {
						d_val = max(d_val, -d_bp);
					}
					$elif (comb == uint(HF_CSG_SMAX)) {
						d_val = smax(d_val, -d_bp, k_val);
					}
					$elif (comb == uint(HF_CSG_CHAMFER_UNION)) {
						Float ch = min(min(d_val, d_bp), (d_val + d_bp - k_val) * 0.70710678f);
						$if (d_bp < prev_d) {
							a_val.x = bp_mat * (1.0f / 255.0f);
						};
						d_val = ch;
					};
					b_val.w = max(b_val.w, 1.0f / 255.0f);
				};

				Float d_clamped = clamp(d_val, -band * 1.25f, band * 1.25f);
				sdf_tex.write(tex_coord, make_float4(d_clamped, 0.0f, 0.0f, 0.0f));
				attr_a_tex.write(tex_coord, clamp(a_val, 0.0f, 1.0f));
				attr_b_tex.write(tex_coord, clamp(b_val, 0.0f, 1.0f));

				$if (d_val >= 0.0f) {
					local_pos = 1u;
				}
				$else {
					local_neg = 1u;
				};
				$if (lx >= 1u & lx <= 8u & ly >= 1u & ly <= 8u & lz >= 1u & lz <= 8u) {
					$if (abs(d_val) <= vs * 2.2f) {
						local_near = 1u;
					};
				};
			};
		};

		$if (local_pos != 0u) {
			s_flags.atomic(0u).fetch_or(1u);
		};
		$if (local_neg != 0u) {
			s_flags.atomic(1u).fetch_or(1u);
		};
		$if (local_near != 0u) {
			s_flags.atomic(2u).fetch_or(1u);
		};
		sync_block();

		$if (tid == 0u) {
			dirty_m.write(b_idx, 0u);
			UInt has_pos = s_flags[0u];
			UInt has_neg = s_flags[1u];
			UInt has_near = s_flags[2u];
			Bool keep_surface = ((has_pos != 0u) & (has_neg != 0u)) | (has_near != 0u);

			UInt3 m = ub >> 2u;
			UInt3 sub = ub & 3u;
			UInt m_idx = top_linear_idx(c, m);
			UInt bit = sub.x + (sub.y << 2u) + (sub.z << 4u);

			$if (keep_surface) {
				$if (bit < 32u) {
					top_lo.atomic(m_idx).fetch_or(1u << bit);
				}
				$else {
					top_hi.atomic(m_idx).fetch_or(1u << (bit - 32u));
				};
			}
			$else {
				$if (bit < 32u) {
					top_lo.atomic(m_idx).fetch_and(~(1u << bit));
				}
				$else {
					top_hi.atomic(m_idx).fetch_and(~(1u << (bit - 32u)));
				};
				ind_grid.write(b_idx, ite(has_neg != 0u, kIndEmptyInside, kIndEmptyOutside));
				UInt push_idx = cnt.atomic(kS2CntFreeTop).fetch_add(1u);
				$if (push_idx < kPoolCapacity) {
					free_stack.write(push_idx, slot);
				};
				cnt.atomic(kS2CntReclaimedTotal).fetch_add(1u);
			};
		};
	};

	impl->sh_reset_indirection.emplace(p_device.compile(k_reset_indirection));
	impl->sh_reset_pool.emplace(p_device.compile(k_reset_pool));
	impl->sh_classify_world.emplace(p_device.compile(k_classify_world));
	impl->sh_prep_full_rebuild_indirect.emplace(p_device.compile(k_prep_full_rebuild_indirect));
	impl->sh_mark_dirty_aabb.emplace(p_device.compile(k_mark_dirty_aabb));
	impl->sh_prep_pending_indirect.emplace(p_device.compile(k_prep_pending_indirect));
	impl->sh_bucket_count.emplace(p_device.compile(k_bucket_count));
	impl->sh_bucket_prefix.emplace(p_device.compile(k_bucket_prefix));
	impl->sh_bucket_partition_alloc.emplace(p_device.compile(k_bucket_partition_alloc));
	impl->sh_rebuild_dirty_bricks.emplace(p_device.compile(k_rebuild_dirty_bricks));
	impl->sh_finalize_top_counts.emplace(p_device.compile(k_finalize_top_counts));
	impl->sh_relax_coarse_dist.emplace(p_device.compile(k_relax_coarse_dist));
	impl->sh_stamp_collect_bricks.emplace(p_device.compile(k_stamp_collect_bricks));
	impl->sh_stamp_rebuild_bricks.emplace(p_device.compile(k_stamp_rebuild_bricks));

	auto t1 = Clock::now();
	impl->compile_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
	if (r_compile_ms) {
		*r_compile_ms = impl->compile_ms;
	}

	impl->ready = true;
	(void)p_stream;
	return true;
}

void HFSparseVoxelField::rebuild_world(Stream &p_stream, const HFSpike2Params &p_params) {
	if (!impl || !impl->ready) {
		return;
	}
	{
		std::lock_guard<std::mutex> lock(impl->queue_mtx);
		impl->queued_brushes.clear();
	}
	impl->latest_edit_seq = 0u;
	impl->pending_ping_pong = 0u;
	impl->deferred_drain_frames = 0u;
	impl->prev_stress_count = 0u;

	HFSpike2Uniforms u = build_field_uniforms(
			p_params,
			1280u,
			720u,
			1u,
			0u,
			0u,
			0u,
			make_float3(1.0f),
			make_float3(-1.0f));

	p_stream
			<< (*impl->sh_reset_indirection)(impl->indirection_grid, impl->dirty_marks, impl->brick_edit_seq).dispatch(kTotalLogicalBricks)
			<< (*impl->sh_reset_pool)(impl->free_brick_stack, impl->top_grid_lo, impl->top_grid_hi, impl->top_coarse_dist, impl->counters).dispatch(kPoolCapacity)
			<< (*impl->sh_classify_world)(
					   impl->indirection_grid,
					   impl->free_brick_stack,
					   impl->dispatch_dirty_q,
					   impl->dirty_marks,
					   impl->counters,
					   u)
					   .dispatch(kTotalLogicalBricks)
			<< (*impl->sh_prep_full_rebuild_indirect)(impl->counters, impl->dirty_indirect).dispatch(1u)
			<< (*impl->sh_rebuild_dirty_bricks)(
					   impl->sdf_atlas,
					   impl->attr_a_atlas,
					   impl->attr_b_atlas,
					   impl->indirection_grid,
					   impl->top_grid_lo,
					   impl->top_grid_hi,
					   impl->free_brick_stack,
					   impl->dispatch_dirty_q,
					   impl->dirty_marks,
					   impl->brick_edit_seq,
					   impl->counters,
					   impl->edit_log_buf,
					   impl->stress_brush_buf,
					   u)
					   .dispatch(impl->dirty_indirect, 0u, 1u)
			<< (*impl->sh_finalize_top_counts)(
					   impl->top_grid_lo,
					   impl->top_grid_hi,
					   impl->top_coarse_dist,
					   impl->counters)
					   .dispatch(kTotalTopCells)
			<< (*impl->sh_relax_coarse_dist)(impl->top_coarse_dist, impl->top_coarse_dist_tmp).dispatch(kTotalTopCells)
			<< (*impl->sh_relax_coarse_dist)(impl->top_coarse_dist_tmp, impl->top_coarse_dist).dispatch(kTotalTopCells)
			<< synchronize();

	// Read back initial baseline counters and zero cumulative reclaim counter after initial classification pruning.
	p_stream << impl->counters.copy_to(impl->cached_cnt.data()) << synchronize();
	static const uint32_t kZeroReclaim[2] = { 0u, 0u };
	p_stream << impl->counters.view(kS2CntReclaimedTotal, 2u).copy_from(kZeroReclaim) << synchronize();
	impl->cached_cnt[kS2CntReclaimedTotal] = 0u;
	impl->cached_cnt[kS2CntAllocatedTotal] = 0u;
	impl->current_scene_variant = p_params.scene_variant;
	impl->world_initialized = true;
}

void HFSparseVoxelField::ensure_world_ready(Stream &p_stream, const HFSpike2Params &p_params) {
	if (!impl || !impl->ready) {
		return;
	}
	if (!impl->world_initialized || impl->current_scene_variant != p_params.scene_variant) {
		rebuild_world(p_stream, p_params);
	}
}

double HFSparseVoxelField::stamp_blueprint_to_world(
		Stream &p_stream,
		const HFSceneGpuView &p_scene,
		const HFGpuStampDesc &p_stamp,
		const HFSpike2Params &p_params) {
	if (!impl || !impl->ready || !p_scene.ops_buf) {
		return -1.0;
	}
	ensure_world_ready(p_stream, p_params);

	using Clock = std::chrono::steady_clock;
	auto t0 = Clock::now();

	float3 union_min = make_float3(p_stamp.aabb_min_scale.x, p_stamp.aabb_min_scale.y, p_stamp.aabb_min_scale.z);
	float3 union_max = make_float3(p_stamp.aabb_max_k.x, p_stamp.aabb_max_k.y, p_stamp.aabb_max_k.z);
	HFSpike2Uniforms u = build_field_uniforms(
			p_params,
			1280u,
			720u,
			0u,
			impl->latest_edit_seq,
			0u,
			1u,
			union_min,
			union_max);

	if (u.mark_offsets_cnt.z == 0u) {
		return 0.0;
	}

	static constexpr uint32_t kZeroDispatch = 0u;
	p_stream
			<< impl->counters.view(kS2CntDispatch, 1u).copy_from(&kZeroDispatch)
			<< (*impl->sh_stamp_collect_bricks)(
					   impl->indirection_grid,
					   impl->free_brick_stack,
					   impl->dispatch_dirty_q,
					   impl->dirty_marks,
					   impl->counters,
					   *p_scene.ops_buf,
					   p_stamp,
					   u)
					   .dispatch(u.mark_offsets_cnt.z)
			<< (*impl->sh_prep_full_rebuild_indirect)(impl->counters, impl->dirty_indirect).dispatch(1u)
			<< (*impl->sh_stamp_rebuild_bricks)(
					   impl->sdf_atlas,
					   impl->attr_a_atlas,
					   impl->attr_b_atlas,
					   impl->indirection_grid,
					   impl->top_grid_lo,
					   impl->top_grid_hi,
					   impl->free_brick_stack,
					   impl->dispatch_dirty_q,
					   impl->dirty_marks,
					   impl->counters,
					   *p_scene.ops_buf,
					   p_stamp,
					   u)
					   .dispatch(impl->dirty_indirect, 0u, 1u)
			<< (*impl->sh_finalize_top_counts)(
					   impl->top_grid_lo,
					   impl->top_grid_hi,
					   impl->top_coarse_dist,
					   impl->counters)
					   .dispatch(kTotalTopCells)
			<< (*impl->sh_relax_coarse_dist)(impl->top_coarse_dist, impl->top_coarse_dist_tmp).dispatch(kTotalTopCells)
			<< (*impl->sh_relax_coarse_dist)(impl->top_coarse_dist_tmp, impl->top_coarse_dist).dispatch(kTotalTopCells)
			<< impl->counters.copy_to(impl->cached_cnt.data())
			<< synchronize();

	auto t1 = Clock::now();
	return std::chrono::duration<double, std::milli>(t1 - t0).count();
}

double HFSparseVoxelField::stamp_world_from_scene(
		Stream &p_stream,
		HFSceneManager &p_scene,
		const HFWorldStampPod &p_stamp,
		const HFSpike2Params &p_params) {
	if (!impl || !impl->ready || !p_scene.is_ready()) {
		return -1.0;
	}
	p_scene.flush_ops_to_gpu(p_stream);
	HFGpuStampDesc gpu_stamp;
	if (!p_scene.build_world_stamp_desc(p_stamp, gpu_stamp)) {
		return -1.0;
	}
	double ms = stamp_blueprint_to_world(p_stream, p_scene.get_gpu_view(), gpu_stamp, p_params);
	if (ms >= 0.0 && !p_stamp.revert_only) {
		p_scene.record_static_stamp_count(1u, false);
	}
	return ms;
}

void HFSparseVoxelField::submit_brush(const HFVoxelBrushPod &p_brush) {
	if (!impl) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->queue_mtx);
	impl->queued_brushes.push_back(p_brush);
}

void HFSparseVoxelField::clear_dynamic_voxels(Stream &p_stream, const HFSpike2Params &p_params) {
	rebuild_world(p_stream, p_params);
}

bool HFSparseVoxelField::record_pass0_dirty_update(
		CommandList &p_cmd_list,
		const HFSpike2Params &p_params,
		uint32_t p_screen_w,
		uint32_t p_screen_h,
		uint64_t p_frame_index) {
	(void)p_frame_index;
	if (!impl || !impl->ready || !impl->world_initialized) {
		return false;
	}

	// 1. Drain host-submitted persistent brushes (up to 32 per frame; remaining stay queued for next frame)
	std::vector<HFVoxelBrushPod> batch;
	{
		std::lock_guard<std::mutex> lock(impl->queue_mtx);
		if (!impl->queued_brushes.empty()) {
			size_t take = std::min<size_t>(impl->queued_brushes.size(), 32u);
			batch.assign(impl->queued_brushes.begin(), impl->queued_brushes.begin() + take);
			impl->queued_brushes.erase(impl->queued_brushes.begin(), impl->queued_brushes.begin() + take);
		}
	}

	const uint32_t first_new_seq = impl->latest_edit_seq + 1u;
	uint32_t mark_cnt = 0u;
	float3 union_min = make_float3(1e9f);
	float3 union_max = make_float3(-1e9f);

	auto expand_union = [&](const HFGpuVoxelBrush &gb) {
		float3 bmin, bmax;
		brush_world_aabb(gb, bmin, bmax);
		union_min = min(union_min, bmin);
		union_max = max(union_max, bmax);
	};

	bool uploaded_edits = false;
	for (const HFVoxelBrushPod &b : batch) {
		impl->latest_edit_seq += 1u;
		HFGpuVoxelBrush gb = pack_brush_gpu(b, impl->latest_edit_seq);
		impl->host_edit_log[impl->latest_edit_seq & (kEditLogCapacity - 1u)] = gb;
		uploaded_edits = true;
		if (mark_cnt < kMaxMarkBrushesPerFrame) {
			impl->host_mark_brushes[mark_cnt++] = gb;
			expand_union(gb);
		}
	}

	// 2. Generate 12 continuous moving dynamic mud & environment brushes inside Cascade 0 when stress toggle is ON
	uint32_t stress_curr_cnt = 0u;
	std::array<HFGpuVoxelBrush, kStressBrushCount> curr_stress = {};
	if (p_params.stress_brushes_enabled != 0u) {
		const float t = p_params.time_sec;
		for (uint32_t i = 0u; i < kStressBrushCount; ++i) {
			float fi = float(i);
			float ang = t * (0.65f + 0.08f * fi) + fi * (2.0f * kPi / float(kStressBrushCount));
			float rad_orb = 2.8f + 4.2f * (0.5f + 0.5f * std::sin(t * 0.55f + fi * 1.13f));
			float px = std::cos(ang) * rad_orb;
			float pz = std::sin(ang) * rad_orb;
			// Half skim the ground with smin mud fusion, half bob in mid-air to continuously exercise alloc+reclaim!
			float py = (i % 2u == 0u)
					? (0.15f + 0.35f * std::sin(t * 1.6f + fi))
					: (1.35f + 0.55f * std::sin(t * 1.9f + fi * 0.7f));
			HFVoxelBrushPod sb;
			sb.px = px;
			sb.py = py;
			sb.pz = pz;
			sb.radius = 0.52f + 0.14f * std::sin(fi * 1.7f);
			sb.smooth_k = 0.22f;
			sb.shape = (i % 4u == 3u) ? HF_VBRUSH_SHAPE_NOISE_BLOB : HF_VBRUSH_SHAPE_SPHERE;
			if (i == 9u) {
				sb.op = HF_VBRUSH_OP_HEAT;
				sb.radius = 0.75f;
			} else if (i == 10u) {
				sb.op = HF_VBRUSH_OP_WET;
				sb.radius = 0.75f;
			} else if (i == 11u) {
				sb.op = HF_VBRUSH_OP_FREEZE;
				sb.radius = 0.75f;
			} else {
				sb.op = (i % 3u == 2u) ? HF_VBRUSH_OP_SUB : HF_VBRUSH_OP_SMIN;
			}
			sb.strength = 0.95f;
			HFGpuVoxelBrush gb = pack_brush_gpu(sb, 0u); // seq = 0 denotes dynamic stress brush
			curr_stress[i] = gb;
			impl->host_stress_brushes[stress_curr_cnt++] = gb;
			if (mark_cnt < kMaxMarkBrushesPerFrame) {
				impl->host_mark_brushes[mark_cnt++] = gb;
				expand_union(gb);
			}
		}
	}

	// Append previous-frame stress brush footprints so bricks left behind cleanly revert & recycle!
	for (uint32_t i = 0u; i < impl->prev_stress_count; ++i) {
		if (mark_cnt < kMaxMarkBrushesPerFrame) {
			HFGpuVoxelBrush erase_gb = impl->prev_stress_brushes[i];
			erase_gb.shape_op_seq.y = HF_VBRUSH_OP_ERASE_MARK;
			erase_gb.shape_op_seq.w = 0u;
			impl->host_mark_brushes[mark_cnt++] = erase_gb;
			expand_union(erase_gb);
		}
	}
	impl->prev_stress_count = stress_curr_cnt;
	for (uint32_t i = 0u; i < stress_curr_cnt; ++i) {
		impl->prev_stress_brushes[i] = curr_stress[i];
	}

	const bool has_new_work = (mark_cnt > 0u);
	const bool has_deferred_drain = (impl->deferred_drain_frames > 0u);
	if (!has_new_work && !has_deferred_drain) {
		return false;
	}

	HFSpike2Uniforms u = build_field_uniforms(
			p_params,
			p_screen_w,
			p_screen_h,
			first_new_seq,
			impl->latest_edit_seq,
			stress_curr_cnt,
			mark_cnt,
			union_min,
			union_max);

	if (has_new_work) {
		const uint32_t budget = std::max(u.seq_budget.z, 64u);
		// Conservative drain horizon so deferred far bricks finish draining automatically over subsequent frames.
		uint32_t est_frames = (u.mark_offsets_cnt.z / budget) + 2u;
		impl->deferred_drain_frames = std::max(impl->deferred_drain_frames, std::min(est_frames, 32u));
	}
	if (impl->deferred_drain_frames > 0u) {
		impl->deferred_drain_frames -= 1u;
	}

	Buffer<uint> &pending_curr = (impl->pending_ping_pong == 0u) ? impl->pending_dirty_a : impl->pending_dirty_b;
	Buffer<uint> &pending_next = (impl->pending_ping_pong == 0u) ? impl->pending_dirty_b : impl->pending_dirty_a;

	if (uploaded_edits) {
		p_cmd_list << impl->edit_log_buf.copy_from(impl->host_edit_log.data());
	}
	if (stress_curr_cnt > 0u) {
		p_cmd_list << impl->stress_brush_buf.copy_from(impl->host_stress_brushes.data());
	}
	if (mark_cnt > 0u && u.mark_offsets_cnt.z > 0u) {
		p_cmd_list << impl->mark_brush_buf.copy_from(impl->host_mark_brushes.data());
		p_cmd_list << (*impl->sh_mark_dirty_aabb)(
				impl->indirection_grid,
				impl->dirty_marks,
				impl->brick_edit_seq,
				pending_curr,
				impl->counters,
				impl->mark_brush_buf,
				u)
				.dispatch(u.mark_offsets_cnt.z);
	}

	// Camera-distance-prioritized budget selection + brick slot allocation
	p_cmd_list
			<< (*impl->sh_prep_pending_indirect)(impl->counters, impl->bucket_counts, impl->pending_indirect).dispatch(32u)
			<< (*impl->sh_bucket_count)(pending_curr, impl->counters, impl->bucket_counts, u).dispatch(impl->pending_indirect, 0u, 1u)
			<< (*impl->sh_bucket_prefix)(impl->bucket_counts, impl->bucket_offsets, impl->bucket_cursors, impl->counters, impl->dirty_indirect, u).dispatch(1u)
			<< (*impl->sh_bucket_partition_alloc)(
					   pending_curr,
					   pending_next,
					   impl->dispatch_dirty_q,
					   impl->bucket_offsets,
					   impl->bucket_cursors,
					   impl->indirection_grid,
					   impl->free_brick_stack,
					   impl->dirty_marks,
					   impl->counters,
					   impl->counters,
					   u)
					   .dispatch(impl->pending_indirect, 0u, 1u)
			<< (*impl->sh_rebuild_dirty_bricks)(
					   impl->sdf_atlas,
					   impl->attr_a_atlas,
					   impl->attr_b_atlas,
					   impl->indirection_grid,
					   impl->top_grid_lo,
					   impl->top_grid_hi,
					   impl->free_brick_stack,
					   impl->dispatch_dirty_q,
					   impl->dirty_marks,
					   impl->brick_edit_seq,
					   impl->counters,
					   impl->edit_log_buf,
					   impl->stress_brush_buf,
					   u)
					   .dispatch(impl->dirty_indirect, 0u, 1u)
			<< (*impl->sh_finalize_top_counts)(
					   impl->top_grid_lo,
					   impl->top_grid_hi,
					   impl->top_coarse_dist,
					   impl->counters)
					   .dispatch(kTotalTopCells)
			<< (*impl->sh_relax_coarse_dist)(impl->top_coarse_dist, impl->top_coarse_dist_tmp).dispatch(kTotalTopCells)
			<< (*impl->sh_relax_coarse_dist)(impl->top_coarse_dist_tmp, impl->top_coarse_dist).dispatch(kTotalTopCells);

	// Flip ping-pong queue for next frame's deferred bricks
	impl->pending_ping_pong ^= 1u;
	return true;
}

void HFSparseVoxelField::refresh_gpu_counters(Stream &p_stream) {
	if (!impl || !impl->ready) {
		return;
	}
	p_stream << impl->counters.copy_to(impl->cached_cnt.data()) << synchronize();
}

HFWorldGpuView HFSparseVoxelField::get_gpu_view() const noexcept {
	HFWorldGpuView v;
	if (impl && impl->ready) {
		v.sdf_atlas = &impl->sdf_atlas;
		v.attr_a_atlas = &impl->attr_a_atlas;
		v.attr_b_atlas = &impl->attr_b_atlas;
		v.indirection_grid = &impl->indirection_grid;
		v.top_grid_lo = &impl->top_grid_lo;
		v.top_grid_hi = &impl->top_grid_hi;
		v.top_coarse_dist = &impl->top_coarse_dist;
		v.counters = &impl->counters;
	}
	return v;
}

uint64_t HFSparseVoxelField::get_counters_handle() const noexcept {
	return (impl && impl->ready) ? impl->counters.handle() : 0u;
}

size_t HFSparseVoxelField::get_counters_size_bytes() const noexcept {
	return (impl && impl->ready) ? impl->counters.size_bytes() : 0u;
}

uint64_t HFSparseVoxelField::get_sdf_atlas_handle() const noexcept {
	return (impl && impl->ready) ? impl->sdf_atlas.handle() : 0u;
}

HFWorldFieldStats HFSparseVoxelField::get_stats() const noexcept {
	HFWorldFieldStats s;
	s.logical_voxels = kTotalLogicalVoxels;
	s.logical_bricks = kTotalLogicalBricks;
	s.pool_capacity = kPoolCapacity;
	if (!impl) {
		return s;
	}
	s.free_bricks = impl->cached_cnt[kS2CntFreeTop];
	s.active_bricks_total = impl->cached_cnt[kS2CntActiveTotal];
	s.active_bricks_cascade[0] = impl->cached_cnt[kS2CntActiveC0];
	s.active_bricks_cascade[1] = impl->cached_cnt[kS2CntActiveC1];
	s.active_bricks_cascade[2] = impl->cached_cnt[kS2CntActiveC2];
	s.dirty_bricks_last = impl->cached_cnt[kS2CntLastRebuilt];
	s.deferred_dirty_bricks = impl->cached_cnt[kS2CntDeferred];
	s.reclaimed_bricks_total = impl->cached_cnt[kS2CntReclaimedTotal];
	s.allocated_bricks_total = impl->cached_cnt[kS2CntAllocatedTotal];
	s.vram_sdf_atlas_mb = impl->vram_sdf_mb();
	s.vram_attr_atlas_mb = impl->vram_attr_mb();
	s.vram_index_queues_mb = impl->vram_index_mb();
	s.vram_total_mb = s.vram_sdf_atlas_mb + s.vram_attr_atlas_mb + s.vram_index_queues_mb;
	s.compile_ms = impl->compile_ms;
	return s;
}

bool HFSparseVoxelField::is_ready() const noexcept {
	return impl && impl->ready;
}

void HFSparseVoxelField::release() noexcept {
	if (!impl) {
		return;
	}
	impl->sh_reset_indirection.reset();
	impl->sh_reset_pool.reset();
	impl->sh_classify_world.reset();
	impl->sh_prep_full_rebuild_indirect.reset();
	impl->sh_mark_dirty_aabb.reset();
	impl->sh_prep_pending_indirect.reset();
	impl->sh_bucket_count.reset();
	impl->sh_bucket_prefix.reset();
	impl->sh_bucket_partition_alloc.reset();
	impl->sh_rebuild_dirty_bricks.reset();
	impl->sh_finalize_top_counts.reset();
	impl->sh_relax_coarse_dist.reset();
	impl->sh_stamp_collect_bricks.reset();
	impl->sh_stamp_rebuild_bricks.reset();

	impl->sdf_atlas = {};
	impl->attr_a_atlas = {};
	impl->attr_b_atlas = {};
	impl->indirection_grid = {};
	impl->top_grid_lo = {};
	impl->top_grid_hi = {};
	impl->top_coarse_dist = {};
	impl->top_coarse_dist_tmp = {};
	impl->free_brick_stack = {};
	impl->dirty_marks = {};
	impl->brick_edit_seq = {};
	impl->pending_dirty_a = {};
	impl->pending_dirty_b = {};
	impl->dispatch_dirty_q = {};
	impl->bucket_counts = {};
	impl->bucket_offsets = {};
	impl->bucket_cursors = {};
	impl->counters = {};
	impl->edit_log_buf = {};
	impl->mark_brush_buf = {};
	impl->stress_brush_buf = {};
	impl->pending_indirect = {};
	impl->dirty_indirect = {};

	impl->ready = false;
	impl->world_initialized = false;
}

#else

struct HFSparseVoxelField::Impl {};
HFSparseVoxelField::HFSparseVoxelField() = default;
HFSparseVoxelField::~HFSparseVoxelField() = default;
bool HFSparseVoxelField::initialize(luisa::compute::Device &, luisa::compute::Stream &, double *) { return false; }
void HFSparseVoxelField::release() noexcept {}
bool HFSparseVoxelField::is_ready() const noexcept { return false; }
void HFSparseVoxelField::rebuild_world(luisa::compute::Stream &, const hf::HFSpike2Params &) {}
void HFSparseVoxelField::ensure_world_ready(luisa::compute::Stream &, const hf::HFSpike2Params &) {}
void HFSparseVoxelField::submit_brush(const hf::HFVoxelBrushPod &) {}
void HFSparseVoxelField::clear_dynamic_voxels(luisa::compute::Stream &, const hf::HFSpike2Params &) {}
double HFSparseVoxelField::stamp_blueprint_to_world(luisa::compute::Stream &, const hf::HFSceneGpuView &, const HFGpuStampDesc &, const hf::HFSpike2Params &) { return -1.0; }
double HFSparseVoxelField::stamp_world_from_scene(luisa::compute::Stream &, HFSceneManager &, const hf::HFWorldStampPod &, const hf::HFSpike2Params &) { return -1.0; }
bool HFSparseVoxelField::record_pass0_dirty_update(luisa::compute::CommandList &, const hf::HFSpike2Params &, uint32_t, uint32_t, uint64_t) { return false; }
void HFSparseVoxelField::refresh_gpu_counters(luisa::compute::Stream &) {}
hf::HFWorldFieldStats HFSparseVoxelField::get_stats() const noexcept { return {}; }
uint64_t HFSparseVoxelField::get_counters_handle() const noexcept { return 0u; }
size_t HFSparseVoxelField::get_counters_size_bytes() const noexcept { return 0u; }
uint64_t HFSparseVoxelField::get_sdf_atlas_handle() const noexcept { return 0u; }

#endif // HF_LUISA_RENDERER_ENABLED
