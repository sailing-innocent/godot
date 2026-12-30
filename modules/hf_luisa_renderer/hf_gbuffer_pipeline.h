#pragma once

#include "hf_deformation_system.h"
#include "hf_deformation_types.h"
#include "hf_lighting_atmosphere.h"
#include "hf_lookdev_types.h"
#include "hf_post_process.h"
#include "hf_scene_manager.h"
#include "hf_sdf_ir.h"
#include "hf_semantic_bus.h"
#include "hf_sparse_voxel_field.h"
#include "hf_spatial_query.h"
#include "hf_spatial_query_types.h"
#include "hf_voxel_types.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

namespace luisa::compute {
class Device;
class Stream;
template <typename T>
class Image;
} // namespace luisa::compute

// Render Spike 2, 3 & 4 Unified G-Buffer & Multi-Pass Strict-XIR Pipeline (HFGBufferPipeline).
//
// Pass Architecture (Spike 2..4 Contract):
//   Pass 0   · DirtyBrickUpdate           (HFSparseVoxelField)
//   Pass 0.5 · TileInstanceAndLightCull   (HFSceneManager 16x16 Instance Cull + HFLightingAtmosphere 16x16 Light Cull)
//   Pass 1   · SparseVoxelVisibility      (3-Cascade WorldBrickField + Tiled Dynamic SDF/LocalBrick -> Unified 7-Target G-Buffer)
//   Pass 2A  · HalfResShadowAndConeAO     (HFLightingAtmosphere W/2 x H/2 Soft Shadow + 2-Scale 5-Step Cone AO)
//   Pass 2B  · DeferredMaterialAndLighting(HFLightingAtmosphere 3x3 Bilateral Upsample + 9-Mat PBR + Env Modifier + 64 Local Lights -> lit_hdr)
//   Pass 2C  · TransparentAndAtmosphere   (HFLightingAtmosphere Qtr-Res God-Rays/Steam + Water/Glass Refraction + 24h Sky/Starsea/Fog/Rain/Snow -> lit_hdr_atmo)
//   Pass 3   · PostProcessAndPresent      (HFPostProcess 5-Level Bloom + Tilt-Shift DoF + AgX Soft-Shoulder + Act Grading + Debug Views 0..12 -> output)
//
// Deliberately includes ZERO Godot headers.
class HFGBufferPipeline {
	struct Impl;
	std::unique_ptr<Impl> impl;

public:
	HFGBufferPipeline();
	~HFGBufferPipeline();

	HFGBufferPipeline(const HFGBufferPipeline &) = delete;
	HFGBufferPipeline &operator=(const HFGBufferPipeline &) = delete;

	bool initialize(luisa::compute::Device &p_device, double *r_compile_ms = nullptr);
	bool ensure_screen_targets(luisa::compute::Device &p_device, uint32_t p_width, uint32_t p_height);
	void release() noexcept;
	bool is_ready() const noexcept;

	// Dispatch all passes into a single async CommandList with Vulkan GPU Timestamp markers.
	void dispatch_frame(
			luisa::compute::Stream &p_stream,
			HFSparseVoxelField &p_field,
			HFSceneManager &p_scene,
			luisa::compute::Image<float> &p_output,
			uint32_t p_width,
			uint32_t p_height,
			const hf::HFSpike2Params &p_params,
			uint64_t p_frame_index,
			const HFS2MarkerHooks *p_markers = nullptr,
			bool p_synchronize = false,
			std::atomic<bool> *p_output_write_active = nullptr);

	// ---- Spike 4 & Wave 1 Materials, Craft Tints, VFX Arcs, Lights, Env Volumes, Atmosphere & Post Configuration ----
	void set_material_desc(uint32_t p_mat_id, const hf::HFMaterialDescPod &p_desc);
	void reset_materials();
	void set_craft_tint(uint32_t p_tint_id, const hf::HFCraftTintDescPod &p_desc);
	void reset_craft_tints();
	void set_vfx_arcs(const std::vector<hf::HFVfxArcPod> &p_arcs);
	void clear_vfx_arcs();
	void set_lights(const std::vector<hf::HFLightDescPod> &p_lights);
	void set_env_volumes(const std::vector<hf::HFLocalEnvVolumePod> &p_volumes);
	void set_global_env_state(const hf::HFGlobalEnvStatePod &p_env);
	void set_atmosphere_preset(uint32_t p_preset_id, float p_blend_sec = 0.0f);
	void set_atmosphere_params(const hf::HFAtmosphereParamsPod &p_atmo);
	void set_post_params(const hf::HFPostParamsPod &p_params, bool p_override_preset = true);
	void clear_post_override();
	void set_lookdev_overrides(const hf::HFLookDevOverridePod &p_ld);
	void set_weather_rt_texture(
			luisa::compute::Device &p_device,
			luisa::compute::Stream &p_stream,
			const std::vector<uint8_t> &p_rgba8,
			uint32_t p_w,
			uint32_t p_h,
			const hf::HFWeatherRtParamsPod &p_params);
	void clear_weather_rt_texture();
	void set_ceramic_ibl_textures(
			luisa::compute::Device &p_device,
			luisa::compute::Stream &p_stream,
			const std::vector<uint8_t> &p_env_rgba8, uint32_t p_env_w, uint32_t p_env_h,
			const std::vector<uint8_t> &p_brdf_rgba8, uint32_t p_brdf_w, uint32_t p_brdf_h,
			const std::vector<uint8_t> &p_aob_rgba8, uint32_t p_aob_w, uint32_t p_aob_h,
			const hf::HFCeramicIblParamsPod &p_params);
	void clear_ceramic_ibl_textures();
	hf::HFVisAnatomyStatsPod get_vis_anatomy_stats(luisa::compute::Stream &p_stream);

