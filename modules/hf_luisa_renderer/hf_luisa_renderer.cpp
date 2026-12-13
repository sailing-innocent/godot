#ifdef HF_LUISA_RENDERER_ENABLED

#include "hf_luisa_renderer.h"

#include "core/config/engine.h"
#include "core/error/error_macros.h"
#include "core/io/image.h"
#include "core/object/callable_mp.h"
#include "core/object/class_db.h"
#include "core/os/os.h"
#include "core/os/time.h"
#include "core/string/ustring.h"
#include "core/variant/array.h"
#include "servers/rendering/rendering_context_driver.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/rendering_server.h"

#ifdef VULKAN_ENABLED
#include "drivers/vulkan/rendering_context_driver_vulkan.h"
#endif

#include <luisa/backends/ext/native_resource_ext.hpp>

#include <array>
#include <cmath>
#include <cstring>

using namespace luisa::compute;

namespace {

static Command *hf_profiler_begin_cb(void *p_user, uint32_t p_slot, uint64_t p_dep_buf, size_t p_dep_buf_size, uint64_t p_dep_tex) {
	HFGpuProfiler *prof = static_cast<HFGpuProfiler *>(p_user);
	if (!prof || !prof->is_valid()) {
		return nullptr;
	}
	return prof->cmd_reset_and_begin(p_slot, p_dep_buf, p_dep_buf_size, p_dep_tex).release();
}

static Command *hf_profiler_mark_cb(void *p_user, uint32_t p_slot, uint32_t p_mark, uint64_t p_dep_buf, size_t p_dep_buf_size, uint64_t p_dep_tex) {
	HFGpuProfiler *prof = static_cast<HFGpuProfiler *>(p_user);
	if (!prof || !prof->is_valid()) {
		return nullptr;
	}
	return prof->cmd_write_mark(p_slot, static_cast<HFGpuProfiler::TimestampMark>(p_mark), p_dep_buf, p_dep_buf_size, p_dep_tex).release();
}

static Dictionary stat_summary_to_dict(const HFGpuProfiler::StatSummary &s) {
	Dictionary d;
	d["avg"] = s.avg;
	d["min"] = s.min_val;
	d["p50"] = s.p50;
	d["p95"] = s.p95;
	d["p99"] = s.p99;
	d["max"] = s.max_val;
	return d;
}

static uint32_t parse_brush_shape(const Variant &v) {
	if (v.get_type() == Variant::STRING || v.get_type() == Variant::STRING_NAME) {
		String s = String(v).to_lower();
		if (s == "capsule") {
			return hf::HF_VBRUSH_SHAPE_CAPSULE;
		}
		if (s == "cone") {
			return hf::HF_VBRUSH_SHAPE_CONE;
		}
		if (s == "noise_blob" || s == "noise" || s == "blob") {
			return hf::HF_VBRUSH_SHAPE_NOISE_BLOB;
		}
		return hf::HF_VBRUSH_SHAPE_SPHERE;
	}
	return static_cast<uint32_t>(CLAMP(int(v), 0, 3));
}

static uint32_t parse_brush_op(const Variant &v) {
	if (v.get_type() == Variant::STRING || v.get_type() == Variant::STRING_NAME) {
		String s = String(v).to_lower();
		if (s == "add") {
			return hf::HF_VBRUSH_OP_ADD;
		}
		if (s == "sub" || s == "carve") {
			return hf::HF_VBRUSH_OP_SUB;
		}
		if (s == "smin" || s == "mud") {
			return hf::HF_VBRUSH_OP_SMIN;
		}
		if (s == "paint" || s == "primer") {
			return hf::HF_VBRUSH_OP_PAINT;
		}
		if (s == "wet") {
			return hf::HF_VBRUSH_OP_WET;
		}
		if (s == "heat" || s == "fire") {
			return hf::HF_VBRUSH_OP_HEAT;
		}
		if (s == "freeze" || s == "snow") {
			return hf::HF_VBRUSH_OP_FREEZE;
		}
		if (s == "water") {
			return hf::HF_VBRUSH_OP_WATER;
		}
		if (s == "revert") {
			return hf::HF_VBRUSH_OP_REVERT;
		}
		return hf::HF_VBRUSH_OP_SMIN;
	}
	return static_cast<uint32_t>(CLAMP(int(v), 0, 8));
}

} // namespace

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

	gpu_profiler.initialize(vk_physical_device, vk_device, queue_family);

	uint32_t init_scene_mode = 0u;
	{
		MutexLock lock(params_mtx);
		init_scene_mode = sparse_params.scene_mode;
	}
	shader_compile_ms = 0.0;
	initialized = true;

	if (!_ensure_active_pipeline_rt(init_scene_mode)) {
		initialized = false;
		ERR_FAIL_V_MSG(false, "HFLuisaRenderer: failed to initialize active Strict-XIR pipeline.");
	}

	print_line(vformat("HFLuisaRenderer: initialized single-VkDevice LuisaCompute Vulkan %d.%d.%d (GPU=%s, pipeline=%s, Strict-XIR compiled in %.1f ms).",
			VK_API_VERSION_MAJOR(negotiated_api_version),
			VK_API_VERSION_MINOR(negotiated_api_version),
			VK_API_VERSION_PATCH(negotiated_api_version),
			String::utf8(gpu_profiler.get_gpu_name().c_str()),
			spike2_active ? "Spike2-3Cascade-GBuffer (322M voxels)" : "Spike1-DualPath (151M voxels)",
			shader_compile_ms));
	return true;
#endif
}

bool HFLuisaRenderer::_ensure_active_pipeline_rt(uint32_t p_scene_mode) {
	if (!luisa_device || !luisa_stream) {
		return false;
	}
	const bool want_s2 = (p_scene_mode == 2u);
	if (want_s2) {
		if (sparse_pipeline.is_ready()) {
			luisa_stream->synchronize();
			sparse_pipeline.release();
		}
		if (!voxel_field.is_ready()) {
			double c1 = 0.0;
			if (!voxel_field.initialize(*luisa_device, *luisa_stream, &c1)) {
				return false;
			}
			shader_compile_ms += c1;
		}
		if (!gbuffer_pipeline.is_ready()) {
			double c2 = 0.0;
			if (!gbuffer_pipeline.initialize(*luisa_device, &c2)) {
				return false;
			}
			shader_compile_ms += c2;
		}
		if (output_width > 0u && output_height > 0u) {
			if (!gbuffer_pipeline.ensure_screen_targets(*luisa_device, output_width, output_height)) {
				return false;
			}
		}
		spike2_active = true;
		return true;
	}

	// Spike 1 legacy compatibility mode (scene_mode == 0 or 1)
	if (gbuffer_pipeline.is_ready() || voxel_field.is_ready()) {
		luisa_stream->synchronize();
		gbuffer_pipeline.release();
		voxel_field.release();
	}
	if (!sparse_pipeline.is_ready()) {
		double c1 = 0.0;
		if (!sparse_pipeline.initialize(*luisa_device, *luisa_stream, &c1)) {
			return false;
		}
		shader_compile_ms += c1;
	}
	if (!whitebox_pipeline.is_compiled()) {
		double c2 = 0.0;
		if (!whitebox_pipeline.compile(*luisa_device, &c2)) {
			return false;
		}
		shader_compile_ms += c2;
	}
	if (output_width > 0u && output_height > 0u) {
		if (!sparse_pipeline.ensure_screen_targets(*luisa_device, output_width, output_height)) {
			return false;
		}
	}
	spike2_active = false;
	return true;
}

