#ifdef HF_LUISA_RENDERER_ENABLED

#include "hf_luisa_renderer.h"

#include "core/config/engine.h"
#include "core/error/error_macros.h"
#include "core/object/callable_mp.h"
#include "core/object/class_db.h"
#include "core/os/os.h"
#include "core/os/time.h"
#include "core/string/ustring.h"
#include "servers/rendering/rendering_context_driver.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/rendering_server.h"

#ifdef VULKAN_ENABLED
#include "drivers/vulkan/rendering_context_driver_vulkan.h"
#endif

#include <luisa/backends/ext/native_resource_ext.hpp>

#include <array>
#include <cmath>

using namespace luisa::compute;

HFLuisaRenderer *HFLuisaRenderer::singleton = nullptr;

HFLuisaRenderer::HFLuisaRenderer() {
	singleton = this;
	output_texture.instantiate();
}

HFLuisaRenderer::~HFLuisaRenderer() {
	shutdown();
	if (singleton == this) {
		singleton = nullptr;
	}
}

bool HFLuisaRenderer::_ensure_device_rt() {
	if (initialized) {
		return true;
	}

#ifndef VULKAN_ENABLED
	ERR_FAIL_V_MSG(false, "HFLuisaRenderer: requires a Vulkan-enabled Godot build.");
#else
	RenderingDevice *rd = RenderingDevice::get_singleton();
	ERR_FAIL_NULL_V_MSG(rd, false, "HFLuisaRenderer: RenderingDevice singleton is null (cannot run under --headless / dummy driver).");

	RenderingContextDriver *ctx = rd->get_context_driver();
	RenderingContextDriverVulkan *vk_ctx = dynamic_cast<RenderingContextDriverVulkan *>(ctx);
	ERR_FAIL_NULL_V_MSG(vk_ctx, false, "HFLuisaRenderer: active RenderingContextDriver is not Vulkan.");

	VkInstance vk_instance = (VkInstance)rd->get_driver_resource(RenderingDevice::DRIVER_RESOURCE_TOPMOST_OBJECT);
	VkPhysicalDevice vk_physical_device = (VkPhysicalDevice)rd->get_driver_resource(RenderingDevice::DRIVER_RESOURCE_PHYSICAL_DEVICE);
	VkDevice vk_device = (VkDevice)rd->get_driver_resource(RenderingDevice::DRIVER_RESOURCE_LOGICAL_DEVICE);

	ERR_FAIL_COND_V_MSG(vk_instance == VK_NULL_HANDLE, false, "HFLuisaRenderer: Godot VkInstance is null.");
	ERR_FAIL_COND_V_MSG(vk_physical_device == VK_NULL_HANDLE, false, "HFLuisaRenderer: Godot VkPhysicalDevice is null.");
	ERR_FAIL_COND_V_MSG(vk_device == VK_NULL_HANDLE, false, "HFLuisaRenderer: Godot VkDevice is null.");

	VkQueue vk_queue = (VkQueue)rd->get_driver_resource(RenderingDevice::DRIVER_RESOURCE_COMMAND_QUEUE, RID(), 0);
	uint32_t queue_family = (uint32_t)rd->get_driver_resource(RenderingDevice::DRIVER_RESOURCE_QUEUE_FAMILY);
	ERR_FAIL_COND_V_MSG(vk_queue == VK_NULL_HANDLE, false, "HFLuisaRenderer: Godot VkQueue is null.");

	negotiated_api_version = vk_ctx->application_api_version_get();
	if (negotiated_api_version < VK_API_VERSION_1_3) {
		ERR_FAIL_V_MSG(false, vformat("HFLuisaRenderer: Vulkan instance API version %d.%d.%d is below 1.3 (required by LuisaCompute).", VK_API_VERSION_MAJOR(negotiated_api_version), VK_API_VERSION_MINOR(negotiated_api_version), VK_API_VERSION_PATCH(negotiated_api_version)));
	}

	HFLuisaVulkanConfigExt::GodotVulkanHandles handles;
	handles.instance = vk_instance;
	handles.api_version = negotiated_api_version;
	handles.physical_device = vk_physical_device;
	handles.device = vk_device;
	handles.graphics_queue = vk_queue;
	handles.compute_queue = vk_queue;
	handles.copy_queue = vk_queue;
	handles.graphics_queue_family_index = queue_family;
	handles.compute_queue_family_index = queue_family;
	handles.copy_queue_family_index = queue_family;
	handles.synchronization2 = true;
	handles.timeline_semaphore = true;
	// Godot's RenderingDeviceDriverVulkan::_check_device_features() enables both
	// bits via VK_DEVICEFEATURE_ENABLE_IF whenever physically supported, and
	// LuisaCompute's plan_storage_image_format_features() ANDs these attestations
	// against VkPhysicalDeviceFeatures.
	handles.shader_storage_image_read_without_format = true;
	handles.shader_storage_image_write_without_format = true;

	CharString exe_dir = OS::get_singleton()->get_executable_path().get_base_dir().utf8();
	luisa_context = new Context(exe_dir.get_data());

	HFLuisaVulkanConfigExt *ext = new HFLuisaVulkanConfigExt(handles, &shared_output_state);
	DeviceConfig config;
	config.extension = luisa::unique_ptr<DeviceConfigExt>(ext);
	config.headless = true;

	luisa_device = new Device(luisa_context->create_device("vk", &config));
	luisa_stream = new Stream(luisa_device->create_stream(StreamTag::COMPUTE));

	bool compiled = whitebox_pipeline.compile(*luisa_device, &shader_compile_ms);
	ERR_FAIL_COND_V_MSG(!compiled, false, "HFLuisaRenderer: failed to compile whitebox SDF Strict-XIR shader.");

	initialized = true;
	print_line(vformat("HFLuisaRenderer: initialized single-VkDevice LuisaCompute Vulkan %d.%d.%d (Strict-XIR whitebox SDF compiled in %.1f ms).",
			VK_API_VERSION_MAJOR(negotiated_api_version),
			VK_API_VERSION_MINOR(negotiated_api_version),
			VK_API_VERSION_PATCH(negotiated_api_version),
			shader_compile_ms));
	return true;
#endif
}

