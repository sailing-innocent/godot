#include "hf_sparse_voxel_pipeline.h"

#ifdef HF_LUISA_RENDERER_ENABLED

#include <luisa/dsl/dispatch_indirect.h>
#include <luisa/dsl/shared.h>
#include <luisa/dsl/struct.h>
#include <luisa/dsl/sugar.h>
#include <luisa/dsl/syntax.h>
#include <luisa/runtime/buffer.h>
#include <luisa/runtime/device.h>
#include <luisa/runtime/dispatch_buffer.h>
#include <luisa/runtime/image.h>
#include <luisa/runtime/shader.h>
#include <luisa/runtime/stream.h>
#include <luisa/runtime/volume.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <optional>
#include <vector>

using namespace luisa;
using namespace luisa::compute;

// ============================================================================
// GPU POD Structs (16-byte aligned, shared between C++ host and Strict-XIR)
// ============================================================================

struct HFGpuBrush {
	luisa::float4 pos_radius; // xyz = world pos, w = radius
	luisa::float4 params;     // x = op_type (0=add_smin,1=sub,2=paint), y = smooth_k, z = wetness, w = dry_crack
};

struct HFVoxelUniforms {
	luisa::float4 world_origin_vs;  // xyz = world_min, w = voxel_size
	luisa::float4 cam_ro_focal;     // xyz = camera origin, w = focal_length
	luisa::float4 cam_right_aspect; // xyz = camera right (uu), w = aspect
	luisa::float4 cam_up_tmax;      // xyz = camera up (vv), w = t_max
	luisa::float4 cam_fwd_time;     // xyz = camera forward (ww), w = anim_t
	luisa::float4 clay_params;      // x = wetness, y = dry_crack, z = hat_tilt_rad, w = real_time_sec
	luisa::uint4 flags_a;           // x = scene_mode, y = hat_type, z = faction_mat, w = stop_motion_12fps
	luisa::uint4 flags_b;           // x = debug_view, y = render_mode, z = persistent_brushes, w = dynamic_brushes
	luisa::uint4 dirty_min_pad;     // xyz = dirty aabb min brick, w = enable_aabb_dirty
	luisa::uint4 dirty_max_pad;     // xyz = dirty aabb max brick, w = screen_w | (screen_h << 16)
};

LUISA_STRUCT(HFGpuBrush, pos_radius, params) {};
LUISA_STRUCT(HFVoxelUniforms,
		world_origin_vs,
		cam_ro_focal,
		cam_right_aspect,
		cam_up_tmax,
		cam_fwd_time,
		clay_params,
		flags_a,
		flags_b,
		dirty_min_pad,
		dirty_max_pad) {};

namespace {

static constexpr uint32_t kBrickDim = HFSparseVoxelPipeline::BRICK_DIM;
static constexpr uint32_t kBrickPad = HFSparseVoxelPipeline::BRICK_PAD;
static constexpr uint32_t kGridBX = HFSparseVoxelPipeline::GRID_BX;
static constexpr uint32_t kGridBY = HFSparseVoxelPipeline::GRID_BY;
static constexpr uint32_t kGridBZ = HFSparseVoxelPipeline::GRID_BZ;
static constexpr uint32_t kTotalBricks = HFSparseVoxelPipeline::TOTAL_LOGICAL_BRICKS;
static constexpr uint32_t kTopX = HFSparseVoxelPipeline::TOP_X;
static constexpr uint32_t kTopY = HFSparseVoxelPipeline::TOP_Y;
static constexpr uint32_t kTopZ = HFSparseVoxelPipeline::TOP_Z;
static constexpr uint32_t kTotalTop = kTopX * kTopY * kTopZ;
static constexpr uint32_t kPoolBX = HFSparseVoxelPipeline::POOL_BX;
static constexpr uint32_t kPoolBY = HFSparseVoxelPipeline::POOL_BY;
static constexpr uint32_t kPoolBZ = HFSparseVoxelPipeline::POOL_BZ;
static constexpr uint32_t kPoolCap = HFSparseVoxelPipeline::POOL_CAPACITY;
static constexpr uint32_t kAtlasW = kPoolBX * kBrickPad; // 400
static constexpr uint32_t kAtlasH = kPoolBY * kBrickPad; // 320
static constexpr uint32_t kAtlasD = kPoolBZ * kBrickPad; // 400
static constexpr uint32_t kMaxTotalBrushes = HFSparseVoxelPipeline::MAX_PERSISTENT_BRUSHES + HFSparseVoxelPipeline::MAX_DYNAMIC_BRUSHES;

static constexpr uint32_t kIndEmptyOutside = 0x00000000u;
static constexpr uint32_t kIndAllocatedBit = 0x40000000u;
static constexpr uint32_t kIndEmptyInside = 0x80000000u;
static constexpr uint32_t kIndSlotMask = 0x3FFFFFFFu;

// Counter buffer slots
static constexpr uint32_t kCntFreeTop = 0u;
static constexpr uint32_t kCntDirty = 1u;
static constexpr uint32_t kCntActive = 2u;
static constexpr uint32_t kCntVisible = 3u;
static constexpr uint32_t kCntLastRebuilt = 4u;
static constexpr uint32_t kCntSplatTris = 5u;

static constexpr uint32_t kSceneHero = static_cast<uint32_t>(HF_SCENE_HERO_GATE1C);
static constexpr uint32_t kSceneStress = static_cast<uint32_t>(HF_SCENE_STRESS_150M);
static constexpr uint32_t kHatBlank = static_cast<uint32_t>(HF_HAT_BLANK_CLAY_CAP);
static constexpr uint32_t kMatLiveClay = static_cast<uint32_t>(HF_MAT_LIVE_CLAY);
static constexpr uint32_t kMatKintsugi = static_cast<uint32_t>(HF_MAT_KINTSUGI_CLAY);
static constexpr uint32_t kMatPorcelain = static_cast<uint32_t>(HF_MAT_FIRED_PORCELAIN);
static constexpr uint32_t kDbgNormals = static_cast<uint32_t>(HF_DEBUG_NORMALS);
static constexpr uint32_t kDbgHeatmap = static_cast<uint32_t>(HF_DEBUG_HEATMAP);
static constexpr uint32_t kDbgBrickGrid = static_cast<uint32_t>(HF_DEBUG_BRICK_GRID);
static constexpr uint32_t kDbgCurvAO = static_cast<uint32_t>(HF_DEBUG_CURVATURE_AO);

static constexpr float kPi = 3.14159265359f;

static HFVoxelUniforms build_uniforms(
		const HFSparseVoxelParams &p_params,
		uint32_t p_width,
		uint32_t p_height,
		uint32_t p_persistent_count,
		uint32_t p_dynamic_count,
		uint32_t p_enable_hero_dirty) {
	HFVoxelUniforms u = {};
	const bool is_stress = (p_params.scene_mode == HF_SCENE_STRESS_150M);
	const float voxel_size = is_stress ? 0.08f : 0.015f;
	const float world_w = float(kGridBX * kBrickDim) * voxel_size;
	const float world_d = float(kGridBZ * kBrickDim) * voxel_size;
	const float world_min_y = is_stress ? -1.28f : -0.24f;
	u.world_origin_vs = luisa::make_float4(-world_w * 0.5f, world_min_y, -world_d * 0.5f, voxel_size);

	const float pitch_deg = std::clamp(p_params.camera_pitch_deg, 10.0f, 82.0f);
	const float pitch_rad = pitch_deg * (kPi / 180.0f);
	const float dist = std::max(p_params.camera_dist, 1.8f);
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

	// uu = normalize(cross(ww, (0,1,0))) = normalize((-wwz, 0, wwx))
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

	// vv = cross(uu, ww)
	const float vvx = uuy * wwz - uuz * wwy;
	const float vvy = uuz * wwx - uux * wwz;
	const float vvz = uux * wwy - uuy * wwx;

	const float aspect = float(p_width) / std::max(float(p_height), 1.0f);
	const float focal = is_stress ? 1.85f : 2.10f;
	const float t_max = is_stress ? 115.0f : 32.0f;

	const float anim_t = (p_params.stop_motion_12fps != 0u)
			? (std::floor(p_params.time_sec * 12.0f) / 12.0f)
			: p_params.time_sec;

	u.cam_ro_focal = luisa::make_float4(rox, roy, roz, focal);
	u.cam_right_aspect = luisa::make_float4(uux, uuy, uuz, aspect);
	u.cam_up_tmax = luisa::make_float4(vvx, vvy, vvz, t_max);
	u.cam_fwd_time = luisa::make_float4(wwx, wwy, wwz, anim_t);
	u.clay_params = luisa::make_float4(
			std::clamp(p_params.wetness, 0.0f, 1.0f),
			std::clamp(p_params.dry_crack, 0.0f, 1.0f),
			std::clamp(p_params.hat_tilt_deg, -45.0f, 45.0f) * (kPi / 180.0f),
			p_params.time_sec);
	u.flags_a = luisa::make_uint4(
			p_params.scene_mode,
			p_params.hat_type,
			p_params.faction_material,
			p_params.stop_motion_12fps);
	u.flags_b = luisa::make_uint4(
			p_params.debug_view,
			p_params.render_mode,
			p_persistent_count,
			p_dynamic_count);

	// Tight brick AABB around Gate 1C hero + hat ([-1.15..+1.15] x [-0.08..2.30] x [-1.15..+1.15]).
	const float brick_world = voxel_size * float(kBrickDim);
	auto to_brick = [&](float coord, float origin, uint32_t max_b) -> uint32_t {
		int v = static_cast<int>(std::floor((coord - origin) / brick_world));
		if (v < 0) {
			return 0u;
		}
		if (static_cast<uint32_t>(v) >= max_b) {
			return max_b - 1u;
		}
		return static_cast<uint32_t>(v);
	};
	uint32_t hx0 = to_brick(-1.18f, u.world_origin_vs.x, kGridBX);
	uint32_t hy0 = to_brick(-0.06f, u.world_origin_vs.y, kGridBY);
	uint32_t hz0 = to_brick(-1.18f, u.world_origin_vs.z, kGridBZ);
	uint32_t hx1 = to_brick(1.18f, u.world_origin_vs.x, kGridBX);
	uint32_t hy1 = to_brick(2.32f, u.world_origin_vs.y, kGridBY);
	uint32_t hz1 = to_brick(1.18f, u.world_origin_vs.z, kGridBZ);

	u.dirty_min_pad = luisa::make_uint4(hx0, hy0, hz0, p_enable_hero_dirty);
	u.dirty_max_pad = luisa::make_uint4(hx1, hy1, hz1, (p_width & 0xFFFFu) | ((p_height & 0xFFFFu) << 16u));
	return u;
}

} // namespace

// ============================================================================
// Private GPU Resource & Shader Implementation
// ============================================================================

struct HFSparseVoxelPipeline::Impl {
	// Sparse Voxel Brick Pool & Spatial Index
	Volume<float> sdf_atlas;           // 400x320x400 HALF1 (102.4 MB)
	Volume<float> attr_atlas;          // 400x320x400 BYTE4 (204.8 MB)
	Buffer<uint> indirection_grid;     // 294,912 uints (1.18 MB)
	Buffer<uint> top_grid_lo;          // 4,608 uints (18 KB)
	Buffer<uint> top_grid_hi;          // 4,608 uints (18 KB)
	Buffer<uint> free_brick_stack;     // 51,200 uints (204 KB)
	Buffer<uint> brick_world_coords;   // 51,200 uints (204 KB)
	Buffer<uint> active_brick_list;    // 51,200 uints (204 KB)
	Buffer<uint> visible_brick_list;   // 51,200 uints (204 KB)
	Buffer<uint> dirty_brick_queue;    // 51,200 uints (204 KB)
	Buffer<uint> dirty_marks;          // 294,912 uints (1.18 MB)
	Buffer<uint> counters;             // 16 uints
	Buffer<HFGpuBrush> brush_buffer;   // 80 brushes
	IndirectDispatchBuffer dirty_indirect;
	IndirectDispatchBuffer splat_indirect;

	// Unified G-Buffer & Splatting Visibility Depth Buffer (screen-sized)
	Image<float> gbuf_depth_mat;       // FLOAT4: (linear_t, part_id, curvature, steps_norm)
	Image<float> gbuf_normal_aux;      // HALF4 : (nx, ny, nz, unused)
	Image<float> gbuf_env;             // BYTE4 : (wetness, dry_crack, paint, extra)
	Buffer<uint> splat_depth_u32;      // W*H uints (float_as_uint linear depth)
	uint32_t screen_w = 0u;
	uint32_t screen_h = 0u;

	// Compiled Strict-XIR Kernels
	std::optional<Shader1D<Buffer<uint>, Buffer<uint>>> sh_reset_indirection;
	std::optional<Shader1D<Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>>> sh_reset_pool;
	std::optional<Shader1D<
			Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>,
			Buffer<uint>, Buffer<HFGpuBrush>, HFVoxelUniforms>>
			sh_classify_world;
	std::optional<Shader1D<
			Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>,
			Buffer<uint>, Buffer<uint>, Buffer<HFGpuBrush>, HFVoxelUniforms>>
			sh_mark_dirty;
	std::optional<Shader1D<Buffer<uint>, IndirectDispatchBuffer, uint>> sh_prepare_indirect;
	std::optional<Shader1D<
			Volume<float>, Volume<float>, Buffer<uint>, Buffer<uint>, Buffer<uint>,
			Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>,
			Buffer<HFGpuBrush>, HFVoxelUniforms>>
			sh_rebuild_dirty_bricks;
	std::optional<Shader1D<Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>>> sh_compact_active;

	// Gate 1A empty composite baseline
	std::optional<Shader2D<Image<float>, HFVoxelUniforms>> sh_empty_gate1a;

	// Path A: Sparse Voxel Raymarching Visibility -> G-Buffer
	std::optional<Shader2D<
			Volume<float>, Volume<float>, Buffer<uint>, Buffer<uint>, Buffer<uint>,
			Image<float>, Image<float>, Image<float>, HFVoxelUniforms>>
			sh_raymarch_visibility;

	// Path B: Sparse Voxel Tetrahedron-Sliced Splatting -> G-Buffer
	std::optional<Shader2D<Buffer<uint>, Buffer<uint>, uint, uint>> sh_splat_clear;
	std::optional<Shader1D<Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>, HFVoxelUniforms>> sh_splat_cull;
	std::optional<Shader1D<Volume<float>, Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>, HFVoxelUniforms>> sh_splat_tetra;
	std::optional<Shader2D<
			Volume<float>, Volume<float>, Buffer<uint>, Buffer<uint>,
			Image<float>, Image<float>, Image<float>, HFVoxelUniforms>>
			sh_splat_resolve;

	// Unified Pass 2: Deferred Four-Faction Shading + Sparse Soft Shadow + Cone AO + AgX -> Output
	std::optional<Shader2D<
			Volume<float>, Buffer<uint>, Buffer<uint>, Buffer<uint>,
			Image<float>, Image<float>, Image<float>, Image<float>, HFVoxelUniforms>>
			sh_shade_present;

	// Host-side state
	bool ready = false;
	bool world_initialized = false;
	uint32_t current_scene_mode = 0xFFFFFFFFu;
	double compile_ms = 0.0;

	std::vector<HFBrushPod> persistent_brushes;
	std::vector<HFGpuBrush> staging_brushes;
	bool persistent_brushes_dirty = false;
	// Track previous hero state so static frames don't redundantly rebuild hero bricks when idle.
	float last_hero_anim_t = -999.0f;
	float last_hero_wetness = -1.0f;
	float last_hero_dry = -1.0f;
	float last_hero_tilt = -999.0f;
	uint32_t last_hero_hat = 0xFFFFFFFFu;
	std::vector<HFGpuBrush> prev_dynamic_brushes;

	// Cached counters
	uint32_t cached_active_bricks = 0u;
	uint32_t cached_dirty_bricks = 0u;
	uint32_t cached_visible_bricks = 0u;
	uint32_t cached_splat_tris = 0u;

	uint32_t vram_brick_pool_mb() const noexcept {
		// sdf_atlas (HALF1: 2B) + attr_atlas (BYTE4: 4B) + grids (~4 MB)
		const uint64_t atlas_texels = uint64_t(kAtlasW) * uint64_t(kAtlasH) * uint64_t(kAtlasD);
		const uint64_t bytes = atlas_texels * 6ull + 4ull * 1024ull * 1024ull;
		return static_cast<uint32_t>((bytes + (1024ull * 1024ull - 1ull)) / (1024ull * 1024ull));
	}
	uint32_t vram_gbuffer_mb() const noexcept {
		const uint64_t px = uint64_t(screen_w) * uint64_t(screen_h);
		// FLOAT4 (16B) + HALF4 (8B) + BYTE4 (4B) = 28 B/px
		const uint64_t bytes = px * 28ull;
		return static_cast<uint32_t>((bytes + (1024ull * 1024ull - 1ull)) / (1024ull * 1024ull));
	}
	uint32_t vram_splat_mb() const noexcept {
		const uint64_t px = uint64_t(screen_w) * uint64_t(screen_h);
		// splat_depth_u32 (4 B/px) + visible_brick_list (~200 KB)
		const uint64_t bytes = px * 4ull + 256ull * 1024ull;
		return static_cast<uint32_t>((bytes + (1024ull * 1024ull - 1ull)) / (1024ull * 1024ull));
	}
};

HFSparseVoxelPipeline::HFSparseVoxelPipeline() :
		impl(std::make_unique<Impl>()) {}

HFSparseVoxelPipeline::~HFSparseVoxelPipeline() {
	release();
}