void HFLuisaRenderer::_destroy_output_rt() {
	if (luisa_stream) {
		luisa_stream->synchronize();
	}
	shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
	shared_output_state.output_texture_handle.store(0u, std::memory_order_release);
	shared_output_state.output_initialized_for_godot.store(false, std::memory_order_release);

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

	if (luisa_stream) {
		luisa_stream->synchronize();
	}
	RID old_rd_rid = output_rd_rid;
	luisa::compute::Image<float> *old_image = output_image;

	RenderingDevice *rd = RenderingDevice::get_singleton();
	ERR_FAIL_NULL_V(rd, false);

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

	bool targets_ok = spike2_active
			? gbuffer_pipeline.ensure_screen_targets(*luisa_device, p_width, p_height)
			: sparse_pipeline.ensure_screen_targets(*luisa_device, p_width, p_height);
	if (!targets_ok) {
		delete new_image;
		rd->free_rid(new_rd_rid);
		ERR_FAIL_V_MSG(false, "HFLuisaRenderer: failed to allocate screen G-Buffer targets.");
	}

	output_image = new_image;
	output_rd_rid = new_rd_rid;
	output_width = p_width;
	output_height = p_height;

	shared_output_state.output_initialized_for_godot.store(false, std::memory_order_release);
	shared_output_state.output_texture_handle.store(output_image->handle(), std::memory_order_release);

	_dispatch_frame_rt(0.0f, true);

	if (!output_texture.is_valid()) {
		output_texture.instantiate();
	}
	output_texture->_set_texture_rd_rid(output_rd_rid);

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
	HFSparseVoxelParams s_snap;
	HFWhiteboxParams w_snap;
	hf::HFSpike2Params s2_snap;
	{
		MutexLock lock(params_mtx);
		sparse_params.time_sec = p_time_sec;
		whitebox_params.time_sec = p_time_sec;
		spike2_params.time_sec = p_time_sec;
		s_snap = sparse_params;
		w_snap = whitebox_params;
		s2_snap = spike2_params;
	}

	if (!_ensure_active_pipeline_rt(s_snap.scene_mode)) {
		return;
	}

	const uint64_t f_idx = frame_count.load(std::memory_order_relaxed);
	uint64_t t0 = Time::get_singleton()->get_ticks_usec();

	if (spike2_active) {
		// Ensure 3-cascade static world builds BEFORE enabling output_write_pass_active!
		shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
		voxel_field.ensure_world_ready(*luisa_stream, s2_snap);

		HFS2MarkerHooks markers = {};
		const HFS2MarkerHooks *marker_ptr = nullptr;
		if (gpu_profiler.is_valid()) {
			hf::HFWorldFieldStats ws = voxel_field.get_stats();
			HFGpuProfiler::FrameMetadata meta;
			meta.frame_index = f_idx;
			meta.width = output_width;
			meta.height = output_height;
			meta.render_mode = HF_RENDER_SPARSE_RAYMARCH;
			meta.scene_mode = 2u;
			meta.active_bricks = ws.active_bricks_total;
			meta.dirty_bricks = ws.dirty_bricks_last;
			meta.visible_bricks = ws.active_bricks_total;
			meta.vram_total_mb = ws.vram_total_mb + gbuffer_pipeline.get_vram_gbuffer_mb();
			markers.user = &gpu_profiler;
			markers.slot = gpu_profiler.begin_frame(meta);
			markers.begin_cmd = &hf_profiler_begin_cb;
			markers.mark_cmd = &hf_profiler_mark_cb;
			marker_ptr = &markers;
		}
		shared_output_state.output_write_pass_active.store(true, std::memory_order_release);
		gbuffer_pipeline.dispatch_frame(
				*luisa_stream,
				voxel_field,
				*output_image,
				output_width,
				output_height,
				s2_snap,
				f_idx,
				marker_ptr,
				p_synchronize);
		shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
		if (p_synchronize && gpu_profiler.is_valid()) {
			gpu_profiler.harvest_ready(true);
		}
	} else if (s_snap.render_mode == HF_RENDER_WHITEBOX_FALLBACK) {
		shared_output_state.output_write_pass_active.store(true, std::memory_order_release);
		whitebox_pipeline.dispatch(*luisa_stream, *output_image, output_width, output_height, w_snap, p_synchronize);
		shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
	} else {
		shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
		sparse_pipeline.ensure_world_ready(*luisa_stream, s_snap);

		HFPassMarkerHooks markers = {};
		const HFPassMarkerHooks *marker_ptr = nullptr;
		if (gpu_profiler.is_valid()) {
			HFSparseVoxelStats vstats = sparse_pipeline.get_stats();
			HFGpuProfiler::FrameMetadata meta;
			meta.frame_index = f_idx;
			meta.width = output_width;
			meta.height = output_height;
			meta.render_mode = s_snap.render_mode;
			meta.scene_mode = s_snap.scene_mode;
			meta.active_bricks = vstats.active_bricks;
			meta.dirty_bricks = vstats.dirty_bricks_last;
			meta.visible_bricks = vstats.visible_bricks_last;
			meta.vram_total_mb = vstats.vram_total_mb;
			markers.user = &gpu_profiler;
			markers.slot = gpu_profiler.begin_frame(meta);
			markers.begin_cmd = &hf_profiler_begin_cb;
			markers.mark_cmd = &hf_profiler_mark_cb;
			marker_ptr = &markers;
		}
		shared_output_state.output_write_pass_active.store(true, std::memory_order_release);
		sparse_pipeline.dispatch_frame(
				*luisa_stream,
				*output_image,
				output_width,
				output_height,
				s_snap,
				f_idx,
				marker_ptr,
				p_synchronize);
		shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
		if (p_synchronize && gpu_profiler.is_valid()) {
			gpu_profiler.harvest_ready(true);
		}
	}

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

void HFLuisaRenderer::_rt_step_frames(int p_count, float p_dt) {
	if (!initialized || !luisa_stream) {
		return;
	}
	float t = 0.0f;
	{
		MutexLock lock(params_mtx);
		t = spike2_active ? spike2_params.time_sec : sparse_params.time_sec;
	}
	int n = MAX(p_count, 1);
	for (int i = 0; i < n; ++i) {
		t += p_dt;
		_dispatch_frame_rt(t, false);
	}
	luisa_stream->synchronize();
	if (spike2_active) {
		voxel_field.refresh_gpu_counters(*luisa_stream);
	} else {
		sparse_pipeline.refresh_gpu_counters(*luisa_stream);
	}
	gpu_profiler.harvest_ready(true);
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

void HFLuisaRenderer::_rt_rebuild_world() {
	if (!initialized || !luisa_stream) {
		return;
	}
	HFSparseVoxelParams snap;
	hf::HFSpike2Params s2_snap;
	{
		MutexLock lock(params_mtx);
		snap = sparse_params;
		s2_snap = spike2_params;
	}
	if (!_ensure_active_pipeline_rt(snap.scene_mode)) {
		return;
	}
	shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
	if (spike2_active) {
		voxel_field.rebuild_world(*luisa_stream, s2_snap);
	} else {
		sparse_pipeline.rebuild_world(*luisa_stream, snap.scene_mode, snap);
	}
}

void HFLuisaRenderer::_rt_clear_brushes() {
	if (!initialized || !luisa_stream) {
		return;
	}
	if (spike2_active) {
		_rt_clear_dynamic_voxels();
		return;
	}
	sparse_pipeline.clear_persistent_brushes();
	HFSparseVoxelParams snap;
	{
		MutexLock lock(params_mtx);
		snap = sparse_params;
	}
	shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
	sparse_pipeline.rebuild_world(*luisa_stream, snap.scene_mode, snap);
}

void HFLuisaRenderer::_rt_clear_dynamic_voxels() {
	if (!initialized || !luisa_stream) {
		return;
	}
	hf::HFSpike2Params s2_snap;
	{
		MutexLock lock(params_mtx);
		s2_snap = spike2_params;
	}
	shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
	if (voxel_field.is_ready()) {
		voxel_field.clear_dynamic_voxels(*luisa_stream, s2_snap);
	}
}

void HFLuisaRenderer::_rt_reset_profiler() {
	if (luisa_stream) {
		luisa_stream->synchronize();
	}
	gpu_profiler.harvest_ready(true);
	gpu_profiler.clear_history();
}

void HFLuisaRenderer::_rt_harvest_profiler() {
	if (luisa_stream) {
		luisa_stream->synchronize();
		if (spike2_active && voxel_field.is_ready()) {
			voxel_field.refresh_gpu_counters(*luisa_stream);
		} else if (sparse_pipeline.is_ready()) {
			sparse_pipeline.refresh_gpu_counters(*luisa_stream);
		}
	}
	gpu_profiler.harvest_ready(true);
}

void HFLuisaRenderer::_rt_export_json(const String &p_path) {
	_rt_harvest_profiler();
	HFGpuProfiler::ExportExtraInfo extra;
	if (spike2_active && voxel_field.is_ready()) {
		hf::HFWorldFieldStats ws = voxel_field.get_stats();
		uint32_t gb_mb = gbuffer_pipeline.get_vram_gbuffer_mb();
		extra.spike_id = "spike-02";
		extra.scene_id = "ts_02_sparse_voxel_sandbox";
		extra.logical_voxels = ws.logical_voxels;
		extra.logical_bricks = ws.logical_bricks;
		extra.pool_capacity = ws.pool_capacity;
		extra.active_bricks = ws.active_bricks_total;
		extra.active_bricks_c0 = ws.active_bricks_cascade[0];
		extra.active_bricks_c1 = ws.active_bricks_cascade[1];
		extra.active_bricks_c2 = ws.active_bricks_cascade[2];
		extra.free_bricks = ws.free_bricks;
		extra.deferred_dirty_bricks = ws.deferred_dirty_bricks;
		extra.reclaimed_bricks_total = ws.reclaimed_bricks_total;
		extra.vram_brick_pool_mb = ws.vram_sdf_atlas_mb + ws.vram_attr_atlas_mb + ws.vram_index_queues_mb;
		extra.vram_gbuffer_mb = gb_mb;
		extra.vram_splat_mb = 0u;
		extra.vram_total_mb = extra.vram_brick_pool_mb + gb_mb;
	} else {
		HFSparseVoxelStats vs = sparse_pipeline.get_stats();
		extra.spike_id = "spike-01";
		extra.logical_voxels = vs.logical_voxels;
		extra.logical_bricks = vs.logical_bricks;
		extra.pool_capacity = vs.pool_capacity;
		extra.active_bricks = vs.active_bricks;
		extra.vram_brick_pool_mb = vs.vram_brick_pool_mb;
		extra.vram_gbuffer_mb = vs.vram_gbuffer_mb;
		extra.vram_splat_mb = vs.vram_splat_mb;
		extra.vram_total_mb = vs.vram_total_mb;
	}
	CharString utf8 = p_path.utf8();
	bool ok = gpu_profiler.export_json(std::string(utf8.get_data()), extra);
	last_op_ok.store(ok, std::memory_order_release);
}

void HFLuisaRenderer::_rt_export_csv(const String &p_path) {
	if (luisa_stream) {
		luisa_stream->synchronize();
	}
	gpu_profiler.harvest_ready(true);
	CharString utf8 = p_path.utf8();
	bool ok = gpu_profiler.export_csv(std::string(utf8.get_data()));
	last_op_ok.store(ok, std::memory_order_release);
}

void HFLuisaRenderer::_rt_run_benchmark(int p_scene_mode, int p_render_mode, int p_width, int p_height, int p_warmup, int p_samples) {
	last_op_ok.store(false, std::memory_order_release);
	if (!initialized || !luisa_stream) {
		return;
	}
	uint32_t clamped_scene = static_cast<uint32_t>(CLAMP(p_scene_mode, 0, 2));
	{
		MutexLock lock(params_mtx);
		sparse_params.scene_mode = clamped_scene;
		sparse_params.render_mode = static_cast<uint32_t>(CLAMP(p_render_mode, 0, 3));
		if (clamped_scene == HF_SCENE_STRESS_150M) {
			sparse_params.camera_dist = 18.5f;
			sparse_params.camera_pitch_deg = 42.0f;
			sparse_params.camera_target_x = 0.0f;
			sparse_params.camera_target_y = 1.6f;
			sparse_params.camera_target_z = 0.0f;
		} else if (clamped_scene == HF_SCENE_HERO_GATE1C) {
			sparse_params.camera_dist = 4.8f;
			sparse_params.camera_pitch_deg = 55.0f;
			sparse_params.camera_target_x = 0.0f;
			sparse_params.camera_target_y = 0.75f;
			sparse_params.camera_target_z = 0.0f;
		}
	}

	if (!_ensure_active_pipeline_rt(clamped_scene)) {
		return;
	}

	uint32_t w = static_cast<uint32_t>(MAX(p_width, 64));
	uint32_t h = static_cast<uint32_t>(MAX(p_height, 64));
	if (!_create_or_resize_output_rt(w, h)) {
		return;
	}

	shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
	if (spike2_active) {
		hf::HFSpike2Params s2_snap;
		{
			MutexLock lock(params_mtx);
			s2_snap = spike2_params;
		}
		voxel_field.ensure_world_ready(*luisa_stream, s2_snap);
	} else {
		HFSparseVoxelParams snap;
		{
			MutexLock lock(params_mtx);
			snap = sparse_params;
		}
		sparse_pipeline.rebuild_world(*luisa_stream, snap.scene_mode, snap);
	}

	gpu_profiler.harvest_ready(true);
	gpu_profiler.clear_history();

	const int warmup = MAX(p_warmup, 4);
	const int samples = MAX(p_samples, 16);
	float t = 0.0f;
	for (int i = 0; i < warmup; ++i) {
		t += 0.016f;
		_dispatch_frame_rt(t, false);
	}
	luisa_stream->synchronize();
	gpu_profiler.harvest_ready(true);
	gpu_profiler.clear_history();

	for (int i = 0; i < samples; ++i) {
		t += 0.016f;
		_dispatch_frame_rt(t, false);
	}
	luisa_stream->synchronize();
	if (spike2_active) {
		voxel_field.refresh_gpu_counters(*luisa_stream);
	} else {
		sparse_pipeline.refresh_gpu_counters(*luisa_stream);
	}
	gpu_profiler.harvest_ready(true);

	{
		MutexLock lock(params_mtx);
		benchmark_result_cache = _build_perf_dict_locked();
	}
	last_op_ok.store(true, std::memory_order_release);
}

void HFLuisaRenderer::_rt_save_screenshot(const String &p_path) {
	last_op_ok.store(false, std::memory_order_release);
	if (!initialized || !luisa_stream || !output_image || output_width == 0u || output_height == 0u) {
		return;
	}
	luisa_stream->synchronize();
	const size_t byte_count = size_t(output_width) * size_t(output_height) * 4u;
	Vector<uint8_t> buf;
	buf.resize(static_cast<int64_t>(byte_count));
	shared_output_state.output_write_pass_active.store(true, std::memory_order_release);
	*luisa_stream << output_image->copy_to(buf.ptrw()) << synchronize();
	shared_output_state.output_write_pass_active.store(false, std::memory_order_release);

	Ref<::Image> img = ::Image::create_from_data(int(output_width), int(output_height), false, ::Image::FORMAT_RGBA8, buf);
	if (img.is_valid()) {
		Error err = img->save_png(p_path);
		last_op_ok.store(err == OK, std::memory_order_release);
	}
}

void HFLuisaRenderer::_rt_pick_world_pos(float p_u, float p_v) {
	Dictionary out;
	out["hit"] = false;
	if (initialized && luisa_stream && spike2_active && gbuffer_pipeline.is_ready()) {
		hf::HFSpike2Params s2_snap;
		{
			MutexLock lock(params_mtx);
			s2_snap = spike2_params;
		}
		shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
		hf::HFPickResult r = gbuffer_pipeline.pick_screen_uv(*luisa_stream, p_u, p_v, s2_snap);
		out["hit"] = r.hit;
		out["depth"] = r.depth;
		out["pos"] = Vector3(r.px, r.py, r.pz);
		out["normal"] = Vector3(r.nx, r.ny, r.nz);
		out["cascade"] = static_cast<int>(r.cascade_id);
		out["mat_id"] = static_cast<int>(r.mat_id);
		out["entity_id"] = static_cast<int>(r.entity_id);
		out["part_id"] = static_cast<int>(r.part_id);
	}
	MutexLock lock(params_mtx);
	pick_result_cache = out;
}

void HFLuisaRenderer::_rt_probe_seam_continuity() {
	Dictionary out;
	if (initialized && luisa_stream && spike2_active && gbuffer_pipeline.is_ready()) {
		hf::HFSpike2Params s2_snap;
		{
			MutexLock lock(params_mtx);
			s2_snap = spike2_params;
		}
		shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
		hf::HFSeamContinuityReport rep = gbuffer_pipeline.probe_seam_continuity(*luisa_stream, s2_snap);
		out["brick_boundary_pairs"] = static_cast<int>(rep.brick_boundary_pairs);
		out["brick_seam_violations"] = static_cast<int>(rep.brick_seam_violations);
		out["brick_max_normal_angle_deg"] = rep.brick_max_normal_angle_deg;
		out["brick_p95_normal_angle_deg"] = rep.brick_p95_normal_angle_deg;
		out["cascade_boundary_pairs"] = static_cast<int>(rep.cascade_boundary_pairs);
		out["cascade_hole_count"] = static_cast<int>(rep.cascade_hole_count);
		out["cascade_max_normal_angle_deg"] = rep.cascade_max_normal_angle_deg;
		out["cascade_max_depth_jump_m"] = rep.cascade_max_depth_jump_m;
	}
	MutexLock lock(params_mtx);
	seam_result_cache = out;
}

void HFLuisaRenderer::_rt_run_self_test() {
	last_op_ok.store(false, std::memory_order_release);
	_dispatch_frame_rt(0.5f, true);
	if (!output_image || !output_rd_rid.is_valid()) {
		ERR_PRINT("HFLuisaRenderer self-test: output image or RD RID invalid.");
		return;
	}
	if (spike2_active) {
		voxel_field.refresh_gpu_counters(*luisa_stream);
	} else {
		sparse_pipeline.refresh_gpu_counters(*luisa_stream);
	}

	luisa::vector<std::array<uint8_t, 4u>> host_pixels(static_cast<size_t>(output_width) * static_cast<size_t>(output_height));
	shared_output_state.output_write_pass_active.store(true, std::memory_order_release);
	*luisa_stream << output_image->copy_to(luisa::span{ host_pixels }) << synchronize();
	shared_output_state.output_write_pass_active.store(false, std::memory_order_release);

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

	uint32_t active_b = 0u;
	uint32_t pool_cap = 0u;
	uint64_t log_vox = 0u;
	uint32_t vram_mb = 0u;
	if (spike2_active) {
		hf::HFWorldFieldStats ws = voxel_field.get_stats();
		active_b = ws.active_bricks_total;
		pool_cap = ws.pool_capacity;
		log_vox = ws.logical_voxels;
		vram_mb = ws.vram_total_mb + gbuffer_pipeline.get_vram_gbuffer_mb();
	} else {
		HFSparseVoxelStats vs = sparse_pipeline.get_stats();
		active_b = vs.active_bricks;
		pool_cap = vs.pool_capacity;
		log_vox = vs.logical_voxels;
		vram_mb = vs.vram_total_mb;
	}

	const size_t center_idx = (size_t(output_height) / 2u) * size_t(output_width) + (size_t(output_width) / 2u);
	const auto &c = host_pixels[center_idx];
	print_line(vformat("HFLuisaRenderer self-test PASS: %dx%d Vulkan %d.%d.%d, active_bricks=%d/%d (logical=%dM voxels, vram=%dMB), luma=[%d..%d], centerRGBA=(%d,%d,%d,%d), compile=%.1fms.",
			int(output_width), int(output_height),
			VK_API_VERSION_MAJOR(negotiated_api_version),
			VK_API_VERSION_MINOR(negotiated_api_version),
			VK_API_VERSION_PATCH(negotiated_api_version),
			int(active_b), int(pool_cap),
			int(log_vox / 1000000ull),
			int(vram_mb),
			int(min_luma), int(max_luma),
			int(c[0]), int(c[1]), int(c[2]), int(c[3]),
			shader_compile_ms));
	last_op_ok.store(true, std::memory_order_release);
}

Dictionary HFLuisaRenderer::_build_perf_dict_locked() const {
	HFGpuProfiler::AggregatedReport r = gpu_profiler.build_report();
	Dictionary d;
	d["gpu_name"] = String::utf8(r.gpu_name.c_str());
	d["width"] = static_cast<int>(output_width);
	d["height"] = static_cast<int>(output_height);
	d["render_mode"] = static_cast<int>(sparse_params.render_mode);
	d["scene_mode"] = static_cast<int>(sparse_params.scene_mode);
	d["frames_sampled"] = static_cast<int>(r.frames_sampled);

	if (spike2_active && voxel_field.is_ready()) {
		hf::HFWorldFieldStats ws = voxel_field.get_stats();
		uint32_t gb_mb = gbuffer_pipeline.get_vram_gbuffer_mb();
		uint32_t pool_mb = ws.vram_sdf_atlas_mb + ws.vram_attr_atlas_mb + ws.vram_index_queues_mb;
		double sparse_ratio = (ws.logical_bricks > 0u) ? (double(ws.active_bricks_total) / double(ws.logical_bricks)) : 0.0;

		d["logical_voxels"] = static_cast<int64_t>(ws.logical_voxels);
		d["logical_bricks"] = static_cast<int>(ws.logical_bricks);
		d["pool_capacity"] = static_cast<int>(ws.pool_capacity);
		d["active_bricks"] = static_cast<int>(ws.active_bricks_total);
		d["active_bricks_c0"] = static_cast<int>(ws.active_bricks_cascade[0]);
		d["active_bricks_c1"] = static_cast<int>(ws.active_bricks_cascade[1]);
		d["active_bricks_c2"] = static_cast<int>(ws.active_bricks_cascade[2]);
		d["free_bricks"] = static_cast<int>(ws.free_bricks);
		d["sparse_ratio"] = sparse_ratio;
		d["dirty_bricks_last"] = static_cast<int>(ws.dirty_bricks_last);
		d["deferred_dirty_bricks"] = static_cast<int>(ws.deferred_dirty_bricks);
		d["reclaimed_bricks_total"] = static_cast<int>(ws.reclaimed_bricks_total);
		d["allocated_bricks_total"] = static_cast<int>(ws.allocated_bricks_total);
		d["visible_bricks_last"] = static_cast<int>(ws.active_bricks_total);
		d["vram_sdf_atlas_mb"] = static_cast<int>(ws.vram_sdf_atlas_mb);
		d["vram_attr_atlas_mb"] = static_cast<int>(ws.vram_attr_atlas_mb);
		d["vram_brick_pool_mb"] = static_cast<int>(pool_mb);
		d["vram_gbuffer_mb"] = static_cast<int>(gb_mb);
		d["vram_splat_mb"] = 0;
		d["vram_total_mb"] = static_cast<int>(pool_mb + gb_mb);
	} else {
		HFSparseVoxelStats vs = sparse_pipeline.get_stats();
		d["logical_voxels"] = static_cast<int64_t>(vs.logical_voxels);
		d["logical_bricks"] = static_cast<int>(vs.logical_bricks);
		d["pool_capacity"] = static_cast<int>(vs.pool_capacity);
		d["active_bricks"] = static_cast<int>(vs.active_bricks);
		d["dirty_bricks_last"] = static_cast<int>(vs.dirty_bricks_last);
		d["visible_bricks_last"] = static_cast<int>(vs.visible_bricks_last);
		d["vram_brick_pool_mb"] = static_cast<int>(vs.vram_brick_pool_mb);
		d["vram_gbuffer_mb"] = static_cast<int>(vs.vram_gbuffer_mb);
		d["vram_splat_mb"] = static_cast<int>(vs.vram_splat_mb);
		d["vram_total_mb"] = static_cast<int>(vs.vram_total_mb);
	}

	d["frame_ms"] = stat_summary_to_dict(r.total_gpu_ms);
	d["dirty_brick_rebuild_ms"] = stat_summary_to_dict(r.dirty_brick_rebuild_ms);
	d["primary_prep_ms"] = stat_summary_to_dict(r.primary_prep_ms);
	d["primary_core_ms"] = stat_summary_to_dict(r.primary_core_ms);
	d["primary_resolve_ms"] = stat_summary_to_dict(r.primary_resolve_ms);
	d["primary_visibility_ms"] = stat_summary_to_dict(r.primary_visibility_ms);
	d["base_shading_ms"] = stat_summary_to_dict(r.base_shading_ms);
	d["debug_present_ms"] = stat_summary_to_dict(r.debug_present_ms);
	d["shading_present_ms"] = stat_summary_to_dict(r.shading_present_ms);
	d["latest_gpu_ms"] = r.latest.total_gpu_ms;
	d["latest_dirty_ms"] = r.latest.dirty_brick_rebuild_ms;
	d["latest_primary_ms"] = r.latest.primary_visibility_ms;
	d["latest_base_shading_ms"] = r.latest.base_shading_ms;
	d["latest_present_ms"] = r.latest.debug_present_ms;
	d["latest_shading_ms"] = r.latest.shading_present_ms;
	d["rtx3060_1080p_est_ms"] = r.total_gpu_ms.p95 * 1.35;
	return d;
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
	bool expected = false;
	if (!render_pending.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
		return;
	}
	rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_render_frame).bind(p_time_sec));
}

