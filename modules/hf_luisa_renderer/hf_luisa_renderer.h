#pragma once

#ifdef HF_LUISA_RENDERER_ENABLED

#include "hf_gbuffer_pipeline.h"
#include "hf_gpu_profiler.h"
#include "hf_lookdev_types.h"
#include "hf_luisa_vulkan_config_ext.h"
#include "hf_scene_manager.h"
#include "hf_sdf_ir.h"
#include "hf_sparse_voxel_field.h"
#include "hf_sparse_voxel_pipeline.h"
#include "hf_voxel_types.h"
#include "hf_whitebox_sdf_pipeline.h"

#include <luisa/runtime/context.h>
#include <luisa/runtime/device.h>
#include <luisa/runtime/image.h>
#include <luisa/runtime/stream.h>

#include "core/math/rect2.h"
#include "core/math/vector2.h"
#include "core/math/vector3.h"
#include "core/object/object.h"
#include "core/os/mutex.h"
#include "core/templates/rid.h"
#include "core/variant/dictionary.h"
#include "scene/resources/texture_rd.h"

#include <atomic>
#include <cstdint>

class RenderingDevice;

// HFLuisaRenderer is HatFactory's engine singleton owning the single-VkDevice
// LuisaCompute Vulkan 1.4 companion, GPU Timestamp Profiler, and both:
//   - Spike 2 Primary Architecture: HFSparseVoxelField (3-Cascade WorldBrickField) + HFGBufferPipeline (4-Pass Unified G-Buffer)
//   - Spike 1 Legacy Compatibility: HFSparseVoxelPipeline (Gate 1A/1B/1C) + HFWhiteboxSDFPipeline
//
// Only the active pipeline (Spike 1 vs Spike 2) allocates its GPU brick pool at runtime,
// keeping VRAM strictly minimal with zero double allocation.
class HFLuisaRenderer : public Object {
	GDCLASS(HFLuisaRenderer, Object)

	static HFLuisaRenderer *singleton;

	luisa::compute::Context *luisa_context = nullptr;
	luisa::compute::Device *luisa_device = nullptr;
	luisa::compute::Stream *luisa_stream = nullptr;
	luisa::compute::Image<float> *output_image = nullptr;

	// Shared layout-handoff state referenced by HFLuisaVulkanConfigExt.
	// Owned directly by HFLuisaRenderer and guaranteed to outlive luisa_device.
	HFLuisaVulkanConfigExt::SharedOutputState shared_output_state;

	HFGpuProfiler gpu_profiler;

	// Spike 2 & 3 Primary 3-Cascade WorldBrickField + Dynamic HFSceneManager + Unified 4-Pass G-Buffer Pipeline
	HFSparseVoxelField voxel_field;
	HFSceneManager scene_manager;
	HFGBufferPipeline gbuffer_pipeline;

	// Spike 1 Legacy Compatibility Pipelines (lazy-initialized only when scene_mode 0/1 is active)
	HFSparseVoxelPipeline sparse_pipeline;
	HFWhiteboxSDFPipeline whitebox_pipeline;

	RID output_rd_rid;
	Ref<Texture2DRD> output_texture;

	uint32_t output_width = 0u;
	uint32_t output_height = 0u;
	uint32_t negotiated_api_version = 0u;
	double shader_compile_ms = 0.0;
	std::atomic<uint64_t> frame_count{ 0u };
	std::atomic<uint64_t> last_dispatch_us{ 0u };
	std::atomic<bool> render_pending{ false };
	std::atomic<bool> last_op_ok{ false };

	mutable Mutex params_mtx;
	HFWhiteboxParams whitebox_params;
	HFSparseVoxelParams sparse_params;
	hf::HFSpike2Params spike2_params;
	Dictionary benchmark_result_cache;
	Dictionary pick_result_cache;
	Dictionary seam_result_cache;
	Dictionary stamp_result_cache;
	Dictionary silhouette_result_cache;
	Dictionary histogram_result_cache;
	Dictionary surface_sample_cache;
	Dictionary entity_phys_state_cache;
	Dictionary deform_stats_cache;
	Array roi_diff_result_cache;
	hf::HFWorldStampPod pending_stamp_pod;
	double pt_bake_ms_cache = 0.0;
	std::vector<uint8_t> pending_weather_rt_rgba8;
	uint32_t pending_weather_rt_w = 0u;
	uint32_t pending_weather_rt_h = 0u;
	hf::HFWeatherRtParamsPod pending_weather_rt_params;
	std::vector<uint8_t> pending_cibl_env_rgba8;
	uint32_t pending_cibl_env_w = 0u;
	uint32_t pending_cibl_env_h = 0u;
	std::vector<uint8_t> pending_cibl_brdf_rgba8;
	uint32_t pending_cibl_brdf_w = 0u;
	uint32_t pending_cibl_brdf_h = 0u;
	std::vector<uint8_t> pending_cibl_aob_rgba8;
	uint32_t pending_cibl_aob_w = 0u;
	uint32_t pending_cibl_aob_h = 0u;
	hf::HFCeramicIblParamsPod pending_cibl_params;
	Dictionary vis_anatomy_cache;

