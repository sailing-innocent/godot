#include "hf_spatial_query.h"
#include "hf_deformation_gpu.h"
#include "hf_deformation_system.h"
#include "hf_material_library.h"
#include "hf_sdf_ir_dsl.h"
#include "hf_voxel_gpu_resources.h"

#ifdef HF_LUISA_RENDERER_ENABLED

#include <luisa/dsl/sugar.h>
#include <luisa/dsl/syntax.h>
#include <luisa/runtime/buffer.h>
#include <luisa/runtime/command_list.h>
#include <luisa/runtime/device.h>
#include <luisa/runtime/image.h>
#include <luisa/runtime/shader.h>
#include <luisa/runtime/stream.h>
#include <luisa/runtime/volume.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <optional>

using namespace luisa;
using namespace luisa::compute;
using namespace hf;

// ---- GPU POD Structs for Pass Q · SpatialQueryAndReduction ----

struct HFGpuPickReq {
	luisa::float4 coord_mode; // x, y, z = (1.0 if normalized UV else 0.0), w = 0
};

struct HFGpuPickOut {
	luisa::float4 pos_depth; // xyz = world_pos, w = depth (-1 if miss)
	luisa::float4 nor_mat;   // xyz = world_normal, w = as_float(mat_id)
	luisa::uint4 ids;        // x = hit(0/1), y = entity_id, z = part_id, w = as_uint(shelter_factor)
	luisa::float4 env;       // x = wetness, y = thermal, z = snow_frost, w = paint_cover
};

struct HFGpuRayReq {
	luisa::float4 origin_maxd; // xyz = origin, w = max_dist
	luisa::float4 dir_ignore;  // xyz = unit dir, w = as_float(ignore_entity_id)
	luisa::uint4 mask_pad;     // x = layer_mask, y = 0, z = 0, w = 0
};

struct HFGpuRayOut {
	luisa::float4 pos_t;   // xyz = world_pos, w = t (-1 if miss)
	luisa::float4 nor_mat; // xyz = world_normal, w = as_float(mat_id)
	luisa::uint4 ids;      // x = hit(0/1), y = entity_id, z = part_id, w = 0
};

struct HFGpuProbeReq {
	luisa::float4 pos_ignore; // xyz = world_pos, w = as_float(ignore_entity_id)
	luisa::uint4 mask_pad;    // x = layer_mask, y = 0, z = 0, w = 0
};

struct HFGpuProbeOut {
	luisa::float4 dist_nor; // x = sdf_dist, yzw = grad_normal
	luisa::float4 env0;     // x = wetness, y = thermal, z = snow_frost, w = dry_crack_scorch
	luisa::float4 env1;     // x = paint_cover, y = water_depth, z = shelter_factor, w = 0
	luisa::uint4 ids;       // x = mat_id, y = nearest_entity_id, z = part_id, w = 0
};

struct HFGpuCapsuleReq {
	luisa::float4 pos_rad;      // xyz = foot bottom center, w = radius
	luisa::float4 delta_height; // xyz = desired delta_move, w = height
	luisa::float4 slope_meta;   // x = cos(max_slope_deg), y = as_float(ignore_eid), z = as_float(prev_standing_eid), w = as_float(layer_mask)
	luisa::uint4 req_meta;      // x = req_tag, yzw = 0
};

struct HFGpuCapsuleOut {
	luisa::float4 pos_grounded; // xyz = resolved_pos, w = (1.0 if grounded else 0.0)
	luisa::float4 vel_yaw;      // xyz = velocity_out, w = platform_delta_yaw
	luisa::float4 gnor_water;   // xyz = ground_normal, w = water_depth
	luisa::float4 pdelta_shelt; // xyz = platform_delta_pos, w = head_shelter_factor
	luisa::float4 env_foot;     // x = foot_wetness, y = foot_thermal, z = foot_snow_frost, w = foot_paint_cover
	luisa::uint4 ids;           // x = standing_entity_id, y = foot_mat_id, z = req_tag, w = 0
};

struct HFGpuAreaReq {
	luisa::float4 center_rx;     // xyz = center, w = radius_or_half_x
	luisa::float4 shape_rz_step; // x = shape(0=circle,1=aabb), y = half_z, z = step_m, w = y_band_half
};

LUISA_STRUCT(HFGpuPickReq, coord_mode) {};
LUISA_STRUCT(HFGpuPickOut, pos_depth, nor_mat, ids, env) {};
LUISA_STRUCT(HFGpuRayReq, origin_maxd, dir_ignore, mask_pad) {};
LUISA_STRUCT(HFGpuRayOut, pos_t, nor_mat, ids) {};
LUISA_STRUCT(HFGpuProbeReq, pos_ignore, mask_pad) {};
LUISA_STRUCT(HFGpuProbeOut, dist_nor, env0, env1, ids) {};
LUISA_STRUCT(HFGpuCapsuleReq, pos_rad, delta_height, slope_meta, req_meta) {};
LUISA_STRUCT(HFGpuCapsuleOut, pos_grounded, vel_yaw, gnor_water, pdelta_shelt, env_foot, ids) {};
LUISA_STRUCT(HFGpuAreaReq, center_rx, shape_rz_step) {};

namespace {

static constexpr uint32_t kAreaStrideUints = 16u;
// Area raw uint layout per region (16 uints):
//   [0] sample_count
//   [1] paint_cover > 0.5 count
//   [2] dry_crack_scorch > 0.5 count
//   [3] wet_sum (fixed-point * 1000)
//   [4] thermal_sum (fixed-point * 1000)
//   [5] snow_sum (fixed-point * 1000)
//   [6..11] mat_counts[0..5]

static inline float u32_bits_to_f32(uint32_t u) {
	float f = 0.0f;
	std::memcpy(&f, &u, sizeof(float));
	return f;
}

static inline uint32_t f32_bits_to_u32(float f) {
	uint32_t u = 0u;
	std::memcpy(&u, &f, sizeof(uint32_t));
	return u;
}

struct RingSlotData {
	// Pinned host staging inputs (kept alive until GPU completes command list)
	std::array<HFGpuPickReq, kMaxScreenPicks> host_pick_in = {};
	std::array<HFGpuRayReq, kMaxRaycasts> host_ray_in = {};
	std::array<HFGpuProbeReq, kMaxSurfaceProbes> host_probe_in = {};
	std::array<HFGpuCapsuleReq, kMaxCapsuleMoves> host_cap_in = {};
	std::array<HFGpuAreaReq, kMaxAreaRegions> host_area_in = {};

	// Pinned host staging outputs (populated asynchronously by Luisa completion thread!)
	std::array<HFGpuPickOut, kMaxScreenPicks> host_pick_out = {};
	std::array<HFGpuRayOut, kMaxRaycasts> host_ray_out = {};
	std::array<HFGpuProbeOut, kMaxSurfaceProbes> host_probe_out = {};
	std::array<HFGpuCapsuleOut, kMaxCapsuleMoves> host_cap_out = {};
	std::array<uint32_t, kMaxAreaRegions * kAreaStrideUints> host_area_raw = {};

	uint32_t pick_cnt = 0u;
	uint32_t ray_cnt = 0u;
	uint32_t probe_cnt = 0u;
	uint32_t cap_cnt = 0u;
	uint32_t area_cnt = 0u;
	uint64_t seq = 0u;
	bool in_flight = false;
};

struct RingSharedState {
	std::array<RingSlotData, kQueryRingSize> slots;

	mutable std::mutex done_mtx;
	std::condition_variable slot_cv;
	bool released = false;
	uint64_t completed_seq = 0u;
	uint64_t done_pick_seq = 0u;
	uint64_t done_ray_seq = 0u;
	uint64_t done_probe_seq = 0u;
	uint64_t done_cap_seq = 0u;
	uint64_t done_area_seq = 0u;
	std::vector<HFScreenPickOutPod> done_picks;
	std::vector<HFRaycastOutPod> done_rays;
	std::vector<HFSurfaceProbeOutPod> done_probes;
	std::vector<HFCapsuleMoveOutPod> done_capsules;
	std::vector<HFAreaCoverageOutPod> done_areas;
};

} // namespace

struct HFSpatialQuery::Impl {
	std::shared_ptr<RingSharedState> ring_state;

	// Dedicated GPU buffers per ring slot (zero hazard across up to 3 in-flight frames!)
	std::array<Buffer<HFGpuPickReq>, kQueryRingSize> gpu_pick_in;
	std::array<Buffer<HFGpuPickOut>, kQueryRingSize> gpu_pick_out;
	std::array<Buffer<HFGpuRayReq>, kQueryRingSize> gpu_ray_in;
	std::array<Buffer<HFGpuRayOut>, kQueryRingSize> gpu_ray_out;
	std::array<Buffer<HFGpuProbeReq>, kQueryRingSize> gpu_probe_in;
	std::array<Buffer<HFGpuProbeOut>, kQueryRingSize> gpu_probe_out;
	std::array<Buffer<HFGpuCapsuleReq>, kQueryRingSize> gpu_cap_in;
	std::array<Buffer<HFGpuCapsuleOut>, kQueryRingSize> gpu_cap_out;
	std::array<Buffer<HFGpuAreaReq>, kQueryRingSize> gpu_area_in;
	std::array<Buffer<uint>, kQueryRingSize> gpu_area_raw;

	// Strict-XIR Kernels
	std::optional<Shader1D<
			Buffer<HFGpuPickReq>, Buffer<HFGpuPickOut>,
			Image<float>, Image<uint>, Image<float>, Image<uint>, Image<float>, Image<float>,
			Buffer<HFGpuInstanceDeform>, Buffer<HFGpuEnvVolume>,
			HFGpuEnvLightingUniforms, HFSpike2Uniforms, uint>>
			sh_pick_screen;

	std::optional<Shader1D<
			Buffer<HFGpuRayReq>, Buffer<HFGpuRayOut>,
			Volume<float>, Volume<float>,
			Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>,
			Buffer<HFGpuSdfOp>, Buffer<HFGpuBlueprintDesc>, Buffer<HFGpuDynamicInstance>,
			Volume<float>, Volume<float>, Buffer<HFGpuInstanceDeform>,
			HFSpike2Uniforms, uint, uint>>
			sh_raycast_batch;

	std::optional<Shader1D<
			Buffer<HFGpuProbeReq>, Buffer<HFGpuProbeOut>,
			Volume<float>, Volume<float>, Volume<float>,
			Buffer<uint>,
			Buffer<HFGpuSdfOp>, Buffer<HFGpuBlueprintDesc>, Buffer<HFGpuDynamicInstance>,
			Volume<float>, Volume<float>, Buffer<HFGpuInstanceDeform>,
			Buffer<HFGpuEnvVolume>, HFGpuEnvLightingUniforms, HFSpike2Uniforms, uint, uint>>
			sh_surface_probe;

	std::optional<Shader1D<
			Buffer<HFGpuCapsuleReq>, Buffer<HFGpuCapsuleOut>,
			Volume<float>, Volume<float>, Volume<float>,
			Buffer<uint>,
			Buffer<HFGpuSdfOp>, Buffer<HFGpuBlueprintDesc>, Buffer<HFGpuDynamicInstance>,
			Buffer<uint>, Buffer<HFGpuInstanceMotion>,
			Volume<float>, Volume<float>, Buffer<HFGpuInstanceDeform>,
			Buffer<HFGpuEnvVolume>, HFGpuEnvLightingUniforms, HFSpike2Uniforms, uint, uint>>
			sh_capsule_slide;

	std::optional<Shader1D<Buffer<uint>, uint>> sh_clear_area;

	std::optional<Shader1D<
			Buffer<HFGpuAreaReq>, Buffer<uint>,
			Volume<float>, Volume<float>, Volume<float>,
			Buffer<uint>,
			Buffer<HFGpuEnvVolume>, HFGpuEnvLightingUniforms, HFSpike2Uniforms, uint>>
			sh_area_coverage;

	// Pending CPU requests queued for next frame
	mutable std::mutex pending_mtx;
	std::vector<HFScreenPickReqPod> pending_picks;
	std::vector<HFRaycastReqPod> pending_rays;
	std::vector<HFSurfaceProbeReqPod> pending_probes;
	std::vector<HFCapsuleMoveReqPod> pending_capsules;
	std::vector<HFAreaCoverageReqPod> pending_areas;

	std::atomic<uint64_t> submitted_seq{ 0u };
	uint32_t last_pick_count = 0u;
	uint32_t last_ray_count = 0u;
	uint32_t last_probe_count = 0u;
	uint32_t last_cap_count = 0u;
	uint32_t last_area_count = 0u;
	uint64_t last_dep_handle = 0u;
	size_t last_dep_size = 0u;
	double last_consume_wait_ms = 0.0;
	double compile_ms = 0.0;
	bool ready = false;
};

HFSpatialQuery::HFSpatialQuery() :
		impl(std::make_unique<Impl>()) {}

HFSpatialQuery::~HFSpatialQuery() {
	release();
}