void HFLuisaRenderer::step_frames(int p_count, float p_dt) {
	if (!initialized) {
		return;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (!rs) {
		return;
	}
	if (rs->is_on_render_thread()) {
		_rt_step_frames(p_count, p_dt);
	} else {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_step_frames).bind(p_count, p_dt));
		rs->sync();
	}
}

void HFLuisaRenderer::shutdown() {
	if (!initialized && !output_image && !luisa_device && !luisa_context) {
		return;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs && !rs->is_on_render_thread()) {
		rs->sync();
	}
	render_pending.store(false, std::memory_order_release);

	if (output_texture.is_valid()) {
		output_texture->set_texture_rd_rid(RID());
		if (rs && !rs->is_on_render_thread()) {
			rs->sync();
		}
	}

	if (luisa_stream) {
		luisa_stream->synchronize();
	}
	gpu_profiler.destroy();
	_destroy_output_rt();
	gbuffer_pipeline.release();
	voxel_field.release();
	sparse_pipeline.release();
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
	spike2_active = false;
	negotiated_api_version = 0u;
	frame_count.store(0u, std::memory_order_relaxed);
	last_dispatch_us.store(0u, std::memory_order_relaxed);
}

void HFLuisaRenderer::set_camera(float p_yaw, float p_pitch_deg, float p_dist) {
	MutexLock lock(params_mtx);
	whitebox_params.camera_yaw = p_yaw;
	whitebox_params.camera_pitch_deg = CLAMP(p_pitch_deg, 10.0f, 82.0f);
	whitebox_params.camera_dist = CLAMP(p_dist, 1.8f, 14.0f);

	sparse_params.camera_yaw = p_yaw;
	sparse_params.camera_pitch_deg = CLAMP(p_pitch_deg, 10.0f, 82.0f);
	sparse_params.camera_dist = CLAMP(p_dist, 1.8f, 45.0f);

	spike2_params.camera_yaw = p_yaw;
	spike2_params.camera_pitch_deg = CLAMP(p_pitch_deg, 6.0f, 84.0f);
	spike2_params.camera_dist = CLAMP(p_dist, 2.0f, 135.0f);
}

