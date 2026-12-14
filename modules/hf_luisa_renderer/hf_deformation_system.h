#pragma once

#include "hf_deformation_types.h"
#include "hf_lookdev_types.h"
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
} // namespace luisa::compute

namespace hf {
struct HFWorldGpuView;
struct HFSceneGpuView;
} // namespace hf

class HFSceneManager;
struct HFSpike2Uniforms;
struct HFGpuEnvVolume;
struct HFGpuEnvLightingUniforms;
struct HFGpuInstanceDeform;
struct HFGpuDebris;

namespace hf {

struct HFDeformGpuView {
	luisa::compute::Buffer<HFGpuInstanceDeform> *deform_buf = nullptr;
	luisa::compute::Buffer<HFGpuDebris> *debris_buf = nullptr;
	luisa::compute::Buffer<uint32_t> *tile_debris_counts_buf = nullptr;
	luisa::compute::Buffer<uint32_t> *tile_debris_lists_buf = nullptr;
	uint32_t active_debris_hint = 0u;
	uint32_t tile_x = 0u;
	uint32_t tile_y = 0u;
};

} // namespace hf

// Render Spike 5 · Bone-Free Articulated Rig, Dual-Track 12fps/Native Clock Scheduler,
// GPU Environmental Physical Integrator (Pass 0B: Rain/Snow/Water/Fire/Freeze/Shelter),
// 64-Chunk Shell Peeling, and 512-Slot GPU Physics SDF Debris Pool.
//
// Deliberately includes ZERO Godot headers and ZERO LuisaCompute DSL headers.
class HFDeformationSystem {
	struct Impl;
	std::unique_ptr<Impl> impl;

public:
	HFDeformationSystem();
	~HFDeformationSystem();

	HFDeformationSystem(const HFDeformationSystem &) = delete;
	HFDeformationSystem &operator=(const HFDeformationSystem &) = delete;

	bool initialize(luisa::compute::Device &p_device, double *r_compile_ms = nullptr);
	void release() noexcept;
	bool is_ready() const noexcept;

	// ---- Per-Entity Pose & Deformation API (thread-safe) ----
	void set_entity_pose_params(uint32_t p_entity_id, const hf::HFEntityPoseParamsPod &p_params);
	void remove_entity(uint32_t p_entity_id);
	void clear_all();

	// Shell chunk peeling (returns number of newly peeled chunks & world center of peeled patch)
	uint32_t peel_shell_chunks(uint32_t p_entity_id, const float p_local_hit[3], float p_radius, uint32_t p_target_count, uint64_t *r_new_mask = nullptr);
	// Add a radial brittle-porcelain impact crack in local coordinates (max 2 simultaneous focal hits)
	uint32_t add_porcelain_crack(uint32_t p_entity_id, const float p_local_hit[3], float p_radius);
	// Direct environmental impulse on one entity (e.g. WATER_SOAK_SPLASH / PAINT_SPLAT)
	void apply_entity_env_impulse(uint32_t p_entity_id, float p_wet_add, float p_thermal_target, float p_thermal_blend, float p_snow_mul, float p_dry_mul, float p_paint_cover, int32_t p_paint_palette);
	// Trigger hitstop freeze & subtle camera shake
	void trigger_hitstop(uint32_t p_entity_id, float p_freeze_sec, float p_shake_amp = 0.0f);
	// Trigger hat spring knockback impulse
	void impulse_hat_spring(uint32_t p_entity_id, const float p_impulse_rad[3]);
	// Trigger squash impulse
	void impulse_squash(uint32_t p_entity_id, float p_impulse);
	// Set entity visibility (e.g. hide shattered porcelain shell)
	void set_entity_hidden(uint32_t p_entity_id, bool p_hidden);

	// ---- 512-Slot GPU Physics SDF Debris Pool ----
	uint32_t spawn_debris_burst(const hf::HFDebrisSpawnRequestPod &p_req);
	void clear_debris();
	uint32_t get_active_debris_count() const noexcept;

	// ---- Per-Frame CPU Stepping (before HFSceneManager::sync_and_record_tile_cull) ----
	// Updates dual-track clocks, bone-free springs, hat shelter cones, and applies pose offsets to scene_manager.
	void step_cpu(
			float p_dt,
			float p_time_sec,
			HFSceneManager &p_scene,
			std::vector<hf::HFLocalEnvVolumePod> &r_auto_env_volumes);

	// ---- Pass 0B GPU Recording (inside dispatch_frame single CommandList) ----
	// Uploads dirty entity deform states & new debris bursts, runs:
	//   1. k_env_physical_integrator (coupled rain/snow/water/fire/shelter/freeze-lock evolution)
	//   2. k_step_debris (512-slot GPU gravity + WorldBrickField SDF bounce physics + auto reclaim)
	//   3. k_cull_debris_tiles (16x16 screen tile scatter for debris Pass 1 visibility)
	void sync_and_record_pass0b(
			luisa::compute::CommandList &p_cmd_list,
			const hf::HFWorldGpuView &p_wv,
			const hf::HFSceneGpuView &p_sv,
			luisa::compute::Buffer<HFGpuEnvVolume> &p_env_vols,
			const HFGpuEnvLightingUniforms &p_eu,
			const HFSpike2Uniforms &p_u,
			float p_dt,
			uint32_t p_screen_w,
			uint32_t p_screen_h);

	// Read back integrated physical state of one entity from GPU deform buffer (for tests & HUD)
	hf::HFEntityPhysicalStatePod readback_entity_physical_state(
			luisa::compute::Stream &p_stream,
			uint32_t p_entity_id);

	// Refresh active/reclaimed debris counters from GPU
	void refresh_gpu_counters(luisa::compute::Stream &p_stream);

	hf::HFDeformGpuView get_gpu_view() const noexcept;
	hf::HFDeformationStatsPod get_stats() const noexcept;
	double get_compile_ms() const noexcept;
};