void HFLuisaRenderer::_destroy_output_rt() {
	if (luisa_stream) {
		luisa_stream->synchronize();
	}
	shared_output_state.output_texture_handle.store(0u, std::memory_order_release);
	shared_output_state.output_initialized_for_godot.store(false, std::memory_order_release);

	// Destroy LC's non-owning external Texture wrapper BEFORE Godot frees the underlying VkImage.
	if (output_image) {
		delete output_image;
		output_image = nullptr;
	}

	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (rd && output_rd_rid.is_valid()) {
		if (rd->texture_is_valid(output_rd_rid)) {
			rd->free_rid(output_rd_rid);
		}
		output_rd_rid = RID();
	}

	output_width = 0u;
	output_height = 0u;
}

bool HFLuisaRenderer::_create_or_resize_output_rt(uint32_t p_width, uint32_t p_height) {
	ERR_FAIL_COND_V(!initialized || !luisa_device, false);
	p_width = MAX(p_width, 64u);
	p_height = MAX(p_height, 64u);

	if (output_image && output_rd_rid.is_valid() && output_width == p_width && output_height == p_height) {
		return true;
	}

	// Keep old RD RID and LC wrapper alive until Texture2DRD swaps onto the new RID
	// so Godot's canvas sampler never observes a freed descriptor during resize.
	if (luisa_stream) {
		luisa_stream->synchronize();
	}
	RID old_rd_rid = output_rd_rid;
	luisa::compute::Image<float> *old_image = output_image;

	RenderingDevice *rd = RenderingDevice::get_singleton();
	ERR_FAIL_NULL_V(rd, false);

	// Allocate the shared 2D RGBA8 VkImage through Godot's RenderingDevice so it carries
	// full Vulkan mutable-format metadata (UNORM + SRGB shareable views for Texture2DRD)
	// and complete VkImageUsageFlags (SAMPLED | STORAGE | TRANSFER_SRC | TRANSFER_DST).
	RenderingDevice::TextureFormat tf;
	tf.texture_type = RenderingDevice::TEXTURE_TYPE_2D;
	tf.format = RenderingDevice::DATA_FORMAT_R8G8B8A8_UNORM;
	tf.width = p_width;
	tf.height = p_height;
	tf.depth = 1;
	tf.array_layers = 1;
	tf.mipmaps = 1;
	tf.samples = RenderingDevice::TEXTURE_SAMPLES_1;
	tf.usage_bits =
			RenderingDevice::TEXTURE_USAGE_SAMPLING_BIT |
			RenderingDevice::TEXTURE_USAGE_STORAGE_BIT |
			RenderingDevice::TEXTURE_USAGE_CAN_COPY_FROM_BIT |
			RenderingDevice::TEXTURE_USAGE_CAN_COPY_TO_BIT;
	tf.shareable_formats.push_back(RenderingDevice::DATA_FORMAT_R8G8B8A8_UNORM);
	tf.shareable_formats.push_back(RenderingDevice::DATA_FORMAT_R8G8B8A8_SRGB);

	RenderingDevice::TextureView tv;
	RID new_rd_rid = rd->texture_create(tf, tv);
	if (!new_rd_rid.is_valid()) {
		ERR_FAIL_V_MSG(false, "HFLuisaRenderer: RenderingDevice::texture_create() failed.");
	}

	uint64_t native_vk_image = rd->get_driver_resource(RenderingDevice::DRIVER_RESOURCE_TEXTURE, new_rd_rid, 0);
	if (native_vk_image == 0u) {
		rd->free_rid(new_rd_rid);
		ERR_FAIL_V_MSG(false, "HFLuisaRenderer: DRIVER_RESOURCE_TEXTURE returned null VkImage.");
	}

	NativeResourceExt *native_ext = luisa_device->extension<NativeResourceExt>();
	if (!native_ext) {
		rd->free_rid(new_rd_rid);
		ERR_FAIL_V_MSG(false, "HFLuisaRenderer: LuisaCompute NativeResourceExt unavailable.");
	}

	// Import Godot's VkImage as a zero-copy non-owning LC Image<float> (VK_FORMAT_R8G8B8A8_UNORM).
	luisa::compute::Image<float> *new_image = new luisa::compute::Image<float>(
			native_ext->create_native_image<float>(
					reinterpret_cast<void *>(native_vk_image),
					p_width,
					p_height,
					PixelStorage::BYTE4,
					1u,
					nullptr));
	if (!new_image || !(*new_image)) {
		delete new_image;
		rd->free_rid(new_rd_rid);
		ERR_FAIL_V_MSG(false, "HFLuisaRenderer: NativeResourceExt::create_native_image() failed.");
	}

	output_image = new_image;
	output_rd_rid = new_rd_rid;
	output_width = p_width;
	output_height = p_height;

	// Publish handle to HFLuisaVulkanConfigExt before first dispatch so after_states()
	// transitions it cleanly to VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL for Godot.
	shared_output_state.output_initialized_for_godot.store(false, std::memory_order_release);
	shared_output_state.output_texture_handle.store(output_image->handle(), std::memory_order_release);

	// Dispatch initial whitebox frame synchronously so the image has valid pixels and
	// sits in SHADER_READ_ONLY_OPTIMAL before Godot binds/samples Texture2DRD.
	HFWhiteboxParams snap;
	{
		MutexLock lock(params_mtx);
		snap = params;
	}
	whitebox_pipeline.dispatch(*luisa_stream, *output_image, output_width, output_height, snap, true);

	if (!output_texture.is_valid()) {
		output_texture.instantiate();
	}
	output_texture->_set_texture_rd_rid(output_rd_rid);

	// Now that Texture2DRD points to the new RID, release LC's non-owning wrapper first,
	// then let Godot free the previous VkImage.
	if (old_image) {
		delete old_image;
	}
	if (old_rd_rid.is_valid() && rd->texture_is_valid(old_rd_rid)) {
		rd->free_rid(old_rd_rid);
	}
	return true;
}