void HFLuisaRenderer::set_camera_target(float p_x, float p_y, float p_z) {
	MutexLock lock(params_mtx);
	sparse_params.camera_target_x = p_x;
	sparse_params.camera_target_y = p_y;
	sparse_params.camera_target_z = p_z;

	spike2_params.camera_target_x = p_x;
	spike2_params.camera_target_y = p_y;
	spike2_params.camera_target_z = p_z;
}

void HFLuisaRenderer::set_whitebox_params(float p_wetness, float p_hat_tilt_deg, bool p_stop_motion_12fps, bool p_show_normals) {
	MutexLock lock(params_mtx);
	whitebox_params.wetness = CLAMP(p_wetness, 0.0f, 1.0f);
	whitebox_params.hat_tilt_deg = CLAMP(p_hat_tilt_deg, -45.0f, 45.0f);
	whitebox_params.stop_motion_12fps = p_stop_motion_12fps ? 1.0f : 0.0f;
	whitebox_params.show_normals = p_show_normals ? 1.0f : 0.0f;

	sparse_params.wetness = CLAMP(p_wetness, 0.0f, 1.0f);
	sparse_params.hat_tilt_deg = CLAMP(p_hat_tilt_deg, -45.0f, 45.0f);
	sparse_params.stop_motion_12fps = p_stop_motion_12fps ? 1u : 0u;
	sparse_params.debug_view = p_show_normals ? HF_DEBUG_NORMALS : HF_DEBUG_LIT_AGX;
}