bool HFSpatialQuery::initialize(Device &p_device, double *r_compile_ms) {
	using Clock = std::chrono::steady_clock;
	auto t0 = Clock::now();

	impl->ring_state = std::make_shared<RingSharedState>();
	for (uint32_t i = 0u; i < kQueryRingSize; ++i) {
		impl->gpu_pick_in[i] = p_device.create_buffer<HFGpuPickReq>(kMaxScreenPicks);
		impl->gpu_pick_out[i] = p_device.create_buffer<HFGpuPickOut>(kMaxScreenPicks);
		impl->gpu_ray_in[i] = p_device.create_buffer<HFGpuRayReq>(kMaxRaycasts);
		impl->gpu_ray_out[i] = p_device.create_buffer<HFGpuRayOut>(kMaxRaycasts);
		impl->gpu_probe_in[i] = p_device.create_buffer<HFGpuProbeReq>(kMaxSurfaceProbes);
		impl->gpu_probe_out[i] = p_device.create_buffer<HFGpuProbeOut>(kMaxSurfaceProbes);
		impl->gpu_cap_in[i] = p_device.create_buffer<HFGpuCapsuleReq>(kMaxCapsuleMoves);
		impl->gpu_cap_out[i] = p_device.create_buffer<HFGpuCapsuleOut>(kMaxCapsuleMoves);
		impl->gpu_area_in[i] = p_device.create_buffer<HFGpuAreaReq>(kMaxAreaRegions);
		impl->gpu_area_raw[i] = p_device.create_buffer<uint>(kMaxAreaRegions * kAreaStrideUints);
	}

	// ========================================================================
	// Shared Strict-XIR Helpers (3-Cascade World SDF + Dynamic SDF + EnvVolumes)
	// ========================================================================

	auto eval_ir_grow = dsl_ir::make_eval_sdf_ir_grow_callable();
	auto eval_pt_sq = pt_dsl::make_eval_phasetree_ir_callable();

	Callable slot_to_atlas_origin = [](UInt slot) noexcept {
		UInt slice = kPoolBX * kPoolBZ;
		UInt py = slot / slice;
		UInt rem = slot - py * slice;
		UInt pz = rem / kPoolBX;
		UInt px = rem - pz * kPoolBX;
		return make_uint3(px * kBrickPad, py * kBrickPad, pz * kBrickPad);
	};

	Callable cascade_origin_vs = [](UInt c, Var<HFSpike2Uniforms> u) noexcept {
		return ite(c == 0u, u.c0_origin_vs, ite(c == 1u, u.c1_origin_vs, u.c2_origin_vs));
	};

	Callable cascade_grid_dims = [](UInt c) noexcept {
		return ite(c == 0u, make_uint3(kC0BX, kC0BY, kC0BZ),
				ite(c == 1u, make_uint3(kC1BX, kC1BY, kC1BZ), make_uint3(kC2BX, kC2BY, kC2BZ)));
	};

	Callable cascade_top_dims = [](UInt c) noexcept {
		return ite(c == 0u, make_uint3(kC0TX, kC0TY, kC0TZ),
				ite(c == 1u, make_uint3(kC1TX, kC1TY, kC1TZ), make_uint3(kC2TX, kC2TY, kC2TZ)));
	};

	Callable cascade_brick_offset = [](UInt c) noexcept {
		return ite(c == 0u, kC0BrickOffset, ite(c == 1u, kC1BrickOffset, kC2BrickOffset));
	};

	Callable cascade_top_offset = [](UInt c) noexcept {
		return ite(c == 0u, kC0TopOffset, ite(c == 1u, kC1TopOffset, kC2TopOffset));
	};

	Callable sample_slot_sdf = [&](Float3 p, UInt c, UInt3 ub, UInt slot, VolumeFloat sdf_tex, Var<HFSpike2Uniforms> u) noexcept {
		Float4 ovs = cascade_origin_vs(c, u);
		Float inv_vs = 1.0f / ovs.w;
		Float3 local_v = (p - ovs.xyz()) * inv_vs - make_float3(ub * kBrickDim);
		UInt3 atlas_orig = slot_to_atlas_origin(slot);
		Float3 inv_atlas = make_float3(1.0f / float(kAtlasW), 1.0f / float(kAtlasH), 1.0f / float(kAtlasD));
		Float3 uvw = (make_float3(atlas_orig) + 1.0f + clamp(local_v, -0.5f, float(kBrickDim) + 0.5f)) * inv_atlas;
		return sdf_tex.sample(uvw, 0.0f, SamplerFilter::LINEAR_POINT, SamplerAddress::EDGE).x;
	};

	// Exact 3-Cascade world SDF lookup that falls through EMPTY_OUTSIDE / EMPTY_INSIDE in finer cascades
	// to coarser allocated bands so airborne capsules/probes never hit false half-band floors!
	Callable sample_world_sdf_exact = [&](Float3 p, VolumeFloat sdf_tex, BufferUInt ind_grid, Var<HFSpike2Uniforms> u) noexcept {
		Float out_d = def(2.5f);
		Bool resolved = def(false);
		Bool saw_inside = def(false);

		$for (ci, 3u) {
			$if (!resolved) {
				Float4 ovs = cascade_origin_vs(ci, u);
				UInt3 gdims = cascade_grid_dims(ci);
				Float vs = ovs.w;
				Float3 v_pos = (p - ovs.xyz()) * (1.0f / vs);
				Int3 b = make_int3(floor(v_pos * (1.0f / float(kBrickDim))));
				Bool in_b = (b.x >= 0) & (b.y >= 0) & (b.z >= 0) &
						(b.x < cast<int>(gdims.x)) & (b.y < cast<int>(gdims.y)) & (b.z < cast<int>(gdims.z));
				$if (in_b) {
					UInt3 ub = make_uint3(b);
					UInt b_idx = cascade_brick_offset(ci) + ub.x + ub.z * gdims.x + ub.y * (gdims.x * gdims.z);
					UInt ind = ind_grid.read(b_idx);
					$if ((ind & kIndAllocatedBit) != 0u) {
						UInt slot = ind & kIndSlotMask;
						out_d = sample_slot_sdf(p, ci, ub, slot, sdf_tex, u);
						resolved = true;
					}
					$elif ((ind & kIndEmptyInside) != 0u) {
						saw_inside = true;
						out_d = -vs * 4.5f;
					};
				};
			};
		};
		$if (!resolved & saw_inside) {
			out_d = min(out_d, -0.55f);
		};
		return out_d;
	};

	// Sample AttrA & AttrB from the finest allocated cascade brick near point p.
	Callable sample_world_attrs_exact = [&](Float3 p, VolumeFloat attr_a_tex, VolumeFloat attr_b_tex, BufferUInt ind_grid, Var<HFSpike2Uniforms> u, Float4 &r_attr_a, Float4 &r_attr_b) noexcept {
		r_attr_a = make_float4(0.0f, 0.08f, 0.0f, 0.0f);
		r_attr_b = make_float4(0.50f, 0.04f, 0.0f, 0.0f);
		Bool resolved = def(false);

		$for (ci, 3u) {
			$if (!resolved) {
				Float4 ovs = cascade_origin_vs(ci, u);
				UInt3 gdims = cascade_grid_dims(ci);
				Float vs = ovs.w;
				Float3 v_pos = (p - ovs.xyz()) * (1.0f / vs);
				Int3 b = make_int3(floor(v_pos * (1.0f / float(kBrickDim))));
				Bool in_b = (b.x >= 0) & (b.y >= 0) & (b.z >= 0) &
						(b.x < cast<int>(gdims.x)) & (b.y < cast<int>(gdims.y)) & (b.z < cast<int>(gdims.z));
				$if (in_b) {
					UInt3 ub = make_uint3(b);
					UInt b_idx = cascade_brick_offset(ci) + ub.x + ub.z * gdims.x + ub.y * (gdims.x * gdims.z);
					UInt ind = ind_grid.read(b_idx);
					$if ((ind & kIndAllocatedBit) != 0u) {
						UInt slot = ind & kIndSlotMask;
						Float3 local_v = v_pos - make_float3(ub * kBrickDim);
						UInt3 ao = slot_to_atlas_origin(slot);
						Int3 lv = clamp(make_int3(floor(local_v)), 0, int(kBrickDim) - 1);
						UInt3 tc = ao + make_uint3(1u) + make_uint3(lv);
						r_attr_a = attr_a_tex.read(tc);
						r_attr_b = attr_b_tex.read(tc);
						resolved = true;
					};
				};
			};
		};
	};

	// Evaluate one dynamic instance's deformed SDF at world point p! Returns float2(world_sdf, mat_id_float).
	Callable eval_dynamic_instance_sdf = [&](
												 Float3 wp,
												 const Var<HFGpuDynamicInstance> &ins,
												 BufferVar<HFGpuSdfOp> ops,
												 BufferVar<HFGpuBlueprintDesc> bps,
												 VolumeFloat lb_sdf,
												 VolumeFloat lb_mat,
												 BufferVar<HFGpuInstanceDeform> dbuf) noexcept {
		Float3 lp = make_float3(
				dot(ins.inv_row0.xyz(), wp) + ins.inv_row0.w,
				dot(ins.inv_row1.xyz(), wp) + ins.inv_row1.w,
				dot(ins.inv_row2.xyz(), wp) + ins.inv_row2.w);
		Float sc = ins.fwd_row0.w;
		UInt eid = ins.ids_meta.x;
		UInt bp_idx = ins.ids_meta.y;
		Var<HFGpuBlueprintDesc> bp = bps.read(bp_idx);
		UInt bslot = bp.brick_meta.x;

		Var<HFGpuInstanceDeform> df = dbuf.read(min(eid, kMaxDeformEntities - 1u));
		UInt dflags = as<uint>(df.deform1.w);
		Float scale_corr = def(1.0f);
		Bool has_deform = (abs(df.anim0.x - 1.0f) > 0.002f) | (df.anim0.y > 0.005f) |
				(df.anim0.z > 0.005f) | (length(df.anim1.xyz()) > 0.05f) |
				(((dflags >> 16u) & 0xFFu) != 0u) | ((dflags & kDeformFlagShellVoronoi) != 0u) |
				(df.deform0.z > 0.002f) | ((dflags & kDeformFlagGrowthEnabled) != 0u);

		Float d_loc = def(1e4f);
		Float m_loc = def(cast<float>(bp.brick_meta.y));

		$if (bslot != 0xFFFFFFFFu & !has_deform) {
			Float3 bmin_l = bp.bmin_op_off.xyz();
			Float3 bmax_l = bp.bmax_op_cnt.xyz();
			Float3 ext_l = max(bmax_l - bmin_l, make_float3(1e-3f));
			Float3 norm_p = (lp - bmin_l) / ext_l;
			Float3 clipped = clamp(lp, bmin_l, bmax_l);
			Float box_dist = length(lp - clipped);
			$if (box_dist > 0.001f) {
				d_loc = box_dist + 0.015f;
			}
			$else {
				UInt bs_y = bslot / 16u;
				UInt bs_rem = bslot - bs_y * 16u;
				UInt bs_z = bs_rem / 4u;
				UInt bs_x = bs_rem - bs_z * 4u;
				Float3 ao = make_float3(cast<float>(bs_x * kLocalBrickPad), cast<float>(bs_y * kLocalBrickPad), cast<float>(bs_z * kLocalBrickPad));
				Float inv_ad = 1.0f / float(kLocalBrickAtlasDim);
				Float3 uvw = (ao + 1.0f + clamp(norm_p, 0.0f, 1.0f) * float(kLocalBrickDim)) * inv_ad;
				d_loc = lb_sdf.sample(uvw, 0.0f, SamplerFilter::LINEAR_POINT, SamplerAddress::EDGE).x;
				UInt3 tc = make_uint3(ao) + make_uint3(1u) + make_uint3(clamp(make_int3(floor(norm_p * float(kLocalBrickDim))), 0, int(kLocalBrickDim) - 1));
				m_loc = floor(lb_mat.read(tc).x * 255.0f + 0.5f);
			};
		}
		$else {
			Float3 q = lp;
			$if (has_deform) {
				q = deform_dsl::warp_local_point_deform(lp, df, scale_corr);
			};
			Float split_off = df.deform0.z;
			$if (split_off > 0.002f) {
				Float split_y = 0.54f;
				q.y = ite(q.y >= split_y, q.y - split_off, q.y + split_off * 0.15f);
			};
			UInt op_off = as<uint>(bp.bmin_op_off.w);
			UInt op_cnt = as<uint>(bp.bmax_op_cnt.w);
			Float grow_t = ite((dflags & kDeformFlagGrowthEnabled) != 0u, clamp(df.deform0.w, 0.0f, 1.0f), 1.0f);
			$if ((bp.brick_meta.z & kBpFlagPhaseTree) != 0u) {
				Float4 lo_sq = def(make_float4(pt_dsl::kPtInf));
				Float4 hi_sq = def(make_float4(pt_dsl::kPtInf));
				eval_pt_sq(q, ops, op_off, op_cnt, grow_t, lo_sq, hi_sq);
				pt_dsl::HFPhase8 ph_sq;
				ph_sq.lo = lo_sq;
				ph_sq.hi = hi_sq;
				d_loc = pt_dsl::pt8_min_phase(ph_sq) * scale_corr;
				m_loc = cast<float>(bp.brick_meta.y & 0xFFu);
			}
			$else {
				Float2 dm = eval_ir_grow(q, ops, op_off, op_cnt, grow_t);
				d_loc = dm.x * scale_corr;
				m_loc = cast<float>(cast<uint>(floor(dm.y + 0.5f)) & 0xFFu);
			};
			$if ((dflags & kDeformFlagShellVoronoi) != 0u) {
				UInt mlo = as<uint>(df.deform0.x);
				UInt mhi = as<uint>(df.deform0.y);
				$if (mlo != 0xFFFFFFFFu | mhi != 0xFFFFFFFFu) {
					Float3 vc = deform_dsl::eval_voronoi_shell_chunk(q);
					UInt cid = cast<uint>(vc.x + 0.5f);
					Bool intact = deform_dsl::is_shell_chunk_intact(cid, mlo, mhi);
					$if (!intact) {
						d_loc = max(d_loc, 0.085f);
					};
				};
			};
		};

		UInt packed_pm = ins.ids_meta.z;
		UInt mat_ovr = (packed_pm >> 12u) & 0xFFu;
		Float out_mat = ite(mat_ovr > 0u, cast<float>(mat_ovr - 1u), m_loc);
		return make_float2(d_loc * sc, out_mat);
	};

	// Filter whether dynamic instance `ins` matches query's `ignore_eid` & `layer_mask`
	Callable instance_passes_filter = [&](const Var<HFGpuDynamicInstance> &ins, UInt ignore_eid, UInt layer_mask, BufferVar<HFGpuInstanceDeform> dbuf) noexcept {
		UInt eid = ins.ids_meta.x;
		UInt root_eid = as<uint>(ins.world_aabb_min.w);
		UInt pid = ins.ids_meta.z & 0xFFFu;
		Bool keep = def(true);
		$if (ignore_eid != 0u & (eid == ignore_eid | root_eid == ignore_eid)) {
			keep = false;
		};
		$if (keep) {
			UInt dflags = as<uint>(dbuf.read(min(eid, kMaxDeformEntities - 1u)).deform1.w);
			$if ((dflags & kDeformFlagHidden) != 0u) {
				keep = false;
			};
		};
		$if (keep) {
			$if (pid == 2u) {
				keep = (layer_mask & uint(HF_QLAYER_HATS)) != 0u;
			}
			$elif (pid == 1u) {
				keep = (layer_mask & uint(HF_QLAYER_CHARACTERS)) != 0u;
			}
			$else {
				keep = (layer_mask & uint(HF_QLAYER_SOLID_INST)) != 0u;
			};
		};
		return keep;
	};

	// Evaluate LocalEnvVolume[] fields at arbitrary world point p:
	// Writes shelter, water_depth, fire_rad, paint_vol via out refs!
	Callable eval_env_volumes_at = [&](
										   Float3 p,
										   BufferVar<HFGpuEnvVolume> env_vols,
										   UInt vol_cnt,
										   Float &r_shelter,
										   Float &r_water_depth,
										   Float &r_fire_rad,
										   Float &r_paint_vol) noexcept {
		r_shelter = 0.0f;
		r_water_depth = 0.0f;
		r_fire_rad = 0.0f;
		r_paint_vol = 0.0f;
		UInt vc_n = min(vol_cnt, kMaxLocalEnvVolumes);

		$for (vi, vc_n) {
			Var<HFGpuEnvVolume> vol = env_vols.read(vi);
			UInt vtype = as<uint>(vol.pos_type.w);
			Float3 vc = vol.pos_type.xyz();
			Float3 ve = vol.ext_p0.xyz();

			$if (vtype == uint(HF_ENV_VOL_SHELTER)) {
				Float shape = vol.p1_p2_p3_pad.x;
				Float soft = max(vol.ext_p0.w, 0.04f);
				$if (shape > 0.5f) {
					// Conical hat-brim shelter cone
					Float horiz = length(p.xz() - vc.xz());
					Float in_r = 1.0f - smoothstep(ve.x - soft, ve.x + soft, horiz);
					Float under_roof = smoothstep(vc.y + 0.06f, vc.y - 0.10f, p.y) *
							smoothstep(vc.y - ve.y - 0.25f, vc.y - ve.y + 0.05f, p.y);
					r_shelter = max(r_shelter, in_r * under_roof);
				}
				$else {
					// Box shelter (Old Kiln Roof)
					Float3 dbox = abs(p - vc) - ve;
					Float m_xz = 1.0f - smoothstep(-soft, soft, max(dbox.x, dbox.z));
					Float m_y = smoothstep(vc.y + ve.y + 0.05f, vc.y + ve.y - 0.15f, p.y) *
							smoothstep(vc.y - ve.y - 0.25f, vc.y - ve.y + 0.05f, p.y);
					r_shelter = max(r_shelter, m_xz * m_y);
				};
			}
			$elif (vtype == uint(HF_ENV_VOL_WATER)) {
				Float water_y = vc.y + ve.y;
				Float2 d_xz = abs(p.xz() - vc.xz()) - ve.xz();
				$if (max(d_xz.x, d_xz.y) <= 0.02f & p.y >= vc.y - ve.y - 0.50f & p.y < water_y) {
					r_water_depth = max(r_water_depth, water_y - p.y);
				};
			}
			$elif (vtype == uint(HF_ENV_VOL_FIRE_HEAT)) {
				Float outer_r = max(ve.x, 0.5f);
				Float core_r = max(ve.y, 0.25f);
				Float inten = max(vol.ext_p0.w, 0.0f);
				Float d_f = length(p - vc);
				$if (d_f < outer_r * 1.15f) {
					Float t_core = 1.0f - smoothstep(core_r * 0.55f, core_r * 1.15f, d_f);
					Float t_mid = 1.0f - smoothstep(core_r * 0.45f, outer_r, d_f);
					r_fire_rad = max(r_fire_rad, clamp((t_mid * 0.78f + t_core * 0.32f) * inten, 0.0f, 1.0f));
				};
			}
			$elif (vtype == uint(HF_ENV_VOL_PAINT_SPRAY)) {
				Float rad = max(ve.x, 0.2f);
				Float d_p = length(p - vc);
				Float mp = (1.0f - smoothstep(rad * 0.65f, rad, d_p)) * vol.ext_p0.w;
				r_paint_vol = max(r_paint_vol, mp);
			};
		};
	};

	// Combine world AttrA/AttrB + LocalEnvVolumes + global weather into effective (wet, thermal, snow, scorch, paint)
	Callable resolve_point_env_state = [&](
											   Float4 attr_a,
											   Float4 attr_b,
											   Float shelter,
											   Float water_depth,
											   Float fire_rad,
											   Float paint_vol,
											   Var<HFGpuEnvLightingUniforms> eu,
											   Float &r_wet,
											   Float &r_therm,
											   Float &r_snow,
											   Float &r_scorch,
											   Float &r_paint) noexcept {
		Float rain = eu.env_rain_snow_temp.x;
		Float snow_g = eu.env_rain_snow_temp.y;
		Float amb_temp = eu.env_rain_snow_temp.z;

		Float expose = 1.0f - shelter;
		Float wet = max(attr_a.y, rain * expose * 0.85f);
		$if (water_depth > 0.005f) {
			wet = 1.0f;
		};
		Float fire_temp = 0.35f + fire_rad * 0.65f;
		Float therm = clamp(max(lerp(amb_temp, attr_b.x, 0.25f), ite(fire_rad > 0.05f, fire_temp, 0.0f)), 0.0f, 1.0f);
		$if (water_depth > 0.005f) {
			therm = min(therm, 0.35f);
		};
		Float cold_mask = smoothstep(0.45f, 0.18f, therm);
		Float snow = max(attr_a.z, snow_g * expose * cold_mask);
		$if (fire_rad > 0.25f | water_depth > 0.01f) {
			Float melt = clamp((fire_rad - 0.20f) * 1.8f, 0.0f, 1.0f);
			wet = max(wet, snow * melt * 0.9f);
			snow *= (1.0f - melt);
			$if (water_depth > 0.01f) {
				snow = 0.0f;
			};
		};
		Float scorch = clamp(max(attr_b.y, fire_rad * 0.85f), 0.0f, 1.0f);
		$if (water_depth > 0.02f) {
			scorch *= 0.15f;
		};
		Float paint = clamp(max(attr_a.w, paint_vol), 0.0f, 1.0f);

		r_wet = clamp(wet, 0.0f, 1.0f);
		r_therm = therm;
		r_snow = clamp(snow, 0.0f, 1.0f);
		r_scorch = scorch;
		r_paint = paint;
	};

	Callable ray_aabb = [](Float3 ro, Float3 inv_rd, Float3 bmin, Float3 bmax) noexcept {
		Float3 t0 = (bmin - ro) * inv_rd;
		Float3 t1 = (bmax - ro) * inv_rd;
		Float3 ts = min(t0, t1);
		Float3 tl = max(t0, t1);
		return make_float2(max(ts.x, max(ts.y, ts.z)), min(tl.x, min(tl.y, tl.z)));
	};

	// ========================================================================
	// KERNEL 1: PICK_SCREEN (Zero-Stall G-Buffer Exact Pick + Live Env Readout)
	// ========================================================================
	Kernel1D k_pick_screen = [&](BufferVar<HFGpuPickReq> reqs,
									 BufferVar<HFGpuPickOut> outs,
									 ImageFloat gbuf0_depth,
									 ImageUInt gbuf0_entity,
									 ImageFloat gbuf1_nor,
									 ImageUInt gbuf2_mat,
									 ImageFloat gbuf3a,
									 ImageFloat gbuf3b,
									 BufferVar<HFGpuInstanceDeform> dbuf,
									 BufferVar<HFGpuEnvVolume> env_vols,
									 Var<HFGpuEnvLightingUniforms> eu,
									 Var<HFSpike2Uniforms> u,
									 UInt count) noexcept {
		set_block_size(32u);
		UInt i = dispatch_id().x;
		$if (i >= count) {
			$return();
		};
		Var<HFGpuPickReq> rq = reqs.read(i);
		UInt sw = u.view_screen.y;
		UInt sh = u.view_screen.z;
		Float fpx = ite(rq.coord_mode.z > 0.5f, rq.coord_mode.x * cast<float>(sw), rq.coord_mode.x);
		Float fpy = ite(rq.coord_mode.z > 0.5f, rq.coord_mode.y * cast<float>(sh), rq.coord_mode.y);
		UInt px = cast<uint>(clamp(cast<int>(floor(fpx)), 0, cast<int>(sw) - 1));
		UInt py = cast<uint>(clamp(cast<int>(floor(fpy)), 0, cast<int>(sh) - 1));

		Float depth = gbuf0_depth.read(make_uint2(px, py)).x;
		Var<HFGpuPickOut> out;
		$if (depth <= 0.0f) {
			out.pos_depth = make_float4(0.0f, 0.0f, 0.0f, -1.0f);
			out.nor_mat = make_float4(0.0f, 1.0f, 0.0f, as<float>(0u));
			out.ids = make_uint4(0u, 0u, 0u, as<uint>(0.0f));
			out.env = make_float4(0.0f, eu.env_rain_snow_temp.z, 0.0f, 0.0f);
			outs.write(i, out);
			$return();
		};

		Float2 ndc = make_float2(
				((cast<float>(px) + 0.5f) / cast<float>(sw)) * 2.0f - 1.0f,
				1.0f - ((cast<float>(py) + 0.5f) / cast<float>(sh)) * 2.0f);
		Float3 ro = u.cam_ro_focal.xyz();
		Float3 rd = normalize(
				u.cam_right_aspect.xyz() * (ndc.x * u.cam_right_aspect.w) +
				u.cam_up_tmax.xyz() * ndc.y +
				u.cam_fwd_time.xyz() * u.cam_ro_focal.w);
		Float3 wp = ro + rd * depth;

		UInt ent_raw = gbuf0_entity.read(make_uint2(px, py)).x;
		UInt eid = ent_raw & 0xFFFFFu;
		UInt pid = (ent_raw >> 20u) & 0xFFFu;
		Float3 nor = gbuf1_nor.read(make_uint2(px, py)).xyz();
		UInt mat_raw = gbuf2_mat.read(make_uint2(px, py)).x;
		UInt mat_id = mat_raw & 0xFFu;
		Float4 g3a = gbuf3a.read(make_uint2(px, py));
		Float4 g3b = gbuf3b.read(make_uint2(px, py));

		Float sh_v = def(0.0f);
		Float wd_v = def(0.0f);
		Float fr_v = def(0.0f);
		Float pv_v = def(0.0f);
		eval_env_volumes_at(wp, env_vols, eu.counts_flags.y, sh_v, wd_v, fr_v, pv_v);
		Float shelter = max(g3b.z, sh_v);

		Float wet = g3a.x;
		Float therm = g3a.y;
		Float snow = g3a.z;
		Float paint = max(g3b.x, pv_v);

		$if (eid > 0u & eid < kMaxDeformEntities) {
			Var<HFGpuInstanceDeform> df = dbuf.read(eid);
			wet = max(wet, df.env_state.x);
			therm = df.env_state.y;
			snow = max(snow, df.env_state.z);
			paint = max(paint, df.coat_state.x);
			shelter = max(shelter, df.coat_state.z);
		}
		$else {
			Float r_wet = def(0.0f), r_th = def(0.5f), r_sn = def(0.0f), r_sc = def(0.0f), r_pt = def(0.0f);
			resolve_point_env_state(
					make_float4(0.0f, g3a.x, g3a.z, g3b.x),
					make_float4(g3a.y, g3a.w, 0.0f, 0.0f),
					shelter, wd_v, fr_v, pv_v, eu,
					r_wet, r_th, r_sn, r_sc, r_pt);
			wet = r_wet;
			therm = r_th;
			snow = r_sn;
			paint = r_pt;
		};

		out.pos_depth = make_float4(wp, depth);
		out.nor_mat = make_float4(nor, as<float>(mat_id));
		out.ids = make_uint4(1u, eid, pid, as<uint>(shelter));
		out.env = make_float4(wet, therm, snow, paint);
		outs.write(i, out);
	};

	// ========================================================================
	// KERNEL 2: RAYCAST_BATCH (3-Cascade TopGrid DDA + Dynamic Instances <= 2cm)
	// ========================================================================
	Kernel1D k_raycast_batch = [&](BufferVar<HFGpuRayReq> reqs,
									   BufferVar<HFGpuRayOut> outs,
									   VolumeFloat sdf_tex,
									   VolumeFloat attr_a_tex,
									   BufferUInt ind_grid,
									   BufferUInt top_lo,
									   BufferUInt top_hi,
									   BufferUInt top_coarse,
									   BufferVar<HFGpuSdfOp> ops,
									   BufferVar<HFGpuBlueprintDesc> bps,
									   BufferVar<HFGpuDynamicInstance> insts,
									   VolumeFloat lb_sdf,
									   VolumeFloat lb_mat,
									   BufferVar<HFGpuInstanceDeform> dbuf,
									   Var<HFSpike2Uniforms> u,
									   UInt ray_count,
									   UInt inst_count) noexcept {
		set_block_size(64u);
		UInt i = dispatch_id().x;
		$if (i >= ray_count) {
			$return();
		};
		Var<HFGpuRayReq> rq = reqs.read(i);
		Float3 ro = rq.origin_maxd.xyz();
		Float max_d = max(rq.origin_maxd.w, 0.05f);
		Float3 rd_raw = rq.dir_ignore.xyz();
		Float rd_len = length(rd_raw);
		Float3 rd = ite(rd_len > 1e-6f, rd_raw / rd_len, make_float3(0.0f, -1.0f, 0.0f));
		Float3 inv_rd = make_float3(
				1.0f / ite(abs(rd.x) < 1e-6f, 1e-6f, rd.x),
				1.0f / ite(abs(rd.y) < 1e-6f, 1e-6f, rd.y),
				1.0f / ite(abs(rd.z) < 1e-6f, 1e-6f, rd.z));
		UInt ignore_eid = as<uint>(rq.dir_ignore.w);
		UInt layer_mask = rq.mask_pad.x;

		Bool best_hit = def(false);
		Float best_t = def(max_d);
		Float3 best_nor = def(make_float3(0.0f, 1.0f, 0.0f));
		UInt best_eid = def(0u);
		UInt best_pid = def(0u);
		UInt best_mat = def(0u);

		// 1. March 3-Cascade WorldBrickField (exact TopGrid DDA + 1-step bisection!)
		$if ((layer_mask & uint(HF_QLAYER_WORLD)) != 0u) {
			$for (ci, 3u) {
				$if (!best_hit) {
					Float4 ovs = cascade_origin_vs(ci, u);
					UInt3 gdims = cascade_grid_dims(ci);
					UInt3 tdims = cascade_top_dims(ci);
					Float vs = ovs.w;
					Float inv_vs = 1.0f / vs;
					Float brick_w = vs * float(kBrickDim);
					Float3 cmin = ovs.xyz();
					Float3 cmax = cmin + make_float3(gdims) * brick_w;
					Float2 span = ray_aabb(ro, inv_rd, cmin, cmax);
					Float t_lo = max(span.x, 0.002f);
					Float t_hi = min(span.y, best_t);
					$if (t_lo < t_hi) {
						Float mw = brick_w * 4.0f;
						Float3 safe_rd = make_float3(
								ite(abs(rd.x) < 1e-6f, ite(rd.x >= 0.0f, 1e-6f, -1e-6f), rd.x),
								ite(abs(rd.y) < 1e-6f, ite(rd.y >= 0.0f, 1e-6f, -1e-6f), rd.y),
								ite(abs(rd.z) < 1e-6f, ite(rd.z >= 0.0f, 1e-6f, -1e-6f), rd.z));
						Float3 s_inv_rd = 1.0f / safe_rd;
						Float3 step_sign = make_float3(
								ite(safe_rd.x >= 0.0f, 1.0f, 0.0f),
								ite(safe_rd.y >= 0.0f, 1.0f, 0.0f),
								ite(safe_rd.z >= 0.0f, 1.0f, 0.0f));
						Float t = def(t_lo + 1e-4f);
						Float eps = vs * 0.06f;
						$for (st, 128u) {
							$if (t >= t_hi | best_hit) {
								$break;
							};
							Float3 p = ro + rd * t;
							Float3 v_pos = (p - cmin) * inv_vs;
							Int3 b = make_int3(floor(v_pos * (1.0f / float(kBrickDim))));
							Bool in_b = (b.x >= 0) & (b.y >= 0) & (b.z >= 0) &
									(b.x < cast<int>(gdims.x)) & (b.y < cast<int>(gdims.y)) & (b.z < cast<int>(gdims.z));
							$if (!in_b) {
								$break;
							};
							UInt3 ub = make_uint3(b);
							UInt3 tc_cell = ub >> 2u;
							UInt t_idx = cascade_top_offset(ci) + tc_cell.x + tc_cell.z * tdims.x + tc_cell.y * (tdims.x * tdims.z);
							UInt lo_w = top_lo.read(t_idx);
							UInt hi_w = top_hi.read(t_idx);

							$if ((lo_w | hi_w) == 0u) {
								// Exact conservative multi-macro-cell skip (matches Pass 1!)
								UInt cdist = max(top_coarse.read(t_idx), 1u);
								Float cf = cast<float>(cdist);
								Float3 off_sign = make_float3(
										ite(safe_rd.x >= 0.0f, cf, 1.0f - cf),
										ite(safe_rd.y >= 0.0f, cf, 1.0f - cf),
										ite(safe_rd.z >= 0.0f, cf, 1.0f - cf));
								Float3 m_bound = cmin + (make_float3(tc_cell) + off_sign) * mw;
								Float3 tm = (m_bound - ro) * s_inv_rd;
								Float t_next = min(tm.x, min(tm.y, tm.z));
								t = max(t + vs * 0.5f, t_next + 1e-4f);
							}
							$else {
								UInt3 loc4 = ub & 3u;
								UInt bit_i = loc4.x + (loc4.y << 2u) + (loc4.z << 4u);
								UInt b_occ = ite(bit_i < 32u, (lo_w >> bit_i) & 1u, (hi_w >> (bit_i - 32u)) & 1u);

								Float3 b_bound = cmin + (make_float3(ub) + step_sign) * brick_w;
								Float3 tb = (b_bound - ro) * s_inv_rd;
								Float t_b_exit = min(min(tb.x, min(tb.y, tb.z)), t_hi);

								$if (b_occ != 0u) {
									UInt b_idx = cascade_brick_offset(ci) + ub.x + ub.z * gdims.x + ub.y * (gdims.x * gdims.z);
									UInt ind = ind_grid.read(b_idx);
									$if ((ind & kIndAllocatedBit) != 0u) {
										UInt slot = ind & kIndSlotMask;
										Float t_cur = def(t);
										Float prev_t = def(t);
										Float prev_d = def(1.0f);
										$for (m_step, 20u) {
											Float3 mp = ro + rd * t_cur;
											Float d = sample_slot_sdf(mp, ci, ub, slot, sdf_tex, u);
											$if (d <= eps) {
												Float t_hit = t_cur;
												$if (d < 0.0f & prev_d > 0.0f) {
													Float frac = prev_d / max(prev_d - d, 1e-5f);
													t_hit = lerp(prev_t, t_cur, clamp(frac, 0.0f, 1.0f));
												}
												$else {
													t_hit = clamp(t_cur + clamp(d, -vs * 0.5f, vs * 0.25f), t_lo, t_hi);
												};
												Float3 hp = ro + rd * t_hit;
												Float e = vs * 0.48f;
												Float3 k0 = make_float3(1.0f, -1.0f, -1.0f);
												Float3 k1 = make_float3(-1.0f, -1.0f, 1.0f);
												Float3 k2 = make_float3(-1.0f, 1.0f, -1.0f);
												Float3 k3 = make_float3(1.0f, 1.0f, 1.0f);
												Float3 g = k0 * sample_slot_sdf(hp + k0 * e, ci, ub, slot, sdf_tex, u) +
														k1 * sample_slot_sdf(hp + k1 * e, ci, ub, slot, sdf_tex, u) +
														k2 * sample_slot_sdf(hp + k2 * e, ci, ub, slot, sdf_tex, u) +
														k3 * sample_slot_sdf(hp + k3 * e, ci, ub, slot, sdf_tex, u);
												Float gl = length(g);
												best_nor = ite(gl > 1e-6f, g / gl, make_float3(0.0f, 1.0f, 0.0f));
												best_t = t_hit;
												best_hit = true;
												best_eid = 0u;
												best_pid = 0u;
												UInt3 ao = slot_to_atlas_origin(slot);
												Float3 lv_f = (hp - cmin) * inv_vs - make_float3(ub * kBrickDim);
												Int3 lvi = clamp(make_int3(floor(lv_f)), 0, int(kBrickDim) - 1);
												best_mat = cast<uint>(floor(attr_a_tex.read(ao + make_uint3(1u) + make_uint3(lvi)).x * 255.0f + 0.5f));
												$break;
											};
											prev_t = t_cur;
											prev_d = d;
											t_cur += max(d * 0.95f, eps * 0.85f);
											$if (t_cur > t_b_exit + 1e-4f) {
												$break;
											};
										};
										$if (best_hit) {
											$break;
										};
										t = max(t_cur, t_b_exit + 1e-4f);
									}
									$else {
										t = max(t + vs * 0.5f, t_b_exit + 1e-4f);
									};
								}
								$else {
									t = max(t + vs * 0.5f, t_b_exit + 1e-4f);
								};
							};
						};
					};
				};
			};
		};

		// 2. Intersect Dynamic Instances (exact AABB reject + sphere trace!)
		$if ((layer_mask & (uint(HF_QLAYER_SOLID_INST) | uint(HF_QLAYER_HATS) | uint(HF_QLAYER_CHARACTERS))) != 0u) {
			$for (idx, inst_count) {
				Var<HFGpuDynamicInstance> ins = insts.read(idx);
				$if (instance_passes_filter(ins, ignore_eid, layer_mask, dbuf)) {
					Float2 span = ray_aabb(ro, inv_rd, ins.world_aabb_min.xyz(), ins.world_aabb_max.xyz());
					Float t_lo = max(span.x, 0.002f);
					Float t_hi = min(span.y, best_t);
					$if (t_lo < t_hi) {
						Float t = def(t_lo);
						Float prev_t = def(t_lo);
						Float prev_d = def(1.0f);
						$for (st, 48u) {
							$if (t >= t_hi) {
								$break;
							};
							Float3 p = ro + rd * t;
							Float2 dm = eval_dynamic_instance_sdf(p, ins, ops, bps, lb_sdf, lb_mat, dbuf);
							$if (dm.x <= 0.002f) {
								Float t_hit = t;
								$if (dm.x < 0.0f & prev_d > 0.0f) {
									t_hit = lerp(prev_t, t, clamp(prev_d / max(prev_d - dm.x, 1e-5f), 0.0f, 1.0f));
								};
								Float3 hp = ro + rd * t_hit;
								Float e = 0.006f;
								Float3 k0 = make_float3(1.0f, -1.0f, -1.0f);
								Float3 k1 = make_float3(-1.0f, -1.0f, 1.0f);
								Float3 k2 = make_float3(-1.0f, 1.0f, -1.0f);
								Float3 k3 = make_float3(1.0f, 1.0f, 1.0f);
								Float3 g = k0 * eval_dynamic_instance_sdf(hp + k0 * e, ins, ops, bps, lb_sdf, lb_mat, dbuf).x +
										k1 * eval_dynamic_instance_sdf(hp + k1 * e, ins, ops, bps, lb_sdf, lb_mat, dbuf).x +
										k2 * eval_dynamic_instance_sdf(hp + k2 * e, ins, ops, bps, lb_sdf, lb_mat, dbuf).x +
										k3 * eval_dynamic_instance_sdf(hp + k3 * e, ins, ops, bps, lb_sdf, lb_mat, dbuf).x;
								Float gl = length(g);
								best_hit = true;
								best_t = t_hit;
								best_nor = ite(gl > 1e-6f, g / gl, make_float3(0.0f, 1.0f, 0.0f));
								best_eid = ins.ids_meta.x;
								best_pid = ins.ids_meta.z & 0xFFFu;
								best_mat = cast<uint>(dm.y + 0.5f);
								$break;
							};
							prev_t = t;
							prev_d = dm.x;
							t += max(dm.x * 0.90f, 0.006f);
						};
					};
				};
			};
		};

		Var<HFGpuRayOut> out;
		$if (best_hit) {
			out.pos_t = make_float4(ro + rd * best_t, best_t);
			out.nor_mat = make_float4(best_nor, as<float>(best_mat));
			out.ids = make_uint4(1u, best_eid, best_pid, 0u);
		}
		$else {
			out.pos_t = make_float4(0.0f, 0.0f, 0.0f, -1.0f);
			out.nor_mat = make_float4(0.0f, 1.0f, 0.0f, as<float>(0u));
			out.ids = make_uint4(0u, 0u, 0u, 0u);
		};
		outs.write(i, out);
	};

	// ========================================================================
	// KERNEL 3: SURFACE_PROBE_BATCH (Single-Point SDF + Env/Water/Shelter State)
	// ========================================================================
	Kernel1D k_surface_probe = [&](BufferVar<HFGpuProbeReq> reqs,
									   BufferVar<HFGpuProbeOut> outs,
									   VolumeFloat sdf_tex,
									   VolumeFloat attr_a_tex,
									   VolumeFloat attr_b_tex,
									   BufferUInt ind_grid,
									   BufferVar<HFGpuSdfOp> ops,
									   BufferVar<HFGpuBlueprintDesc> bps,
									   BufferVar<HFGpuDynamicInstance> insts,
									   VolumeFloat lb_sdf,
									   VolumeFloat lb_mat,
									   BufferVar<HFGpuInstanceDeform> dbuf,
									   BufferVar<HFGpuEnvVolume> env_vols,
									   Var<HFGpuEnvLightingUniforms> eu,
									   Var<HFSpike2Uniforms> u,
									   UInt probe_count,
									   UInt inst_count) noexcept {
		set_block_size(64u);
		UInt i = dispatch_id().x;
		$if (i >= probe_count) {
			$return();
		};
		Var<HFGpuProbeReq> rq = reqs.read(i);
		Float3 p = rq.pos_ignore.xyz();
		UInt ignore_eid = as<uint>(rq.pos_ignore.w);
		UInt layer_mask = rq.mask_pad.x;

		Float best_d = def(1e4f);
		Float3 best_nor = def(make_float3(0.0f, 1.0f, 0.0f));
		UInt best_mat = def(0u);
		UInt best_eid = def(0u);
		UInt best_pid = def(0u);
		Float4 w_aa = def(make_float4(0.0f, 0.08f, 0.0f, 0.0f));
		Float4 w_ab = def(make_float4(0.50f, 0.04f, 0.0f, 0.0f));

		$if ((layer_mask & uint(HF_QLAYER_WORLD)) != 0u) {
			best_d = sample_world_sdf_exact(p, sdf_tex, ind_grid, u);
			sample_world_attrs_exact(p, attr_a_tex, attr_b_tex, ind_grid, u, w_aa, w_ab);
			best_mat = cast<uint>(floor(w_aa.x * 255.0f + 0.5f));
			Float e = 0.032f;
			Float3 k0 = make_float3(1.0f, -1.0f, -1.0f);
			Float3 k1 = make_float3(-1.0f, -1.0f, 1.0f);
			Float3 k2 = make_float3(-1.0f, 1.0f, -1.0f);
			Float3 k3 = make_float3(1.0f, 1.0f, 1.0f);
			Float3 g = k0 * sample_world_sdf_exact(p + k0 * e, sdf_tex, ind_grid, u) +
					k1 * sample_world_sdf_exact(p + k1 * e, sdf_tex, ind_grid, u) +
					k2 * sample_world_sdf_exact(p + k2 * e, sdf_tex, ind_grid, u) +
					k3 * sample_world_sdf_exact(p + k3 * e, sdf_tex, ind_grid, u);
			Float gl = length(g);
			best_nor = ite(gl > 1e-6f, g / gl, make_float3(0.0f, 1.0f, 0.0f));
		};

		// Check dynamic instances whose AABB (expanded by 0.45m) contains p
		$if ((layer_mask & (uint(HF_QLAYER_SOLID_INST) | uint(HF_QLAYER_HATS) | uint(HF_QLAYER_CHARACTERS))) != 0u) {
			$for (idx, inst_count) {
				Var<HFGpuDynamicInstance> ins = insts.read(idx);
				$if (instance_passes_filter(ins, ignore_eid, layer_mask, dbuf)) {
					Float3 bmin = ins.world_aabb_min.xyz() - 0.45f;
					Float3 bmax = ins.world_aabb_max.xyz() + 0.45f;
					Bool in_box = (p.x >= bmin.x) & (p.y >= bmin.y) & (p.z >= bmin.z) &
							(p.x <= bmax.x) & (p.y <= bmax.y) & (p.z <= bmax.z);
					$if (in_box) {
						Float2 dm = eval_dynamic_instance_sdf(p, ins, ops, bps, lb_sdf, lb_mat, dbuf);
						$if (dm.x < best_d) {
							best_d = dm.x;
							best_mat = cast<uint>(dm.y + 0.5f);
							best_eid = ins.ids_meta.x;
							best_pid = ins.ids_meta.z & 0xFFFu;
							Float e = 0.015f;
							Float3 k0 = make_float3(1.0f, -1.0f, -1.0f);
							Float3 k1 = make_float3(-1.0f, -1.0f, 1.0f);
							Float3 k2 = make_float3(-1.0f, 1.0f, -1.0f);
							Float3 k3 = make_float3(1.0f, 1.0f, 1.0f);
							Float3 g = k0 * eval_dynamic_instance_sdf(p + k0 * e, ins, ops, bps, lb_sdf, lb_mat, dbuf).x +
									k1 * eval_dynamic_instance_sdf(p + k1 * e, ins, ops, bps, lb_sdf, lb_mat, dbuf).x +
									k2 * eval_dynamic_instance_sdf(p + k2 * e, ins, ops, bps, lb_sdf, lb_mat, dbuf).x +
									k3 * eval_dynamic_instance_sdf(p + k3 * e, ins, ops, bps, lb_sdf, lb_mat, dbuf).x;
							Float gl = length(g);
							best_nor = ite(gl > 1e-6f, g / gl, make_float3(0.0f, 1.0f, 0.0f));
						};
					};
				};
			};
		};

		Float sh_v = def(0.0f), wd_v = def(0.0f), fr_v = def(0.0f), pv_v = def(0.0f);
		eval_env_volumes_at(p, env_vols, eu.counts_flags.y, sh_v, wd_v, fr_v, pv_v);
		Float wet = def(0.0f), therm = def(0.5f), snow = def(0.0f), scorch = def(0.0f), paint = def(0.0f);
		resolve_point_env_state(w_aa, w_ab, sh_v, wd_v, fr_v, pv_v, eu, wet, therm, snow, scorch, paint);

		Var<HFGpuProbeOut> out;
		out.dist_nor = make_float4(best_d, best_nor.x, best_nor.y, best_nor.z);
		out.env0 = make_float4(wet, therm, snow, scorch);
		out.env1 = make_float4(paint, wd_v, sh_v, 0.0f);
		out.ids = make_uint4(best_mat, best_eid, best_pid, 0u);
		outs.write(i, out);
	};

	// ========================================================================
	// KERNEL 4: CAPSULE_SLIDE_BATCH (4-Iter Unified SDF Slide + Exact Platform Carry)
	// ========================================================================
	Kernel1D k_capsule_slide = [&](BufferVar<HFGpuCapsuleReq> reqs,
									   BufferVar<HFGpuCapsuleOut> outs,
									   VolumeFloat sdf_tex,
									   VolumeFloat attr_a_tex,
									   VolumeFloat attr_b_tex,
									   BufferUInt ind_grid,
									   BufferVar<HFGpuSdfOp> ops,
									   BufferVar<HFGpuBlueprintDesc> bps,
									   BufferVar<HFGpuDynamicInstance> insts,
									   BufferUInt inst_id_to_idx,
									   BufferVar<HFGpuInstanceMotion> inst_motion,
									   VolumeFloat lb_sdf,
									   VolumeFloat lb_mat,
									   BufferVar<HFGpuInstanceDeform> dbuf,
									   BufferVar<HFGpuEnvVolume> env_vols,
									   Var<HFGpuEnvLightingUniforms> eu,
									   Var<HFSpike2Uniforms> u,
									   UInt cap_count,
									   UInt inst_count) noexcept {
		set_block_size(64u);
		UInt i = dispatch_id().x;
		$if (i >= cap_count) {
			$return();
		};

		Var<HFGpuCapsuleReq> rq = reqs.read(i);
		Float3 start_pos = rq.pos_rad.xyz();
		Float radius = clamp(rq.pos_rad.w, 0.12f, 1.0f);
		Float3 delta_move = rq.delta_height.xyz();
		Float height = max(rq.delta_height.w, radius * 2.1f);
		Float min_ground_ny = clamp(rq.slope_meta.x, 0.25f, 0.98f);
		UInt ignore_eid = as<uint>(rq.slope_meta.y);
		UInt prev_stand_eid = as<uint>(rq.slope_meta.z);
		UInt layer_mask = as<uint>(rq.slope_meta.w);

		// Helper: evaluate unified SDF (World + filtered Dynamic Instances) at point q, returning (dist, eid, mat)
		auto eval_unified_pt = [&](Float3 q, UInt &r_eid, UInt &r_mat) {
			Float d_best = def(1e4f);
			r_eid = 0u;
			r_mat = 0u;
			$if ((layer_mask & uint(HF_QLAYER_WORLD)) != 0u) {
				d_best = sample_world_sdf_exact(q, sdf_tex, ind_grid, u);
			};
			$if ((layer_mask & (uint(HF_QLAYER_SOLID_INST) | uint(HF_QLAYER_HATS) | uint(HF_QLAYER_CHARACTERS))) != 0u) {
				$for (idx, inst_count) {
					Var<HFGpuDynamicInstance> ins = insts.read(idx);
					$if (instance_passes_filter(ins, ignore_eid, layer_mask, dbuf)) {
						Float3 bmin = ins.world_aabb_min.xyz() - 0.35f;
						Float3 bmax = ins.world_aabb_max.xyz() + 0.35f;
						Bool in_box = (q.x >= bmin.x) & (q.y >= bmin.y) & (q.z >= bmin.z) &
								(q.x <= bmax.x) & (q.y <= bmax.y) & (q.z <= bmax.z);
						$if (in_box) {
							Float2 dm = eval_dynamic_instance_sdf(q, ins, ops, bps, lb_sdf, lb_mat, dbuf);
							$if (dm.x < d_best) {
								d_best = dm.x;
								r_eid = ins.ids_meta.x;
								r_mat = cast<uint>(dm.y + 0.5f);
							};
						};
					};
				};
			};
			return d_best;
		};

		auto eval_unified_normal = [&](Float3 q, UInt hit_eid) {
			Float3 k0 = make_float3(1.0f, -1.0f, -1.0f);
			Float3 k1 = make_float3(-1.0f, -1.0f, 1.0f);
			Float3 k2 = make_float3(-1.0f, 1.0f, -1.0f);
			Float3 k3 = make_float3(1.0f, 1.0f, 1.0f);
			Float3 g = def(make_float3(0.0f, 1.0f, 0.0f));
			$if (hit_eid == 0u) {
				Float e = 0.032f;
				g = k0 * sample_world_sdf_exact(q + k0 * e, sdf_tex, ind_grid, u) +
						k1 * sample_world_sdf_exact(q + k1 * e, sdf_tex, ind_grid, u) +
						k2 * sample_world_sdf_exact(q + k2 * e, sdf_tex, ind_grid, u) +
						k3 * sample_world_sdf_exact(q + k3 * e, sdf_tex, ind_grid, u);
			}
			$else {
				UInt slot_idx = inst_id_to_idx.read(min(hit_eid, kMaxDynamicInstances - 1u));
				$if (slot_idx < inst_count) {
					Var<HFGpuDynamicInstance> ins = insts.read(slot_idx);
					Float e = 0.014f;
					g = k0 * eval_dynamic_instance_sdf(q + k0 * e, ins, ops, bps, lb_sdf, lb_mat, dbuf).x +
							k1 * eval_dynamic_instance_sdf(q + k1 * e, ins, ops, bps, lb_sdf, lb_mat, dbuf).x +
							k2 * eval_dynamic_instance_sdf(q + k2 * e, ins, ops, bps, lb_sdf, lb_mat, dbuf).x +
							k3 * eval_dynamic_instance_sdf(q + k3 * e, ins, ops, bps, lb_sdf, lb_mat, dbuf).x;
				};
			};
			Float gl = length(g);
			return ite(gl > 1e-6f, g / gl, make_float3(0.0f, 1.0f, 0.0f));
		};

		// ---- Step 0: Exact Moving / Rotating Platform Carry (Zero Slip!) ----
		Float3 plat_delta_pos = def(make_float3(0.0f));
		Float plat_delta_yaw = def(0.0f);
		Bool carried = def(false);

		$if ((layer_mask & uint(HF_QLAYER_SOLID_INST)) != 0u) {
			// Check previous standing platform first (fast O(1)), then any moving solid platform touching feet!
			auto try_carry_platform = [&](UInt cand_slot_idx) {
				$if (!carried & cand_slot_idx < inst_count) {
					Var<HFGpuDynamicInstance> ins = insts.read(cand_slot_idx);
					UInt peid = ins.ids_meta.x;
					$if (peid > 0u & peid < kMaxDynamicInstances & instance_passes_filter(ins, ignore_eid, layer_mask, dbuf)) {
						Var<HFGpuInstanceMotion> mot = inst_motion.read(peid);
						$if (mot.motion_meta.y > 0.5f) {
							// Transform previous foot point into Frame N via M_delta = M_curr * inv(M_prev).
							// Since inv(M_curr) * (M_delta * p) == inv(M_prev) * p, evaluating ins at p_carried
							// checks exact previous-frame foot contact!
							Float3 p_carried = make_float3(
									dot(mot.delta_row0.xyz(), start_pos) + mot.delta_row0.w,
									dot(mot.delta_row1.xyz(), start_pos) + mot.delta_row1.w,
									dot(mot.delta_row2.xyz(), start_pos) + mot.delta_row2.w);
							Float3 bmin = ins.world_aabb_min.xyz() - 0.30f;
							Float3 bmax = ins.world_aabb_max.xyz() + 0.30f;
							Bool near_b = (p_carried.x >= bmin.x) & (p_carried.y >= bmin.y - 0.25f) & (p_carried.z >= bmin.z) &
									(p_carried.x <= bmax.x) & (p_carried.y <= bmax.y + 0.25f) & (p_carried.z <= bmax.z);
							$if (near_b) {
								Float d_foot = eval_dynamic_instance_sdf(p_carried + make_float3(0.0f, 0.08f, 0.0f), ins, ops, bps, lb_sdf, lb_mat, dbuf).x;
								$if (d_foot >= -0.28f & d_foot <= 0.22f) {
									Float3 pn = eval_unified_normal(p_carried + make_float3(0.0f, 0.08f, 0.0f), peid);
									$if (pn.y >= min_ground_ny * 0.85f) {
										plat_delta_pos = p_carried - start_pos;
										plat_delta_yaw = mot.motion_meta.x;
										carried = true;
									};
								};
							};
						};
					};
				};
			};

			$if (prev_stand_eid > 0u & prev_stand_eid < kMaxDynamicInstances) {
				try_carry_platform(inst_id_to_idx.read(prev_stand_eid));
			};
			$if (!carried) {
				$for (idx, inst_count) {
					$if (carried) {
						$break;
					};
					try_carry_platform(idx);
				};
			};
		};

		// ---- Step 1: Apply Platform Carry + Sub-Stepped 4-Iteration SDF Capsule Slide ----
		Float3 p = start_pos + plat_delta_pos;
		Float move_len = length(delta_move);
		UInt substeps = ite(move_len > radius * 0.55f, 2u, 1u);
		Float3 step_delta = delta_move / cast<float>(substeps);

		Bool grounded = def(false);
		Float3 ground_nor = def(make_float3(0.0f, 1.0f, 0.0f));
		UInt stand_eid = def(0u);
		UInt foot_mat = def(0u);

		// Three capsule probe heights:
		//  - Sole probe (y + 0.12m, r = 0.12m) stays inside Cascade 0's 3.125cm allocated band!
		//  - Lower waist probe (y + radius, r = radius)
		//  - Upper chest/head probe (y + max(height - radius, radius), r = radius)
		Float sole_r = min(0.12f, radius * 0.55f);
		Float top_y = max(height - radius, radius + 0.15f);

		$for (ss, substeps) {
			p += step_delta;

			$for (iter, 5u) {
				Bool any_push = def(false);

				// 1A. Sole probe (high-precision C0 ground/slope/step contact)
				Float3 q_sole = p + make_float3(0.0f, sole_r, 0.0f);
				UInt eid_s = def(0u), mat_s = def(0u);
				Float d_sole = eval_unified_pt(q_sole, eid_s, mat_s);
				$if (d_sole < sole_r) {
					Float3 n_s = eval_unified_normal(q_sole, eid_s);
					Float pen = sole_r - d_sole;
					$if (n_s.y >= min_ground_ny) {
						// Walkable ground/slope/gear: lift vertically so character climbs slopes cleanly without backward slip!
						p.y += pen / max(n_s.y, 0.55f);
						grounded = true;
						ground_nor = n_s;
						stand_eid = eid_s;
						foot_mat = mat_s;
					}
					$else {
						// Steep curb / dug crater rim / clay mound: if open space exists within knee step-up height (<=0.42m),
						// scramble smoothly up and out; taller walls (kiln, perimeter wall) strictly slide horizontally!
						Float3 q_step = p + make_float3(0.0f, 0.42f + sole_r, 0.0f);
						UInt eid_st = def(0u), mat_st = def(0u);
						Float d_step = eval_unified_pt(q_step, eid_st, mat_st);
						$if (d_step > sole_r * 1.15f & n_s.y > -0.25f) {
							p.y += min(0.14f, pen + 0.055f);
							grounded = true;
							ground_nor = make_float3(0.0f, 1.0f, 0.0f);
							stand_eid = eid_s;
							foot_mat = mat_s;
						}
						$else {
							Float2 nh = make_float2(n_s.x, n_s.z);
							Float nhl = length(nh);
							$if (nhl > 1e-4f) {
								Float2 dir_h = nh / nhl;
								p.x += dir_h.x * (pen + 0.002f);
								p.z += dir_h.y * (pen + 0.002f);
							}
							$else {
								p += n_s * pen;
							};
						};
					};
					any_push = true;
				};

				// 1B. Waist/hip sphere probe (prevents wall clipping & handles deep clay mound / crater lip climb!)
				Float3 q_mid = p + make_float3(0.0f, radius + 0.16f, 0.0f);
				UInt eid_m = def(0u), mat_m = def(0u);
				Float d_mid = eval_unified_pt(q_mid, eid_m, mat_m);
				$if (d_mid < radius) {
					Float3 n_m = eval_unified_normal(q_mid, eid_m);
					Float pen = radius - d_mid;
					$if (n_m.y >= min_ground_ny) {
						p.y += pen;
						grounded = true;
						ground_nor = n_m;
						stand_eid = eid_m;
						foot_mat = mat_m;
					}
					$else {
						Float3 q_step_m = p + make_float3(0.0f, 0.42f + radius, 0.0f);
						UInt eid_sm = def(0u), mat_sm = def(0u);
						Float d_step_m = eval_unified_pt(q_step_m, eid_sm, mat_sm);
						$if (d_step_m > radius * 1.05f & n_m.y > -0.20f) {
							p.y += min(0.14f, pen * 0.75f + 0.045f);
						}
						$else {
							Float2 nh = make_float2(n_m.x, n_m.z);
							Float nhl = length(nh);
							$if (nhl > 1e-4f) {
								Float2 dir_h = nh / nhl;
								p.x += dir_h.x * (pen + 0.002f);
								p.z += dir_h.y * (pen + 0.002f);
							}
							$else {
								p.y += pen;
							};
						};
					};
					any_push = true;
				};

				// 1C. Upper chest/head sphere probe (ceilings & brick arches!)
				Float3 q_top = p + make_float3(0.0f, top_y, 0.0f);
				UInt eid_t = def(0u), mat_t = def(0u);
				Float d_top = eval_unified_pt(q_top, eid_t, mat_t);
				$if (d_top < radius) {
					Float3 n_t = eval_unified_normal(q_top, eid_t);
					Float pen = radius - d_top;
					$if (n_t.y < -0.35f) {
						// Ceiling / kiln arch beam overhead
						p += n_t * pen;
					}
					$else {
						Float2 nh = make_float2(n_t.x, n_t.z);
						Float nhl = length(nh);
						$if (nhl > 1e-4f) {
							Float2 dir_h = nh / nhl;
							p.x += dir_h.x * (pen + 0.002f);
							p.z += dir_h.y * (pen + 0.002f);
						}
						$else {
							p += n_t * pen;
						};
					};
					any_push = true;
				};

				$if (!any_push) {
					$break;
				};
			};
		};

		// ---- Step 2: Gentle Step-Down Ground Snap (keeps hero glued downhill & across carved pits!) ----
		$if (!grounded & delta_move.y <= 0.02f) {
			Float3 q_snap = p + make_float3(0.0f, sole_r, 0.0f);
			UInt eid_g = def(0u), mat_g = def(0u);
			Float d_g = eval_unified_pt(q_snap, eid_g, mat_g);
			$if (d_g > sole_r & d_g <= sole_r + 0.16f) {
				Float3 n_g = eval_unified_normal(q_snap, eid_g);
				$if (n_g.y >= min_ground_ny) {
					p.y -= (d_g - sole_r);
					grounded = true;
					ground_nor = n_g;
					stand_eid = eid_g;
					foot_mat = mat_g;
				};
			};
		};

		// Safety net: if deeply embedded after a giant sudden terrain edit, pop smoothly onto surface!
		UInt eid_chk = def(0u), mat_chk = def(0u);
		Float d_chk = eval_unified_pt(p + make_float3(0.0f, sole_r, 0.0f), eid_chk, mat_chk);
		$if (d_chk < -0.02f) {
			p.y += (sole_r - d_chk);
			grounded = true;
		};

		// ---- Step 3: Foot & Head Environmental State Readback (Shelter / Water / Fire / Snow / Paint) ----
		Float3 p_foot = p + make_float3(0.0f, 0.08f, 0.0f);
		Float3 p_head = p + make_float3(0.0f, max(height * 0.72f, 0.65f), 0.0f);

		Float4 w_aa = def(make_float4(0.0f, 0.08f, 0.0f, 0.0f));
		Float4 w_ab = def(make_float4(0.50f, 0.04f, 0.0f, 0.0f));
		sample_world_attrs_exact(p_foot, attr_a_tex, attr_b_tex, ind_grid, u, w_aa, w_ab);
		$if (stand_eid == 0u) {
			foot_mat = cast<uint>(floor(w_aa.x * 255.0f + 0.5f));
		};

		Float sh_f = def(0.0f), wd_f = def(0.0f), fr_f = def(0.0f), pv_f = def(0.0f);
		eval_env_volumes_at(p_foot, env_vols, eu.counts_flags.y, sh_f, wd_f, fr_f, pv_f);

		Float sh_h = def(0.0f), wd_h = def(0.0f), fr_h = def(0.0f), pv_h = def(0.0f);
		eval_env_volumes_at(p_head, env_vols, eu.counts_flags.y, sh_h, wd_h, fr_h, pv_h);

		// Also probe exact foot bottom y for accurate water_depth (<= 2cm precision!)
		Float sh_b = def(0.0f), wd_b = def(0.0f), fr_b = def(0.0f), pv_b = def(0.0f);
		eval_env_volumes_at(p, env_vols, eu.counts_flags.y, sh_b, wd_b, fr_b, pv_b);
		Float water_depth = max(wd_b, wd_f);

		Float f_wet = def(0.0f), f_therm = def(0.5f), f_snow = def(0.0f), f_scorch = def(0.0f), f_paint = def(0.0f);
		resolve_point_env_state(w_aa, w_ab, max(sh_f, sh_h), water_depth, max(fr_f, fr_h), pv_f, eu,
				f_wet, f_therm, f_snow, f_scorch, f_paint);

		Float3 vel_out = (p - start_pos) - plat_delta_pos;

		Var<HFGpuCapsuleOut> out;
		out.pos_grounded = make_float4(p, ite(grounded, 1.0f, 0.0f));
		out.vel_yaw = make_float4(vel_out, plat_delta_yaw);
		out.gnor_water = make_float4(ground_nor, water_depth);
		out.pdelta_shelt = make_float4(plat_delta_pos, sh_h);
		out.env_foot = make_float4(f_wet, f_therm, f_snow, f_paint);
		out.ids = make_uint4(stand_eid, foot_mat, rq.req_meta.x, 0u);
		outs.write(i, out);
	};

	// ========================================================================
	// KERNEL 5: AREA_COVERAGE_REDUCE (Up to 8 Regions, 256 Threads/Region!)
	// ========================================================================
	Kernel1D k_clear_area = [&](BufferUInt area_raw, UInt total_uints) noexcept {
		set_block_size(128u);
		UInt i = dispatch_id().x;
		$if (i < total_uints) {
			area_raw.write(i, 0u);
		};
	};

	Kernel1D k_area_coverage = [&](BufferVar<HFGpuAreaReq> reqs,
									   BufferUInt area_raw,
									   VolumeFloat sdf_tex,
									   VolumeFloat attr_a_tex,
									   VolumeFloat attr_b_tex,
									   BufferUInt ind_grid,
									   BufferVar<HFGpuEnvVolume> env_vols,
									   Var<HFGpuEnvLightingUniforms> eu,
									   Var<HFSpike2Uniforms> u,
									   UInt region_count) noexcept {
		set_block_size(256u);
		UInt gid = dispatch_id().x;
		UInt rid = gid >> 8u;
		UInt lid = gid & 255u;
		$if (rid >= region_count) {
			$return();
		};

		Var<HFGpuAreaReq> rq = reqs.read(rid);
		Float3 center = rq.center_rx.xyz();
		Float rx = max(rq.center_rx.w, 0.5f);
		Bool is_aabb = rq.shape_rz_step.x > 0.5f;
		Float rz = ite(is_aabb, max(rq.shape_rz_step.y, 0.5f), rx);
		Float step_m = clamp(rq.shape_rz_step.z, 0.125f, 1.0f);
		Float y_band = clamp(rq.shape_rz_step.w, 0.5f, 6.0f);

		UInt nx = clamp(cast<uint>(ceil((2.0f * rx) / step_m)), 4u, 64u);
		UInt nz = clamp(cast<uint>(ceil((2.0f * rz) / step_m)), 4u, 64u);
		UInt total_cells = nx * nz;
		Float dx = (2.0f * rx) / cast<float>(nx);
		Float dz = (2.0f * rz) / cast<float>(nz);

		UInt l_samples = def(0u);
		UInt l_paint = def(0u);
		UInt l_scorch = def(0u);
		UInt l_wet_fp = def(0u);
		UInt l_therm_fp = def(0u);
		UInt l_snow_fp = def(0u);
		UInt l_m0 = def(0u), l_m1 = def(0u), l_m2 = def(0u), l_m3 = def(0u), l_m4 = def(0u), l_m5 = def(0u);

		UInt cell = def(lid);
		$while (cell < total_cells) {
			UInt cz = cell / nx;
			UInt cx = cell - cz * nx;
			Float ox = -rx + (cast<float>(cx) + 0.5f) * dx;
			Float oz = -rz + (cast<float>(cz) + 0.5f) * dz;
			Bool inside = ite(is_aabb, true, (ox * ox + oz * oz) <= (rx * rx));

			$if (inside) {
				// Rapid 4-step vertical projection onto surface SDF near center.y!
				Float sy = def(center.y + 0.35f);
				$for (vi, 4u) {
					Float d_s = sample_world_sdf_exact(make_float3(center.x + ox, sy, center.z + oz), sdf_tex, ind_grid, u);
					sy = clamp(sy - d_s, center.y - y_band, center.y + y_band);
				};
				Float3 sp = make_float3(center.x + ox, sy, center.z + oz);
				Float4 w_aa = def(make_float4(0.0f));
				Float4 w_ab = def(make_float4(0.5f, 0.0f, 0.0f, 0.0f));
				sample_world_attrs_exact(sp, attr_a_tex, attr_b_tex, ind_grid, u, w_aa, w_ab);

				Float sh_v = def(0.0f), wd_v = def(0.0f), fr_v = def(0.0f), pv_v = def(0.0f);
				eval_env_volumes_at(sp, env_vols, eu.counts_flags.y, sh_v, wd_v, fr_v, pv_v);
				Float wet = def(0.0f), therm = def(0.5f), snow = def(0.0f), scorch = def(0.0f), paint = def(0.0f);
				resolve_point_env_state(w_aa, w_ab, sh_v, wd_v, fr_v, pv_v, eu, wet, therm, snow, scorch, paint);

				l_samples += 1u;
				$if (paint > 0.5f) {
					l_paint += 1u;
				};
				$if (scorch > 0.5f) {
					l_scorch += 1u;
				};
				l_wet_fp += cast<uint>(clamp(wet, 0.0f, 1.0f) * 1000.0f + 0.5f);
				l_therm_fp += cast<uint>(clamp(therm, 0.0f, 1.0f) * 1000.0f + 0.5f);
				l_snow_fp += cast<uint>(clamp(snow, 0.0f, 1.0f) * 1000.0f + 0.5f);

				UInt mid = cast<uint>(floor(w_aa.x * 255.0f + 0.5f));
				$if (mid == 0u) {
					l_m0 += 1u;
				}
				$elif (mid == 1u) {
					l_m1 += 1u;
				}
				$elif (mid == 2u) {
					l_m2 += 1u;
				}
				$elif (mid == 3u) {
					l_m3 += 1u;
				}
				$elif (mid == 4u) {
					l_m4 += 1u;
				}
				$else {
					l_m5 += 1u;
				};
			};
			cell += 256u;
		};

		UInt base = rid * kAreaStrideUints;
		$if (l_samples > 0u) {
			area_raw.atomic(base + 0u).fetch_add(l_samples);
			$if (l_paint > 0u) { area_raw.atomic(base + 1u).fetch_add(l_paint); };
			$if (l_scorch > 0u) { area_raw.atomic(base + 2u).fetch_add(l_scorch); };
			area_raw.atomic(base + 3u).fetch_add(l_wet_fp);
			area_raw.atomic(base + 4u).fetch_add(l_therm_fp);
			area_raw.atomic(base + 5u).fetch_add(l_snow_fp);
			$if (l_m0 > 0u) { area_raw.atomic(base + 6u).fetch_add(l_m0); };
			$if (l_m1 > 0u) { area_raw.atomic(base + 7u).fetch_add(l_m1); };
			$if (l_m2 > 0u) { area_raw.atomic(base + 8u).fetch_add(l_m2); };
			$if (l_m3 > 0u) { area_raw.atomic(base + 9u).fetch_add(l_m3); };
			$if (l_m4 > 0u) { area_raw.atomic(base + 10u).fetch_add(l_m4); };
			$if (l_m5 > 0u) { area_raw.atomic(base + 11u).fetch_add(l_m5); };
		};
	};

	impl->sh_pick_screen.emplace(p_device.compile(k_pick_screen));
	impl->sh_raycast_batch.emplace(p_device.compile(k_raycast_batch));
	impl->sh_surface_probe.emplace(p_device.compile(k_surface_probe));
	impl->sh_capsule_slide.emplace(p_device.compile(k_capsule_slide));
	impl->sh_clear_area.emplace(p_device.compile(k_clear_area));
	impl->sh_area_coverage.emplace(p_device.compile(k_area_coverage));

	auto t1 = Clock::now();
	impl->compile_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
	if (r_compile_ms) {
		*r_compile_ms = impl->compile_ms;
	}
	impl->ready = true;
	return true;
}

