#pragma once

#include "hf_voxel_types.h"

#ifdef HF_LUISA_RENDERER_ENABLED

#include <luisa/dsl/struct.h>
#include <luisa/runtime/buffer.h>
#include <luisa/runtime/volume.h>

// Internal GPU POD structs & resource view shared ONLY between
// hf_sparse_voxel_field.cpp and hf_gbuffer_pipeline.cpp (zero Godot headers).

struct HFGpuVoxelBrush {
	luisa::float4 pos_radius;   // xyz = pos A (world), w = radius
	luisa::float4 pos_b_smooth; // xyz = pos B / axis, w = smooth_k
	luisa::uint4 shape_op_seq;  // x = shape, y = op, z = packed (mat_id+1 | (palette<<8)), w = edit_seq
	luisa::float4 strength_aux; // x = strength, y = aux0, z = aux1, w = aux2
};

struct HFSpike2Uniforms {
	// Per-cascade world origin (xyz) and voxel_size (w)
	luisa::float4 c0_origin_vs; // (-12, -2, -12, 0.03125)
	luisa::float4 c1_origin_vs; // (-32, -6, -32, 0.125)
	luisa::float4 c2_origin_vs; // (-96, -16, -96, 0.50)

	// Camera basis
	luisa::float4 cam_ro_focal;     // xyz = ro, w = focal
	luisa::float4 cam_right_aspect; // xyz = uu, w = aspect
	luisa::float4 cam_up_tmax;      // xyz = vv, w = t_max
	luisa::float4 cam_fwd_time;     // xyz = ww, w = time_sec

	// Dirty marking union brick AABB per cascade: xyz = min_b, w = size_x | (size_y<<10) | (size_z<<20)
	luisa::uint4 mark_c0_min_dims;
	luisa::uint4 mark_c1_min_dims;
	luisa::uint4 mark_c2_min_dims;
	luisa::uint4 mark_offsets_cnt; // x = c0_vol, y = c0_vol+c1_vol, z = total_vol, w = mark_brush_count

	// Sequence & budget control
	luisa::uint4 seq_budget;  // x = first_new_seq, y = latest_seq, z = dirty_budget, w = stress_curr_count
	luisa::uint4 view_screen; // x = debug_view, y = screen_w, z = screen_h, w = scene_variant
};

LUISA_STRUCT(HFGpuVoxelBrush, pos_radius, pos_b_smooth, shape_op_seq, strength_aux) {};
LUISA_STRUCT(HFSpike2Uniforms,
		c0_origin_vs,
		c1_origin_vs,
		c2_origin_vs,
		cam_ro_focal,
		cam_right_aspect,
		cam_up_tmax,
		cam_fwd_time,
		mark_c0_min_dims,
		mark_c1_min_dims,
		mark_c2_min_dims,
		mark_offsets_cnt,
		seq_budget,
		view_screen) {};

namespace hf {

// GPU counter buffer slots (32 uints)
static constexpr uint32_t kS2CntFreeTop = 0u;
static constexpr uint32_t kS2CntPending = 1u;
static constexpr uint32_t kS2CntDispatch = 2u;
static constexpr uint32_t kS2CntDeferred = 3u;
static constexpr uint32_t kS2CntActiveTotal = 4u;
static constexpr uint32_t kS2CntActiveC0 = 5u;
static constexpr uint32_t kS2CntActiveC1 = 6u;
static constexpr uint32_t kS2CntActiveC2 = 7u;
static constexpr uint32_t kS2CntLastRebuilt = 8u;
static constexpr uint32_t kS2CntReclaimedTotal = 9u;
static constexpr uint32_t kS2CntAllocatedTotal = 10u;

struct HFWorldGpuView {
	luisa::compute::Volume<float> *sdf_atlas = nullptr;
	luisa::compute::Volume<float> *attr_a_atlas = nullptr;
	luisa::compute::Volume<float> *attr_b_atlas = nullptr;
	luisa::compute::Buffer<uint> *indirection_grid = nullptr;
	luisa::compute::Buffer<uint> *top_grid_lo = nullptr;
	luisa::compute::Buffer<uint> *top_grid_hi = nullptr;
	luisa::compute::Buffer<uint> *top_coarse_dist = nullptr;
	luisa::compute::Buffer<uint> *counters = nullptr;
};

} // namespace hf

#endif // HF_LUISA_RENDERER_ENABLED