void HFLuisaRenderer::_dispatch_frame_rt(float p_time_sec, bool p_synchronize) {
	if (!initialized || !luisa_stream || !output_image || output_width == 0u || output_height == 0u) {
		return;
	}
	HFWhiteboxParams snap;
	{
		MutexLock lock(params_mtx);
		params.time_sec = p_time_sec;
		snap = params;
	}
	uint64_t t0 = Time::get_singleton()->get_ticks_usec();
	whitebox_pipeline.dispatch(*luisa_stream, *output_image, output_width, output_height, snap, p_synchronize);
	uint64_t t1 = Time::get_singleton()->get_ticks_usec();
	last_dispatch_us.store(t1 - t0, std::memory_order_relaxed);
	frame_count.fetch_add(1u, std::memory_order_relaxed);
}

void HFLuisaRenderer::_rt_initialize(int p_width, int p_height) {
	bool ok = false;
	if (_ensure_device_rt()) {
		ok = _create_or_resize_output_rt(
				static_cast<uint32_t>(MAX(p_width, 64)),
				static_cast<uint32_t>(MAX(p_height, 64)));
	}
	last_op_ok.store(ok, std::memory_order_release);
}

void HFLuisaRenderer::_rt_render_frame(float p_time_sec) {
	render_pending.store(false, std::memory_order_release);
	_dispatch_frame_rt(p_time_sec, false);
}