void HFSpatialQuery::request_screen_picks(const std::vector<HFScreenPickReqPod> &p_reqs) {
	if (!impl) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->pending_mtx);
	impl->pending_picks = p_reqs;
	if (impl->pending_picks.size() > kMaxScreenPicks) {
		impl->pending_picks.resize(kMaxScreenPicks);
	}
}

void HFSpatialQuery::request_raycasts(const std::vector<HFRaycastReqPod> &p_reqs) {
	if (!impl) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->pending_mtx);
	impl->pending_rays = p_reqs;
	if (impl->pending_rays.size() > kMaxRaycasts) {
		impl->pending_rays.resize(kMaxRaycasts);
	}
}

void HFSpatialQuery::request_surface_probes(const std::vector<HFSurfaceProbeReqPod> &p_reqs) {
	if (!impl) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->pending_mtx);
	impl->pending_probes = p_reqs;
	if (impl->pending_probes.size() > kMaxSurfaceProbes) {
		impl->pending_probes.resize(kMaxSurfaceProbes);
	}
}

void HFSpatialQuery::request_capsule_moves(const std::vector<HFCapsuleMoveReqPod> &p_reqs) {
	if (!impl) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->pending_mtx);
	impl->pending_capsules = p_reqs;
	if (impl->pending_capsules.size() > kMaxCapsuleMoves) {
		impl->pending_capsules.resize(kMaxCapsuleMoves);
	}
}

