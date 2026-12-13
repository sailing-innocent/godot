#pragma once

#ifdef HF_LUISA_RENDERER_ENABLED

#include "hf_gpu_profiler.h"
#include "hf_luisa_vulkan_config_ext.h"
#include "hf_sparse_voxel_pipeline.h"
#include "hf_whitebox_sdf_pipeline.h"

#include <luisa/runtime/context.h>
#include <luisa/runtime/device.h>
#include <luisa/runtime/image.h>
#include <luisa/runtime/stream.h>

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
// LuisaCompute Vulkan 1.4 companion, GPU Timestamp Profiler, and the unified
// Global Sparse Voxel SDF Pipeline (Spike 1 Gate 1A / 1B / 1C).
//
// Zero-copy output flow:
//   LuisaCompute Image<float> (VkImage, R8G8B8A8_UNORM)
//     -> HFLuisaVulkanConfigExt::after_states() -> VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
//     -> RenderingDevice::texture_create_from_extension() / texture_create() -> RID
//     -> Texture2DRD -> Godot 2D TextureRect + native Control HUD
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
	Dictionary benchmark_result_cache;

	bool initialized = false;

protected:
	static void _bind_methods();

private:
	bool _ensure_device_rt();
	bool _create_or_resize_output_rt(uint32_t p_width, uint32_t p_height);
	void _destroy_output_rt();
	void _dispatch_frame_rt(float p_time_sec, bool p_synchronize);
	Dictionary _build_perf_dict_locked() const;

	// Callable targets invoked on Godot's render thread via RenderingServer::call_on_render_thread.
	void _rt_initialize(int p_width, int p_height);
	void _rt_render_frame(float p_time_sec);
	void _rt_resize(int p_width, int p_height);
	void _rt_run_self_test();
	void _rt_rebuild_world();
	void _rt_clear_brushes();
	void _rt_reset_profiler();
	void _rt_harvest_profiler();
	void _rt_export_json(const String &p_path);
	void _rt_export_csv(const String &p_path);
	void _rt_run_benchmark(int p_scene_mode, int p_render_mode, int p_width, int p_height, int p_warmup, int p_samples);
	void _rt_save_screenshot(const String &p_path);

public:
	static HFLuisaRenderer *get_singleton() { return singleton; }

	HFLuisaRenderer();
	~HFLuisaRenderer();

	bool initialize(int p_width = 1280, int p_height = 720);
	bool resize(int p_width, int p_height);
	void render_frame(float p_time_sec);
	void shutdown();

	bool is_initialized() const { return initialized; }
	Ref<Texture2DRD> get_output_texture() const { return output_texture; }
	RID get_output_rd_rid() const { return output_rd_rid; }

	// Camera & Gate 1A legacy whitebox params
	void set_camera(float p_yaw, float p_pitch_deg, float p_dist);
	void set_camera_target(float p_x, float p_y, float p_z);
	void set_whitebox_params(float p_wetness, float p_hat_tilt_deg, bool p_stop_motion_12fps, bool p_show_normals);

	// Spike 1 Gate 1B / 1C sparse voxel & pure-code DSL clay controls
	void set_render_mode(int p_mode);
	void set_scene_mode(int p_scene_mode);
	void set_clay_params(float p_wetness, float p_dry_crack, float p_hat_tilt_deg, int p_hat_type, int p_faction_material, bool p_stop_motion_12fps);
	void set_debug_view(int p_view_mode);
	void set_stress_brushes_enabled(bool p_enabled);
	void submit_clay_brush(const Vector3 &p_pos, float p_radius, int p_op_type = 0, float p_smooth_k = 0.14f, float p_wetness = 0.85f, float p_dry_crack = 0.0f);
	void clear_clay_brushes();
	void rebuild_world();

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
