#pragma once

#ifdef HF_LUISA_RENDERER_ENABLED

#include "hf_luisa_vulkan_config_ext.h"
#include "hf_whitebox_sdf_pipeline.h"

#include <luisa/runtime/context.h>
#include <luisa/runtime/device.h>
#include <luisa/runtime/image.h>
#include <luisa/runtime/stream.h>

#include "core/object/object.h"
#include "core/os/mutex.h"
#include "core/templates/rid.h"
#include "core/variant/dictionary.h"
#include "scene/resources/texture_rd.h"

#include <atomic>
#include <cstdint>

class RenderingDevice;

// HFLuisaRenderer is HatFactory's engine singleton owning the single-VkDevice
// LuisaCompute Vulkan 1.4 companion and the whitebox SDF rendering pipeline
// (Spike 1 Gate 1A foundation).
//
// Zero-copy output flow:
//   LuisaCompute Image<float> (VkImage, R8G8B8A8_UNORM)
//     -> HFLuisaVulkanConfigExt::after_states() -> VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
//     -> RenderingDevice::texture_create_from_extension() -> RID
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
	HFWhiteboxParams params;

	bool initialized = false;

protected:
	static void _bind_methods();

private:
	bool _ensure_device_rt();
	bool _create_or_resize_output_rt(uint32_t p_width, uint32_t p_height);
	void _destroy_output_rt();
	void _dispatch_frame_rt(float p_time_sec, bool p_synchronize);

	// Callable targets invoked on Godot's render thread via RenderingServer::call_on_render_thread.
	void _rt_initialize(int p_width, int p_height);
	void _rt_render_frame(float p_time_sec);
	void _rt_resize(int p_width, int p_height);
	void _rt_run_self_test();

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

	void set_camera(float p_yaw, float p_pitch_deg, float p_dist);
	void set_whitebox_params(float p_wetness, float p_hat_tilt_deg, bool p_stop_motion_12fps, bool p_show_normals);
	Dictionary get_stats() const;

	// End-to-end Gate 1A automated self-test:
	// initializes the shared Vulkan 1.4 device, compiles Strict-XIR whitebox SDF,
	// dispatches a frame, verifies output pixels via LC readback, and checks RD RID validity.
	bool run_self_test(int p_width = 256, int p_height = 256);
};

#endif // HF_LUISA_RENDERER_ENABLED