void HFSpatialQuery::request_area_coverage(const std::vector<HFAreaCoverageReqPod> &p_reqs) {
	if (!impl) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->pending_mtx);
	impl->pending_areas = p_reqs;
	if (impl->pending_areas.size() > kMaxAreaRegions) {
		impl->pending_areas.resize(kMaxAreaRegions);
	}
}

std::vector<HFScreenPickOutPod> HFSpatialQuery::consume_screen_pick_results(uint64_t *r_seq) {
	if (!impl || !impl->ring_state) {
		if (r_seq) *r_seq = 0u;
		return {};
	}
	// Strictly non-blocking read (0.0 ms GPU wait!)
	std::lock_guard<std::mutex> lock(impl->ring_state->done_mtx);
	if (r_seq) *r_seq = impl->ring_state->done_pick_seq;
	impl->last_consume_wait_ms = 0.0;
	return impl->ring_state->done_picks;
}

std::vector<HFRaycastOutPod> HFSpatialQuery::consume_raycast_results(uint64_t *r_seq) {
	if (!impl || !impl->ring_state) {
		if (r_seq) *r_seq = 0u;
		return {};
	}
	std::lock_guard<std::mutex> lock(impl->ring_state->done_mtx);
	if (r_seq) *r_seq = impl->ring_state->done_ray_seq;
	impl->last_consume_wait_ms = 0.0;
	return impl->ring_state->done_rays;
}