void HFLuisaRenderer::set_render_mode(int p_mode) {
	MutexLock lock(params_mtx);
	sparse_params.render_mode = static_cast<uint32_t>(CLAMP(p_mode, 0, 3));
}

void HFLuisaRenderer::set_scene_mode(int p_scene_mode) {
	MutexLock lock(params_mtx);
	sparse_params.scene_mode = static_cast<uint32_t>(CLAMP(p_scene_mode, 0, 2));
}

void HFLuisaRenderer::set_clay_params(float p_wetness, float p_dry_crack, float p_hat_tilt_deg, int p_hat_type, int p_faction_material, bool p_stop_motion_12fps) {
	MutexLock lock(params_mtx);
	sparse_params.wetness = CLAMP(p_wetness, 0.0f, 1.0f);
	sparse_params.dry_crack = CLAMP(p_dry_crack, 0.0f, 1.0f);
	sparse_params.hat_tilt_deg = CLAMP(p_hat_tilt_deg, -45.0f, 45.0f);
	sparse_params.hat_type = static_cast<uint32_t>(CLAMP(p_hat_type, 0, 1));
	sparse_params.faction_material = static_cast<uint32_t>(CLAMP(p_faction_material, 0, 3));
	sparse_params.stop_motion_12fps = p_stop_motion_12fps ? 1u : 0u;
}