void HFLuisaRenderer::_rt_resize(int p_width, int p_height) {
	bool ok = false;
	if (initialized) {
		ok = _create_or_resize_output_rt(
				static_cast<uint32_t>(MAX(p_width, 64)),
				static_cast<uint32_t>(MAX(p_height, 64)));
	}
	last_op_ok.store(ok, std::memory_order_release);
}

void HFLuisaRenderer::_rt_run_self_test() {
	last_op_ok.store(false, std::memory_order_release);
	_dispatch_frame_rt(0.5f, true);
	if (!output_image || !output_rd_rid.is_valid()) {
		ERR_PRINT("HFLuisaRenderer self-test: output image or RD RID invalid.");
		return;
	}
	luisa::vector<std::array<uint8_t, 4u>> host_pixels(static_cast<size_t>(output_width) * static_cast<size_t>(output_height));
	*luisa_stream << output_image->copy_to(luisa::span{ host_pixels }) << synchronize();

	uint8_t min_luma = 255u;
	uint8_t max_luma = 0u;
	uint64_t sum_alpha = 0u;
	for (const auto &px : host_pixels) {
		uint8_t luma = static_cast<uint8_t>((uint32_t(px[0]) * 77u + uint32_t(px[1]) * 150u + uint32_t(px[2]) * 29u) >> 8u);
		min_luma = MIN(min_luma, luma);
		max_luma = MAX(max_luma, luma);
		sum_alpha += px[3];
	}

	const uint64_t expected_alpha = uint64_t(host_pixels.size()) * 255ull;
	if (sum_alpha != expected_alpha) {
		ERR_PRINT(vformat("HFLuisaRenderer self-test: unexpected alpha sum (%d != %d).", sum_alpha, expected_alpha));
		return;
	}
	if (int(max_luma) - int(min_luma) < 35) {
		ERR_PRINT(vformat("HFLuisaRenderer self-test: insufficient image contrast (min=%d, max=%d).", int(min_luma), int(max_luma)));
		return;
	}

	const size_t center_idx = (size_t(output_height) / 2u) * size_t(output_width) + (size_t(output_width) / 2u);
	const auto &c = host_pixels[center_idx];
	print_line(vformat("HFLuisaRenderer self-test PASS: %dx%d Vulkan %d.%d.%d, luma=[%d..%d], centerRGBA=(%d,%d,%d,%d), compile=%.1fms.",
			int(output_width), int(output_height),
			VK_API_VERSION_MAJOR(negotiated_api_version),
			VK_API_VERSION_MINOR(negotiated_api_version),
			VK_API_VERSION_PATCH(negotiated_api_version),
			int(min_luma), int(max_luma),
			int(c[0]), int(c[1]), int(c[2]), int(c[3]),
			shader_compile_ms));
	last_op_ok.store(true, std::memory_order_release);
}