std::vector<HFSurfaceProbeOutPod> HFSpatialQuery::consume_surface_probe_results(uint64_t *r_seq) {
	if (!impl || !impl->ring_state) {
		if (r_seq) *r_seq = 0u;
		return {};
	}
	std::lock_guard<std::mutex> lock(impl->ring_state->done_mtx);
	if (r_seq) *r_seq = impl->ring_state->done_probe_seq;
	impl->last_consume_wait_ms = 0.0;
	return impl->ring_state->done_probes;
}

std::vector<HFCapsuleMoveOutPod> HFSpatialQuery::consume_capsule_move_results(uint64_t *r_seq) {
	if (!impl || !impl->ring_state) {
		if (r_seq) *r_seq = 0u;
		return {};
	}
	std::lock_guard<std::mutex> lock(impl->ring_state->done_mtx);
	if (r_seq) *r_seq = impl->ring_state->done_cap_seq;
	impl->last_consume_wait_ms = 0.0;
	return impl->ring_state->done_capsules;
}

std::vector<HFAreaCoverageOutPod> HFSpatialQuery::consume_area_coverage_results(uint64_t *r_seq) {
	if (!impl || !impl->ring_state) {
		if (r_seq) *r_seq = 0u;
		return {};
	}
	std::lock_guard<std::mutex> lock(impl->ring_state->done_mtx);
	if (r_seq) *r_seq = impl->ring_state->done_area_seq;
	impl->last_consume_wait_ms = 0.0;
	return impl->ring_state->done_areas;
}

