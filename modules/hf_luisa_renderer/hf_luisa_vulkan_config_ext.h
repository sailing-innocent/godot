#pragma once

#if defined(HF_LUISA_RENDERER_ENABLED) && defined(VULKAN_ENABLED)

// Include Godot's volk-aware Vulkan header BEFORE LuisaCompute headers so
// Vk* types and Volk ordering match Godot's driver cleanly.
#include "drivers/vulkan/godot_vulkan.h"

#include <luisa/backends/ext/vk_config_ext.h>

#include <atomic>
#include <cstdint>

// HFLuisaVulkanConfigExt imports Godot's live Vulkan 1.4/1.3 VkInstance,
// VkPhysicalDevice, VkDevice, and VkQueue into LuisaCompute's Vulkan backend
// (single-VkDevice zero-copy sharing, Spike 1 ADR D-E2) and manages the
// before_states / after_states image-layout handoff for the shared viewport
// output VkImage sampled by Godot's Texture2DRD.
class HFLuisaVulkanConfigExt final : public luisa::compute::VulkanDeviceConfigExt {
public:
	struct GodotVulkanHandles {
		VkInstance instance = VK_NULL_HANDLE;
		uint32_t api_version = VK_API_VERSION_1_3;
		VkPhysicalDevice physical_device = VK_NULL_HANDLE;
		VkDevice device = VK_NULL_HANDLE;
		VkQueue graphics_queue = VK_NULL_HANDLE;
		VkQueue compute_queue = VK_NULL_HANDLE;
		VkQueue copy_queue = VK_NULL_HANDLE;
		uint32_t graphics_queue_family_index = VK_QUEUE_FAMILY_IGNORED;
		uint32_t compute_queue_family_index = VK_QUEUE_FAMILY_IGNORED;
		uint32_t copy_queue_family_index = VK_QUEUE_FAMILY_IGNORED;
		bool synchronization2 = true;
		bool timeline_semaphore = true;
		bool shader_storage_image_read_without_format = true;
		bool shader_storage_image_write_without_format = true;
	};

	// Shared atomic state updated by HFLuisaRenderer whenever the output image
	// is created, resized, or destroyed. Lifetime is owned via shared-state
	// pointer held by HFLuisaRenderer (always outlives the Luisa Device).
	struct SharedOutputState {
		std::atomic<uint64_t> output_texture_handle{ 0u };
		std::atomic<bool> output_initialized_for_godot{ false };
		std::atomic<bool> output_write_pass_active{ false };
	};

private:
	GodotVulkanHandles handles;
	SharedOutputState *shared_output = nullptr;
	mutable luisa::vector<luisa::compute::VKCustomCmd::ResourceUsage> before_scratch;
	mutable luisa::vector<luisa::compute::VKCustomCmd::ResourceUsage> after_scratch;

public:
	HFLuisaVulkanConfigExt(const GodotVulkanHandles &p_handles, SharedOutputState *p_shared_output) noexcept;

	// Route allocation through Luisa's exported allocator because luisa-backend-vk.dll
	// takes ownership of this object via luisa::unique_ptr<DeviceConfigExt>.
	void *operator new(size_t p_size);
	void operator delete(void *p_ptr);
	void operator delete(void *p_ptr, size_t p_size);

	[[nodiscard]] ExternalDevice create_external_device() noexcept override;

	// Imported VkDevice feature safety: keep optional features that Godot's
	// VkDevice does not attest disabled so validation layers stay 0-error.
	[[nodiscard]] bool enable_bindless_feature() const noexcept override { return false; }
	[[nodiscard]] bool enable_raytracing_feature() const noexcept override { return false; }
	[[nodiscard]] bool enable_interop_feature() const noexcept override { return false; }
	[[nodiscard]] bool enable_device_address_feature() const noexcept override { return false; }
	[[nodiscard]] bool enable_surface_feature() const noexcept override { return false; }
	[[nodiscard]] bool enable_motion_blur() const noexcept override { return false; }
	[[nodiscard]] bool load_dxc() const noexcept override { return false; }

	// Let Luisa's Vulkan backend manage its own recyclable command buffers and
	// volk dispatch table without touching Godot's engine-wide volk state.
	VkCommandBuffer borrow_command_buffer(luisa::compute::StreamTag p_stream_tag) noexcept override;
	bool execute_command_buffer(VkCommandBuffer p_cmd_buffer) noexcept override { return false; }
	void init_volk(PFN_vkGetInstanceProcAddr p_handler) noexcept override;
	void readback_vulkan_device(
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
			IDxcUtils *p_dxc_utils) noexcept override;

	// Symmetric Vulkan image layout handoff with Godot's Texture2DRD sampling:
	// - before_states: informs LC that Godot sampled the output image in
	//   SHADER_READ_ONLY_OPTIMAL (skipped on frame 0 when layout is UNDEFINED).
	// - after_states : instructs LC's restore_states() to transition the output
	//   image cleanly back to SHADER_READ_ONLY_OPTIMAL for Godot's fragment shader.
	luisa::span<luisa::compute::VKCustomCmd::ResourceUsage const> before_states(uint64_t p_stream_handle) noexcept override;
	luisa::span<luisa::compute::VKCustomCmd::ResourceUsage const> after_states(uint64_t p_stream_handle) noexcept override;
};

#endif // HF_LUISA_RENDERER_ENABLED && VULKAN_ENABLED