	// DSL blueprint file registry, static stamp records & hot-reload state (pure engine capability)
	struct StaticStampRecord {
		String blueprint_id;
		Vector3 pos;
		Vector3 rot_deg;
		float scale = 1.0f;
		String combine_op = "smin";
		float smooth_k = 0.14f;
		int mat_override = -1;
	};
	Dictionary blueprint_file_mtimes;
	Dictionary blueprint_path_to_id;
	Dictionary blueprint_id_to_path;
	Dictionary blueprint_ir_cache;
	Vector<StaticStampRecord> static_stamp_records;
	Dictionary last_reload_summary;

	// Semantic presets file hot-reload state
	String semantic_presets_path;
	uint64_t semantic_presets_mtime = 0u;
	Dictionary semantic_presets_cache;

	// Wave 1 Per-Op Craft Tint deduplication registry (slots 1..127 -> gbuf2_mat_id[8..14])
	Dictionary craft_tint_key_to_id;
	uint32_t next_craft_tint_slot = 1u;

	bool initialized = false;
	bool spike2_active = false;

protected:
	static void _bind_methods();

private:
	bool _ensure_device_rt();
	bool _ensure_active_pipeline_rt(uint32_t p_scene_mode);
	bool _create_or_resize_output_rt(uint32_t p_width, uint32_t p_height);
	void _destroy_output_rt();
	void _dispatch_frame_rt(float p_time_sec, bool p_synchronize);
	Dictionary _build_perf_dict_locked() const;
	void _collect_hf_json_recursive(const String &p_dir_path, Vector<String> &r_paths) const;
	Dictionary _load_blueprint_json_file(const String &p_res_path, String &r_err) const;
	Dictionary _stamp_blueprint_to_world_internal(const String &p_blueprint_id, const Vector3 &p_pos, const Vector3 &p_rot_deg, float p_scale, const String &p_combine_op, float p_smooth_k, int p_mat_override, bool p_revert_only, bool p_record_stamp);
	double _restamp_affected_static(const String &p_blueprint_id);
	uint32_t _intern_craft_tint(const Dictionary &p_op_dict);

	// Render-thread callbacks invoked via RenderingServer::call_on_render_thread.
	void _rt_initialize(int p_width, int p_height);
	void _rt_render_frame(float p_time_sec);
	void _rt_step_frames(int p_count, float p_dt);
	void _rt_resize(int p_width, int p_height);
	void _rt_run_self_test();
	void _rt_rebuild_world();
	void _rt_clear_brushes();
	void _rt_clear_dynamic_voxels();
	void _rt_reset_profiler();
	void _rt_harvest_profiler();
	void _rt_export_json(const String &p_path);
	void _rt_export_csv(const String &p_path);
	void _rt_run_benchmark(int p_scene_mode, int p_render_mode, int p_width, int p_height, int p_warmup, int p_samples);
	void _rt_save_screenshot(const String &p_path);
	void _rt_pick_world_pos(float p_u, float p_v);
	void _rt_probe_seam_continuity();
	void _rt_stamp_blueprint_to_world();
	void _rt_analyze_silhouette_metrics(int p_body_entity_id, int p_hat_entity_id);
	void _rt_analyze_image_histogram(const Rect2 &p_roi_uv, int p_target_entity_id);
	void _rt_sample_surface_state(float p_u, float p_v);
	void _rt_get_entity_physical_state(int p_entity_id);
	void _rt_refresh_deform_stats();
	void _rt_measure_roi_frame_diff(const Array &p_roi_rects, const Array &p_entity_filters, bool p_reset_reference);
	void _rt_flush_phasetree_bakes();
	void _rt_refresh_pt_counters();
	void _rt_apply_weather_rt_texture();
	void _rt_clear_weather_rt_texture();
	void _rt_apply_ceramic_ibl_textures();
	void _rt_clear_ceramic_ibl_textures();
	void _rt_read_vis_anatomy_stats();
	void _parse_cmdline_sdf_flags();

public:
	static HFLuisaRenderer *get_singleton() { return singleton; }