bool HFSpatialQuery::has_pending_queries() const noexcept {
	if (!impl || !impl->ready) {
		return false;
	}
	std::lock_guard<std::mutex> lock(impl->pending_mtx);
	return !impl->pending_picks.empty() || !impl->pending_rays.empty() ||
			!impl->pending_probes.empty() || !impl->pending_capsules.empty() ||
			!impl->pending_areas.empty();
}

void HFSpatialQuery::clear_all() {
	if (!impl) {
		return;
	}
	{
		std::lock_guard<std::mutex> lock(impl->pending_mtx);
		impl->pending_picks.clear();
		impl->pending_rays.clear();
		impl->pending_probes.clear();
		impl->pending_capsules.clear();
		impl->pending_areas.clear();
	}
	if (impl->ring_state) {
		std::lock_guard<std::mutex> lock(impl->ring_state->done_mtx);
		impl->ring_state->done_picks.clear();
		impl->ring_state->done_rays.clear();
		impl->ring_state->done_probes.clear();
		impl->ring_state->done_capsules.clear();
		impl->ring_state->done_areas.clear();
	}
}

bool HFSpatialQuery::record_pass_q(
		CommandList &p_cmd_list,
		const HFWorldGpuView &p_wv,
		const HFSceneGpuView &p_sv,
		const HFDeformGpuView &p_dv,
		Buffer<HFGpuEnvVolume> &p_env_vols,
		const HFGpuEnvLightingUniforms &p_eu,
		Image<float> &p_gbuf0_depth,
		Image<uint32_t> &p_gbuf0_entity,
		Image<float> &p_gbuf1_normal_curv,
		Image<uint32_t> &p_gbuf2_mat_id,
		Image<float> &p_gbuf3a,
		Image<float> &p_gbuf3b,
		const HFSpike2Uniforms &p_u,
		uint32_t p_width,
		uint32_t p_height) {
	(void)p_width;
	(void)p_height;
	if (!impl || !impl->ready || !impl->ring_state || !p_wv.sdf_atlas || !p_sv.instances_buf || !p_sv.instance_motion_buf || !p_dv.deform_buf) {
		return false;
	}

	std::vector<HFScreenPickReqPod> picks;
	std::vector<HFRaycastReqPod> rays;
	std::vector<HFSurfaceProbeReqPod> probes;
	std::vector<HFCapsuleMoveReqPod> caps;
	std::vector<HFAreaCoverageReqPod> areas;
	{
		std::lock_guard<std::mutex> lock(impl->pending_mtx);
		picks.swap(impl->pending_picks);
		rays.swap(impl->pending_rays);
		probes.swap(impl->pending_probes);
		caps.swap(impl->pending_capsules);
		areas.swap(impl->pending_areas);
	}

	const uint32_t pick_cnt = static_cast<uint32_t>(std::min(picks.size(), size_t(kMaxScreenPicks)));
	const uint32_t ray_cnt = static_cast<uint32_t>(std::min(rays.size(), size_t(kMaxRaycasts)));
	const uint32_t probe_cnt = static_cast<uint32_t>(std::min(probes.size(), size_t(kMaxSurfaceProbes)));
	const uint32_t cap_cnt = static_cast<uint32_t>(std::min(caps.size(), size_t(kMaxCapsuleMoves)));
	const uint32_t area_cnt = static_cast<uint32_t>(std::min(areas.size(), size_t(kMaxAreaRegions)));

	impl->last_pick_count = pick_cnt;
	impl->last_ray_count = ray_cnt;
	impl->last_probe_count = probe_cnt;
	impl->last_cap_count = cap_cnt;
	impl->last_area_count = area_cnt;

	if (pick_cnt == 0u && ray_cnt == 0u && probe_cnt == 0u && cap_cnt == 0u && area_cnt == 0u) {
		return false;
	}

	const uint64_t seq = impl->submitted_seq.fetch_add(1u, std::memory_order_acq_rel) + 1u;
	const uint32_t sidx = static_cast<uint32_t>(seq % kQueryRingSize);
	{
		// Guard against overwriting an in-flight ring slot in tight uncapped offscreen step_frames() loops.
		// Under interactive rendering (<= 3 frames in flight vs 8 ring slots), slot.in_flight is always false -> 0.000 ms wait.
		std::unique_lock<std::mutex> lock(impl->ring_state->done_mtx);
		impl->ring_state->slot_cv.wait(lock, [&]() {
			return impl->ring_state->released || !impl->ring_state->slots[sidx].in_flight;
		});
		if (impl->ring_state->released) {
			return false;
		}
		impl->ring_state->slots[sidx].in_flight = true;
	}
	RingSlotData &slot = impl->ring_state->slots[sidx];
	slot.pick_cnt = pick_cnt;
	slot.ray_cnt = ray_cnt;
	slot.probe_cnt = probe_cnt;
	slot.cap_cnt = cap_cnt;
	slot.area_cnt = area_cnt;
	slot.seq = seq;

	impl->last_dep_handle = 0u;
	impl->last_dep_size = 0u;

	// Group ALL uploads FIRST -> ALL compute dispatches SECOND -> ALL downloads LAST
	// so Luisa's Vulkan stream executes Pass Q as ONE single vkQueueSubmit (zero host-transfer chunk splits!)
	// and all 5 spatial query kernels can run concurrently on the GPU.

	// ---- Phase A: Host -> Device Staging Uploads ----
	if (pick_cnt > 0u) {
		for (uint32_t i = 0u; i < pick_cnt; ++i) {
			slot.host_pick_in[i].coord_mode = make_float4(picks[i].x, picks[i].y, picks[i].normalized_uv ? 1.0f : 0.0f, 0.0f);
		}
		p_cmd_list << impl->gpu_pick_in[sidx].view(0u, pick_cnt).copy_from(slot.host_pick_in.data());
	}
	if (ray_cnt > 0u) {
		for (uint32_t i = 0u; i < ray_cnt; ++i) {
			const HFRaycastReqPod &r = rays[i];
			slot.host_ray_in[i].origin_maxd = make_float4(r.origin[0], r.origin[1], r.origin[2], r.max_dist);
			slot.host_ray_in[i].dir_ignore = make_float4(r.dir[0], r.dir[1], r.dir[2], u32_bits_to_f32(r.ignore_entity_id));
			slot.host_ray_in[i].mask_pad = make_uint4(r.layer_mask, 0u, 0u, 0u);
		}
		p_cmd_list << impl->gpu_ray_in[sidx].view(0u, ray_cnt).copy_from(slot.host_ray_in.data());
	}
	if (probe_cnt > 0u) {
		for (uint32_t i = 0u; i < probe_cnt; ++i) {
			const HFSurfaceProbeReqPod &pr = probes[i];
			slot.host_probe_in[i].pos_ignore = make_float4(pr.world_pos[0], pr.world_pos[1], pr.world_pos[2], u32_bits_to_f32(pr.ignore_entity_id));
			slot.host_probe_in[i].mask_pad = make_uint4(pr.layer_mask, 0u, 0u, 0u);
		}
		p_cmd_list << impl->gpu_probe_in[sidx].view(0u, probe_cnt).copy_from(slot.host_probe_in.data());
	}
	if (cap_cnt > 0u) {
		constexpr float kDeg2Rad = 3.14159265359f / 180.0f;
		for (uint32_t i = 0u; i < cap_cnt; ++i) {
			const HFCapsuleMoveReqPod &c = caps[i];
			const float cos_slope = std::cos(std::clamp(c.max_slope_deg, 10.0f, 80.0f) * kDeg2Rad);
			slot.host_cap_in[i].pos_rad = make_float4(c.pos[0], c.pos[1], c.pos[2], c.radius);
			slot.host_cap_in[i].delta_height = make_float4(c.delta_move[0], c.delta_move[1], c.delta_move[2], c.height);
			slot.host_cap_in[i].slope_meta = make_float4(
					cos_slope,
					u32_bits_to_f32(c.ignore_entity_id),
					u32_bits_to_f32(c.prev_standing_entity_id),
					u32_bits_to_f32(c.layer_mask));
			slot.host_cap_in[i].req_meta = make_uint4(c.req_tag, 0u, 0u, 0u);
		}
		p_cmd_list << impl->gpu_cap_in[sidx].view(0u, cap_cnt).copy_from(slot.host_cap_in.data());
	}
	const uint32_t area_raw_uints = area_cnt * kAreaStrideUints;
	if (area_cnt > 0u) {
		for (uint32_t i = 0u; i < area_cnt; ++i) {
			const HFAreaCoverageReqPod &a = areas[i];
			slot.host_area_in[i].center_rx = make_float4(a.center[0], a.center[1], a.center[2], a.radius_or_half_x);
			slot.host_area_in[i].shape_rz_step = make_float4(float(a.shape), a.half_z, a.step_m, a.y_band_half);
		}
		p_cmd_list << impl->gpu_area_in[sidx].view(0u, area_cnt).copy_from(slot.host_area_in.data());
	}

	// ---- Phase B: Concurrent Strict-XIR Spatial Query Dispatches ----
	if (pick_cnt > 0u) {
		impl->last_dep_handle = impl->gpu_pick_out[sidx].handle();
		impl->last_dep_size = impl->gpu_pick_out[sidx].size_bytes();
		p_cmd_list << (*impl->sh_pick_screen)(
				impl->gpu_pick_in[sidx],
				impl->gpu_pick_out[sidx],
				p_gbuf0_depth,
				p_gbuf0_entity,
				p_gbuf1_normal_curv,
				p_gbuf2_mat_id,
				p_gbuf3a,
				p_gbuf3b,
				*p_dv.deform_buf,
				p_env_vols,
				p_eu,
				p_u,
				pick_cnt)
				.dispatch(pick_cnt);
	}
	if (ray_cnt > 0u) {
		impl->last_dep_handle = impl->gpu_ray_out[sidx].handle();
		impl->last_dep_size = impl->gpu_ray_out[sidx].size_bytes();
		p_cmd_list << (*impl->sh_raycast_batch)(
				impl->gpu_ray_in[sidx],
				impl->gpu_ray_out[sidx],
				*p_wv.sdf_atlas,
				*p_wv.attr_a_atlas,
				*p_wv.indirection_grid,
				*p_wv.top_grid_lo,
				*p_wv.top_grid_hi,
				*p_wv.top_coarse_dist,
				*p_sv.ops_buf,
				*p_sv.blueprints_buf,
				*p_sv.instances_buf,
				*p_sv.local_brick_sdf,
				*p_sv.local_brick_mat,
				*p_dv.deform_buf,
				p_u,
				ray_cnt,
				p_sv.instance_count)
				.dispatch(ray_cnt);
	}
	if (probe_cnt > 0u) {
		impl->last_dep_handle = impl->gpu_probe_out[sidx].handle();
		impl->last_dep_size = impl->gpu_probe_out[sidx].size_bytes();
		p_cmd_list << (*impl->sh_surface_probe)(
				impl->gpu_probe_in[sidx],
				impl->gpu_probe_out[sidx],
				*p_wv.sdf_atlas,
				*p_wv.attr_a_atlas,
				*p_wv.attr_b_atlas,
				*p_wv.indirection_grid,
				*p_sv.ops_buf,
				*p_sv.blueprints_buf,
				*p_sv.instances_buf,
				*p_sv.local_brick_sdf,
				*p_sv.local_brick_mat,
				*p_dv.deform_buf,
				p_env_vols,
				p_eu,
				p_u,
				probe_cnt,
				p_sv.instance_count)
				.dispatch(probe_cnt);
	}
	if (cap_cnt > 0u) {
		impl->last_dep_handle = impl->gpu_cap_out[sidx].handle();
		impl->last_dep_size = impl->gpu_cap_out[sidx].size_bytes();
		p_cmd_list << (*impl->sh_capsule_slide)(
				impl->gpu_cap_in[sidx],
				impl->gpu_cap_out[sidx],
				*p_wv.sdf_atlas,
				*p_wv.attr_a_atlas,
				*p_wv.attr_b_atlas,
				*p_wv.indirection_grid,
				*p_sv.ops_buf,
				*p_sv.blueprints_buf,
				*p_sv.instances_buf,
				*p_sv.inst_id_to_idx_buf,
				*p_sv.instance_motion_buf,
				*p_sv.local_brick_sdf,
				*p_sv.local_brick_mat,
				*p_dv.deform_buf,
				p_env_vols,
				p_eu,
				p_u,
				cap_cnt,
				p_sv.instance_count)
				.dispatch(cap_cnt);
	}
	if (area_cnt > 0u) {
		impl->last_dep_handle = impl->gpu_area_raw[sidx].handle();
		impl->last_dep_size = impl->gpu_area_raw[sidx].size_bytes();
		p_cmd_list
				<< (*impl->sh_clear_area)(impl->gpu_area_raw[sidx], area_raw_uints).dispatch(area_raw_uints)
				<< (*impl->sh_area_coverage)(
						   impl->gpu_area_in[sidx],
						   impl->gpu_area_raw[sidx],
						   *p_wv.sdf_atlas,
						   *p_wv.attr_a_atlas,
						   *p_wv.attr_b_atlas,
						   *p_wv.indirection_grid,
						   p_env_vols,
						   p_eu,
						   p_u,
						   area_cnt)
						   .dispatch(area_cnt * 256u);
	}

	// ---- Phase C: Device -> Host Async Ring Downloads (Single Tail Transfer!) ----
	if (pick_cnt > 0u) {
		p_cmd_list << impl->gpu_pick_out[sidx].view(0u, pick_cnt).copy_to(slot.host_pick_out.data());
	}
	if (ray_cnt > 0u) {
		p_cmd_list << impl->gpu_ray_out[sidx].view(0u, ray_cnt).copy_to(slot.host_ray_out.data());
	}
	if (probe_cnt > 0u) {
		p_cmd_list << impl->gpu_probe_out[sidx].view(0u, probe_cnt).copy_to(slot.host_probe_out.data());
	}
	if (cap_cnt > 0u) {
		p_cmd_list << impl->gpu_cap_out[sidx].view(0u, cap_cnt).copy_to(slot.host_cap_out.data());
	}
	if (area_cnt > 0u) {
		p_cmd_list << impl->gpu_area_raw[sidx].view(0u, area_raw_uints).copy_to(slot.host_area_raw.data());
	}

	// Register zero-stall async completion callback executed strictly AFTER all copy_to downloads finish!
	std::shared_ptr<RingSharedState> rs = impl->ring_state;
	p_cmd_list.add_callback([rs, sidx, seq, pick_cnt, ray_cnt, probe_cnt, cap_cnt, area_cnt]() {
		{
			std::lock_guard<std::mutex> lock(rs->done_mtx);
			RingSlotData &sl = rs->slots[sidx];
			const bool seq_matches = (sl.seq == seq);
			if (seq_matches) {
				sl.in_flight = false;
			}
			if (rs->released || !seq_matches) {
				rs->slot_cv.notify_all();
				return;
			}

		if (pick_cnt > 0u && seq >= rs->done_pick_seq) {
			rs->done_picks.resize(pick_cnt);
			for (uint32_t i = 0u; i < pick_cnt; ++i) {
				const HFGpuPickOut &g = sl.host_pick_out[i];
				HFScreenPickOutPod &o = rs->done_picks[i];
				o.hit = (g.ids.x != 0u);
				o.depth = g.pos_depth.w;
				o.world_pos[0] = g.pos_depth.x;
				o.world_pos[1] = g.pos_depth.y;
				o.world_pos[2] = g.pos_depth.z;
				o.normal[0] = g.nor_mat.x;
				o.normal[1] = g.nor_mat.y;
				o.normal[2] = g.nor_mat.z;
				o.mat_id = f32_bits_to_u32(g.nor_mat.w);
				o.entity_id = g.ids.y;
				o.part_id = g.ids.z;
				o.shelter_factor = u32_bits_to_f32(g.ids.w);
				o.wetness = g.env.x;
				o.thermal = g.env.y;
				o.snow_frost = g.env.z;
				o.paint_cover = g.env.w;
			}
			rs->done_pick_seq = seq;
		}

		if (ray_cnt > 0u && seq >= rs->done_ray_seq) {
			rs->done_rays.resize(ray_cnt);
			for (uint32_t i = 0u; i < ray_cnt; ++i) {
				const HFGpuRayOut &g = sl.host_ray_out[i];
				HFRaycastOutPod &o = rs->done_rays[i];
				o.hit = (g.ids.x != 0u);
				o.t = g.pos_t.w;
				o.world_pos[0] = g.pos_t.x;
				o.world_pos[1] = g.pos_t.y;
				o.world_pos[2] = g.pos_t.z;
				o.normal[0] = g.nor_mat.x;
				o.normal[1] = g.nor_mat.y;
				o.normal[2] = g.nor_mat.z;
				o.mat_id = f32_bits_to_u32(g.nor_mat.w);
				o.entity_id = g.ids.y;
				o.part_id = g.ids.z;
			}
			rs->done_ray_seq = seq;
		}

		if (probe_cnt > 0u && seq >= rs->done_probe_seq) {
			rs->done_probes.resize(probe_cnt);
			for (uint32_t i = 0u; i < probe_cnt; ++i) {
				const HFGpuProbeOut &g = sl.host_probe_out[i];
				HFSurfaceProbeOutPod &o = rs->done_probes[i];
				o.sdf_dist = g.dist_nor.x;
				o.grad_normal[0] = g.dist_nor.y;
				o.grad_normal[1] = g.dist_nor.z;
				o.grad_normal[2] = g.dist_nor.w;
				o.wetness = g.env0.x;
				o.thermal = g.env0.y;
				o.snow_frost = g.env0.z;
				o.dry_crack_scorch = g.env0.w;
				o.paint_cover = g.env1.x;
				o.water_depth = g.env1.y;
				o.shelter_factor = g.env1.z;
				o.mat_id = g.ids.x;
				o.nearest_entity_id = g.ids.y;
				o.part_id = g.ids.z;
			}
			rs->done_probe_seq = seq;
		}

		if (cap_cnt > 0u && seq >= rs->done_cap_seq) {
			rs->done_capsules.resize(cap_cnt);
			for (uint32_t i = 0u; i < cap_cnt; ++i) {
				const HFGpuCapsuleOut &g = sl.host_cap_out[i];
				HFCapsuleMoveOutPod &o = rs->done_capsules[i];
				o.resolved_pos[0] = g.pos_grounded.x;
				o.resolved_pos[1] = g.pos_grounded.y;
				o.resolved_pos[2] = g.pos_grounded.z;
				o.grounded = (g.pos_grounded.w > 0.5f);
				o.velocity_out[0] = g.vel_yaw.x;
				o.velocity_out[1] = g.vel_yaw.y;
				o.velocity_out[2] = g.vel_yaw.z;
				o.platform_delta_yaw = g.vel_yaw.w;
				o.ground_normal[0] = g.gnor_water.x;
				o.ground_normal[1] = g.gnor_water.y;
				o.ground_normal[2] = g.gnor_water.z;
				o.water_depth = g.gnor_water.w;
				o.platform_delta_pos[0] = g.pdelta_shelt.x;
				o.platform_delta_pos[1] = g.pdelta_shelt.y;
				o.platform_delta_pos[2] = g.pdelta_shelt.z;
				o.head_shelter_factor = g.pdelta_shelt.w;
				o.foot_wetness = g.env_foot.x;
				o.foot_thermal = g.env_foot.y;
				o.foot_snow_frost = g.env_foot.z;
				o.foot_paint_cover = g.env_foot.w;
				o.standing_entity_id = g.ids.x;
				o.foot_mat_id = g.ids.y;
				o.req_tag = g.ids.z;
			}
			rs->done_cap_seq = seq;
		}

		if (area_cnt > 0u && seq >= rs->done_area_seq) {
			rs->done_areas.resize(area_cnt);
			for (uint32_t r = 0u; r < area_cnt; ++r) {
				const uint32_t base = r * kAreaStrideUints;
				const uint32_t cnt = sl.host_area_raw[base + 0u];
				HFAreaCoverageOutPod &o = rs->done_areas[r];
				o.sample_count = cnt;
				if (cnt > 0u) {
					const float inv_n = 1.0f / float(cnt);
					o.paint_cover_ratio = float(sl.host_area_raw[base + 1u]) * inv_n;
					o.scorch_crust_ratio = float(sl.host_area_raw[base + 2u]) * inv_n;
					o.mean_wetness = (float(sl.host_area_raw[base + 3u]) * 0.001f) * inv_n;
					o.mean_thermal = (float(sl.host_area_raw[base + 4u]) * 0.001f) * inv_n;
					o.mean_snow_frost = (float(sl.host_area_raw[base + 5u]) * 0.001f) * inv_n;
					for (uint32_t m = 0u; m < 6u; ++m) {
						o.mat_ratios[m] = float(sl.host_area_raw[base + 6u + m]) * inv_n;
					}
				} else {
					o = HFAreaCoverageOutPod{};
				}
			}
			rs->done_area_seq = seq;
		}

		if (seq > rs->completed_seq) {
			rs->completed_seq = seq;
		}
		}
		rs->slot_cv.notify_all();
	});

	return true;
}