bool HFSparseVoxelPipeline::initialize(Device &p_device, Stream &p_stream, double *r_compile_ms) {
	using Clock = std::chrono::steady_clock;
	auto t0 = Clock::now();

	// 1. Allocate GPU Sparse Voxel Brick Pool & Index Buffers
	impl->sdf_atlas = p_device.create_volume<float>(PixelStorage::HALF1, kAtlasW, kAtlasH, kAtlasD);
	impl->attr_atlas = p_device.create_volume<float>(PixelStorage::BYTE4, kAtlasW, kAtlasH, kAtlasD);
	impl->indirection_grid = p_device.create_buffer<uint>(kTotalBricks);
	impl->top_grid_lo = p_device.create_buffer<uint>(kTotalTop);
	impl->top_grid_hi = p_device.create_buffer<uint>(kTotalTop);
	impl->free_brick_stack = p_device.create_buffer<uint>(kPoolCap);
	impl->brick_world_coords = p_device.create_buffer<uint>(kPoolCap);
	impl->active_brick_list = p_device.create_buffer<uint>(kPoolCap);
	impl->visible_brick_list = p_device.create_buffer<uint>(kPoolCap);
	impl->dirty_brick_queue = p_device.create_buffer<uint>(kPoolCap);
	impl->dirty_marks = p_device.create_buffer<uint>(kTotalBricks);
	impl->counters = p_device.create_buffer<uint>(16u);
	impl->brush_buffer = p_device.create_buffer<HFGpuBrush>(kMaxTotalBrushes);
	impl->dirty_indirect = p_device.create_indirect_dispatch_buffer(1u);
	impl->splat_indirect = p_device.create_indirect_dispatch_buffer(1u);

	impl->staging_brushes.resize(kMaxTotalBrushes);

	// ========================================================================
	// 2. Shared Pure-Code SDF & Utility Callables (LuisaCompute Strict-XIR)
	// ========================================================================

	Callable pack_brick = [](UInt3 b) noexcept {
		return (b.x & 0x3FFu) | ((b.y & 0x3FFu) << 10u) | ((b.z & 0x3FFu) << 20u);
	};
	Callable unpack_brick = [](UInt packed) noexcept {
		return make_uint3(packed & 0x3FFu, (packed >> 10u) & 0x3FFu, (packed >> 20u) & 0x3FFu);
	};
	Callable brick_linear_idx = [](UInt3 b) noexcept {
		return b.x + b.z * kGridBX + b.y * (kGridBX * kGridBZ);
	};
	Callable brick_from_linear = [](UInt idx) noexcept {
		UInt slice = kGridBX * kGridBZ;
		UInt by = idx / slice;
		UInt rem = idx - by * slice;
		UInt bz = rem / kGridBX;
		UInt bx = rem - bz * kGridBX;
		return make_uint3(bx, by, bz);
	};
	Callable slot_to_atlas_origin = [](UInt slot) noexcept {
		UInt slice = kPoolBX * kPoolBZ;
		UInt py = slot / slice;
		UInt rem = slot - py * slice;
		UInt pz = rem / kPoolBX;
		UInt px = rem - pz * kPoolBX;
		return make_uint3(px * kBrickPad, py * kBrickPad, pz * kBrickPad);
	};
	Callable top_linear_idx = [](UInt3 m) noexcept {
		return m.x + m.z * kTopX + m.y * (kTopX * kTopZ);
	};

	Callable smin = [](Float a, Float b, Float k) noexcept {
		Float h = clamp(0.5f + 0.5f * (b - a) / max(k, 1e-4f), 0.0f, 1.0f);
		return lerp(b, a, h) - k * h * (1.0f - h);
	};
	Callable smax = [](Float a, Float b, Float k) noexcept {
		Float h = clamp(0.5f - 0.5f * (b - a) / max(k, 1e-4f), 0.0f, 1.0f);
		return lerp(b, a, h) + k * h * (1.0f - h);
	};
	Callable sd_sphere = [](Float3 p, Float r) noexcept {
		return length(p) - r;
	};
	Callable sd_capsule = [](Float3 p, Float3 a, Float3 b, Float r) noexcept {
		Float3 pa = p - a;
		Float3 ba = b - a;
		Float h = clamp(dot(pa, ba) / max(dot(ba, ba), 1e-6f), 0.0f, 1.0f);
		return length(pa - ba * h) - r;
	};
	Callable sd_round_box = [](Float3 p, Float3 b, Float r) noexcept {
		Float3 q = abs(p) - b;
		return length(max(q, make_float3(0.0f))) + min(max(q.x, max(q.y, q.z)), 0.0f) - r;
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

	// Hand-pinched low-frequency organic clay asymmetry (eliminates plastic math-sphere look).
	Callable clay_asymm_disp = [](Float3 p) noexcept {
		Float w1 = sin(p.x * 5.3f + 0.4f) * cos(p.y * 4.7f - 0.3f) * sin(p.z * 5.9f + 0.9f);
		Float w2 = sin((p.x + p.z) * 9.1f) * cos((p.y - p.x) * 8.3f);
		return w1 * 0.014f + w2 * 0.0055f;
	};

	// Evaluate the full world + pure-code DSL hero/hats + dynamic sculpting brushes.
	// Returns float4(signed_distance, part_id, wetness_out, dry_crack_out).
	// part_id:
	//   0 = kiln ground / terrain
	//   1 = Gate 1C live-clay protagonist body
	//   2 = Gate 1C switchable/tiltable hat (HAT-01 or HAT-02)
	//   3 = kiln plinth & courtyard props / canyon pillars
	//   4 = dynamic sculpted clay brush deposit
	Callable eval_world_sdf = [&](Float3 p, BufferVar<HFGpuBrush> brushes, Var<HFVoxelUniforms> u) noexcept {
		UInt scene_mode = u.flags_a.x;
		Float anim_t = u.cam_fwd_time.w;
		Float wetness = u.clay_params.x;
		Float dry_crack = u.clay_params.y;
		Float hat_tilt_rad = u.clay_params.z;
		UInt hat_type = u.flags_a.y;

		Float d = def(1e5f);
		Float part_id = def(0.0f);
		Float wet_val = def(0.0f);
		Float dry_val = def(dry_crack);

		$if (scene_mode == kSceneHero) {
			// ---- GATE 1C: KILN COURTYARD + PURE-CODE DSL HERO + HAT-01 / HAT-02 ----
			// 1. Sculpted earthen courtyard floor with gentle kiln-yard undulations & left mud basin.
			Float floor_undul = 0.025f * sin(p.x * 0.9f) * cos(p.z * 0.85f) + 0.012f * sin(p.x * 2.3f - p.z * 1.7f);
			Float puddle_r = length(p.xz() - make_float2(-2.3f, 0.7f));
			Float puddle_dip = -0.09f * exp(-puddle_r * puddle_r * 0.65f);
			Float d_floor = p.y - (floor_undul + puddle_dip);

			// 2. Hand-turned circular ceramic turntable plinth (r = 1.42m, wheel-ribbed rim).
			Float plinth_rib = 0.006f * sin(p.y * 90.0f);
			Float d_plinth = sd_capped_cone(p - make_float3(0.0f, 0.055f, 0.0f), 0.055f, 1.44f, 1.36f) - 0.016f + plinth_rib;

			// 3. Kiln courtyard background archway & stacked clay blocks (diorama framing).
			Float d_prop_l = sd_round_box(p - make_float3(-2.15f, 0.34f, -1.55f), make_float3(0.36f, 0.30f, 0.34f), 0.05f);
			Float d_prop_r = sd_round_box(p - make_float3(2.05f, 0.24f, -1.65f), make_float3(0.28f, 0.22f, 0.42f), 0.05f);
			Float d_kiln_l = sd_round_box(p - make_float3(-1.35f, 0.85f, -3.10f), make_float3(0.45f, 0.85f, 0.42f), 0.07f);
			Float d_kiln_r = sd_round_box(p - make_float3(1.35f, 0.85f, -3.10f), make_float3(0.45f, 0.85f, 0.42f), 0.07f);
			Float d_kiln_top = sd_round_box(p - make_float3(0.0f, 1.72f, -3.10f), make_float3(1.85f, 0.28f, 0.46f), 0.08f);
			Float d_kiln_arch = smin(min(d_kiln_l, d_kiln_r), d_kiln_top, 0.14f);
			Float d_props = min(min(d_prop_l, d_prop_r), d_kiln_arch);

			// 4. Pure-Code DSL Live-Clay Protagonist Body (1.35m handcrafted asymmetric figurine).
			Float breath = sin(anim_t * 2.3f) * 0.032f;
			Float slump = wetness * 0.16f;
			Float3 bp = p - make_float3(0.0f, 0.09f, 0.0f);
			Float scale_y = 1.0f - slump + breath;
			Float scale_xz = 1.0f + slump * 0.58f - breath * 0.38f;
			// Subtle organic hand-sculpted lean (+X tilt with height) to break math symmetry.
			Float3 q_body = make_float3((bp.x - bp.y * 0.025f) / scale_xz, bp.y / scale_y, (bp.z + bp.y * 0.015f) / scale_xz);

			Float d_torso = sd_capsule(q_body, make_float3(0.0f, 0.26f, 0.0f), make_float3(0.0f, 0.84f, 0.0f), 0.31f);
			Float d_belly = sd_sphere(q_body - make_float3(0.015f, 0.29f, 0.03f), 0.39f + wetness * 0.075f);
			Float d_body = smin(d_torso, d_belly, 0.22f);

			// Handcrafted clay head with subtle egg taper + pinched nose & eye dimples facing +Z.
			Float3 head_c = make_float3(0.01f, 1.18f - slump * 0.30f + breath * 0.55f, 0.01f);
			Float3 hp_head = bp - head_c;
			Float d_head = sd_sphere(hp_head * make_float3(1.02f, 0.96f, 1.0f), 0.275f);
			Float d_nose = sd_sphere(hp_head - make_float3(0.0f, -0.01f, 0.265f), 0.052f);
			d_head = smin(d_head, d_nose, 0.035f);
			// Gentle recessed eye dimples (thumb/stylus presses).
			Float d_eye_l = sd_sphere(hp_head - make_float3(-0.095f, 0.035f, 0.255f), 0.042f);
			Float d_eye_r = sd_sphere(hp_head - make_float3(0.095f, 0.035f, 0.255f), 0.042f);
			d_head = smax(d_head, -min(d_eye_l, d_eye_r), 0.018f);
			d_body = smin(d_body, d_head, 0.13f);

			// Stubby clay arms swaying gently (quantized to 12fps when stop-motion enabled).
			Float arm_sway = sin(anim_t * 2.3f + 0.7f) * 0.048f;
			Float d_arm_l = sd_capsule(bp, make_float3(-0.29f, 0.78f - slump * 0.16f, 0.02f), make_float3(-0.46f, 0.50f + arm_sway - slump * 0.18f, 0.16f), 0.095f);
			Float d_arm_r = sd_capsule(bp, make_float3(0.29f, 0.78f - slump * 0.16f, 0.02f), make_float3(0.45f, 0.52f - arm_sway - slump * 0.18f, 0.14f), 0.095f);
			d_body = smin(d_body, min(d_arm_l, d_arm_r), 0.11f);

			// Anti-plasticity thumb indents on lower torso + macro hand-pinched asymmetry.
			Float d_thumb_1 = sd_sphere(q_body - make_float3(-0.29f, 0.44f, 0.21f), 0.085f);
			Float d_thumb_2 = sd_sphere(q_body - make_float3(0.26f, 0.36f, -0.22f), 0.095f);
			d_body = smax(d_body, -min(d_thumb_1, d_thumb_2), 0.045f);
			d_body += clay_asymm_disp(q_body);

			// Wet clay smoothly fuses into the turntable plinth (Gate 1C wetness smin demo!).
			Float ground_k = 0.045f + wetness * 0.28f;
			Float d_clay_grounded = smin(d_body, d_plinth, ground_k);

			// 5. Switchable & Real-Time Tiltable Pure-Code DSL Hats (mounted at head_socket).
			Float3 hat_pivot = head_c + make_float3(0.0f, 0.17f, 0.0f);
			Float3 hp = bp - hat_pivot;
			Float ct = cos(hat_tilt_rad);
			Float st = sin(hat_tilt_rad);
			// Rotate around Z (primary tilt) + mild jaunty X pitch proportional to tilt.
			Float3 hp_z = make_float3(hp.x * ct - hp.y * st, hp.x * st + hp.y * ct, hp.z);
			Float pitch_j = 0.12f + abs(hat_tilt_rad) * 0.18f;
			Float cpj = cos(pitch_j);
			Float spj = sin(pitch_j);
			Float3 hpr = make_float3(hp_z.x, hp_z.y * cpj - hp_z.z * spj, hp_z.y * spj + hp_z.z * cpj);

			Float d_hat = def(1e5f);
			$if (hat_type == kHatBlank) {
				// HAT-01 空白泥坯帽: asymmetric hand-pinched domed crown + rolled thick clay brim + thumb pinches.
				Float3 hq = hpr * make_float3(0.96f, 1.0f, 1.03f);
				Float d_dome = sd_capped_cone(hq - make_float3(0.0f, 0.20f, 0.0f), 0.21f, 0.44f, 0.24f) - 0.045f;
				Float d_top = sd_sphere(hq - make_float3(0.015f, 0.34f, -0.01f), 0.26f);
				Float d_rolled_rim = sd_torus(hq - make_float3(0.0f, 0.03f, 0.0f), 0.47f, 0.075f);
				Float d_cap = smin(smin(d_dome, d_top, 0.11f), d_rolled_rim, 0.075f);
				// Hand-pinched dimple on top crown & rim thumb indent.
				Float d_crown_pinch = sd_sphere(hq - make_float3(-0.06f, 0.56f, 0.05f), 0.12f);
				Float d_rim_pinch = sd_sphere(hq - make_float3(0.45f, 0.07f, 0.16f), 0.085f);
				d_cap = smax(d_cap, -min(d_crown_pinch, d_rim_pinch), 0.035f);
				// Hollow underside cavity so tilting reveals true clay cap rim.
				Float d_cav = sd_sphere(hq - make_float3(0.0f, -0.04f, 0.0f), 0.30f);
				d_hat = smax(d_cap, -d_cav, 0.025f) + clay_asymm_disp(hq * 1.15f) * 0.85f;
			}
			$else {
				// HAT-02 粗陶斗笠: wide conical brim (1.36m diameter!) + bamboo-ceramic weave ribs + flat top cap.
				Float rad = length(hpr.xz());
				Float ang = atan2(hpr.z, hpr.x);
				// Gentle flare curve on the conical brim + subtle woven bamboo ribs.
				Float weave_ribs = 0.0075f * sin(ang * 26.0f) * clamp((rad - 0.14f) * 2.5f, 0.0f, 1.0f);
				Float ring_steps = 0.0045f * sin(rad * 42.0f);
				Float d_outer_cone = sd_capped_cone(hpr - make_float3(0.0f, 0.18f, 0.0f), 0.19f, 0.70f, 0.12f) - 0.026f;
				Float d_top_knob = sd_capped_cone(hpr - make_float3(0.0f, 0.37f, 0.0f), 0.045f, 0.15f, 0.10f) - 0.022f;
				Float d_brim_lip = sd_torus(hpr - make_float3(0.0f, 0.005f, 0.0f), 0.69f, 0.032f);
				Float d_douli = smin(smin(d_outer_cone, d_top_knob, 0.045f), d_brim_lip, 0.035f);
				// Concave underside so hat sits over the head cleanly.
				Float d_under = sd_capped_cone(hpr - make_float3(0.0f, 0.10f, 0.0f), 0.16f, 0.61f, 0.09f);
				d_hat = smax(d_douli, -d_under, 0.022f) + weave_ribs + ring_steps + clay_asymm_disp(hpr * 0.8f) * 0.45f;
			};

			// Combine courtyard, plinth, hero, hat, props.
			d = d_floor;
			part_id = 0.0f;
			wet_val = clamp(wetness * 0.65f + exp(-puddle_r * puddle_r * 0.8f) * 0.85f, 0.0f, 1.0f);

			$if (d_clay_grounded < d) {
				d = d_clay_grounded;
				Bool is_body = d_body < (d_plinth + 0.035f);
				part_id = ite(is_body, 1.0f, 3.0f);
				wet_val = ite(is_body, wetness, wetness * 0.75f);
			};
			$if (d_hat < d) {
				d = d_hat;
				part_id = 2.0f;
				wet_val = wetness;
			};
			$if (d_props < d) {
				d = d_props;
				part_id = 3.0f;
				wet_val = wetness * 0.5f;
			};
		}
		$else {
			// ---- GATE 1B STRESS BENCHMARK: 151M-VOXEL SCULPTED KILN CANYON & RUINS ----
			// Rich multi-frequency clay terraces, canyon mounds, and repeating kiln monolith pillars
			// spanning the 61.44m x 20.48m x 61.44m (768x256x768 = 150,994,944 voxel) world!
			Float h1 = 1.65f * sin(p.x * 0.14f) * cos(p.z * 0.13f);
			Float h2 = 0.75f * sin(p.x * 0.37f + p.z * 0.29f);
			Float h3 = 0.30f * cos(p.x * 0.82f - p.z * 0.74f);
			Float ridge = 2.8f * exp(-0.008f * (p.x * p.x + (p.z + 10.0f) * (p.z + 10.0f)));
			Float terrain_y = 0.45f + h1 + h2 + h3 + ridge;
			// Quantized kiln terrace shelves.
			terrain_y += 0.18f * sin(terrain_y * 3.2f);
			Float d_terrain = (p.y - terrain_y) * 0.78f;

			// Repeating kiln ruined pillars across 8m x 8m grid cells (clipped inside world bounds).
			Float cell_sz = 8.0f;
			Float2 cell_id = floor((p.xz() + cell_sz * 0.5f) / cell_sz);
			Float2 qxz = p.xz() - cell_id * cell_sz;
			Float pillar_h = 2.4f + 1.8f * fract(sin(dot(cell_id, make_float2(12.9898f, 78.233f))) * 43758.5453f);
			Float d_pillar = sd_round_box(
					make_float3(qxz.x, p.y - (terrain_y + pillar_h * 0.45f), qxz.y),
					make_float3(0.75f, pillar_h * 0.55f, 0.75f),
					0.16f);
			// Leave central 10m arena clearer for dynamic sculpting brush spectacle.
			Float arena_dist = length(p.xz());
			d_pillar = ite(arena_dist < 6.2f, 1e4f, d_pillar);

			// Central sculpted kiln caldera monument.
			Float d_monolith = sd_capped_cone(p - make_float3(0.0f, 1.4f, 0.0f), 1.4f, 2.2f, 0.9f) - 0.18f;
			Float d_ring = sd_torus(p - make_float3(0.0f, 3.1f, 0.0f), 1.6f, 0.32f);
			Float d_center = smin(d_monolith, d_ring, 0.35f);

			Float d_world = smin(d_terrain, d_pillar, 0.45f);
			d_world = smin(d_world, d_center, 0.35f);

			d = d_world;
			part_id = ite(d_pillar < d_terrain + 0.25f | d_center < d_terrain + 0.25f, 3.0f, 0.0f);
			wet_val = clamp(wetness * 0.8f + clamp(0.6f - p.y * 0.2f, 0.0f, 0.5f), 0.0f, 1.0f);
		};

		// ---- APPLY PERSISTENT + DYNAMIC CLAY SCULPTING BRUSHES ----
		UInt total_brushes = u.flags_b.z + u.flags_b.w;
		$for (bi, total_brushes) {
			Var<HFGpuBrush> br = brushes.read(bi);
			Float3 bp = p - br.pos_radius.xyz();
			Float rad = br.pos_radius.w;
			Float db = length(bp) - rad;
			Float op = br.params.x;
			Float k = max(br.params.y, 0.02f);

			$if (op < 0.5f) {
				// ADD_SMIN: soft clay pile fusion
				Float prev_d = d;
				d = smin(d, db, k);
				$if (db < prev_d + k * 0.45f) {
					part_id = 4.0f;
					wet_val = max(wet_val, br.params.z);
				};
			}
			$elif (op < 1.5f) {
				// SUB_CARVE: clay scoop / crater
				Float prev_d = d;
				d = smax(d, -db, k);
				$if (abs(db) < k * 1.4f & prev_d < k) {
					wet_val = max(wet_val, br.params.z * 0.7f);
				};
			}
			$elif (op < 2.5f) {
				// PAINT_WET: wetness / dry_crack attribute stamp without moving surface
				Float w = clamp(1.0f - length(bp) / max(rad, 0.05f), 0.0f, 1.0f);
				$if (w > 0.01f) {
					wet_val = lerp(wet_val, br.params.z, w);
					dry_val = lerp(dry_val, br.params.w, w);
				};
			};
			// op >= 2.5f (e.g. 99.0f): erase-footprint dirty marker only, no SDF contribution.
		};

		return make_float4(d, part_id, clamp(wet_val, 0.0f, 1.0f), clamp(dry_val, 0.0f, 1.0f));
	};

	// Sample the sparse voxel SDF field at world position p using hardware trilinear 3D texture filtering.
	// Returns float2(signed_distance, hit_flag [1=inside allocated brick, 0=empty outside, -1=deep inside]).
	Callable sample_sparse_sdf = [&](Float3 p,
										 VolumeFloat sdf_tex,
										 BufferUInt ind_grid,
										 Var<HFVoxelUniforms> u) noexcept {
		Float3 wmin = u.world_origin_vs.xyz();
		Float vs = u.world_origin_vs.w;
		Float inv_vs = 1.0f / vs;
		Float3 v_pos = (p - wmin) * inv_vs;
		Int3 b = make_int3(floor(v_pos * (1.0f / float(kBrickDim))));
		Bool in_bounds = (b.x >= 0) & (b.y >= 0) & (b.z >= 0) &
				(b.x < int(kGridBX)) & (b.y < int(kGridBY)) & (b.z < int(kGridBZ));
		Float out_d = def(vs * 8.0f);
		Float out_flag = def(0.0f);
		$if (in_bounds) {
			UInt3 ub = make_uint3(b);
			UInt b_idx = brick_linear_idx(ub);
			UInt ind = ind_grid.read(b_idx);
			$if ((ind & kIndAllocatedBit) != 0u) {
				UInt slot = ind & kIndSlotMask;
				UInt3 atlas_orig = slot_to_atlas_origin(slot);
				Float3 local_v = v_pos - make_float3(ub * kBrickDim);
				Float3 inv_atlas = make_float3(1.0f / float(kAtlasW), 1.0f / float(kAtlasH), 1.0f / float(kAtlasD));
				Float3 uvw = (make_float3(atlas_orig) + 1.0f + clamp(local_v, -0.5f, float(kBrickDim) + 0.5f)) * inv_atlas;
				out_d = sdf_tex.sample(uvw, 0.0f, SamplerFilter::LINEAR_POINT, SamplerAddress::EDGE).x;
				out_flag = 1.0f;
			}
			$elif ((ind & kIndEmptyInside) != 0u) {
				out_d = -vs * 4.0f;
				out_flag = -1.0f;
			};
		};
		return make_float2(out_d, out_flag);
	};

	// Sample exact brick-local trilinear SDF & attributes given a known allocated slot.
	Callable sample_slot_sdf = [&](Float3 p, UInt3 ub, UInt slot, VolumeFloat sdf_tex, Var<HFVoxelUniforms> u) noexcept {
		Float3 wmin = u.world_origin_vs.xyz();
		Float inv_vs = 1.0f / u.world_origin_vs.w;
		Float3 local_v = (p - wmin) * inv_vs - make_float3(ub * kBrickDim);
		UInt3 atlas_orig = slot_to_atlas_origin(slot);
		Float3 inv_atlas = make_float3(1.0f / float(kAtlasW), 1.0f / float(kAtlasH), 1.0f / float(kAtlasD));
		Float3 uvw = (make_float3(atlas_orig) + 1.0f + clamp(local_v, -0.5f, float(kBrickDim) + 0.5f)) * inv_atlas;
		return sdf_tex.sample(uvw, 0.0f, SamplerFilter::LINEAR_POINT, SamplerAddress::EDGE).x;
	};

	Callable sample_slot_attr = [&](Float3 p, UInt3 ub, UInt slot, VolumeFloat attr_tex, Var<HFVoxelUniforms> u) noexcept {
		Float3 wmin = u.world_origin_vs.xyz();
		Float inv_vs = 1.0f / u.world_origin_vs.w;
		Float3 local_v = (p - wmin) * inv_vs - make_float3(ub * kBrickDim);
		UInt3 atlas_orig = slot_to_atlas_origin(slot);
		Float3 inv_atlas = make_float3(1.0f / float(kAtlasW), 1.0f / float(kAtlasH), 1.0f / float(kAtlasD));
		Float3 uvw = (make_float3(atlas_orig) + 1.0f + clamp(local_v, -0.25f, float(kBrickDim) + 0.25f)) * inv_atlas;
		// POINT filter for discrete integer part_id (zero bright interpolation fringes across material borders!),
		// LINEAR filter for smooth continuous wetness / dry_crack channels.
		Float part_raw = attr_tex.sample(uvw, 0.0f, SamplerFilter::POINT, SamplerAddress::EDGE).x;
		Float4 smooth_attr = attr_tex.sample(uvw, 0.0f, SamplerFilter::LINEAR_POINT, SamplerAddress::EDGE);
		return make_float4(part_raw, smooth_attr.y, smooth_attr.z, smooth_attr.w);
	};

	// Compute seamless trilinear gradient normal + curvature inside an allocated brick (uses 1-voxel halo!).
	Callable calc_brick_normal_curv = [&](Float3 p, UInt3 ub, UInt slot, VolumeFloat sdf_tex, Var<HFVoxelUniforms> u) noexcept {
		Float vs = u.world_origin_vs.w;
		Float e = vs * 0.48f;
		Float3 k0 = make_float3(1.0f, -1.0f, -1.0f);
		Float3 k1 = make_float3(-1.0f, -1.0f, 1.0f);
		Float3 k2 = make_float3(-1.0f, 1.0f, -1.0f);
		Float3 k3 = make_float3(1.0f, 1.0f, 1.0f);
		Float d0 = sample_slot_sdf(p + k0 * e, ub, slot, sdf_tex, u);
		Float d1 = sample_slot_sdf(p + k1 * e, ub, slot, sdf_tex, u);
		Float d2 = sample_slot_sdf(p + k2 * e, ub, slot, sdf_tex, u);
		Float d3 = sample_slot_sdf(p + k3 * e, ub, slot, sdf_tex, u);
		Float dc = sample_slot_sdf(p, ub, slot, sdf_tex, u);
		Float3 g = k0 * d0 + k1 * d1 + k2 * d2 + k3 * d3;
		Float g_len = length(g);
		Float3 nor = ite(g_len > 1e-6f, g / g_len, make_float3(0.0f, 1.0f, 0.0f));
		// Discrete Laplacian curvature proxy: convex ridges > 0, concave crevices < 0.
		Float lap = ((d0 + d1 + d2 + d3) * 0.25f - dc) / max(e, 1e-4f);
		Float curv = clamp(0.5f - lap * 1.8f, 0.0f, 1.0f);
		return make_float4(nor, curv);
	};

	// ========================================================================
	// 3. Kernel Compilation: World Reset, Classification & Dirty Brick Update
	// ========================================================================

	Kernel1D k_reset_indirection = [&](BufferUInt ind_grid, BufferUInt d_marks) noexcept {
		set_block_size(256u);
		UInt i = dispatch_id().x;
		$if (i < kTotalBricks) {
			ind_grid.write(i, kIndEmptyOutside);
			d_marks.write(i, 0u);
		};
	};

	Kernel1D k_reset_pool = [&](BufferUInt free_stack, BufferUInt top_lo, BufferUInt top_hi, BufferUInt cnt) noexcept {
		set_block_size(256u);
		UInt i = dispatch_id().x;
		$if (i < kPoolCap) {
			free_stack.write(i, kPoolCap - 1u - i);
		};
		$if (i < kTotalTop) {
			top_lo.write(i, 0u);
			top_hi.write(i, 0u);
		};
		$if (i == 0u) {
			cnt.write(kCntFreeTop, kPoolCap);
			cnt.write(kCntDirty, 0u);
			cnt.write(kCntActive, 0u);
			cnt.write(kCntVisible, 0u);
			cnt.write(kCntLastRebuilt, 0u);
			cnt.write(kCntSplatTris, 0u);
		};
	};

	// Lock-free atomic stack pop helper callable.
	Callable pop_free_slot = [](BufferUInt cnt, BufferUInt free_stack) noexcept {
		UInt slot = def(0xFFFFFFFFu);
		$loop {
			UInt cur = cnt.read(kCntFreeTop);
			$if (cur == 0u) {
				$break;
			};
			UInt prev = cnt.atomic(kCntFreeTop).compare_exchange(cur, cur - 1u);
			$if (prev == cur) {
				slot = free_stack.read(cur - 1u);
				$break;
			};
		};
		return slot;
	};

	// One-shot full world classification over all 294,912 logical bricks (150.99M voxels).
	Kernel1D k_classify_world = [&](BufferUInt ind_grid,
										BufferUInt free_stack,
										BufferUInt brick_coords,
										BufferUInt dirty_q,
										BufferUInt d_marks,
										BufferUInt cnt,
										BufferVar<HFGpuBrush> brushes,
										Var<HFVoxelUniforms> u) noexcept {
		set_block_size(256u);
		UInt b_idx = dispatch_id().x;
		$if (b_idx >= kTotalBricks) {
			$return();
		};
		UInt3 ub = brick_from_linear(b_idx);
		Float3 wmin = u.world_origin_vs.xyz();
		Float vs = u.world_origin_vs.w;
		Float b_world = vs * float(kBrickDim);
		Float3 center = wmin + (make_float3(ub) + 0.5f) * b_world;
		Float d_center = eval_world_sdf(center, brushes, u).x;
		Float band = vs * 4.5f;
		// Exact Lipschitz bound: half-diagonal of padded 10x10x10 brick = 5 * sqrt(3) * vs ~= 8.66 * vs.
		Float cull_thresh = vs * 8.8f + band;

		$if (abs(d_center) <= cull_thresh) {
			UInt slot = pop_free_slot(cnt, free_stack);
			$if (slot != 0xFFFFFFFFu) {
				ind_grid.write(b_idx, kIndAllocatedBit | slot);
				brick_coords.write(slot, pack_brick(ub));
				d_marks.write(b_idx, 1u);
				UInt q_idx = cnt.atomic(kCntDirty).fetch_add(1u);
				$if (q_idx < kPoolCap) {
					dirty_q.write(q_idx, b_idx);
				};
			};
		}
		$elif (d_center < -cull_thresh) {
			ind_grid.write(b_idx, kIndEmptyInside);
		};
	};

	// Incremental per-frame dirty brick marking (hero AABB + dynamic/new brush AABBs).
	// Dispatched over only the candidate bounding region or brush neighborhoods!
	Kernel1D k_mark_dirty = [&](BufferUInt ind_grid,
									BufferUInt free_stack,
									BufferUInt brick_coords,
									BufferUInt dirty_q,
									BufferUInt d_marks,
									BufferUInt cnt,
									BufferUInt top_lo_unused,
									BufferVar<HFGpuBrush> brushes,
									Var<HFVoxelUniforms> u) noexcept {
		(void)top_lo_unused;
		set_block_size(256u);
		UInt b_idx = dispatch_id().x;
		$if (b_idx >= kTotalBricks) {
			$return();
		};
		UInt3 ub = brick_from_linear(b_idx);
		Float3 wmin = u.world_origin_vs.xyz();
		Float vs = u.world_origin_vs.w;
		Float b_world = vs * float(kBrickDim);
		Float3 b_center = wmin + (make_float3(ub) + 0.5f) * b_world;
		Float b_half_diag = b_world * 0.87f;

		Bool touched = def(false);

		// 1. Check Gate 1C hero AABB if hero animation/params changed this frame.
		$if (u.dirty_min_pad.w != 0u) {
			Bool in_hero = (ub.x >= u.dirty_min_pad.x) & (ub.y >= u.dirty_min_pad.y) & (ub.z >= u.dirty_min_pad.z) &
					(ub.x <= u.dirty_max_pad.x) & (ub.y <= u.dirty_max_pad.y) & (ub.z <= u.dirty_max_pad.z);
			$if (in_hero) {
				touched = true;
			};
		};

		// 2. Check dynamic brushes (located at [persistent_count .. persistent_count + dynamic_count)).
		UInt p_cnt = u.flags_b.z;
		UInt d_cnt = u.flags_b.w;
		$if (!touched & d_cnt > 0u) {
			$for (i, d_cnt) {
				Var<HFGpuBrush> br = brushes.read(p_cnt + i);
				Float infl = br.pos_radius.w + max(br.params.y, 0.05f) + b_half_diag + vs * 3.5f;
				Float3 diff = b_center - br.pos_radius.xyz();
				$if (dot(diff, diff) <= infl * infl) {
					touched = true;
					$break;
				};
			};
		};

		// 3. If persistent brushes were just modified (signaled by dirty_min_pad.w == 2u), check persistent brushes too.
		$if (!touched & u.dirty_min_pad.w >= 2u & p_cnt > 0u) {
			$for (i, p_cnt) {
				Var<HFGpuBrush> br = brushes.read(i);
				Float infl = br.pos_radius.w + max(br.params.y, 0.05f) + b_half_diag + vs * 3.5f;
				Float3 diff = b_center - br.pos_radius.xyz();
				$if (dot(diff, diff) <= infl * infl) {
					touched = true;
					$break;
				};
			};
		};

		$if (!touched) {
			$return();
		};

		UInt cur_ind = ind_grid.read(b_idx);
		Bool was_allocated = (cur_ind & kIndAllocatedBit) != 0u;
		Float band = vs * 4.5f;
		Float cull_thresh = vs * 8.8f + band;

		// Skip empty bricks whose center is still far outside the new surface band.
		$if (!was_allocated) {
			Float d_c = eval_world_sdf(b_center, brushes, u).x;
			$if (abs(d_c) > cull_thresh) {
				$if (d_c < -cull_thresh) {
					ind_grid.write(b_idx, kIndEmptyInside);
				}
				$else {
					ind_grid.write(b_idx, kIndEmptyOutside);
				};
				$return();
			};
			// Newly intersected narrow band -> allocate brick slot from GPU free stack.
			UInt slot = pop_free_slot(cnt, free_stack);
			$if (slot == 0xFFFFFFFFu) {
				$return();
			};
			ind_grid.write(b_idx, kIndAllocatedBit | slot);
			brick_coords.write(slot, pack_brick(ub));
		};

		// Deduplicate and push into dirty_brick_queue (budget-capped at MAX_DIRTY_PER_FRAME).
		UInt prev_mark = d_marks.atomic(b_idx).compare_exchange(0u, 1u);
		$if (prev_mark == 0u) {
			UInt q_idx = cnt.atomic(kCntDirty).fetch_add(1u);
			$if (q_idx < kPoolCap) {
				dirty_q.write(q_idx, b_idx);
			};
		};
	};

	// Prepare GPU IndirectDispatchBuffer from a counter slot (1 workgroup of 256 threads per item).
	Kernel1D k_prepare_indirect = [&](BufferUInt cnt, IndirectDispatchBufferVar ind_buf, UInt cnt_slot) noexcept {
		set_block_size(32u);
		$if (dispatch_id().x == 0u) {
			UInt n = cnt.read(cnt_slot);
			$if (cnt_slot == kCntDirty) {
				n = min(n, kPoolCap);
				cnt.write(kCntLastRebuilt, n);
			}
			$else {
				n = min(n, kPoolCap);
			};
			$if (n == 0u) {
				ind_buf->set_dispatch_count(0u);
			}
			$else {
				ind_buf->set_dispatch_count(1u);
				ind_buf->set_kernel(0u, make_uint3(256u, 1u, 1u), make_uint3(n * 256u, 1u, 1u));
			};
		};
	};

	// Rebuild ONLY dirty bricks (1 workgroup of 256 threads evaluates all 10x10x10 = 1000 padded voxels).
	// Automatically updates TopGrid 64-bit occupancy bitmask and recycles empty bricks to free_brick_stack!
	Kernel1D k_rebuild_dirty_bricks = [&](VolumeFloat sdf_tex,
											  VolumeFloat attr_tex,
											  BufferUInt ind_grid,
											  BufferUInt top_lo,
											  BufferUInt top_hi,
											  BufferUInt free_stack,
											  BufferUInt dirty_q,
											  BufferUInt d_marks,
											  BufferUInt cnt,
											  BufferUInt brick_coords_unused,
											  BufferVar<HFGpuBrush> brushes,
											  Var<HFVoxelUniforms> u) noexcept {
		(void)brick_coords_unused;
		set_block_size(256u);
		UInt q_idx = block_id().x;
		UInt tid = thread_id().x;

		Shared<uint> s_flags{ 4u }; // [0]=has_pos, [1]=has_neg, [2]=has_near_surface
		$if (tid < 4u) {
			s_flags[tid] = 0u;
		};
		sync_block();

		UInt b_idx = dirty_q.read(q_idx);
		UInt ind = ind_grid.read(b_idx);
		$if ((ind & kIndAllocatedBit) == 0u) {
			$if (tid == 0u) {
				d_marks.write(b_idx, 0u);
			};
			$return();
		};

		UInt slot = ind & kIndSlotMask;
		UInt3 ub = brick_from_linear(b_idx);
		UInt3 atlas_orig = slot_to_atlas_origin(slot);
		Float3 wmin = u.world_origin_vs.xyz();
		Float vs = u.world_origin_vs.w;
		Float band = vs * 4.5f;

		UInt local_pos = def(0u);
		UInt local_neg = def(0u);
		UInt local_near = def(0u);

		// 10*10*10 = 1000 padded texels processed cooperatively by 256 threads (~4 texels/thread).
		$for (k, 4u) {
			UInt linear = tid + k * 256u;
			$if (linear < 1000u) {
				UInt lz = linear / 100u;
				UInt rem = linear - lz * 100u;
				UInt ly = rem / 10u;
				UInt lx = rem - ly * 10u;

				// Texel (1,1,1) maps to voxel (0,0,0) center at +0.5; texel (0,0,0) is halo voxel (-1,-1,-1) at -0.5.
				Float3 v_coord = make_float3(ub * kBrickDim) + make_float3(cast<float>(lx) - 0.5f, cast<float>(ly) - 0.5f, cast<float>(lz) - 0.5f);
				Float3 wp = wmin + v_coord * vs;
				Float4 res = eval_world_sdf(wp, brushes, u);
				Float d_clamped = clamp(res.x, -band * 1.25f, band * 1.25f);

				UInt3 tex_coord = atlas_orig + make_uint3(lx, ly, lz);
				sdf_tex.write(tex_coord, make_float4(d_clamped, 0.0f, 0.0f, 0.0f));
				attr_tex.write(tex_coord, make_float4(res.y * (1.0f / 255.0f), res.z, res.w, 0.0f));

				// Track surface presence inside the core 9x9x9 cell corners [1..9] so zero crossings are never pruned.
				$if (lx >= 1u & ly >= 1u & lz >= 1u) {
					$if (res.x >= 0.0f) {
						local_pos = 1u;
					}
					$else {
						local_neg = 1u;
					};
					$if (abs(res.x) <= vs * 2.2f) {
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
			d_marks.write(b_idx, 0u);
			UInt has_pos = s_flags[0u];
			UInt has_neg = s_flags[1u];
			UInt has_near = s_flags[2u];
			Bool keep_surface = ((has_pos != 0u) & (has_neg != 0u)) | (has_near != 0u);

			UInt3 m = ub >> 2u;
			UInt3 sub = ub & 3u;
			UInt m_idx = top_linear_idx(m);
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
				// Brick no longer contains a surface -> recycle slot to GPU free stack!
				$if (bit < 32u) {
					top_lo.atomic(m_idx).fetch_and(~(1u << bit));
				}
				$else {
					top_hi.atomic(m_idx).fetch_and(~(1u << (bit - 32u)));
				};
				ind_grid.write(b_idx, ite(has_neg != 0u, kIndEmptyInside, kIndEmptyOutside));
				UInt push_idx = cnt.atomic(kCntFreeTop).fetch_add(1u);
				$if (push_idx < kPoolCap) {
					free_stack.write(push_idx, slot);
				};
			};
		};
	};

	// Fast hardware popcount+ctz compaction of active bricks from TopGrid (4,608 threads -> ~0.015 ms).
	Kernel1D k_compact_active = [&](BufferUInt top_lo,
										BufferUInt top_hi,
										BufferUInt ind_grid,
										BufferUInt active_list,
										BufferUInt cnt) noexcept {
		set_block_size(256u);
		UInt m_idx = dispatch_id().x;
		$if (m_idx >= kTotalTop) {
			$return();
		};
		UInt lo = top_lo.read(m_idx);
		UInt hi = top_hi.read(m_idx);
		UInt n = popcount(lo) + popcount(hi);
		$if (n == 0u) {
			$return();
		};

		UInt slice = kTopX * kTopZ;
		UInt my = m_idx / slice;
		UInt rem = m_idx - my * slice;
		UInt mz = rem / kTopX;
		UInt mx = rem - mz * kTopX;
		UInt3 base_b = make_uint3(mx * 4u, my * 4u, mz * 4u);

		UInt out_base = cnt.atomic(kCntActive).fetch_add(n);
		UInt cursor = def(out_base);

		UInt m_lo = def(lo);
		$while (m_lo != 0u) {
			UInt bit = ctz(m_lo);
			m_lo = m_lo & (m_lo - 1u);
			UInt sx = bit & 3u;
			UInt sy = (bit >> 2u) & 3u;
			UInt sz = (bit >> 4u) & 3u;
			UInt ind = ind_grid.read(brick_linear_idx(base_b + make_uint3(sx, sy, sz)));
			$if ((ind & kIndAllocatedBit) != 0u & cursor < kPoolCap) {
				active_list.write(cursor, ind & kIndSlotMask);
				cursor += 1u;
			};
		};

		UInt m_hi = def(hi);
		$while (m_hi != 0u) {
			UInt bit = ctz(m_hi);
			m_hi = m_hi & (m_hi - 1u);
			UInt full_bit = bit + 32u;
			UInt sx = full_bit & 3u;
			UInt sy = (full_bit >> 2u) & 3u;
			UInt sz = (full_bit >> 4u) & 3u;
			UInt ind = ind_grid.read(brick_linear_idx(base_b + make_uint3(sx, sy, sz)));
			$if ((ind & kIndAllocatedBit) != 0u & cursor < kPoolCap) {
				active_list.write(cursor, ind & kIndSlotMask);
				cursor += 1u;
			};
		};
	};

	// ========================================================================
	// 4. Gate 1A Empty Composite Baseline Kernel (<1.0ms @ 1440p)
	// ========================================================================
	Kernel2D k_empty_gate1a = [&](ImageFloat output_img, Var<HFVoxelUniforms> u) noexcept {
		set_block_size(16u, 16u, 1u);
		UInt2 px = dispatch_id().xy();
		UInt2 res = dispatch_size().xy();
		Float2 uv = (make_float2(px) + 0.5f) / make_float2(res);
		Float t = u.clay_params.w;
		Float wave = 0.5f + 0.5f * sin(uv.x * 6.28318f + t * 1.5f) * cos(uv.y * 6.28318f - t);
		Float3 col = lerp(make_float3(0.10f, 0.12f, 0.15f), make_float3(0.75f, 0.54f, 0.38f), wave * 0.65f);
		output_img.write(px, make_float4(col, 1.0f));
	};

	// ========================================================================
	// 5. Path A: Sparse Voxel Hierarchical DDA + Hardware Trilinear Raymarching
	// ========================================================================
	Kernel2D k_raymarch_visibility = [&](VolumeFloat sdf_tex,
											 VolumeFloat attr_tex,
											 BufferUInt ind_grid,
											 BufferUInt top_lo,
											 BufferUInt top_hi,
											 ImageFloat out_depth_mat,
											 ImageFloat out_normal_aux,
											 ImageFloat out_env,
											 Var<HFVoxelUniforms> u) noexcept {
		set_block_size(16u, 16u, 1u);
		UInt2 px = dispatch_id().xy();
		UInt2 res = dispatch_size().xy();
		Float2 f_res = make_float2(res);
		Float2 uv = (make_float2(px) + 0.5f) / f_res;
		Float2 ndc = make_float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
		ndc.x *= u.cam_right_aspect.w;

		Float3 ro = u.cam_ro_focal.xyz();
		Float focal = u.cam_ro_focal.w;
		Float3 rd = normalize(ndc.x * u.cam_right_aspect.xyz() + ndc.y * u.cam_up_tmax.xyz() + focal * u.cam_fwd_time.xyz());
		Float t_max = u.cam_up_tmax.w;

		Float3 wmin = u.world_origin_vs.xyz();
		Float vs = u.world_origin_vs.w;
		Float b_world = vs * float(kBrickDim);
		Float inv_b_world = 1.0f / b_world;
		Float m_world = b_world * 4.0f;
		Float3 wmax = wmin + make_float3(float(kGridBX) * b_world, float(kGridBY) * b_world, float(kGridBZ) * b_world);

		// Safe reciprocal ray direction.
		Float3 safe_rd = make_float3(
				ite(abs(rd.x) < 1e-6f, ite(rd.x >= 0.0f, 1e-6f, -1e-6f), rd.x),
				ite(abs(rd.y) < 1e-6f, ite(rd.y >= 0.0f, 1e-6f, -1e-6f), rd.y),
				ite(abs(rd.z) < 1e-6f, ite(rd.z >= 0.0f, 1e-6f, -1e-6f), rd.z));
		Float3 inv_rd = 1.0f / safe_rd;

		// World AABB entry/exit.
		Float3 t0v = (wmin - ro) * inv_rd;
		Float3 t1v = (wmax - ro) * inv_rd;
		Float3 t_small = min(t0v, t1v);
		Float3 t_large = max(t0v, t1v);
		Float t_enter = max(max(t_small.x, max(t_small.y, t_small.z)), 0.01f);
		Float t_exit = min(min(t_large.x, min(t_large.y, t_large.z)), t_max);

		Bool hit = def(false);
		Float t_hit = def(-1.0f);
		UInt hit_slot = def(0u);
		UInt3 hit_ub = make_uint3(0u);
		UInt total_steps = def(0u);
		Float pixel_cone = 1.15f / (focal * max(f_res.y, 1.0f));
		Float3 inv_atlas = make_float3(1.0f / float(kAtlasW), 1.0f / float(kAtlasH), 1.0f / float(kAtlasD));
		Float inv_vs = 1.0f / vs;

		$if (t_enter < t_exit) {
			Float t = def(t_enter + 1e-4f);
			Float3 step_sign = make_float3(
					ite(safe_rd.x >= 0.0f, 1.0f, 0.0f),
					ite(safe_rd.y >= 0.0f, 1.0f, 0.0f),
					ite(safe_rd.z >= 0.0f, 1.0f, 0.0f));

			// 2-Level Hierarchical DDA (TopGrid 24x8x24 macro skip -> Brick 96x32x96 bitmask -> Trilinear march).
			$for (dda_iter, 180u) {
				$if (t >= t_exit) {
					$break;
				};
				Float3 pos = ro + rd * t;
				Int3 b = make_int3(floor((pos - wmin) * inv_b_world));
				$if (b.x < 0 | b.y < 0 | b.z < 0 | b.x >= int(kGridBX) | b.y >= int(kGridBY) | b.z >= int(kGridBZ)) {
					$break;
				};

				UInt3 ub = make_uint3(b);
				UInt3 m = ub >> 2u;
				UInt m_idx = top_linear_idx(m);
				UInt lo = top_lo.read(m_idx);
				UInt hi = top_hi.read(m_idx);
				total_steps += 1u;

				$if ((lo | hi) == 0u) {
					// Empty 4x4x4 macro cell (32x32x32 voxels!) -> jump directly to macro cell exit!
					Float3 m_bound = wmin + (make_float3(m) + step_sign) * m_world;
					Float3 tm = (m_bound - ro) * inv_rd;
					Float t_next = min(tm.x, min(tm.y, tm.z));
					t = max(t + vs * 0.5f, t_next + 1e-4f);
				}
				$else {
					UInt3 sub = ub & 3u;
					UInt bit = sub.x + (sub.y << 2u) + (sub.z << 4u);
					UInt occ = ite(bit < 32u, (lo >> bit) & 1u, (hi >> (bit - 32u)) & 1u);

					Float3 b_bound = wmin + (make_float3(ub) + step_sign) * b_world;
					Float3 tb = (b_bound - ro) * inv_rd;
					Float t_b_exit = min(min(tb.x, min(tb.y, tb.z)), t_exit);

					$if (occ != 0u) {
						UInt ind = ind_grid.read(brick_linear_idx(ub));
						$if ((ind & kIndAllocatedBit) != 0u) {
							UInt slot = ind & kIndSlotMask;
							UInt3 atlas_orig = slot_to_atlas_origin(slot);
							Float3 b_origin_w = wmin + make_float3(ub) * b_world;
							Float t_cur = def(t);
							$for (m_step, 18u) {
								Float3 mp = ro + rd * t_cur;
								Float3 local_v = (mp - b_origin_w) * inv_vs;
								Float3 uvw = (make_float3(atlas_orig) + 1.0f + clamp(local_v, -0.5f, float(kBrickDim) + 0.5f)) * inv_atlas;
								Float d = sdf_tex.sample(uvw, 0.0f, SamplerFilter::LINEAR_POINT, SamplerAddress::EDGE).x;
								total_steps += 1u;
								Float eps = max(0.00075f, t_cur * pixel_cone);
								$if (d < eps) {
									hit = true;
									t_hit = t_cur;
									hit_slot = slot;
									hit_ub = ub;
									$break;
								};
								t_cur += max(d * 0.98f, eps * 0.85f);
								$if (t_cur > t_b_exit + 1e-4f) {
									$break;
								};
							};
							$if (hit) {
								$break;
							};
							t = max(t_cur, t_b_exit + 1e-4f);
						}
						$else {
							t = max(t + vs * 0.25f, t_b_exit + 1e-4f);
						};
					}
					$else {
						t = max(t + vs * 0.25f, t_b_exit + 1e-4f);
					};
				};
			};
		};

		$if (hit) {
			Float3 pos = ro + rd * t_hit;
			Float4 nc = calc_brick_normal_curv(pos, hit_ub, hit_slot, sdf_tex, u);
			Float4 attr = sample_slot_attr(pos, hit_ub, hit_slot, attr_tex, u);
			Float part_id = floor(attr.x * 255.0f + 0.5f);
			out_depth_mat.write(px, make_float4(t_hit, part_id, nc.w, clamp(cast<float>(total_steps) / 96.0f, 0.0f, 1.0f)));
			out_normal_aux.write(px, make_float4(nc.xyz(), 1.0f));
			out_env.write(px, make_float4(attr.y, attr.z, attr.w, 1.0f));
		}
		$else {
			out_depth_mat.write(px, make_float4(-1.0f, -1.0f, 0.0f, clamp(cast<float>(total_steps) / 96.0f, 0.0f, 1.0f)));
			out_normal_aux.write(px, make_float4(0.0f, 1.0f, 0.0f, 0.0f));
			out_env.write(px, make_float4(0.0f, 0.0f, 0.0f, 0.0f));
		};
	};

	// ========================================================================
	// 6. Path B: Sparse Voxel Tetrahedron-Sliced Splatting (Compute Rasterizer)
	// ========================================================================
	Kernel2D k_splat_clear = [&](BufferUInt depth_buf, BufferUInt cnt, UInt w, UInt h) noexcept {
		set_block_size(16u, 16u, 1u);
		UInt2 px = dispatch_id().xy();
		$if (px.x < w & px.y < h) {
			depth_buf.write(px.y * w + px.x, 0x7F7FFFFFu);
		};
		$if (px.x == 0u & px.y == 0u) {
			cnt.write(kCntVisible, 0u);
			cnt.write(kCntSplatTris, 0u);
		};
	};

	Kernel1D k_splat_cull = [&](BufferUInt active_list,
									BufferUInt brick_coords,
									BufferUInt visible_list,
									BufferUInt cnt,
									Var<HFVoxelUniforms> u) noexcept {
		set_block_size(256u);
		UInt tid = dispatch_id().x;
		UInt active_n = cnt.read(kCntActive);
		$if (tid >= active_n) {
			$return();
		};
		UInt slot = active_list.read(tid);
		UInt3 ub = unpack_brick(brick_coords.read(slot));

		Float3 wmin = u.world_origin_vs.xyz();
		Float vs = u.world_origin_vs.w;
		Float b_world = vs * float(kBrickDim);
		Float3 bc = wmin + (make_float3(ub) + 0.5f) * b_world;
		Float rad = b_world * 0.92f;

		Float3 rel = bc - u.cam_ro_focal.xyz();
		Float focal = u.cam_ro_focal.w;
		Float aspect = u.cam_right_aspect.w;
		Float t_max = u.cam_up_tmax.w;
		Float rx = dot(rel, u.cam_right_aspect.xyz());
		Float ry = dot(rel, u.cam_up_tmax.xyz());
		Float rz = dot(rel, u.cam_fwd_time.xyz());

		$if (rz + rad < 0.08f | rz - rad > t_max) {
			$return();
		};
		Float tan_x = aspect / focal;
		Float tan_y = 1.0f / focal;
		Float pad_x = rad * sqrt(1.0f + tan_x * tan_x);
		Float pad_y = rad * sqrt(1.0f + tan_y * tan_y);
		$if (abs(rx) > max(rz, 0.0f) * tan_x + pad_x) {
			$return();
		};
		$if (abs(ry) > max(rz, 0.0f) * tan_y + pad_y) {
			$return();
		};

		// Adaptive screen-space LOD stride: keeps micro-triangles in the 1..6px compute sweet spot
		// while preserving full stride=1 resolution across hero / near-field geometry!
		UInt screen_h = (u.dirty_max_pad.w >> 16u) & 0xFFFFu;
		Float px_per_vox = (vs * focal * 0.5f * cast<float>(screen_h)) / max(rz, 0.25f);
		UInt stride_code = ite(px_per_vox >= 1.45f, 0u, ite(px_per_vox >= 0.72f, 1u, 2u));

		UInt vis_idx = cnt.atomic(kCntVisible).fetch_add(1u);
		$if (vis_idx < kPoolCap) {
			visible_list.write(vis_idx, (slot & 0x00FFFFFFu) | (stride_code << 24u));
		};
	};

	// Helper: rasterize one extracted tetrahedron micro-triangle into splat_depth_u32 via atomic_min.
	// Uses pure single-exit structured control flow for clean Strict-XIR CFG destructuring.
	Callable splat_triangle = [&](Float3 p0, Float3 p1, Float3 p2,
									  Float3 grad_hint,
									  BufferUInt depth_buf,
									  Var<HFVoxelUniforms> u) noexcept {
		Float3 fn = cross(p1 - p0, p2 - p0);
		Float fn_len2 = dot(fn, fn);
		$if (fn_len2 >= 1e-12f) {
			Bool flip = dot(fn, grad_hint) < 0.0f;
			Float3 v0 = p0;
			Float3 v1 = ite(flip, p2, p1);
			Float3 v2 = ite(flip, p1, p2);
			Float3 n_out = ite(flip, -fn, fn);
			Float3 ro = u.cam_ro_focal.xyz();

			$if (dot(n_out, ro - v0) > 0.0f) {
				Float3 uu = u.cam_right_aspect.xyz();
				Float3 vv = u.cam_up_tmax.xyz();
				Float3 ww = u.cam_fwd_time.xyz();
				Float focal = u.cam_ro_focal.w;
				Float aspect = u.cam_right_aspect.w;
				UInt screen_w = u.dirty_max_pad.w & 0xFFFFu;
				UInt screen_h = (u.dirty_max_pad.w >> 16u) & 0xFFFFu;
				Float fw = cast<float>(screen_w);
				Float fh = cast<float>(screen_h);

				Float3 rel0 = v0 - ro;
				Float z0 = dot(rel0, ww);
				Float inv_z0 = focal / max(z0, 0.05f);
				Float4 s0 = make_float4(((dot(rel0, uu) * inv_z0) / aspect * 0.5f + 0.5f) * fw, (0.5f - (dot(rel0, vv) * inv_z0) * 0.5f) * fh, length(rel0), z0);

				Float3 rel1 = v1 - ro;
				Float z1 = dot(rel1, ww);
				Float inv_z1 = focal / max(z1, 0.05f);
				Float4 s1 = make_float4(((dot(rel1, uu) * inv_z1) / aspect * 0.5f + 0.5f) * fw, (0.5f - (dot(rel1, vv) * inv_z1) * 0.5f) * fh, length(rel1), z1);

				Float3 rel2 = v2 - ro;
				Float z2 = dot(rel2, ww);
				Float inv_z2 = focal / max(z2, 0.05f);
				Float4 s2 = make_float4(((dot(rel2, uu) * inv_z2) / aspect * 0.5f + 0.5f) * fw, (0.5f - (dot(rel2, vv) * inv_z2) * 0.5f) * fh, length(rel2), z2);

				$if (s0.w > 0.06f & s1.w > 0.06f & s2.w > 0.06f) {
					Float min_xf = min(s0.x, min(s1.x, s2.x));
					Float max_xf = max(s0.x, max(s1.x, s2.x));
					Float min_yf = min(s0.y, min(s1.y, s2.y));
					Float max_yf = max(s0.y, max(s1.y, s2.y));

					$if (max_xf >= 0.0f & max_yf >= 0.0f & min_xf < fw & min_yf < fh) {
						Int max_x_scr = cast<int>(screen_w) - 1;
						Int max_y_scr = cast<int>(screen_h) - 1;
						Int x0 = clamp(cast<int>(floor(min_xf)), 0, max_x_scr);
						Int y0 = clamp(cast<int>(floor(min_yf)), 0, max_y_scr);
						Int x1 = clamp(cast<int>(floor(max_xf)), 0, max_x_scr);
						Int y1 = clamp(cast<int>(floor(max_yf)), 0, max_y_scr);

						// Sub-pixel / tiny micro-triangle fast splat path (guarantees zero sub-pixel holes!).
						$if ((x1 - x0) <= 1 & (y1 - y0) <= 1) {
							Int cx = clamp(cast<int>(floor((s0.x + s1.x + s2.x) * (1.0f / 3.0f))), 0, max_x_scr);
							Int cy = clamp(cast<int>(floor((s0.y + s1.y + s2.y) * (1.0f / 3.0f))), 0, max_y_scr);
							Float t_mid = (s0.z + s1.z + s2.z) * (1.0f / 3.0f);
							UInt idx = cast<uint>(cy) * screen_w + cast<uint>(cx);
							depth_buf.atomic(idx).fetch_min(as<uint>(t_mid));
						}
						$else {
							Float2 a = s0.xy();
							Float2 b = s1.xy();
							Float2 c = s2.xy();
							Float area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
							$if (abs(area) >= 1e-5f) {
								Float inv_area = 1.0f / area;
								Int rx1 = min(x1, x0 + 27);
								Int ry1 = min(y1, y0 + 27);
								Float margin = -0.06f;

								Int py = def(y0);
								$while (py <= ry1) {
									Float pyf = cast<float>(py) + 0.5f;
									Int px = def(x0);
									$while (px <= rx1) {
										Float pxf = cast<float>(px) + 0.5f;
										Float w0 = ((c.x - b.x) * (pyf - b.y) - (c.y - b.y) * (pxf - b.x)) * inv_area;
										Float w1 = ((a.x - c.x) * (pyf - c.y) - (a.y - c.y) * (pxf - c.x)) * inv_area;
										Float w2 = 1.0f - w0 - w1;
										$if (w0 >= margin & w1 >= margin & w2 >= margin) {
											Float t_interp = clamp(w0, 0.0f, 1.0f) * s0.z + clamp(w1, 0.0f, 1.0f) * s1.z + clamp(w2, 0.0f, 1.0f) * s2.z;
											UInt idx = cast<uint>(py) * screen_w + cast<uint>(px);
											depth_buf.atomic(idx).fetch_min(as<uint>(t_interp));
										};
										px += 1;
									};
									py += 1;
								};
							};
						};
					};
				};
			};
		};
	};

	// Slice one tetrahedron (4 vertices + 4 signed distances) into 0, 1, or 2 isosurface triangles and splat.
	Callable slice_and_splat_tetra = [&](Float3 pa, Float3 pb, Float3 pc, Float3 pd,
											 Float da, Float db, Float dc, Float dd,
											 Float3 grad_hint,
											 BufferUInt depth_buf,
											 Var<HFVoxelUniforms> u) noexcept {
		UInt ia = ite(da < 0.0f, 1u, 0u);
		UInt ib = ite(db < 0.0f, 1u, 0u);
		UInt ic = ite(dc < 0.0f, 1u, 0u);
		UInt id = ite(dd < 0.0f, 1u, 0u);
		UInt inside_cnt = ia + ib + ic + id;

		$if (inside_cnt > 0u & inside_cnt < 4u) {
			auto edge_pt = [](Float3 p0, Float3 p1, Float d0, Float d1) {
				Float denom = d0 - d1;
				Float t = ite(abs(denom) > 1e-6f, clamp(d0 / denom, 0.0f, 1.0f), 0.5f);
				return lerp(p0, p1, t);
			};

			$if (inside_cnt == 1u | inside_cnt == 3u) {
				UInt target_sign = ite(inside_cnt == 1u, 1u, 0u);
				Float3 p0 = def(pa);
				Float3 p1 = def(pb);
				Float3 p2 = def(pc);
				Float3 p3 = def(pd);
				Float d0 = def(da);
				Float d1 = def(db);
				Float d2 = def(dc);
				Float d3 = def(dd);
				$if (ib == target_sign) {
					p0 = pb; d0 = db; p1 = pa; d1 = da;
				}
				$elif (ic == target_sign) {
					p0 = pc; d0 = dc; p2 = pa; d2 = da;
				}
				$elif (id == target_sign) {
					p0 = pd; d0 = dd; p3 = pa; d3 = da;
				};
				Float3 e1 = edge_pt(p0, p1, d0, d1);
				Float3 e2 = edge_pt(p0, p2, d0, d2);
				Float3 e3 = edge_pt(p0, p3, d0, d3);
				splat_triangle(e1, e2, e3, grad_hint, depth_buf, u);
			}
			$else {
				Float3 u0 = def(make_float3(0.0f));
				Float3 u1 = def(make_float3(0.0f));
				Float3 o0 = def(make_float3(0.0f));
				Float3 o1 = def(make_float3(0.0f));
				Float du0 = def(0.0f);
				Float du1 = def(0.0f);
				Float do0 = def(0.0f);
				Float do1 = def(0.0f);

				UInt mask = ia | (ib << 1u) | (ic << 2u) | (id << 3u);
				$if (mask == 3u) {
					u0 = pa; du0 = da; u1 = pb; du1 = db; o0 = pc; do0 = dc; o1 = pd; do1 = dd;
				}
				$elif (mask == 5u) {
					u0 = pa; du0 = da; u1 = pc; du1 = dc; o0 = pb; do0 = db; o1 = pd; do1 = dd;
				}
				$elif (mask == 9u) {
					u0 = pa; du0 = da; u1 = pd; du1 = dd; o0 = pb; do0 = db; o1 = pc; do1 = dc;
				}
				$elif (mask == 6u) {
					u0 = pb; du0 = db; u1 = pc; du1 = dc; o0 = pa; do0 = da; o1 = pd; do1 = dd;
				}
				$elif (mask == 10u) {
					u0 = pb; du0 = db; u1 = pd; du1 = dd; o0 = pa; do0 = da; o1 = pc; do1 = dc;
				}
				$else {
					u0 = pc; du0 = dc; u1 = pd; du1 = dd; o0 = pa; do0 = da; o1 = pb; do1 = db;
				};

				Float3 e00 = edge_pt(u0, o0, du0, do0);
				Float3 e01 = edge_pt(u0, o1, du0, do1);
				Float3 e11 = edge_pt(u1, o1, du1, do1);
				Float3 e10 = edge_pt(u1, o0, du1, do0);
				splat_triangle(e00, e01, e11, grad_hint, depth_buf, u);
				splat_triangle(e00, e11, e10, grad_hint, depth_buf, u);
			};
		};
	};

	// Pass 1B.2: Cooperative 9x9x9 Shared<float> Brick Load + Kuhn 6-Tetrahedra Slicing & Compute Splatting!
	Kernel1D k_splat_tetra = [&](VolumeFloat sdf_tex,
									 BufferUInt visible_list,
									 BufferUInt brick_coords,
									 BufferUInt depth_buf,
									 BufferUInt cnt_unused,
									 Var<HFVoxelUniforms> u) noexcept {
		(void)cnt_unused;
		set_block_size(256u);
		UInt vis_idx = block_id().x;
		UInt tid = thread_id().x;

		UInt packed_item = visible_list.read(vis_idx);
		UInt slot = packed_item & 0x00FFFFFFu;
		UInt stride_code = packed_item >> 24u;
		UInt stride = 1u << stride_code;

		UInt3 ub = unpack_brick(brick_coords.read(slot));
		UInt3 atlas_orig = slot_to_atlas_origin(slot);
		Float3 inv_atlas = make_float3(1.0f / float(kAtlasW), 1.0f / float(kAtlasH), 1.0f / float(kAtlasD));

		// Load 9x9x9 = 729 corner SDF values once into fast workgroup shared memory (2.9 KB).
		Shared<float> s_sdf{ 729u };
		$for (k, 3u) {
			UInt linear = tid + k * 256u;
			$if (linear < 729u) {
				UInt lz = linear / 81u;
				UInt rem = linear - lz * 81u;
				UInt ly = rem / 9u;
				UInt lx = rem - ly * 9u;
				// Texel center (1.5 + l) -> voxel center (0.5 + l) spanning [0.5 .. 8.5] seamlessly across bricks!
				Float3 uvw = (make_float3(atlas_orig) + make_float3(cast<float>(lx) + 1.5f, cast<float>(ly) + 1.5f, cast<float>(lz) + 1.5f)) * inv_atlas;
				s_sdf[linear] = sdf_tex.sample(uvw, 0.0f, SamplerFilter::POINT, SamplerAddress::EDGE).x;
			};
		};
		sync_block();

		UInt cells_per_axis = kBrickDim >> stride_code;
		UInt total_cells = cells_per_axis * cells_per_axis * cells_per_axis;
		Float3 wmin = u.world_origin_vs.xyz();
		Float vs = u.world_origin_vs.w;
		Float3 b_origin_w = wmin + make_float3(ub * kBrickDim) * vs;
		Float cell_w = vs * cast<float>(stride);

		auto s_idx = [](UInt x, UInt y, UInt z) {
			return x + y * 9u + z * 81u;
		};

		// Process cells (2 iterations for stride=1; 1 iteration for stride=2/4).
		$for (iter, 2u) {
			UInt c = tid + iter * 256u;
			$if (c < total_cells) {
				UInt cz = c / (cells_per_axis * cells_per_axis);
				UInt rem = c - cz * (cells_per_axis * cells_per_axis);
				UInt cy = rem / cells_per_axis;
				UInt cx = rem - cy * cells_per_axis;

				UInt x0 = cx * stride;
				UInt y0 = cy * stride;
				UInt z0 = cz * stride;
				UInt x1 = x0 + stride;
				UInt y1 = y0 + stride;
				UInt z1 = z0 + stride;

				Float d0 = s_sdf[s_idx(x0, y0, z0)];
				Float d1 = s_sdf[s_idx(x1, y0, z0)];
				Float d2 = s_sdf[s_idx(x0, y1, z0)];
				Float d3 = s_sdf[s_idx(x1, y1, z0)];
				Float d4 = s_sdf[s_idx(x0, y0, z1)];
				Float d5 = s_sdf[s_idx(x1, y0, z1)];
				Float d6 = s_sdf[s_idx(x0, y1, z1)];
				Float d7 = s_sdf[s_idx(x1, y1, z1)];

				Float dmin = min(min(min(d0, d1), min(d2, d3)), min(min(d4, d5), min(d6, d7)));
				Float dmax = max(max(max(d0, d1), max(d2, d3)), max(max(d4, d5), max(d6, d7)));

				$if (dmin <= 0.0f & dmax >= 0.0f) {
					Float3 p000 = b_origin_w + make_float3(cast<float>(x0) + 0.5f, cast<float>(y0) + 0.5f, cast<float>(z0) + 0.5f) * vs;
					Float3 p100 = p000 + make_float3(cell_w, 0.0f, 0.0f);
					Float3 p010 = p000 + make_float3(0.0f, cell_w, 0.0f);
					Float3 p110 = p000 + make_float3(cell_w, cell_w, 0.0f);
					Float3 p001 = p000 + make_float3(0.0f, 0.0f, cell_w);
					Float3 p101 = p000 + make_float3(cell_w, 0.0f, cell_w);
					Float3 p011 = p000 + make_float3(0.0f, cell_w, cell_w);
					Float3 p111 = p000 + make_float3(cell_w, cell_w, cell_w);

					Float3 grad_hint = make_float3(
							(d1 - d0) + (d3 - d2) + (d5 - d4) + (d7 - d6),
							(d2 - d0) + (d3 - d1) + (d6 - d4) + (d7 - d5),
							(d4 - d0) + (d5 - d1) + (d6 - d2) + (d7 - d3));

					// Cell-level conservative backface cull before extracting the 6 Kuhn tetrahedra!
					Float3 cell_center = p000 + make_float3(cell_w * 0.5f);
					Float3 to_cam = u.cam_ro_focal.xyz() - cell_center;
					Float g_len = length(grad_hint);
					Float c_len = length(to_cam);
					$if (dot(grad_hint, to_cam) > -0.22f * g_len * c_len) {
						// Kuhn 6-Tetrahedra watertight decomposition along main diagonal (0 -> 7).
						slice_and_splat_tetra(p000, p100, p110, p111, d0, d1, d3, d7, grad_hint, depth_buf, u);
						slice_and_splat_tetra(p000, p101, p100, p111, d0, d5, d1, d7, grad_hint, depth_buf, u);
						slice_and_splat_tetra(p000, p110, p010, p111, d0, d3, d2, d7, grad_hint, depth_buf, u);
						slice_and_splat_tetra(p000, p010, p011, p111, d0, d2, d6, d7, grad_hint, depth_buf, u);
						slice_and_splat_tetra(p000, p001, p101, p111, d0, d4, d5, d7, grad_hint, depth_buf, u);
						slice_and_splat_tetra(p000, p011, p001, p111, d0, d6, d4, d7, grad_hint, depth_buf, u);
					};
				};
			};
		};
	};

	// Pass 1B.3: Resolve splatted linear depth -> 2-step trilinear SDF refinement -> Unified G-Buffer!
	Kernel2D k_splat_resolve = [&](VolumeFloat sdf_tex,
									   VolumeFloat attr_tex,
									   BufferUInt ind_grid,
									   BufferUInt depth_buf,
									   ImageFloat out_depth_mat,
									   ImageFloat out_normal_aux,
									   ImageFloat out_env,
									   Var<HFVoxelUniforms> u) noexcept {
		set_block_size(16u, 16u, 1u);
		UInt2 px = dispatch_id().xy();
		UInt2 res = dispatch_size().xy();
		UInt w = res.x;
		UInt t_bits = depth_buf.read(px.y * w + px.x);
		$if (t_bits == 0x7F7FFFFFu) {
			out_depth_mat.write(px, make_float4(-1.0f, -1.0f, 0.0f, 0.0f));
			out_normal_aux.write(px, make_float4(0.0f, 1.0f, 0.0f, 0.0f));
			out_env.write(px, make_float4(0.0f, 0.0f, 0.0f, 0.0f));
			$return();
		};

		Float2 f_res = make_float2(res);
		Float2 uv = (make_float2(px) + 0.5f) / f_res;
		Float2 ndc = make_float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
		ndc.x *= u.cam_right_aspect.w;
		Float3 ro = u.cam_ro_focal.xyz();
		Float3 rd = normalize(ndc.x * u.cam_right_aspect.xyz() + ndc.y * u.cam_up_tmax.xyz() + u.cam_ro_focal.w * u.cam_fwd_time.xyz());

		Float t = def(as<float>(t_bits));
		Float vs = u.world_origin_vs.w;

		// 3 local SDF Newton refinement steps snap linear tetrahedron depth to exact smooth trilinear isosurface!
		$for (r, 3u) {
			Float2 sd = sample_sparse_sdf(ro + rd * t, sdf_tex, ind_grid, u);
			$if (sd.y > 0.5f) {
				t += clamp(sd.x, -vs * 1.4f, vs * 1.4f);
			};
		};

		Float3 pos = ro + rd * t;
		Float3 wmin = u.world_origin_vs.xyz();
		Int3 b = clamp(make_int3(floor((pos - wmin) / (vs * float(kBrickDim)))), make_int3(0), make_int3(int(kGridBX) - 1, int(kGridBY) - 1, int(kGridBZ) - 1));
		UInt3 ub = make_uint3(b);
		UInt ind = ind_grid.read(brick_linear_idx(ub));

		$if ((ind & kIndAllocatedBit) != 0u) {
			UInt slot = ind & kIndSlotMask;
			Float4 nc = calc_brick_normal_curv(pos, ub, slot, sdf_tex, u);
			Float4 attr = sample_slot_attr(pos, ub, slot, attr_tex, u);
			Float part_id = floor(attr.x * 255.0f + 0.5f);
			Float depth_heat = clamp(t / max(u.cam_up_tmax.w * 0.45f, 1.0f), 0.0f, 1.0f);
			out_depth_mat.write(px, make_float4(t, part_id, nc.w, depth_heat));
			out_normal_aux.write(px, make_float4(nc.xyz(), 1.0f));
			out_env.write(px, make_float4(attr.y, attr.z, attr.w, 1.0f));
		}
		$else {
			out_depth_mat.write(px, make_float4(t, 0.0f, 0.5f, 0.25f));
			out_normal_aux.write(px, make_float4(0.0f, 1.0f, 0.0f, 1.0f));
			out_env.write(px, make_float4(u.clay_params.x, u.clay_params.y, 0.0f, 1.0f));
		};
	};

	// ========================================================================
	// 7. Pass 2: Unified Deferred Shading + Four-Faction Microsurface +
	//            Sparse-Voxel Soft Shadow & Cone AO + AgX Tone Mapping
	// ========================================================================

	Callable hash33 = [](Float3 p) noexcept {
		Float3 q = fract(p * make_float3(0.1031f, 0.1030f, 0.0973f));
		q += dot(q, q.yxz() + 33.33f);
		return fract((q.xxy() + q.yxx()) * q.zyx());
	};

	// Fast 3D Voronoi cell distance-to-border (for Kintsugi gold seams & dry clay cracks!).
	// Returns float2(edge_dist, cell_hash).
	Callable voronoi3d_edge = [&](Float3 p) noexcept {
		Float3 n = floor(p);
		Float3 f = fract(p);
		Float md1 = def(8.0f);
		Float md2 = def(8.0f);
		Float cell_id = def(0.0f);

		$for (kz, 3u) {
			$for (ky, 3u) {
				$for (kx, 3u) {
					Float3 g = make_float3(cast<float>(kx) - 1.0f, cast<float>(ky) - 1.0f, cast<float>(kz) - 1.0f);
					Float3 o = hash33(n + g);
					Float3 r = g + o - f;
					Float d = dot(r, r);
					$if (d < md1) {
						md2 = md1;
						md1 = d;
						cell_id = o.x;
					}
					$elif (d < md2) {
						md2 = d;
					};
				};
			};
		};
		return make_float2(sqrt(md2) - sqrt(md1), cell_id);
	};

	// Sparse-voxel soft shadow marching through TopGrid + sdf_atlas.
	Callable sparse_soft_shadow = [&](Float3 ro, Float3 rd,
										  VolumeFloat sdf_tex,
										  BufferUInt ind_grid,
										  BufferUInt top_lo,
										  BufferUInt top_hi,
										  Var<HFVoxelUniforms> u) noexcept {
		Float vs = u.world_origin_vs.w;
		Float b_world = vs * float(kBrickDim);
		Float3 wmin = u.world_origin_vs.xyz();
		Float res = def(1.0f);
		Float t = def(vs * 2.2f);
		Float max_t = ite(u.flags_a.x == kSceneStress, 24.0f, 6.5f);

		$for (i, 22u) {
			Float3 pos = ro + rd * t;
			Int3 b = make_int3(floor((pos - wmin) / b_world));
			$if (b.x < 0 | b.y < 0 | b.z < 0 | b.x >= int(kGridBX) | b.y >= int(kGridBY) | b.z >= int(kGridBZ)) {
				$break;
			};
			UInt3 ub = make_uint3(b);
			UInt3 m = ub >> 2u;
			UInt m_idx = top_linear_idx(m);
			UInt lo = top_lo.read(m_idx);
			UInt hi = top_hi.read(m_idx);
			$if ((lo | hi) == 0u) {
				t += b_world * 1.4f;
			}
			$else {
				UInt3 sub = ub & 3u;
				UInt bit = sub.x + (sub.y << 2u) + (sub.z << 4u);
				UInt occ = ite(bit < 32u, (lo >> bit) & 1u, (hi >> (bit - 32u)) & 1u);
				$if (occ == 0u) {
					t += b_world * 0.55f;
				}
				$else {
					UInt ind = ind_grid.read(brick_linear_idx(ub));
					$if ((ind & kIndAllocatedBit) != 0u) {
						Float h = sample_slot_sdf(pos, ub, ind & kIndSlotMask, sdf_tex, u);
						res = min(res, 7.5f * h / max(t, 1e-3f));
						t += clamp(h, vs * 0.9f, b_world * 0.85f);
					}
					$elif ((ind & kIndEmptyInside) != 0u) {
						res = 0.0f;
						$break;
					}
					$else {
						t += b_world * 0.5f;
					};
				};
			};
			$if (res < 0.02f | t > max_t) {
				$break;
			};
		};
		return clamp(res, 0.0f, 1.0f);
	};

	// 5-step sparse-voxel Cone AO for grounded diorama contact shadows.
	Callable sparse_cone_ao = [&](Float3 pos, Float3 nor,
									  VolumeFloat sdf_tex,
									  BufferUInt ind_grid,
									  Var<HFVoxelUniforms> u) noexcept {
		Float vs = u.world_origin_vs.w;
		Float occ = def(0.0f);
		Float sca = def(1.0f);
		$for (i, 5u) {
			Float h = vs * (1.8f + 4.8f * cast<float>(i));
			Float2 sd = sample_sparse_sdf(pos + nor * h, sdf_tex, ind_grid, u);
			Float d = ite(sd.y > 0.5f, sd.x, ite(sd.y < -0.5f, -h, h));
			occ += max(h - d, 0.0f) * sca / max(h, 1e-4f);
			sca *= 0.62f;
		};
		return clamp(1.0f - 0.55f * occ, 0.16f, 1.0f);
	};

	// AgX Filmic Tone Mapping (Troy Sobotka inset -> contrast polynomial -> outset + Punchy look).
	// NOTE: AgX polynomial output is ALREADY gamma-encoded sRGB (~2.2); do NOT apply an extra 1/2.2 gamma!
	Callable agx_tonemap = [](Float3 col) noexcept {
		Float3 c = max(col, make_float3(0.0f));
		// AgX inset matrix
		Float3 v = make_float3(
				0.84247906f * c.x + 0.07843360f * c.y + 0.07922375f * c.z,
				0.04232824f * c.x + 0.87846864f * c.y + 0.07916613f * c.z,
				0.04237565f * c.x + 0.07843360f * c.y + 0.87914297f * c.z);
		v = clamp(log2(max(v, make_float3(1e-6f))), -12.47393f, 4.026069f);
		v = (v + 12.47393f) / (4.026069f + 12.47393f);
		// 6th-order AgX default contrast approximation (outputs sRGB-encoded values)
		Float3 x2 = v * v;
		Float3 x4 = x2 * x2;
		v = 15.5f * x4 * x2 - 40.14f * x4 * v + 31.96f * x4 - 6.868f * x2 * v + 0.4298f * x2 + 0.1191f * v - 0.00232f;
		// AgX outset matrix
		Float3 out = make_float3(
				1.19687900f * v.x - 0.09802088f * v.y - 0.09902975f * v.z,
				-0.05289685f * v.x + 1.15190313f * v.y - 0.09896118f * v.z,
				-0.05297163f * v.x - 0.09804345f * v.y + 1.15107367f * v.z);
		out = clamp(out, 0.0f, 1.0f);
		// Subtle AgX Punchy diorama look (rich shadows, warm terracotta saturation, crisp porcelain roll-off)
		Float luma = dot(out, make_float3(0.2126f, 0.7152f, 0.0722f));
		out = pow(out, make_float3(1.18f));
		out = lerp(make_float3(luma), out, 1.18f);
		return clamp(out, 0.0f, 1.0f);
	};

	Kernel2D k_shade_present = [&](VolumeFloat sdf_tex,
									   BufferUInt ind_grid,
									   BufferUInt top_lo,
									   BufferUInt top_hi,
									   ImageFloat in_depth_mat,
									   ImageFloat in_normal_aux,
									   ImageFloat in_env,
									   ImageFloat out_img,
									   Var<HFVoxelUniforms> u) noexcept {
		set_block_size(16u, 16u, 1u);
		UInt2 px = dispatch_id().xy();
		UInt2 res = dispatch_size().xy();
		Float2 f_res = make_float2(res);
		Float2 uv = (make_float2(px) + 0.5f) / f_res;
		Float2 ndc = make_float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
		ndc.x *= u.cam_right_aspect.w;

		Float3 ro = u.cam_ro_focal.xyz();
		Float3 rd = normalize(ndc.x * u.cam_right_aspect.xyz() + ndc.y * u.cam_up_tmax.xyz() + u.cam_ro_focal.w * u.cam_fwd_time.xyz());

		Float4 dm = in_depth_mat.read(px);
		Float t_hit = dm.x;
		Float part_id = dm.y;
		Float curv = dm.z;
		Float heat = dm.w;

		UInt debug_view = u.flags_b.x;

		// Warm Act-1 kiln sunset / studio dusk sky backdrop.
		Float sky_t = clamp(uv.y, 0.0f, 1.0f);
		Float3 sky_top = make_float3(0.11f, 0.14f, 0.20f);
		Float3 sky_mid = make_float3(0.24f, 0.20f, 0.18f);
		Float3 sky_bot = make_float3(0.12f, 0.11f, 0.12f);
		Float3 bg = lerp(lerp(sky_top, sky_mid, smoothstep(0.0f, 0.55f, sky_t)), sky_bot, smoothstep(0.55f, 1.0f, sky_t));
		Float3 col = def(bg);

		$if (debug_view == kDbgHeatmap) {
			// Turbo-like heat visualization for ray steps (Path A) or splat depth (Path B).
			Float h = clamp(heat, 0.0f, 1.0f);
			Float3 c0 = make_float3(0.08f, 0.15f, 0.45f);
			Float3 c1 = make_float3(0.12f, 0.78f, 0.52f);
			Float3 c2 = make_float3(0.98f, 0.78f, 0.14f);
			Float3 c3 = make_float3(0.92f, 0.15f, 0.12f);
			col = ite(h < 0.33f, lerp(c0, c1, h * 3.0f), ite(h < 0.66f, lerp(c1, c2, (h - 0.33f) * 3.0f), lerp(c2, c3, (h - 0.66f) * 3.0f)));
			out_img.write(px, make_float4(col, 1.0f));
			$return();
		};

		$if (t_hit > 0.0f) {
			Float3 pos = ro + rd * t_hit;
			Float3 nor = normalize(in_normal_aux.read(px).xyz());
			Float4 env_v = in_env.read(px);
			Float wetness = env_v.x;
			Float dry_crack = env_v.y;

			$if (debug_view == kDbgNormals) {
				out_img.write(px, make_float4(clamp(nor * 0.5f + 0.5f, 0.0f, 1.0f), 1.0f));
				$return();
			};
			$if (debug_view == kDbgBrickGrid) {
				Float b_world = u.world_origin_vs.w * float(kBrickDim);
				Float3 bcoord = (pos - u.world_origin_vs.xyz()) / b_world;
				Float3 bf = abs(fract(bcoord) - 0.5f);
				Float edge = max(bf.x, max(bf.y, bf.z));
				Float grid = smoothstep(0.45f, 0.495f, edge);
				Float3 bcol = hash33(floor(bcoord)) * 0.65f + 0.25f;
				Float3 vis = lerp(bcol * (0.45f + 0.55f * max(nor.y, 0.0f)), make_float3(1.0f, 0.95f, 0.65f), grid);
				out_img.write(px, make_float4(vis, 1.0f));
				$return();
			};

			// Reconstruct Object-Local Coordinates (ZERO microsurface sliding during animation / hat tilt!).
			Float anim_t = u.cam_fwd_time.w;
			Float g_wet = u.clay_params.x;
			Float hat_tilt_rad = u.clay_params.z;
			Float3 local_p = def(pos);
			$if (u.flags_a.x == kSceneHero) {
				Float breath = sin(anim_t * 2.3f) * 0.032f;
				Float slump = g_wet * 0.16f;
				Float3 bp = pos - make_float3(0.0f, 0.09f, 0.0f);
				$if (part_id > 0.5f & part_id < 1.5f) {
					// Hero body inverse transform.
					Float sy = 1.0f - slump + breath;
					Float sxz = 1.0f + slump * 0.58f - breath * 0.38f;
					local_p = make_float3((bp.x - bp.y * 0.025f) / sxz, bp.y / sy, (bp.z + bp.y * 0.015f) / sxz);
				}
				$elif (part_id > 1.5f & part_id < 2.5f) {
					// Hat inverse rotation around head_socket.
					Float3 head_c = make_float3(0.01f, 1.18f - slump * 0.30f + breath * 0.55f, 0.01f);
					Float3 hp = bp - (head_c + make_float3(0.0f, 0.17f, 0.0f));
					Float ct = cos(hat_tilt_rad);
					Float st = sin(hat_tilt_rad);
					Float3 hp_z = make_float3(hp.x * ct - hp.y * st, hp.x * st + hp.y * ct, hp.z);
					Float pitch_j = 0.12f + abs(hat_tilt_rad) * 0.18f;
					Float cpj = cos(pitch_j);
					Float spj = sin(pitch_j);
					local_p = make_float3(hp_z.x, hp_z.y * cpj - hp_z.z * spj, hp_z.y * spj + hp_z.z * cpj);
				};
			};

			// Compute sparse soft shadow & 5-step Cone AO.
			Float3 lig_dir = normalize(make_float3(0.62f, 0.68f, 0.39f));
			Float sha = sparse_soft_shadow(pos + nor * (u.world_origin_vs.w * 1.4f), lig_dir, sdf_tex, ind_grid, top_lo, top_hi, u);
			Float ao = sparse_cone_ao(pos, nor, sdf_tex, ind_grid, u);

			$if (debug_view == kDbgCurvAO) {
				out_img.write(px, make_float4(make_float3(ao, curv, sha), 1.0f));
				$return();
			};

			// ---- FOUR-FACTION & WORLD MICROSURFACE SHADING ----
			Float3 albedo = def(make_float3(0.55f, 0.42f, 0.32f));
			Float roughness = def(0.84f);
			Float metallic = def(0.0f);
			Float clearcoat = def(0.0f);
			Float clearcoat_r = def(0.12f);
			Float sss_strength = def(0.0f);
			Float3 sss_tint = make_float3(0.88f, 0.42f, 0.22f);
			Float3 emissive = def(make_float3(0.0f));
			Float3 micro_n = def(nor);

			Bool is_character_part = (part_id > 0.5f & part_id < 2.5f);
			UInt faction = u.flags_a.z;

			$if (is_character_part) {
				// Optional 12fps stop-motion fingerprint seed phase!
				Float fp_step = ite(u.flags_a.w != 0u, floor(u.clay_params.w * 12.0f), 0.0f);
				Float fp_phase = fract(sin(fp_step * 17.31f) * 43758.5453f) * 6.28318f;

				$if (faction == kMatLiveClay) {
					// 0. LIVE_CLAY: warm terracotta, spiral fingerprints, grog grain, wet slump darkening, dry Voronoi cracks + chalky dust!
					Float3 dry_col = ite(part_id > 1.5f, make_float3(0.68f, 0.52f, 0.37f), make_float3(0.62f, 0.42f, 0.27f));
					Float3 wet_col = ite(part_id > 1.5f, make_float3(0.22f, 0.14f, 0.09f), make_float3(0.18f, 0.10f, 0.06f));
					albedo = lerp(dry_col, wet_col, wetness);
					roughness = lerp(0.86f, 0.22f, wetness);
					clearcoat = wetness * 0.48f;
					clearcoat_r = 0.12f;
					sss_strength = lerp(0.38f, 0.18f, wetness);

					// 3D Object-Local spiral fingerprints (~3.5mm pitch) + fine grog clay sand!
					Float3 fp_c = local_p * 18.0f;
					Float fp_r = length(fp_c.xz() - make_float2(0.4f, 0.2f)) * 4.2f + fp_c.y * 1.4f + fp_phase;
					Float fp_wave = sin(fp_r * 3.14159f + sin(fp_c.x * 1.7f) * 1.4f);
					Float grog = sin(local_p.x * 95.0f) * sin(local_p.y * 91.0f) * sin(local_p.z * 97.0f);
					Float3 bump = make_float3(
							cos(fp_r * 3.14159f) * 0.055f + grog * 0.025f,
							fp_wave * 0.032f,
							sin(fp_r * 3.14159f) * 0.055f - grog * 0.025f);
					// Wet clay softens micro-roughness slightly.
					micro_n = normalize(nor + bump * lerp(1.0f, 0.45f, wetness));

					// Dry sun-baked Voronoi cracks & pale chalky edge powdering!
					$if (dry_crack > 0.02f) {
						Float2 vor = voronoi3d_edge(local_p * 10.5f);
						Float crack_w = lerp(0.015f, 0.095f, dry_crack);
						Float crack_mask = 1.0f - smoothstep(0.0f, crack_w, vor.x);
						Float chalk_rim = smoothstep(crack_w * 0.6f, crack_w * 2.4f, vor.x) * (1.0f - smoothstep(crack_w * 2.4f, crack_w * 5.0f, vor.x));
						Float edge_powder = dry_crack * smoothstep(0.48f, 0.85f, curv) * (1.0f - wetness * 0.8f);
						albedo = lerp(albedo, make_float3(0.09f, 0.06f, 0.04f), crack_mask * dry_crack * 0.85f);
						albedo = lerp(albedo, make_float3(0.82f, 0.74f, 0.64f), clamp((chalk_rim * 0.45f + edge_powder * 0.55f) * dry_crack, 0.0f, 0.65f));
						roughness = clamp(roughness + dry_crack * 0.14f, 0.2f, 0.96f);
						micro_n = normalize(micro_n - nor * (crack_mask * 0.22f * dry_crack));
					};
				}
				$elif (faction == kMatKintsugi) {
					// 1. KINTSUGI_CLAY: dark red kiln stoneware clay + raised Voronoi warm kiln gold seams!
					Float3 stone_dry = make_float3(0.38f, 0.14f, 0.08f);
					Float3 stone_wet = make_float3(0.14f, 0.045f, 0.025f);
					albedo = lerp(stone_dry, stone_wet, wetness);
					roughness = lerp(0.84f, 0.28f, wetness);
					sss_strength = 0.16f;

					Float2 vor = voronoi3d_edge(local_p * 4.4f);
					Float seam_w = 0.055f + dry_crack * 0.045f;
					Float gold_mask = 1.0f - smoothstep(seam_w * 0.45f, seam_w, vor.x);
					Float groove_lip = smoothstep(seam_w, seam_w * 1.9f, vor.x) * (1.0f - smoothstep(seam_w * 1.9f, seam_w * 3.0f, vor.x));

					// Raised warm kiln gold in fracture channels.
					Float3 gold_col = make_float3(0.92f, 0.68f, 0.20f);
					albedo = lerp(albedo * (1.0f - groove_lip * 0.25f), gold_col, gold_mask);
					metallic = gold_mask * 0.95f;
					roughness = lerp(roughness, 0.17f, gold_mask);
					clearcoat = lerp(wetness * 0.35f, 0.25f, gold_mask);
					Float pulse = 0.55f + 0.45f * sin(u.clay_params.w * 2.4f - local_p.y * 5.0f);
					emissive = gold_col * (gold_mask * (0.12f + 0.18f * pulse));
					Float grog = sin(local_p.x * 75.0f) * sin(local_p.z * 75.0f) * 0.028f;
					micro_n = normalize(nor + make_float3(grog, 0.0f, -grog) * (1.0f - gold_mask));
				}
				$elif (faction == kMatPorcelain) {
					// 2. FIRED_PORCELAIN: bone-white industrial ceramic, ZERO fingerprints, crisp mold seam line & hard clearcoat glaze!
					Float3 bone = make_float3(0.86f, 0.88f, 0.87f);
					Float3 band_col = make_float3(0.42f, 0.50f, 0.56f);
					Float stripe = smoothstep(0.06f, 0.07f, abs(local_p.y - 0.52f));
					albedo = lerp(band_col, bone, stripe);
					// Non-porous: wetness never darkens porcelain, only adds slick water film!
					roughness = 0.30f;
					clearcoat = 0.92f;
					clearcoat_r = lerp(0.08f, 0.04f, wetness);
					sss_strength = 0.06f;
					sss_tint = make_float3(0.75f, 0.85f, 0.92f);

					// Industrial mold seam line along symmetry plane x == 0.
					Float seam_d = abs(local_p.x);
					Float seam_ridge = 1.0f - smoothstep(0.003f, 0.011f, seam_d);
					Float seam_sign = ite(local_p.x >= 0.0f, 1.0f, -1.0f);
					micro_n = normalize(nor + make_float3(seam_sign * seam_ridge * 0.18f, 0.0f, 0.0f));
					albedo *= (1.0f - seam_ridge * 0.08f);

					// High dry_crack adds fine thermal-shock craze hairline fractures.
					$if (dry_crack > 0.05f) {
						Float2 craze = voronoi3d_edge(local_p * 14.0f);
						Float hairline = (1.0f - smoothstep(0.0f, 0.022f, craze.x)) * dry_crack;
						albedo = lerp(albedo, make_float3(0.20f, 0.23f, 0.26f), hairline * 0.75f);
					};
				}
				$else {
					// 3. GLOSS_LACQUER: thick gaudy multi-layer carnival paint (crimson/gold/cobalt), orange-peel drips & peeling clay core!
					Float drip_wave = 0.09f * sin(local_p.x * 11.0f + local_p.z * 9.0f) + 0.04f * cos(local_p.x * 23.0f);
					Float band_y = local_p.y + drip_wave;
					Float3 crimson = make_float3(0.76f, 0.06f, 0.06f);
					Float3 faux_gold = make_float3(0.88f, 0.56f, 0.03f);
					Float3 cobalt = make_float3(0.04f, 0.18f, 0.72f);

					Float3 paint_col = ite(part_id > 1.5f,
							ite(band_y > 0.14f, crimson, faux_gold),
							ite(band_y > 0.92f, faux_gold, ite(band_y > 0.42f, crimson, cobalt)));
					Float paint_m = ite(band_y > 0.92f | (part_id > 1.5f & band_y <= 0.14f), 0.45f, 0.05f);

					// Orange-peel & thick paint drip normal.
					Float peel = sin(local_p.x * 48.0f) * cos(local_p.y * 44.0f) * sin(local_p.z * 48.0f);
					micro_n = normalize(nor + make_float3(peel * 0.045f, 0.02f * cos(band_y * 30.0f), -peel * 0.045f));

					// Peeling paint shell under dry_crack -> exposes dull dry inner gray clay core!
					Float2 chip_vor = voronoi3d_edge(local_p * 4.8f);
					Float peel_mask = smoothstep(0.0f, 0.12f, dry_crack - chip_vor.y * 0.92f);
					Float3 inner_clay = make_float3(0.24f, 0.21f, 0.19f);
					albedo = lerp(paint_col, inner_clay, peel_mask);
					metallic = lerp(paint_m, 0.0f, peel_mask);
					roughness = lerp(0.20f, 0.88f, peel_mask);
					clearcoat = lerp(1.0f, 0.0f, peel_mask);
					clearcoat_r = 0.06f;
				};
			}
			$elif (part_id > 3.5f) {
				// Dynamic sculpted clay deposit (live wet terracotta mud).
				albedo = lerp(make_float3(0.45f, 0.31f, 0.20f), make_float3(0.16f, 0.11f, 0.07f), wetness);
				roughness = lerp(0.80f, 0.18f, wetness);
				clearcoat = wetness * 0.55f;
				sss_strength = 0.22f;
			}
			$elif (part_id > 2.5f) {
				// Kiln plinth, brick archway & stone canyon monoliths.
				Float brick_p = sin(pos.x * 16.0f) * sin(pos.y * 24.0f) * 0.03f;
				albedo = lerp(make_float3(0.32f, 0.25f, 0.21f), make_float3(0.14f, 0.11f, 0.09f), wetness);
				albedo *= (0.94f + 0.12f * curv);
				roughness = lerp(0.84f, 0.30f, wetness);
				micro_n = normalize(nor + make_float3(brick_p, 0.0f, -brick_p));
			}
			$else {
				// Courtyard / Canyon ground with subtle kiln reference scale grain & wet puddle sheen.
				Float grain = sin(pos.x * 12.0f) * cos(pos.z * 12.0f) * 0.03f;
				Float3 dry_ground = make_float3(0.22f, 0.18f, 0.15f);
				Float3 wet_ground = make_float3(0.08f, 0.07f, 0.06f);
				albedo = lerp(dry_ground, wet_ground, wetness) * (0.92f + 0.14f * curv);
				$if (u.flags_a.x == kSceneHero) {
					Float2 g = abs(fract(pos.xz() * 1.0f - 0.5f) - 0.5f);
					Float gline = clamp(1.0f - min(g.x, g.y) / 0.018f, 0.0f, 1.0f) * exp(-0.08f * dot(pos.xz(), pos.xz()));
					albedo = lerp(albedo, make_float3(0.34f, 0.28f, 0.23f), gline * 0.35f);
				};
				roughness = lerp(0.90f, 0.16f, wetness);
				clearcoat = wetness * 0.65f;
				micro_n = normalize(nor + make_float3(grain, 0.0f, -grain) * (1.0f - wetness * 0.7f));
			};

			// ---- PHYSICALLY GROUNDED KILN STUDIO LIGHTING ----
			Float3 v_dir = -rd;
			Float3 h_vec = normalize(lig_dir + v_dir);
			Float ndotl = clamp(dot(micro_n, lig_dir), 0.0f, 1.0f);
			Float ndotv = clamp(dot(micro_n, v_dir), 0.001f, 1.0f);
			Float ndoth = clamp(dot(micro_n, h_vec), 0.0f, 1.0f);
			Float vdoth = clamp(dot(v_dir, h_vec), 0.0f, 1.0f);

			// Warm wrap diffuse for organic clay subsurface feel.
			Float wrap_ndotl = clamp((dot(micro_n, lig_dir) + 0.35f) / 1.35f, 0.0f, 1.0f);

			// Base specular (GGX-like Blinn energy-conserved lobe).
			Float3 f0 = lerp(make_float3(0.04f), albedo, metallic);
			Float fres = pow(1.0f - vdoth, 5.0f);
			Float3 F = f0 + (1.0f - f0) * fres;
			Float spec_exp = lerp(10.0f, 180.0f, pow(1.0f - roughness, 1.6f));
			Float spec_norm = (spec_exp + 2.0f) * 0.045f;
			Float3 base_spec = F * pow(ndoth, spec_exp) * spec_norm * ndotl;

			// Dual-layer Clearcoat lobe (wet clay water film / porcelain glaze / thick lacquer).
			Float cc_exp = lerp(24.0f, 420.0f, pow(1.0f - clearcoat_r, 1.6f));
			Float cc_fres = 0.04f + 0.96f * pow(1.0f - ndotv, 5.0f);
			Float cc_spec = clearcoat * (0.04f + 0.96f * fres) * pow(ndoth, cc_exp) * (cc_exp * 0.032f) * ndotl;

			Float3 key_col = make_float3(2.35f, 1.92f, 1.48f); // Warm Act-1 kiln sunset key
			Float3 sky_col = make_float3(0.32f, 0.42f, 0.58f); // Cool sky fill
			Float3 bou_col = make_float3(0.28f, 0.19f, 0.13f); // Warm terracotta ground bounce

			Float sky_w = clamp(0.5f + 0.5f * micro_n.y, 0.0f, 1.0f);
			Float bou_w = clamp(0.5f - 0.5f * micro_n.y, 0.0f, 1.0f);
			Float rim = pow(clamp(1.0f - ndotv, 0.0f, 1.0f), 3.2f) * (0.35f + 0.65f * sky_w);

			Float3 diff_albedo = albedo * (1.0f - metallic);
			Float3 direct = (diff_albedo * (ndotl / kPi) + base_spec + make_float3(cc_spec)) * key_col * sha;
			// Warm clay subsurface scatter glow on shadow terminator & edges.
			Float3 sss_glow = sss_tint * diff_albedo * (wrap_ndotl * (0.35f + 0.65f * sha) * sss_strength * 0.55f);
			// Ambient + subtle reflection for metallic gold / clearcoat.
			Float3 env_refl = lerp(bou_col, sky_col, clamp(reflect(rd, micro_n).y * 0.5f + 0.5f, 0.0f, 1.0f));
			Float3 indirect = diff_albedo * (sky_w * sky_col + bou_w * bou_col) * ao +
					env_refl * (F * (1.0f - roughness * 0.7f) + make_float3(clearcoat * cc_fres * 0.65f)) * ao +
					make_float3(0.32f, 0.24f, 0.18f) * rim * ao * 0.55f;

			col = direct + sss_glow + indirect + emissive;

			// Atmospheric depth fog blending into kiln sunset horizon.
			Float fog_k = ite(u.flags_a.x == kSceneStress, 0.00055f, 0.0045f);
			Float fog = 1.0f - exp(-fog_k * t_hit * t_hit);
			col = lerp(col, bg * 1.15f, clamp(fog, 0.0f, 1.0f));
		};

		// AgX Filmic Tone Mapping (already sRGB-encoded for R8G8B8A8_UNORM).
		Float3 out_rgb = agx_tonemap(col * 1.15f);
		out_img.write(px, make_float4(out_rgb, 1.0f));
	};

	// Compile all Strict-XIR compute shaders.
	impl->sh_reset_indirection.emplace(p_device.compile(k_reset_indirection));
	impl->sh_reset_pool.emplace(p_device.compile(k_reset_pool));
	impl->sh_classify_world.emplace(p_device.compile(k_classify_world));
	impl->sh_mark_dirty.emplace(p_device.compile(k_mark_dirty));
	impl->sh_prepare_indirect.emplace(p_device.compile(k_prepare_indirect));
	impl->sh_rebuild_dirty_bricks.emplace(p_device.compile(k_rebuild_dirty_bricks));
	impl->sh_compact_active.emplace(p_device.compile(k_compact_active));
	impl->sh_empty_gate1a.emplace(p_device.compile(k_empty_gate1a));
	impl->sh_raymarch_visibility.emplace(p_device.compile(k_raymarch_visibility));
	impl->sh_splat_clear.emplace(p_device.compile(k_splat_clear));
	impl->sh_splat_cull.emplace(p_device.compile(k_splat_cull));
	impl->sh_splat_tetra.emplace(p_device.compile(k_splat_tetra));
	impl->sh_splat_resolve.emplace(p_device.compile(k_splat_resolve));
	impl->sh_shade_present.emplace(p_device.compile(k_shade_present));

	auto t1 = Clock::now();
	impl->compile_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
	if (r_compile_ms) {
		*r_compile_ms = impl->compile_ms;
	}

	impl->ready = true;
	(void)p_stream;
	return true;
}

bool HFSparseVoxelPipeline::ensure_screen_targets(Device &p_device, uint32_t p_width, uint32_t p_height) {
	if (!impl || !impl->ready) {
		return false;
	}
	p_width = std::max(p_width, 64u);
	p_height = std::max(p_height, 64u);
	if (impl->screen_w == p_width && impl->screen_h == p_height && impl->gbuf_depth_mat) {
		return true;
	}
	impl->gbuf_depth_mat = p_device.create_image<float>(PixelStorage::FLOAT4, p_width, p_height);
	impl->gbuf_normal_aux = p_device.create_image<float>(PixelStorage::HALF4, p_width, p_height);
	impl->gbuf_env = p_device.create_image<float>(PixelStorage::BYTE4, p_width, p_height);
	impl->splat_depth_u32 = p_device.create_buffer<uint>(size_t(p_width) * size_t(p_height));
	impl->screen_w = p_width;
	impl->screen_h = p_height;
	return true;
}

void HFSparseVoxelPipeline::rebuild_world(Stream &p_stream, uint32_t p_scene_mode, const HFSparseVoxelParams &p_params) {
	if (!impl || !impl->ready) {
		return;
	}
	HFSparseVoxelParams p = p_params;
	p.scene_mode = p_scene_mode;
	const uint32_t p_cnt = static_cast<uint32_t>(std::min<size_t>(impl->persistent_brushes.size(), MAX_PERSISTENT_BRUSHES));
	for (uint32_t i = 0u; i < p_cnt; ++i) {
		const HFBrushPod &b = impl->persistent_brushes[i];
		impl->staging_brushes[i].pos_radius = luisa::make_float4(b.px, b.py, b.pz, b.radius);
		impl->staging_brushes[i].params = luisa::make_float4(float(b.op_type), b.smooth_k, b.wetness, b.dry_crack);
	}
	HFVoxelUniforms u = build_uniforms(p, std::max(impl->screen_w, 256u), std::max(impl->screen_h, 256u), p_cnt, 0u, 0u);

	p_stream
			<< impl->brush_buffer.copy_from(impl->staging_brushes.data())
			<< (*impl->sh_reset_indirection)(impl->indirection_grid, impl->dirty_marks).dispatch(kTotalBricks)
			<< (*impl->sh_reset_pool)(impl->free_brick_stack, impl->top_grid_lo, impl->top_grid_hi, impl->counters).dispatch(kPoolCap)
			<< (*impl->sh_classify_world)(
					   impl->indirection_grid,
					   impl->free_brick_stack,
					   impl->brick_world_coords,
					   impl->dirty_brick_queue,
					   impl->dirty_marks,
					   impl->counters,
					   impl->brush_buffer,
					   u)
					   .dispatch(kTotalBricks)
			<< (*impl->sh_prepare_indirect)(impl->counters, impl->dirty_indirect, kCntDirty).dispatch(1u)
			<< (*impl->sh_rebuild_dirty_bricks)(
					   impl->sdf_atlas,
					   impl->attr_atlas,
					   impl->indirection_grid,
					   impl->top_grid_lo,
					   impl->top_grid_hi,
					   impl->free_brick_stack,
					   impl->dirty_brick_queue,
					   impl->dirty_marks,
					   impl->counters,
					   impl->brick_world_coords,
					   impl->brush_buffer,
					   u)
					   .dispatch(impl->dirty_indirect, 0u, 1u)
			<< (*impl->sh_compact_active)(
					   impl->top_grid_lo,
					   impl->top_grid_hi,
					   impl->indirection_grid,
					   impl->active_brick_list,
					   impl->counters)
					   .dispatch(kTotalTop)
			<< synchronize();

	// Read back initial active brick count.
	std::array<uint32_t, 16u> host_cnt = {};
	p_stream << impl->counters.copy_to(host_cnt.data()) << synchronize();
	impl->cached_active_bricks = host_cnt[kCntActive];
	impl->cached_dirty_bricks = host_cnt[kCntLastRebuilt];
	impl->cached_visible_bricks = host_cnt[kCntActive];

	impl->current_scene_mode = p_scene_mode;
	impl->world_initialized = true;
	impl->persistent_brushes_dirty = false;
	impl->prev_dynamic_brushes.clear();
	impl->last_hero_anim_t = u.cam_fwd_time.w;
	impl->last_hero_wetness = u.clay_params.x;
	impl->last_hero_dry = u.clay_params.y;
	impl->last_hero_tilt = u.clay_params.z;
	impl->last_hero_hat = p.hat_type;
}

void HFSparseVoxelPipeline::add_persistent_brush(const HFBrushPod &p_brush) {
	if (!impl) {
		return;
	}
	if (impl->persistent_brushes.size() >= MAX_PERSISTENT_BRUSHES) {
		impl->persistent_brushes.erase(impl->persistent_brushes.begin());
	}
	impl->persistent_brushes.push_back(p_brush);
	impl->persistent_brushes_dirty = true;
}

void HFSparseVoxelPipeline::clear_persistent_brushes() {
	if (!impl) {
		return;
	}
	impl->persistent_brushes.clear();
	impl->world_initialized = false; // triggers clean rebuild on next frame
}

void HFSparseVoxelPipeline::ensure_world_ready(Stream &p_stream, const HFSparseVoxelParams &p_params) {
	if (!impl || !impl->ready) {
		return;
	}
	if (!impl->world_initialized || impl->current_scene_mode != p_params.scene_mode) {
		rebuild_world(p_stream, p_params.scene_mode, p_params);
	}
}

void HFSparseVoxelPipeline::dispatch_frame(
		Stream &p_stream,
		Image<float> &p_output,
		uint32_t p_width,
		uint32_t p_height,
		const HFSparseVoxelParams &p_params,
		uint64_t p_frame_index,
		const HFPassMarkerHooks *p_markers,
		bool p_synchronize) {
	(void)p_frame_index;
	if (!impl || !impl->ready || p_width == 0u || p_height == 0u || !impl->gbuf_depth_mat) {
		return;
	}

	if (!impl->world_initialized || impl->current_scene_mode != p_params.scene_mode) {
		rebuild_world(p_stream, p_params.scene_mode, p_params);
	}

	// Build brush list: [persistent brushes] + [active dynamic stress brushes] + [prev-frame erase footprints].
	const uint32_t p_cnt = static_cast<uint32_t>(std::min<size_t>(impl->persistent_brushes.size(), MAX_PERSISTENT_BRUSHES));
	for (uint32_t i = 0u; i < p_cnt; ++i) {
		const HFBrushPod &b = impl->persistent_brushes[i];
		impl->staging_brushes[i].pos_radius = luisa::make_float4(b.px, b.py, b.pz, b.radius);
		impl->staging_brushes[i].params = luisa::make_float4(float(b.op_type), b.smooth_k, b.wetness, b.dry_crack);
	}

	uint32_t d_cnt = 0u;
	std::vector<HFGpuBrush> curr_dyn;
	if (p_params.scene_mode == HF_SCENE_STRESS_150M && p_params.stress_brushes_enabled != 0u) {
		// 12 moving dynamic clay sculpting brushes orbiting the central kiln caldera!
		const uint32_t kNumStressBrushes = 12u;
		curr_dyn.reserve(kNumStressBrushes);
		const float t = p_params.time_sec;
		for (uint32_t i = 0u; i < kNumStressBrushes; ++i) {
			float fi = float(i);
			float ang = t * (0.45f + 0.06f * fi) + fi * (2.0f * kPi / float(kNumStressBrushes));
			float rad_orb = 3.2f + 1.4f * std::sin(t * 0.7f + fi * 1.1f);
			float px = std::cos(ang) * rad_orb;
			float pz = std::sin(ang) * rad_orb;
			float py = 1.2f + 0.65f * std::sin(t * 1.3f + fi * 0.8f);
			HFGpuBrush gb;
			gb.pos_radius = luisa::make_float4(px, py, pz, 0.85f + 0.20f * std::sin(fi));
			gb.params = luisa::make_float4(
					(i % 3u == 2u) ? float(HF_BRUSH_SUB_CARVE) : float(HF_BRUSH_ADD_SMIN),
					0.35f,
					0.85f,
					0.0f);
			curr_dyn.push_back(gb);
			impl->staging_brushes[p_cnt + d_cnt] = gb;
			++d_cnt;
		}
	}
	// Append previous-frame dynamic brush footprints as dirty-only markers (op=99) so moving brushes erase cleanly!
	for (const HFGpuBrush &prev_b : impl->prev_dynamic_brushes) {
		if (d_cnt >= MAX_DYNAMIC_BRUSHES) {
			break;
		}
		HFGpuBrush erase_marker = prev_b;
		erase_marker.params.x = 99.0f;
		impl->staging_brushes[p_cnt + d_cnt] = erase_marker;
		++d_cnt;
	}

	const float anim_t_now = (p_params.stop_motion_12fps != 0u)
			? (std::floor(p_params.time_sec * 12.0f) / 12.0f)
			: p_params.time_sec;
	const float tilt_rad_now = std::clamp(p_params.hat_tilt_deg, -45.0f, 45.0f) * (kPi / 180.0f);
	bool hero_changed = false;
	if (p_params.scene_mode == HF_SCENE_HERO_GATE1C) {
		hero_changed = (std::fabs(anim_t_now - impl->last_hero_anim_t) > 1e-4f) ||
				(std::fabs(p_params.wetness - impl->last_hero_wetness) > 1e-4f) ||
				(std::fabs(p_params.dry_crack - impl->last_hero_dry) > 1e-4f) ||
				(std::fabs(tilt_rad_now - impl->last_hero_tilt) > 1e-4f) ||
				(p_params.hat_type != impl->last_hero_hat);
	}

	uint32_t dirty_flag = 0u;
	if (impl->persistent_brushes_dirty) {
		dirty_flag = 2u;
	} else if (hero_changed) {
		dirty_flag = 1u;
	}
	const bool need_dirty_pass = (dirty_flag != 0u) || (d_cnt > 0u);

	HFVoxelUniforms u = build_uniforms(p_params, p_width, p_height, p_cnt, d_cnt, dirty_flag);

	if (hero_changed) {
		impl->last_hero_anim_t = anim_t_now;
		impl->last_hero_wetness = p_params.wetness;
		impl->last_hero_dry = p_params.dry_crack;
		impl->last_hero_tilt = tilt_rad_now;
		impl->last_hero_hat = p_params.hat_type;
	}
	impl->persistent_brushes_dirty = false;

	// Zero-counter reset for dirty pass (counters[1]=0, counters[2]=0 when compacting).
	static const uint32_t kZeroTwo[2] = { 0u, 0u };

	// Resource handles used to anchor HFTimestampCmd strictly between passes in LC's command reorderer.
	const uint64_t h_cnt = impl->counters.handle();
	const size_t sz_cnt = impl->counters.size_bytes();
	const uint64_t h_sdf = impl->sdf_atlas.handle();
	const uint64_t h_splat = impl->splat_depth_u32.handle();
	const size_t sz_splat = impl->splat_depth_u32.size_bytes();
	const uint64_t h_gbuf = impl->gbuf_depth_mat.handle();
	const uint64_t h_out = p_output.handle();

	auto emit_begin = [&](CommandList &cl, uint64_t dep_buf, size_t dep_sz, uint64_t dep_tex) {
		if (p_markers && p_markers->begin_cmd) {
			if (Command *c = p_markers->begin_cmd(p_markers->user, p_markers->slot, dep_buf, dep_sz, dep_tex)) {
				cl << luisa::unique_ptr<Command>(c);
			}
		}
	};
	auto emit_mark = [&](CommandList &cl, uint32_t mark, uint64_t dep_buf, size_t dep_sz, uint64_t dep_tex) {
		if (p_markers && p_markers->mark_cmd) {
			if (Command *c = p_markers->mark_cmd(p_markers->user, p_markers->slot, mark, dep_buf, dep_sz, dep_tex)) {
				cl << luisa::unique_ptr<Command>(c);
			}
		}
	};

	CommandList cmd_list;

	// ---- GATE 1A EMPTY COMPOSITE BASELINE ----
	if (p_params.render_mode == HF_RENDER_EMPTY_GATE1A) {
		emit_begin(cmd_list, 0u, 0u, h_out);
		emit_mark(cmd_list, 1u, 0u, 0u, h_out);
		emit_mark(cmd_list, 2u, 0u, 0u, h_out);
		emit_mark(cmd_list, 3u, 0u, 0u, h_out);
		emit_mark(cmd_list, 4u, 0u, 0u, h_out);
		cmd_list << (*impl->sh_empty_gate1a)(p_output, u).dispatch(p_width, p_height);
		emit_mark(cmd_list, 5u, 0u, 0u, h_out);
		emit_mark(cmd_list, 6u, 0u, 0u, h_out);
		if (p_synchronize) {
			p_stream << cmd_list.commit() << synchronize();
		} else {
			p_stream << cmd_list.commit();
		}
		return;
	}

	emit_begin(cmd_list, h_cnt, sz_cnt, h_sdf);

	// ---- PASS 0: DIRTY BRICK INCREMENTAL UPDATE ----
	if (need_dirty_pass) {
		cmd_list << impl->brush_buffer.copy_from(impl->staging_brushes.data());
		cmd_list << impl->counters.view(kCntDirty, 2u).copy_from(kZeroTwo);
		cmd_list << (*impl->sh_mark_dirty)(
				impl->indirection_grid,
				impl->free_brick_stack,
				impl->brick_world_coords,
				impl->dirty_brick_queue,
				impl->dirty_marks,
				impl->counters,
				impl->top_grid_lo,
				impl->brush_buffer,
				u)
				.dispatch(kTotalBricks);
		cmd_list << (*impl->sh_prepare_indirect)(impl->counters, impl->dirty_indirect, kCntDirty).dispatch(1u);
		cmd_list << (*impl->sh_rebuild_dirty_bricks)(
				impl->sdf_atlas,
				impl->attr_atlas,
				impl->indirection_grid,
				impl->top_grid_lo,
				impl->top_grid_hi,
				impl->free_brick_stack,
				impl->dirty_brick_queue,
				impl->dirty_marks,
				impl->counters,
				impl->brick_world_coords,
				impl->brush_buffer,
				u)
				.dispatch(impl->dirty_indirect, 0u, 1u);
		cmd_list << (*impl->sh_compact_active)(
				impl->top_grid_lo,
				impl->top_grid_hi,
				impl->indirection_grid,
				impl->active_brick_list,
				impl->counters)
				.dispatch(kTotalTop);
	}
	impl->prev_dynamic_brushes = std::move(curr_dyn);
	emit_mark(cmd_list, 1u, h_cnt, sz_cnt, h_sdf); // AFTER_DIRTY (anchored after Pass 0, before Pass 1)

	// ---- PASS 1: PRIMARY VISIBILITY (PATH A: SPARSE RAYMARCH vs PATH B: TETRA SPLATTING) ----
	if (p_params.render_mode == HF_RENDER_TETRA_SPLATTING) {
		cmd_list << (*impl->sh_splat_clear)(impl->splat_depth_u32, impl->counters, p_width, p_height).dispatch(p_width, p_height);
		cmd_list << (*impl->sh_splat_cull)(
				impl->active_brick_list,
				impl->brick_world_coords,
				impl->visible_brick_list,
				impl->counters,
				u)
				.dispatch(kPoolCap);
		cmd_list << (*impl->sh_prepare_indirect)(impl->counters, impl->splat_indirect, kCntVisible).dispatch(1u);
		emit_mark(cmd_list, 2u, h_cnt, sz_cnt, 0u); // AFTER_PRIMARY_PREP
		cmd_list << (*impl->sh_splat_tetra)(
				impl->sdf_atlas,
				impl->visible_brick_list,
				impl->brick_world_coords,
				impl->splat_depth_u32,
				impl->counters,
				u)
				.dispatch(impl->splat_indirect, 0u, 1u);
		emit_mark(cmd_list, 3u, h_splat, sz_splat, 0u); // AFTER_PRIMARY_CORE
		cmd_list << (*impl->sh_splat_resolve)(
				impl->sdf_atlas,
				impl->attr_atlas,
				impl->indirection_grid,
				impl->splat_depth_u32,
				impl->gbuf_depth_mat,
				impl->gbuf_normal_aux,
				impl->gbuf_env,
				u)
				.dispatch(p_width, p_height);
		emit_mark(cmd_list, 4u, 0u, 0u, h_gbuf); // AFTER_PRIMARY_RESOLVE
	} else {
		emit_mark(cmd_list, 2u, h_cnt, sz_cnt, h_gbuf); // AFTER_PRIMARY_PREP (anchored right before Raymarch!)
		cmd_list << (*impl->sh_raymarch_visibility)(
				impl->sdf_atlas,
				impl->attr_atlas,
				impl->indirection_grid,
				impl->top_grid_lo,
				impl->top_grid_hi,
				impl->gbuf_depth_mat,
				impl->gbuf_normal_aux,
				impl->gbuf_env,
				u)
				.dispatch(p_width, p_height);
		emit_mark(cmd_list, 3u, 0u, 0u, h_gbuf); // AFTER_PRIMARY_CORE (anchored strictly after Raymarch!)
		emit_mark(cmd_list, 4u, 0u, 0u, h_gbuf); // AFTER_PRIMARY_RESOLVE
	}

	// ---- PASS 2: UNIFIED DEFERRED SHADING + SOFT SHADOW + CONE AO + AGX -> SHARED VKIMAGE ----
	cmd_list << (*impl->sh_shade_present)(
			impl->sdf_atlas,
			impl->indirection_grid,
			impl->top_grid_lo,
			impl->top_grid_hi,
			impl->gbuf_depth_mat,
			impl->gbuf_normal_aux,
			impl->gbuf_env,
			p_output,
			u)
			.dispatch(p_width, p_height);
	emit_mark(cmd_list, 5u, 0u, 0u, h_out); // AFTER_SHADING
	emit_mark(cmd_list, 6u, 0u, 0u, h_out); // AFTER_PRESENT (Spike 1 fused pass)

	if (p_synchronize) {
		p_stream << cmd_list.commit() << synchronize();
	} else {
		p_stream << cmd_list.commit();
	}
}

void HFSparseVoxelPipeline::refresh_gpu_counters(Stream &p_stream) {
	if (!impl || !impl->ready) {
		return;
	}
	std::array<uint32_t, 16u> host_cnt = {};
	p_stream << impl->counters.copy_to(host_cnt.data()) << synchronize();
	impl->cached_active_bricks = host_cnt[kCntActive];
	impl->cached_dirty_bricks = host_cnt[kCntLastRebuilt];
	impl->cached_visible_bricks = host_cnt[kCntVisible];
	impl->cached_splat_tris = host_cnt[kCntSplatTris];
}

HFSparseVoxelStats HFSparseVoxelPipeline::get_stats() const noexcept {
	HFSparseVoxelStats s;
	s.logical_voxels = TOTAL_LOGICAL_VOXELS;
	s.logical_bricks = TOTAL_LOGICAL_BRICKS;
	s.pool_capacity = POOL_CAPACITY;
	if (!impl) {
		return s;
	}
	s.active_bricks = impl->cached_active_bricks;
	s.dirty_bricks_last = impl->cached_dirty_bricks;
	s.visible_bricks_last = impl->cached_visible_bricks;
	s.splat_tris_last = impl->cached_splat_tris;
	s.vram_brick_pool_mb = impl->vram_brick_pool_mb();
	s.vram_gbuffer_mb = impl->vram_gbuffer_mb();
	s.vram_splat_mb = impl->vram_splat_mb();
	s.vram_total_mb = s.vram_brick_pool_mb + s.vram_gbuffer_mb + s.vram_splat_mb;
	s.compile_ms = impl->compile_ms;
	return s;
}

bool HFSparseVoxelPipeline::is_ready() const noexcept {
	return impl && impl->ready;
}

void HFSparseVoxelPipeline::release() noexcept {
	if (!impl) {
		return;
	}
	impl->sh_reset_indirection.reset();
	impl->sh_reset_pool.reset();
	impl->sh_classify_world.reset();
	impl->sh_mark_dirty.reset();
	impl->sh_prepare_indirect.reset();
	impl->sh_rebuild_dirty_bricks.reset();
	impl->sh_compact_active.reset();
	impl->sh_empty_gate1a.reset();
	impl->sh_raymarch_visibility.reset();
	impl->sh_splat_clear.reset();
	impl->sh_splat_cull.reset();
	impl->sh_splat_tetra.reset();
	impl->sh_splat_resolve.reset();
	impl->sh_shade_present.reset();

	impl->gbuf_depth_mat = {};
	impl->gbuf_normal_aux = {};
	impl->gbuf_env = {};
	impl->splat_depth_u32 = {};

	impl->sdf_atlas = {};
	impl->attr_atlas = {};
	impl->indirection_grid = {};
	impl->top_grid_lo = {};
	impl->top_grid_hi = {};
	impl->free_brick_stack = {};
	impl->brick_world_coords = {};
	impl->active_brick_list = {};
	impl->visible_brick_list = {};
	impl->dirty_brick_queue = {};
	impl->dirty_marks = {};
	impl->counters = {};
	impl->brush_buffer = {};
	impl->dirty_indirect = {};
	impl->splat_indirect = {};

	impl->screen_w = 0u;
	impl->screen_h = 0u;
	impl->ready = false;
	impl->world_initialized = false;
}

#else

struct HFSparseVoxelPipeline::Impl {};
HFSparseVoxelPipeline::HFSparseVoxelPipeline() = default;
HFSparseVoxelPipeline::~HFSparseVoxelPipeline() = default;
bool HFSparseVoxelPipeline::initialize(luisa::compute::Device &, luisa::compute::Stream &, double *) { return false; }
bool HFSparseVoxelPipeline::ensure_screen_targets(luisa::compute::Device &, uint32_t, uint32_t) { return false; }
void HFSparseVoxelPipeline::rebuild_world(luisa::compute::Stream &, uint32_t, const HFSparseVoxelParams &) {}
void HFSparseVoxelPipeline::ensure_world_ready(luisa::compute::Stream &, const HFSparseVoxelParams &) {}
void HFSparseVoxelPipeline::add_persistent_brush(const HFBrushPod &) {}
void HFSparseVoxelPipeline::clear_persistent_brushes() {}
void HFSparseVoxelPipeline::dispatch_frame(luisa::compute::Stream &, luisa::compute::Image<float> &, uint32_t, uint32_t, const HFSparseVoxelParams &, uint64_t, const HFPassMarkerHooks *, bool) {}
void HFSparseVoxelPipeline::refresh_gpu_counters(luisa::compute::Stream &) {}
HFSparseVoxelStats HFSparseVoxelPipeline::get_stats() const noexcept { return {}; }
bool HFSparseVoxelPipeline::is_ready() const noexcept { return false; }
void HFSparseVoxelPipeline::release() noexcept {}

#endif // HF_LUISA_RENDERER_ENABLED