	HFLuisaRenderer();
	~HFLuisaRenderer();

	bool initialize(int p_width = 1280, int p_height = 720);
	bool resize(int p_width, int p_height);
	void render_frame(float p_time_sec);
	void step_frames(int p_count, float p_dt = 0.016f);
	void shutdown();

	bool is_initialized() const { return initialized; }
	Ref<Texture2DRD> get_output_texture() const { return output_texture; }
	RID get_output_rd_rid() const { return output_rd_rid; }

	// Camera & Gate 1A legacy whitebox params
	void set_camera(float p_yaw, float p_pitch_deg, float p_dist);
	void set_camera_target(float p_x, float p_y, float p_z);
	void set_camera_fov(float p_fov_deg);
	void set_whitebox_params(float p_wetness, float p_hat_tilt_deg, bool p_stop_motion_12fps, bool p_show_normals);

	// Scene & Render Path selection (scene_mode: 0=Hero1C, 1=Stress150M, 2=Spike2 3-Cascade TS-02)
	void set_render_mode(int p_mode);
	void set_scene_mode(int p_scene_mode);
	void set_clay_params(float p_wetness, float p_dry_crack, float p_hat_tilt_deg, int p_hat_type, int p_faction_material, bool p_stop_motion_12fps);
	void set_debug_view(int p_view_mode);
	void set_debug_view_mode(int p_view_mode);
	void set_stress_brushes_enabled(bool p_enabled);
	void set_dirty_brick_budget(int p_max_bricks_per_frame);

	// PhaseTree Multiphase SDF Backend Switch, Live A/B Split-Screen & Telemetry API
	void set_sdf_backend(const Variant &p_mode);
	String get_sdf_backend() const;
	void set_phasetree_options(const Dictionary &p_opts);
	Dictionary get_phasetree_options() const;
	Dictionary get_phasetree_stats();
	double flush_phasetree_bakes();

	// Spike 1 Legacy Sculpting API
	void submit_clay_brush(const Vector3 &p_pos, float p_radius, int p_op_type = 0, float p_smooth_k = 0.14f, float p_wetness = 0.85f, float p_dry_crack = 0.0f);
	void clear_clay_brushes();
	void rebuild_world();

	// Spike 2 WorldBrickField Sculpting, Picking & Continuity Diagnostics API
	void submit_voxel_brush(const Dictionary &p_brush_dict);
	void clear_dynamic_voxels();
	Dictionary pick_world_pos(const Vector2 &p_screen_uv);
	Dictionary probe_seam_continuity();

	// Spike 3 HF-DSL v1 Pure-Code Blueprint, 4-Level Socket Scene Graph, Static Stamping & Silhouette API
	void set_world_variant(int p_variant);
	bool register_blueprint(const String &p_id, const Dictionary &p_ir_dict);
	Dictionary reload_blueprint(const String &p_id, const Dictionary &p_ir_dict);
	Dictionary load_blueprint_file(const String &p_res_path, bool p_is_reload = false);
	Dictionary load_blueprints_dir(const String &p_dir_path = String("res://assets/dsl"));
	Array poll_blueprint_hot_reload();
	Dictionary reload_all_blueprints();
	bool has_blueprint(const String &p_id) const;
	Array list_blueprint_ids() const;
	Dictionary get_blueprint_dict(const String &p_id) const;
	Dictionary get_last_reload_summary() const;
	void clear_static_stamps();
	int spawn_instance(const String &p_blueprint_id, const Vector3 &p_pos, const Vector3 &p_rot_deg = Vector3(), float p_scale = 1.0f, int p_parent_id = 0, const String &p_socket_name = String(), int p_mat_override = -1, int p_part_id = 0, float p_smin_world_k = 0.0f);
	bool remove_instance(int p_instance_id);
	void clear_instances();
	bool update_instance_transform(int p_instance_id, const Vector3 &p_pos, const Vector3 &p_rot_deg, float p_scale = 1.0f);
	bool attach_to_socket(int p_instance_id, int p_parent_id, const String &p_socket_name, const Vector3 &p_local_pos = Vector3(), const Vector3 &p_local_rot_deg = Vector3(), float p_scale = 1.0f);
	Dictionary stamp_blueprint_to_world(const String &p_blueprint_id, const Vector3 &p_pos, const Vector3 &p_rot_deg = Vector3(), float p_scale = 1.0f, const String &p_combine_op = String("smin"), float p_smooth_k = 0.14f, int p_mat_override = -1, bool p_revert_only = false);
	Dictionary analyze_silhouette_metrics(int p_body_entity_id = 0, int p_hat_entity_id = 0);
	Dictionary get_scene_stats() const;

