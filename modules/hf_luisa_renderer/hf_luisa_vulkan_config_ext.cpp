#if defined(HF_LUISA_RENDERER_ENABLED) && defined(VULKAN_ENABLED)

#include "hf_luisa_vulkan_config_ext.h"

#include <luisa/core/stl/memory.h>
#include <luisa/runtime/rhi/argument.h>
#include <luisa/runtime/rhi/stream_tag.h>

using namespace luisa::compute;

HFLuisaVulkanConfigExt::HFLuisaVulkanConfigExt(
		const GodotVulkanHandles &p_handles,
		SharedOutputState *p_shared_output) noexcept :
		handles(p_handles),
		shared_output(p_shared_output) {}

void *HFLuisaVulkanConfigExt::operator new(size_t p_size) {
	return luisa::detail::allocator_allocate(p_size, alignof(HFLuisaVulkanConfigExt));
}

void HFLuisaVulkanConfigExt::operator delete(void *p_ptr) {
	if (p_ptr) {
		luisa::detail::allocator_deallocate(p_ptr, alignof(HFLuisaVulkanConfigExt));
	}
}

void HFLuisaVulkanConfigExt::operator delete(void *p_ptr, size_t p_size) {
	operator delete(p_ptr);
	(void)p_size;
}

VulkanDeviceConfigExt::ExternalDevice HFLuisaVulkanConfigExt::create_external_device() noexcept {
	ExternalDevice::RequiredFeatures rf{
		.timeline_semaphore = handles.timeline_semaphore,
		.synchronization2 = handles.synchronization2,
		.shader_storage_image_read_without_format = handles.shader_storage_image_read_without_format,
		.shader_storage_image_write_without_format = handles.shader_storage_image_write_without_format,
	};
	return ExternalDevice{
		.instance = handles.instance,
		.api_version = handles.api_version,
		.physical_device = handles.physical_device,
		.device = handles.device,
		.graphics_queue = handles.graphics_queue,
		.compute_queue = handles.compute_queue,
		.copy_queue = handles.copy_queue,
		.graphics_queue_family_index = handles.graphics_queue_family_index,
		.compute_queue_family_index = handles.compute_queue_family_index,
		.copy_queue_family_index = handles.copy_queue_family_index,
		.required_features = rf,
	};
}

VkCommandBuffer HFLuisaVulkanConfigExt::borrow_command_buffer(StreamTag p_stream_tag) noexcept {
	(void)p_stream_tag;
	return VK_NULL_HANDLE;
}

void HFLuisaVulkanConfigExt::init_volk(PFN_vkGetInstanceProcAddr p_handler) noexcept {
	// Never overwrite Godot's engine-wide volk dispatch table.
	(void)p_handler;
}

void HFLuisaVulkanConfigExt::readback_vulkan_device(
		VkInstance p_instance,
		VkPhysicalDevice p_physical_device,
		VkDevice p_device,
		VkAllocationCallbacks *p_alloc_callback,
		VkPipelineCacheHeaderVersionOne const &p_pso_meta,
		VkQueue p_graphics_queue,
		VkQueue p_compute_queue,
		VkQueue p_copy_queue,
		uint32_t p_graphics_queue_family_index,
		uint32_t p_compute_queue_family_index,
		uint32_t p_copy_queue_family_index,
		IDxcCompiler3 *p_dxc_compiler,
		IDxcLibrary *p_dxc_library,
		IDxcUtils *p_dxc_utils) noexcept {
	(void)p_instance;
	(void)p_physical_device;
	(void)p_device;
	(void)p_alloc_callback;
	(void)p_pso_meta;
	(void)p_graphics_queue;
	(void)p_compute_queue;
	(void)p_copy_queue;
	(void)p_graphics_queue_family_index;
	(void)p_compute_queue_family_index;
	(void)p_copy_queue_family_index;
	(void)p_dxc_compiler;
	(void)p_dxc_library;
	(void)p_dxc_utils;
}

luisa::span<VKCustomCmd::ResourceUsage const> HFLuisaVulkanConfigExt::before_states(uint64_t p_stream_handle) noexcept {
	(void)p_stream_handle;
	before_scratch.clear();
	if (!shared_output || !shared_output->output_write_pass_active.load(std::memory_order_acquire)) {
		return {};
	}
	uint64_t tex_handle = shared_output->output_texture_handle.load(std::memory_order_acquire);
	bool already_handed_off = shared_output->output_initialized_for_godot.load(std::memory_order_acquire);
	if (tex_handle != 0u && already_handed_off) {
		before_scratch.emplace_back(
				Argument::Texture{ .handle = tex_handle, .level = 0u },
				VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
				VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
				VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	}
	return before_scratch;
}

luisa::span<VKCustomCmd::ResourceUsage const> HFLuisaVulkanConfigExt::after_states(uint64_t p_stream_handle) noexcept {
	(void)p_stream_handle;
	after_scratch.clear();
	if (!shared_output || !shared_output->output_write_pass_active.load(std::memory_order_acquire)) {
		return {};
	}
	uint64_t tex_handle = shared_output->output_texture_handle.load(std::memory_order_acquire);
	if (tex_handle != 0u) {
		after_scratch.emplace_back(
				Argument::Texture{ .handle = tex_handle, .level = 0u },
				VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
				VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
				VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		shared_output->output_initialized_for_godot.store(true, std::memory_order_release);
	}
	return after_scratch;
}

#endif // HF_LUISA_RENDERER_ENABLED && VULKAN_ENABLED