void HFLuisaRenderer::set_debug_view(int p_view_mode) {
	set_debug_view_mode(p_view_mode);
}

void HFLuisaRenderer::set_debug_view_mode(int p_view_mode) {
	MutexLock lock(params_mtx);
	sparse_params.debug_view = static_cast<uint32_t>(CLAMP(p_view_mode, 0, 4));
	spike2_params.debug_view = static_cast<uint32_t>(CLAMP(p_view_mode, 0, 6));
}

void HFLuisaRenderer::set_stress_brushes_enabled(bool p_enabled) {
	MutexLock lock(params_mtx);
	sparse_params.stress_brushes_enabled = p_enabled ? 1u : 0u;
	spike2_params.stress_brushes_enabled = p_enabled ? 1u : 0u;
}

void HFLuisaRenderer::set_dirty_brick_budget(int p_max_bricks_per_frame) {
	MutexLock lock(params_mtx);
	spike2_params.dirty_budget_per_frame = static_cast<uint32_t>(CLAMP(p_max_bricks_per_frame, 64, int(hf::kPoolCapacity)));
}

void HFLuisaRenderer::submit_clay_brush(const Vector3 &p_pos, float p_radius, int p_op_type, float p_smooth_k, float p_wetness, float p_dry_crack) {
	HFBrushPod b;
	b.px = p_pos.x;
	b.py = p_pos.y;
	b.pz = p_pos.z;
	b.radius = CLAMP(p_radius, 0.05f, 4.0f);
	b.op_type = static_cast<uint32_t>(CLAMP(p_op_type, 0, 2));
	b.smooth_k = CLAMP(p_smooth_k, 0.02f, 1.5f);
	b.wetness = CLAMP(p_wetness, 0.0f, 1.0f);
	b.dry_crack = CLAMP(p_dry_crack, 0.0f, 1.0f);
	sparse_pipeline.add_persistent_brush(b);
}

void HFLuisaRenderer::submit_voxel_brush(const Dictionary &p_brush_dict) {
	hf::HFVoxelBrushPod b;
	if (p_brush_dict.has("pos")) {
		Vector3 p = p_brush_dict["pos"];
		b.px = p.x;
		b.py = p.y;
		b.pz = p.z;
	}
	if (p_brush_dict.has("pos_b")) {
		Vector3 pb = p_brush_dict["pos_b"];
		b.bx = pb.x;
		b.by = pb.y;
		b.bz = pb.z;
	} else {
		b.bx = b.px;
		b.by = b.py + 0.8f;
		b.bz = b.pz;
	}
	if (p_brush_dict.has("radius")) {
		b.radius = float(p_brush_dict["radius"]);
	}
	if (p_brush_dict.has("smooth_k")) {
		b.smooth_k = float(p_brush_dict["smooth_k"]);
	}
	if (p_brush_dict.has("shape")) {
		b.shape = parse_brush_shape(p_brush_dict["shape"]);
	}
	if (p_brush_dict.has("op")) {
		b.op = parse_brush_op(p_brush_dict["op"]);
	}
	if (p_brush_dict.has("strength")) {
		b.strength = float(p_brush_dict["strength"]);
	}
	if (p_brush_dict.has("mat_id")) {
		b.mat_id = int32_t(p_brush_dict["mat_id"]);
	}
	if (p_brush_dict.has("paint_palette_idx")) {
		b.paint_palette_idx = uint32_t(MAX(int(p_brush_dict["paint_palette_idx"]), 0));
	}
	voxel_field.submit_brush(b);
}