	// Spike 4 Materials, Lights, Env Volumes, 6-Preset Atmosphere, Post-Process & Look-Dev Diagnostics API
	void set_material_desc(int p_mat_id, const Dictionary &p_desc);
	void reset_materials();
	void set_craft_tint(int p_tint_id, const Dictionary &p_desc);
	void reset_craft_tints();
	void set_vfx_arcs(const Array &p_arcs);
	void clear_vfx_arcs();
	void set_lights(const Array &p_lights);
	void set_env_volumes(const Array &p_volumes);
	void set_global_env_state(const Dictionary &p_env_dict);
	void set_atmosphere_preset(const String &p_preset_name, float p_blend_sec = 0.0f);
	void set_atmosphere_params(const Dictionary &p_atmo_dict);
	void set_post_params(const Dictionary &p_post_dict);
	void clear_post_override();
	void set_lookdev_overrides(const Dictionary &p_ld_dict);
	bool set_weather_rt_texture(const String &p_png_path, const Dictionary &p_params = Dictionary());
	void clear_weather_rt_texture();
	bool set_ceramic_ibl_textures(const String &p_env_png, const String &p_brdf_png, const String &p_aob_png, const Dictionary &p_params = Dictionary());
	void clear_ceramic_ibl_textures();
	Dictionary get_vis_anatomy_stats();
	bool capture_screenshot_png(const String &p_path);
	Dictionary analyze_image_histogram(const Rect2 &p_roi_uv = Rect2(0.0f, 0.0f, 1.0f, 1.0f), int p_target_entity_id = 0);
	Dictionary sample_surface_state(const Vector2 &p_screen_uv);

	// Spike 5 Deformation Stack, Dual-Track Clock, Debris Pool & Data-Driven Semantic Event Bus API
	void set_entity_pose_params(int p_entity_id, const Dictionary &p_pose_dict);
	void emit_semantic_event(const String &p_event_name, const Dictionary &p_payload = Dictionary());
	void load_semantic_presets(const Dictionary &p_presets_dict);
	Dictionary load_semantic_presets_file(const String &p_res_path = String("res://src/dsl/semantics/semantic_presets.json"));
	bool poll_semantic_presets_hot_reload();
	Dictionary get_semantic_presets() const;
	int spawn_debris_burst(const Dictionary &p_req_dict);
	void clear_debris();
	void clear_semantics_and_deform();
	Dictionary get_entity_physical_state(int p_entity_id);
	Dictionary get_deformation_stats();
	Dictionary get_semantic_bus_stats() const;
	Array measure_roi_frame_diff(const Array &p_roi_rects, const Array &p_entity_filters = Array(), bool p_reset_reference = false);

	// Spike 6 GPU<->GDScript Bidirectional Spatial Queries, Zero-Stall Ring & Universal Simulation Time Scale API
	void request_screen_pick(const Array &p_coords, bool p_normalized_uv = false);
	Array consume_screen_pick_results();
	void request_raycasts(const Array &p_rays);
	Array consume_raycast_results();
	void request_surface_probes(const Array &p_probes);
	Array consume_surface_probe_results();
	void request_capsule_moves(const Array &p_capsules);
	Array consume_capsule_move_results();
	void request_area_coverage(const Array &p_regions);
	Array consume_area_coverage_results();
	void submit_gameplay_brush(const Dictionary &p_brush_dict);
	void set_sim_time_scale(float p_scale);
	float get_sim_time_scale() const;
	void clear_spatial_queries();
	Dictionary get_spatial_query_stats() const;
	Dictionary project_world_to_screen(const Vector3 &p_world_pos, const Vector2 &p_screen_size = Vector2()) const;
	Dictionary project_world_to_screen_camera(const Vector3 &p_world_pos, const Vector3 &p_cam_target, float p_cam_yaw, float p_cam_pitch_deg, float p_cam_dist, const Vector2 &p_screen_size, float p_fov_deg = 0.0f) const;

	// GPU Timestamp Profiler & Benchmark API
	void reset_profiler();
	Dictionary get_stats() const;
	Dictionary get_perf_report();
	bool export_perf_json(const String &p_path);
	bool export_perf_csv(const String &p_path);
	Dictionary run_benchmark(int p_scene_mode, int p_render_mode, int p_width, int p_height, int p_warmup = 16, int p_samples = 90);
	bool save_screenshot_png(const String &p_path);

	// End-to-end automated self-test (Gate 1A + Sparse Voxel verification).
	bool run_self_test(int p_width = 256, int p_height = 256);
};

#endif // HF_LUISA_RENDERER_ENABLED