bool HFLuisaRenderer::initialize(int p_width, int p_height) {
	RenderingServer *rs = RenderingServer::get_singleton();
	ERR_FAIL_NULL_V(rs, false);

	last_op_ok.store(false, std::memory_order_release);
	if (rs->is_on_render_thread()) {
		_rt_initialize(p_width, p_height);
	} else {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_initialize).bind(p_width, p_height));
		rs->sync();
	}
	return last_op_ok.load(std::memory_order_acquire);
}

bool HFLuisaRenderer::resize(int p_width, int p_height) {
	if (!initialized) {
		return initialize(p_width, p_height);
	}
	int clamped_w = MAX(p_width, 64);
	int clamped_h = MAX(p_height, 64);
	if (static_cast<uint32_t>(clamped_w) == output_width && static_cast<uint32_t>(clamped_h) == output_height) {
		return true;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	ERR_FAIL_NULL_V(rs, false);

	last_op_ok.store(false, std::memory_order_release);
	if (rs->is_on_render_thread()) {
		_rt_resize(clamped_w, clamped_h);
	} else {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_resize).bind(clamped_w, clamped_h));
		rs->sync();
	}
	return last_op_ok.load(std::memory_order_acquire);
}

void HFLuisaRenderer::render_frame(float p_time_sec) {
	if (!initialized) {
		return;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (!rs) {
		return;
	}
	if (rs->is_on_render_thread()) {
		_dispatch_frame_rt(p_time_sec, false);
		return;
	}
	// Coalesce if a render-thread dispatch is already queued.
	bool expected = false;
	if (!render_pending.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
		return;
	}
	rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_render_frame).bind(p_time_sec));
}

void HFLuisaRenderer::shutdown() {
	if (!initialized && !output_image && !luisa_device && !luisa_context) {
		return;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs && !rs->is_on_render_thread()) {
		// Ensure all queued render-thread dispatches have completed before tearing down LC resources.
		rs->sync();
	}
	render_pending.store(false, std::memory_order_release);

	if (output_texture.is_valid()) {
		output_texture->set_texture_rd_rid(RID());
		if (rs && !rs->is_on_render_thread()) {
			rs->sync();
		}
	}

	_destroy_output_rt();
	whitebox_pipeline.release();

	if (luisa_stream) {
		luisa_stream->synchronize();
		delete luisa_stream;
		luisa_stream = nullptr;
	}
	if (luisa_device) {
		delete luisa_device;
		luisa_device = nullptr;
	}
	if (luisa_context) {
		delete luisa_context;
		luisa_context = nullptr;
	}

	initialized = false;
	negotiated_api_version = 0u;
	frame_count.store(0u, std::memory_order_relaxed);
	last_dispatch_us.store(0u, std::memory_order_relaxed);
}