void HFLuisaRenderer::clear_clay_brushes() {
	if (!initialized) {
		sparse_pipeline.clear_persistent_brushes();
		return;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs && !rs->is_on_render_thread()) {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_clear_brushes));
		rs->sync();
	} else {
		_rt_clear_brushes();
	}
}

void HFLuisaRenderer::clear_dynamic_voxels() {
	if (!initialized) {
		return;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs && !rs->is_on_render_thread()) {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_clear_dynamic_voxels));
		rs->sync();
	} else {
		_rt_clear_dynamic_voxels();
	}
}

void HFLuisaRenderer::rebuild_world() {
	if (!initialized) {
		return;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs && !rs->is_on_render_thread()) {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_rebuild_world));
		rs->sync();
	} else {
		_rt_rebuild_world();
	}
}

Dictionary HFLuisaRenderer::pick_world_pos(const Vector2 &p_screen_uv) {
	if (!initialized) {
		Dictionary d;
		d["hit"] = false;
		return d;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs && !rs->is_on_render_thread()) {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_pick_world_pos).bind(p_screen_uv.x, p_screen_uv.y));
		rs->sync();
	} else {
		_rt_pick_world_pos(p_screen_uv.x, p_screen_uv.y);
	}
	MutexLock lock(params_mtx);
	return pick_result_cache;
}

Dictionary HFLuisaRenderer::probe_seam_continuity() {
	if (!initialized) {
		return Dictionary();
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs && !rs->is_on_render_thread()) {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_probe_seam_continuity));
		rs->sync();
	} else {
		_rt_probe_seam_continuity();
	}
	MutexLock lock(params_mtx);
	return seam_result_cache;
}

void HFLuisaRenderer::reset_profiler() {
	if (!initialized) {
		return;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs && !rs->is_on_render_thread()) {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_reset_profiler));
		rs->sync();
	} else {
		_rt_reset_profiler();
	}
}

Dictionary HFLuisaRenderer::get_stats() const {
	Dictionary d;
	d["initialized"] = initialized;
	d["backend"] = "luisa-vk-xir";
	d["pipeline"] = spike2_active ? "spike2-3cascade-gbuffer" : "spike1-dualpath";
	d["gpu_name"] = String::utf8(gpu_profiler.get_gpu_name().c_str());
	d["api_version"] = vformat("%d.%d.%d",
			VK_API_VERSION_MAJOR(negotiated_api_version),
			VK_API_VERSION_MINOR(negotiated_api_version),
			VK_API_VERSION_PATCH(negotiated_api_version));
	d["width"] = static_cast<int>(output_width);
	d["height"] = static_cast<int>(output_height);
	d["frame_count"] = static_cast<int64_t>(frame_count.load(std::memory_order_relaxed));
	d["shader_compile_ms"] = shader_compile_ms;
	d["last_dispatch_us"] = static_cast<int64_t>(last_dispatch_us.load(std::memory_order_relaxed));

	if (spike2_active && voxel_field.is_ready()) {
		hf::HFWorldFieldStats ws = voxel_field.get_stats();
		uint32_t gb_mb = gbuffer_pipeline.get_vram_gbuffer_mb();
		d["logical_voxels"] = static_cast<int64_t>(ws.logical_voxels);
		d["logical_bricks"] = static_cast<int>(ws.logical_bricks);
		d["active_bricks"] = static_cast<int>(ws.active_bricks_total);
		d["active_bricks_c0"] = static_cast<int>(ws.active_bricks_cascade[0]);
		d["active_bricks_c1"] = static_cast<int>(ws.active_bricks_cascade[1]);
		d["active_bricks_c2"] = static_cast<int>(ws.active_bricks_cascade[2]);
		d["free_bricks"] = static_cast<int>(ws.free_bricks);
		d["pool_capacity"] = static_cast<int>(ws.pool_capacity);
		d["dirty_bricks_last"] = static_cast<int>(ws.dirty_bricks_last);
		d["deferred_dirty_bricks"] = static_cast<int>(ws.deferred_dirty_bricks);
		d["reclaimed_bricks_total"] = static_cast<int>(ws.reclaimed_bricks_total);
		d["sparse_ratio"] = (ws.logical_bricks > 0u) ? (double(ws.active_bricks_total) / double(ws.logical_bricks)) : 0.0;
		d["vram_total_mb"] = static_cast<int>(ws.vram_total_mb + gb_mb);
	} else {
		HFSparseVoxelStats vs = sparse_pipeline.get_stats();
		d["logical_voxels"] = static_cast<int64_t>(vs.logical_voxels);
		d["logical_bricks"] = static_cast<int>(vs.logical_bricks);
		d["active_bricks"] = static_cast<int>(vs.active_bricks);
		d["pool_capacity"] = static_cast<int>(vs.pool_capacity);
		d["dirty_bricks_last"] = static_cast<int>(vs.dirty_bricks_last);
		d["vram_total_mb"] = static_cast<int>(vs.vram_total_mb);
	}

	HFGpuProfiler::AggregatedReport r = gpu_profiler.build_report();
	d["gpu_frame_ms"] = r.latest.total_gpu_ms;
	d["gpu_dirty_ms"] = r.latest.dirty_brick_rebuild_ms;
	d["gpu_primary_ms"] = r.latest.primary_visibility_ms;
	d["gpu_base_shading_ms"] = r.latest.base_shading_ms;
	d["gpu_present_ms"] = r.latest.debug_present_ms;
	d["gpu_shading_ms"] = r.latest.shading_present_ms;
	d["gpu_frame_avg_ms"] = r.total_gpu_ms.avg;
	d["gpu_frame_p95_ms"] = r.total_gpu_ms.p95;
	d["gpu_frame_p99_ms"] = r.total_gpu_ms.p99;
	return d;
}

Dictionary HFLuisaRenderer::get_perf_report() {
	if (initialized) {
		RenderingServer *rs = RenderingServer::get_singleton();
		if (rs && !rs->is_on_render_thread()) {
			rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_harvest_profiler));
			rs->sync();
		} else {
			_rt_harvest_profiler();
		}
	}
	MutexLock lock(params_mtx);
	return _build_perf_dict_locked();
}