	// ---- Spike 5 Deformation, Dual-Track Animation, Debris Pool & Semantic Bus API ----
	void set_entity_pose_params(uint32_t p_entity_id, const hf::HFEntityPoseParamsPod &p_params);
	void emit_semantic_event(const hf::HFSemanticEventPod &p_event);
	void set_semantic_presets(const hf::HFSemanticPresetConfigPod &p_cfg);
	uint32_t spawn_debris_burst(const hf::HFDebrisSpawnRequestPod &p_req);
	void clear_debris();
	void clear_deformation_and_semantics();
	hf::HFEntityPhysicalStatePod readback_entity_physical_state(luisa::compute::Stream &p_stream, uint32_t p_entity_id);
	void refresh_deform_counters(luisa::compute::Stream &p_stream);
	hf::HFDeformationStatsPod get_deformation_stats() const noexcept;
	hf::HFSemanticBusStatsPod get_semantic_bus_stats() const noexcept;

	std::vector<hf::HFRoiDiffResultPod> measure_roi_frame_diff(
			luisa::compute::Device &p_device,
			luisa::compute::Stream &p_stream,
			luisa::compute::Image<float> &p_output,
			const std::vector<hf::HFRoiDiffBoxPod> &p_boxes,
			const std::vector<uint32_t> &p_entity_filters,
			bool p_reset_reference);

	// ---- Spike 6 Spatial Queries, Zero-Stall 3-Frame Ring & Universal Simulation Clock Scale ----
	void set_sim_time_scale(float p_scale);
	float get_sim_time_scale() const noexcept;
	void request_screen_picks(const std::vector<hf::HFScreenPickReqPod> &p_reqs);
	void request_raycasts(const std::vector<hf::HFRaycastReqPod> &p_reqs);
	void request_surface_probes(const std::vector<hf::HFSurfaceProbeReqPod> &p_reqs);
	void request_capsule_moves(const std::vector<hf::HFCapsuleMoveReqPod> &p_reqs);
	void request_area_coverage(const std::vector<hf::HFAreaCoverageReqPod> &p_reqs);
	std::vector<hf::HFScreenPickOutPod> consume_screen_pick_results(uint64_t *r_seq = nullptr);
	std::vector<hf::HFRaycastOutPod> consume_raycast_results(uint64_t *r_seq = nullptr);
	std::vector<hf::HFSurfaceProbeOutPod> consume_surface_probe_results(uint64_t *r_seq = nullptr);
	std::vector<hf::HFCapsuleMoveOutPod> consume_capsule_move_results(uint64_t *r_seq = nullptr);
	std::vector<hf::HFAreaCoverageOutPod> consume_area_coverage_results(uint64_t *r_seq = nullptr);
	void clear_spatial_queries();
	hf::HFSpatialQueryStatsPod get_spatial_query_stats() const noexcept;

	// ---- Diagnostics (Spike 2 Pick/Seam, Spike 3 Silhouette, Spike 4 Histogram/Surface Probe) ----
	hf::HFPickResult pick_screen_uv(
			luisa::compute::Stream &p_stream,
			float p_u,
			float p_v,
			const hf::HFSpike2Params &p_params);

	hf::HFSeamContinuityReport probe_seam_continuity(
			luisa::compute::Stream &p_stream,
			const hf::HFSpike2Params &p_params);

	hf::HFSilhouetteAnalysisResult analyze_silhouette_metrics(
			luisa::compute::Stream &p_stream,
			uint32_t p_body_entity_id,
			uint32_t p_hat_entity_id);

	hf::HFHistogramReportPod analyze_image_histogram(
			luisa::compute::Stream &p_stream,
			luisa::compute::Image<float> &p_output,
			float p_u0,
			float p_v0,
			float p_u1,
			float p_v1,
			uint32_t p_target_entity_id = 0u);

	hf::HFSurfaceSamplePod sample_surface_state(
			luisa::compute::Stream &p_stream,
			HFSceneManager &p_scene,
			luisa::compute::Image<float> &p_output,
			float p_u,
			float p_v,
			const hf::HFSpike2Params &p_params);

	uint32_t get_vram_gbuffer_mb() const noexcept;
	double get_compile_ms() const noexcept;
};