void HFLuisaRenderer::set_camera(float p_yaw, float p_pitch_deg, float p_dist) {
	MutexLock lock(params_mtx);
	params.camera_yaw = p_yaw;
	params.camera_pitch_deg = CLAMP(p_pitch_deg, 10.0f, 82.0f);
	params.camera_dist = CLAMP(p_dist, 1.8f, 14.0f);
}

void HFLuisaRenderer::set_whitebox_params(float p_wetness, float p_hat_tilt_deg, bool p_stop_motion_12fps, bool p_show_normals) {
	MutexLock lock(params_mtx);
	params.wetness = CLAMP(p_wetness, 0.0f, 1.0f);
	params.hat_tilt_deg = CLAMP(p_hat_tilt_deg, -45.0f, 45.0f);
	params.stop_motion_12fps = p_stop_motion_12fps ? 1.0f : 0.0f;
	params.show_normals = p_show_normals ? 1.0f : 0.0f;
}

Dictionary HFLuisaRenderer::get_stats() const {
	Dictionary d;
	d["initialized"] = initialized;
	d["backend"] = "luisa-vk-xir";
	d["api_version"] = vformat("%d.%d.%d",
			VK_API_VERSION_MAJOR(negotiated_api_version),
			VK_API_VERSION_MINOR(negotiated_api_version),
			VK_API_VERSION_PATCH(negotiated_api_version));
	d["width"] = static_cast<int>(output_width);
	d["height"] = static_cast<int>(output_height);
	d["frame_count"] = static_cast<int64_t>(frame_count.load(std::memory_order_relaxed));
	d["shader_compile_ms"] = shader_compile_ms;
	d["last_dispatch_us"] = static_cast<int64_t>(last_dispatch_us.load(std::memory_order_relaxed));
	return d;
}

bool HFLuisaRenderer::run_self_test(int p_width, int p_height) {
	if (!initialize(p_width, p_height)) {
		ERR_PRINT("HFLuisaRenderer self-test: initialize() failed.");
		return false;
	}

	RenderingServer *rs = RenderingServer::get_singleton();
	ERR_FAIL_NULL_V(rs, false);

	last_op_ok.store(false, std::memory_order_release);
	if (rs->is_on_render_thread()) {
		_rt_run_self_test();
	} else {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_run_self_test));
		rs->sync();
	}
	return last_op_ok.load(std::memory_order_acquire);
}

void HFLuisaRenderer::_bind_methods() {
	ClassDB::bind_method(D_METHOD("initialize", "width", "height"), &HFLuisaRenderer::initialize, DEFVAL(1280), DEFVAL(720));
	ClassDB::bind_method(D_METHOD("resize", "width", "height"), &HFLuisaRenderer::resize);
	ClassDB::bind_method(D_METHOD("render_frame", "time_sec"), &HFLuisaRenderer::render_frame);
	ClassDB::bind_method(D_METHOD("shutdown"), &HFLuisaRenderer::shutdown);
	ClassDB::bind_method(D_METHOD("is_initialized"), &HFLuisaRenderer::is_initialized);
	ClassDB::bind_method(D_METHOD("get_output_texture"), &HFLuisaRenderer::get_output_texture);
	ClassDB::bind_method(D_METHOD("get_output_rd_rid"), &HFLuisaRenderer::get_output_rd_rid);
	ClassDB::bind_method(D_METHOD("set_camera", "yaw", "pitch_deg", "dist"), &HFLuisaRenderer::set_camera);
	ClassDB::bind_method(D_METHOD("set_whitebox_params", "wetness", "hat_tilt_deg", "stop_motion_12fps", "show_normals"), &HFLuisaRenderer::set_whitebox_params);
	ClassDB::bind_method(D_METHOD("get_stats"), &HFLuisaRenderer::get_stats);
	ClassDB::bind_method(D_METHOD("run_self_test", "width", "height"), &HFLuisaRenderer::run_self_test, DEFVAL(256), DEFVAL(256));
}

#endif // HF_LUISA_RENDERER_ENABLED