bool HFLuisaRenderer::export_perf_json(const String &p_path) {
	ERR_FAIL_COND_V(!initialized, false);
	RenderingServer *rs = RenderingServer::get_singleton();
	ERR_FAIL_NULL_V(rs, false);
	last_op_ok.store(false, std::memory_order_release);
	if (rs->is_on_render_thread()) {
		_rt_export_json(p_path);
	} else {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_export_json).bind(p_path));
		rs->sync();
	}
	return last_op_ok.load(std::memory_order_acquire);
}

bool HFLuisaRenderer::export_perf_csv(const String &p_path) {
	ERR_FAIL_COND_V(!initialized, false);
	RenderingServer *rs = RenderingServer::get_singleton();
	ERR_FAIL_NULL_V(rs, false);
	last_op_ok.store(false, std::memory_order_release);
	if (rs->is_on_render_thread()) {
		_rt_export_csv(p_path);
	} else {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_export_csv).bind(p_path));
		rs->sync();
	}
	return last_op_ok.load(std::memory_order_acquire);
}

Dictionary HFLuisaRenderer::run_benchmark(int p_scene_mode, int p_render_mode, int p_width, int p_height, int p_warmup, int p_samples) {
	ERR_FAIL_COND_V(!initialized, Dictionary());
	RenderingServer *rs = RenderingServer::get_singleton();
	ERR_FAIL_NULL_V(rs, Dictionary());
	last_op_ok.store(false, std::memory_order_release);
	if (rs->is_on_render_thread()) {
		_rt_run_benchmark(p_scene_mode, p_render_mode, p_width, p_height, p_warmup, p_samples);
	} else {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_run_benchmark).bind(p_scene_mode, p_render_mode, p_width, p_height, p_warmup, p_samples));
		rs->sync();
	}
	MutexLock lock(params_mtx);
	return benchmark_result_cache;
}

bool HFLuisaRenderer::save_screenshot_png(const String &p_path) {
	ERR_FAIL_COND_V(!initialized, false);
	RenderingServer *rs = RenderingServer::get_singleton();
	ERR_FAIL_NULL_V(rs, false);
	last_op_ok.store(false, std::memory_order_release);
	if (rs->is_on_render_thread()) {
		_rt_save_screenshot(p_path);
	} else {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_save_screenshot).bind(p_path));
		rs->sync();
	}
	return last_op_ok.load(std::memory_order_acquire);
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
	ClassDB::bind_method(D_METHOD("step_frames", "count", "dt"), &HFLuisaRenderer::step_frames, DEFVAL(0.016f));
	ClassDB::bind_method(D_METHOD("shutdown"), &HFLuisaRenderer::shutdown);
	ClassDB::bind_method(D_METHOD("is_initialized"), &HFLuisaRenderer::is_initialized);
	ClassDB::bind_method(D_METHOD("get_output_texture"), &HFLuisaRenderer::get_output_texture);
	ClassDB::bind_method(D_METHOD("get_output_rd_rid"), &HFLuisaRenderer::get_output_rd_rid);

	ClassDB::bind_method(D_METHOD("set_camera", "yaw", "pitch_deg", "dist"), &HFLuisaRenderer::set_camera);
	ClassDB::bind_method(D_METHOD("set_camera_target", "x", "y", "z"), &HFLuisaRenderer::set_camera_target);
	ClassDB::bind_method(D_METHOD("set_whitebox_params", "wetness", "hat_tilt_deg", "stop_motion_12fps", "show_normals"), &HFLuisaRenderer::set_whitebox_params);

	ClassDB::bind_method(D_METHOD("set_render_mode", "mode"), &HFLuisaRenderer::set_render_mode);
	ClassDB::bind_method(D_METHOD("set_scene_mode", "scene_mode"), &HFLuisaRenderer::set_scene_mode);
	ClassDB::bind_method(D_METHOD("set_clay_params", "wetness", "dry_crack", "hat_tilt_deg", "hat_type", "faction_material", "stop_motion_12fps"), &HFLuisaRenderer::set_clay_params);
	ClassDB::bind_method(D_METHOD("set_debug_view", "view_mode"), &HFLuisaRenderer::set_debug_view);
	ClassDB::bind_method(D_METHOD("set_debug_view_mode", "view_mode"), &HFLuisaRenderer::set_debug_view_mode);
	ClassDB::bind_method(D_METHOD("set_stress_brushes_enabled", "enabled"), &HFLuisaRenderer::set_stress_brushes_enabled);
	ClassDB::bind_method(D_METHOD("set_dirty_brick_budget", "max_bricks_per_frame"), &HFLuisaRenderer::set_dirty_brick_budget);

	ClassDB::bind_method(D_METHOD("submit_clay_brush", "pos", "radius", "op_type", "smooth_k", "wetness", "dry_crack"), &HFLuisaRenderer::submit_clay_brush, DEFVAL(0), DEFVAL(0.14f), DEFVAL(0.85f), DEFVAL(0.0f));
	ClassDB::bind_method(D_METHOD("clear_clay_brushes"), &HFLuisaRenderer::clear_clay_brushes);
	ClassDB::bind_method(D_METHOD("rebuild_world"), &HFLuisaRenderer::rebuild_world);

	ClassDB::bind_method(D_METHOD("submit_voxel_brush", "brush_dict"), &HFLuisaRenderer::submit_voxel_brush);
	ClassDB::bind_method(D_METHOD("clear_dynamic_voxels"), &HFLuisaRenderer::clear_dynamic_voxels);
	ClassDB::bind_method(D_METHOD("pick_world_pos", "screen_uv"), &HFLuisaRenderer::pick_world_pos);
	ClassDB::bind_method(D_METHOD("probe_seam_continuity"), &HFLuisaRenderer::probe_seam_continuity);

	ClassDB::bind_method(D_METHOD("reset_profiler"), &HFLuisaRenderer::reset_profiler);
	ClassDB::bind_method(D_METHOD("get_stats"), &HFLuisaRenderer::get_stats);
	ClassDB::bind_method(D_METHOD("get_perf_report"), &HFLuisaRenderer::get_perf_report);
	ClassDB::bind_method(D_METHOD("export_perf_json", "path"), &HFLuisaRenderer::export_perf_json);
	ClassDB::bind_method(D_METHOD("export_perf_csv", "path"), &HFLuisaRenderer::export_perf_csv);
	ClassDB::bind_method(D_METHOD("run_benchmark", "scene_mode", "render_mode", "width", "height", "warmup", "samples"), &HFLuisaRenderer::run_benchmark, DEFVAL(16), DEFVAL(90));
	ClassDB::bind_method(D_METHOD("save_screenshot_png", "path"), &HFLuisaRenderer::save_screenshot_png);
	ClassDB::bind_method(D_METHOD("run_self_test", "width", "height"), &HFLuisaRenderer::run_self_test, DEFVAL(256), DEFVAL(256));
}

#endif // HF_LUISA_RENDERER_ENABLED