HFSpatialQueryStatsPod HFSpatialQuery::get_stats() const noexcept {
	HFSpatialQueryStatsPod s;
	if (!impl) {
		return s;
	}
	s.submitted_seq = impl->submitted_seq.load(std::memory_order_acquire);
	if (impl->ring_state) {
		std::lock_guard<std::mutex> lock(impl->ring_state->done_mtx);
		s.completed_seq = impl->ring_state->completed_seq;
	}
	s.last_pick_count = impl->last_pick_count;
	s.last_ray_count = impl->last_ray_count;
	s.last_probe_count = impl->last_probe_count;
	s.last_capsule_count = impl->last_cap_count;
	s.last_area_count = impl->last_area_count;
	s.last_cpu_consume_wait_ms = impl->last_consume_wait_ms;
	s.vram_query_mb = 1u;
	s.compile_ms = impl->compile_ms;
	return s;
}

uint64_t HFSpatialQuery::get_dep_buffer_handle() const noexcept {
	if (!impl || !impl->ready) {
		return 0u;
	}
	return (impl->last_dep_handle != 0u) ? impl->last_dep_handle : impl->gpu_cap_out[0].handle();
}

size_t HFSpatialQuery::get_dep_buffer_size_bytes() const noexcept {
	if (!impl || !impl->ready) {
		return 0u;
	}
	return (impl->last_dep_size > 0u) ? impl->last_dep_size : impl->gpu_cap_out[0].size_bytes();
}

