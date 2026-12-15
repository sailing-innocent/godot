#pragma once

#include "hf_lookdev_types.h"
#include "hf_spatial_query_types.h"
#include "hf_voxel_types.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace luisa::compute {
class CommandList;
class Device;
class Stream;
template <typename T>
class Buffer;
template <typename T>
class Image;
} // namespace luisa::compute

namespace hf {
struct HFWorldGpuView;
struct HFSceneGpuView;
struct HFDeformGpuView;
} // namespace hf

struct HFSpike2Uniforms;
struct HFGpuEnvVolume;
struct HFGpuEnvLightingUniforms;

// Render Spike 6 · Pass Q (SpatialQueryAndReduction) & Zero-Stall 3-Frame Ring Staging Bridge.
//
// Executes all 5 GPU spatial query primitives against the Single Source of Truth SDF
// (3-Cascade WorldBrickField + Dynamic Instances + LocalEnvVolumes + Deform State):
//   1. PICK_SCREEN          (<= 16 coords/frame, G-Buffer exact world pos + env/paint state)
//   2. RAYCAST_BATCH        (<= 256 rays/frame, 3-Cascade TopGrid DDA + Dynamic SDF)
//   3. SURFACE_PROBE_BATCH  (<= 512 points/frame, SDF dist/normal/mat/wet/thermal/snow/water/shelter)
//   4. CAPSULE_SLIDE_BATCH  (<= 128 actors/frame, 4-iter SDF slide + exact rotating platform carry)
//   5. AREA_COVERAGE_REDUCE (<= 8 regions/frame, parallel paint/crust/wet/thermal/snow/mat coverage)
//
// Zero CPU stalls: results stream back asynchronously through a 3-frame ring via CommandList
// download + completion callback (no vkDeviceWaitIdle or stream.synchronize during gameplay).
//
// Deliberately includes ZERO Godot headers and ZERO gameplay rules.
class HFSpatialQuery {
	struct Impl;
	std::unique_ptr<Impl> impl;

public:
	HFSpatialQuery();
	~HFSpatialQuery();

	HFSpatialQuery(const HFSpatialQuery &) = delete;
	HFSpatialQuery &operator=(const HFSpatialQuery &) = delete;

	bool initialize(luisa::compute::Device &p_device, double *r_compile_ms = nullptr);
	void release() noexcept;
	bool is_ready() const noexcept;

	// ---- Host Request Submission (thread-safe, batched per frame) ----
	void request_screen_picks(const std::vector<hf::HFScreenPickReqPod> &p_reqs);
	void request_raycasts(const std::vector<hf::HFRaycastReqPod> &p_reqs);
	void request_surface_probes(const std::vector<hf::HFSurfaceProbeReqPod> &p_reqs);
	void request_capsule_moves(const std::vector<hf::HFCapsuleMoveReqPod> &p_reqs);
	void request_area_coverage(const std::vector<hf::HFAreaCoverageReqPod> &p_reqs);

	// ---- Zero-Stall Async Result Consumption (0.0 ms GPU wait; reads latest completed ring slot) ----
	std::vector<hf::HFScreenPickOutPod> consume_screen_pick_results(uint64_t *r_seq = nullptr);
	std::vector<hf::HFRaycastOutPod> consume_raycast_results(uint64_t *r_seq = nullptr);
	std::vector<hf::HFSurfaceProbeOutPod> consume_surface_probe_results(uint64_t *r_seq = nullptr);
	std::vector<hf::HFCapsuleMoveOutPod> consume_capsule_move_results(uint64_t *r_seq = nullptr);
	std::vector<hf::HFAreaCoverageOutPod> consume_area_coverage_results(uint64_t *r_seq = nullptr);

	void clear_all();
	bool has_pending_queries() const noexcept;

	// ---- GPU Pass Q Recording (appended at end of HFGBufferPipeline's single CommandList!) ----
	// Returns true if any query kernels were dispatched this frame.
	bool record_pass_q(
			luisa::compute::CommandList &p_cmd_list,
			const hf::HFWorldGpuView &p_wv,
			const hf::HFSceneGpuView &p_sv,
			const hf::HFDeformGpuView &p_dv,
			luisa::compute::Buffer<HFGpuEnvVolume> &p_env_vols,
			const HFGpuEnvLightingUniforms &p_eu,
			luisa::compute::Image<float> &p_gbuf0_depth,
			luisa::compute::Image<uint32_t> &p_gbuf0_entity,
			luisa::compute::Image<float> &p_gbuf1_normal_curv,
			luisa::compute::Image<uint32_t> &p_gbuf2_mat_id,
			luisa::compute::Image<float> &p_gbuf3a,
			luisa::compute::Image<float> &p_gbuf3b,
			const HFSpike2Uniforms &p_u,
			uint32_t p_width,
			uint32_t p_height);

	hf::HFSpatialQueryStatsPod get_stats() const noexcept;
	uint64_t get_dep_buffer_handle() const noexcept;
	size_t get_dep_buffer_size_bytes() const noexcept;
};