bool HFSpatialQuery::is_ready() const noexcept {
	return impl && impl->ready;
}

void HFSpatialQuery::release() noexcept {
	if (!impl) {
		return;
	}
	if (impl->ring_state) {
		{
			std::lock_guard<std::mutex> lock(impl->ring_state->done_mtx);
			impl->ring_state->released = true;
		}
		impl->ring_state->slot_cv.notify_all();
	}
	impl->sh_pick_screen.reset();
	impl->sh_raycast_batch.reset();
	impl->sh_surface_probe.reset();
	impl->sh_capsule_slide.reset();
	impl->sh_clear_area.reset();
	impl->sh_area_coverage.reset();
	for (uint32_t i = 0u; i < kQueryRingSize; ++i) {
		impl->gpu_pick_in[i] = {};
		impl->gpu_pick_out[i] = {};
		impl->gpu_ray_in[i] = {};
		impl->gpu_ray_out[i] = {};
		impl->gpu_probe_in[i] = {};
		impl->gpu_probe_out[i] = {};
		impl->gpu_cap_in[i] = {};
		impl->gpu_cap_out[i] = {};
		impl->gpu_area_in[i] = {};
		impl->gpu_area_raw[i] = {};
	}
	impl->ring_state.reset();
	impl->ready = false;
}

#else

struct HFSpatialQuery::Impl {};
HFSpatialQuery::HFSpatialQuery() = default;
HFSpatialQuery::~HFSpatialQuery() = default;
bool HFSpatialQuery::initialize(luisa::compute::Device &, double *) { return false; }
void HFSpatialQuery::release() noexcept {}
bool HFSpatialQuery::is_ready() const noexcept { return false; }
void HFSpatialQuery::request_screen_picks(const std::vector<hf::HFScreenPickReqPod> &) {}
void HFSpatialQuery::request_raycasts(const std::vector<hf::HFRaycastReqPod> &) {}
void HFSpatialQuery::request_surface_probes(const std::vector<hf::HFSurfaceProbeReqPod> &) {}
void HFSpatialQuery::request_capsule_moves(const std::vector<hf::HFCapsuleMoveReqPod> &) {}
void HFSpatialQuery::request_area_coverage(const std::vector<hf::HFAreaCoverageReqPod> &) {}
std::vector<hf::HFScreenPickOutPod> HFSpatialQuery::consume_screen_pick_results(uint64_t *r_seq) { if (r_seq) *r_seq = 0u; return {}; }
std::vector<hf::HFRaycastOutPod> HFSpatialQuery::consume_raycast_results(uint64_t *r_seq) { if (r_seq) *r_seq = 0u; return {}; }
std::vector<hf::HFSurfaceProbeOutPod> HFSpatialQuery::consume_surface_probe_results(uint64_t *r_seq) { if (r_seq) *r_seq = 0u; return {}; }
std::vector<hf::HFCapsuleMoveOutPod> HFSpatialQuery::consume_capsule_move_results(uint64_t *r_seq) { if (r_seq) *r_seq = 0u; return {}; }
std::vector<hf::HFAreaCoverageOutPod> HFSpatialQuery::consume_area_coverage_results(uint64_t *r_seq) { if (r_seq) *r_seq = 0u; return {}; }
void HFSpatialQuery::clear_all() {}
bool HFSpatialQuery::has_pending_queries() const noexcept { return false; }
bool HFSpatialQuery::record_pass_q(luisa::compute::CommandList &, const hf::HFWorldGpuView &, const hf::HFSceneGpuView &, const hf::HFDeformGpuView &, luisa::compute::Buffer<HFGpuEnvVolume> &, const HFGpuEnvLightingUniforms &, luisa::compute::Image<float> &, luisa::compute::Image<uint32_t> &, luisa::compute::Image<float> &, luisa::compute::Image<uint32_t> &, luisa::compute::Image<float> &, luisa::compute::Image<float> &, const HFSpike2Uniforms &, uint32_t, uint32_t) { return false; }
hf::HFSpatialQueryStatsPod HFSpatialQuery::get_stats() const noexcept { return {}; }
uint64_t HFSpatialQuery::get_dep_buffer_handle() const noexcept { return 0u; }
size_t HFSpatialQuery::get_dep_buffer_size_bytes() const noexcept { return 0u; }

#endif // HF_LUISA_RENDERER_ENABLED
