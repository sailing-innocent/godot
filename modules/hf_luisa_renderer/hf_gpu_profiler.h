#pragma once

#if defined(HF_LUISA_RENDERER_ENABLED) && defined(VULKAN_ENABLED)

// Include Godot's volk-aware Vulkan header BEFORE LuisaCompute headers.
#include "drivers/vulkan/godot_vulkan.h"

#include <luisa/backends/ext/vk_custom_cmd.h>
#include <luisa/core/stl/memory.h>
#include <luisa/runtime/rhi/command.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

// Vulkan GPU Timestamp Profiler integrated directly into LuisaCompute's
// command buffer via VKCustomCmd (single VkDevice, zero extra queues,
// zero CPU stalls during steady-state rendering, 0 validation errors).
class HFGpuProfiler {
public:
	static constexpr uint32_t RING_SIZE = 4u;
	static constexpr uint32_t QUERY_COUNT = 8u;
	static constexpr size_t MAX_HISTORY = 1024u;

	enum TimestampMark : uint32_t {
		MARK_FRAME_BEGIN = 0u,
		MARK_AFTER_DIRTY = 1u,
		MARK_AFTER_PRIMARY_PREP = 2u,
		MARK_AFTER_PRIMARY_CORE = 3u,
		MARK_AFTER_PRIMARY_RESOLVE = 4u,
		MARK_AFTER_SHADING = 5u,
		MARK_AFTER_PRESENT = 6u,
		MARK_AFTER_QUERY = 7u,
	};

	struct FrameMetadata {
		uint64_t frame_index = 0u;
		uint32_t width = 0u;
		uint32_t height = 0u;
		uint32_t render_mode = 0u; // 0=empty, 1=sparse_raymarch, 2=tetra_splat, 3=whitebox
		uint32_t scene_mode = 0u;  // 0=hero_gate1c, 1=stress_150m, 2=ts_02_sparse_voxel_sandbox
		uint32_t active_bricks = 0u;
		uint32_t dirty_bricks = 0u;
		uint32_t visible_bricks = 0u;
		uint32_t vram_total_mb = 0u;
		uint32_t expected_queries = 7u; // 7 for Spike 1, 8 for Spike 2..6 (includes Pass Q MARK_AFTER_QUERY)
	};

	struct FrameSample {
		FrameMetadata meta;
		double dirty_brick_rebuild_ms = 0.0;
		double primary_prep_ms = 0.0;
		double primary_core_ms = 0.0;
		double primary_resolve_ms = 0.0;
		double primary_visibility_ms = 0.0;
		double base_shading_ms = 0.0;
		double debug_present_ms = 0.0;
		double shading_present_ms = 0.0; // base_shading + debug_present (Spike 1 compat)
		double spatial_query_ms = 0.0;   // Spike 6 Pass Q · SpatialQueryAndReduction
		double total_gpu_ms = 0.0;
	};

	struct StatSummary {
		double avg = 0.0;
		double min_val = 0.0;
		double p50 = 0.0;
		double p95 = 0.0;
		double p99 = 0.0;
		double max_val = 0.0;
	};

	struct AggregatedReport {
		std::string gpu_name;
		uint32_t width = 0u;
		uint32_t height = 0u;
		uint32_t render_mode = 0u;
		uint32_t scene_mode = 0u;
		uint32_t frames_sampled = 0u;
		uint32_t active_bricks = 0u;
		uint32_t dirty_bricks = 0u;
		uint32_t visible_bricks = 0u;
		uint32_t vram_total_mb = 0u;
		StatSummary total_gpu_ms;
		StatSummary dirty_brick_rebuild_ms;
		StatSummary primary_prep_ms;
		StatSummary primary_core_ms;
		StatSummary primary_resolve_ms;
		StatSummary primary_visibility_ms;
		StatSummary base_shading_ms;
		StatSummary debug_present_ms;
		StatSummary shading_present_ms;
		StatSummary spatial_query_ms;
		FrameSample latest;
	};

	struct ExportExtraInfo {
		std::string spike_id = "spike-01";
		std::string scene_id;
		uint64_t logical_voxels = 0u;
		uint32_t logical_bricks = 0u;
		uint32_t pool_capacity = 0u;
		uint32_t active_bricks = 0u;
		uint32_t active_bricks_c0 = 0u;
		uint32_t active_bricks_c1 = 0u;
		uint32_t active_bricks_c2 = 0u;
		uint32_t free_bricks = 0u;
		uint32_t deferred_dirty_bricks = 0u;
		uint32_t reclaimed_bricks_total = 0u;
		uint32_t vram_brick_pool_mb = 0u;
		uint32_t vram_gbuffer_mb = 0u;
		uint32_t vram_splat_mb = 0u;
		uint32_t vram_total_mb = 0u;
	};

private:
	struct SlotState {
		VkQueryPool pool = VK_NULL_HANDLE;
		bool submitted = false;
		bool harvested = false;
		FrameMetadata meta;
	};

	VkPhysicalDevice physical_device = VK_NULL_HANDLE;
	VkDevice device = VK_NULL_HANDLE;
	double timestamp_period_ns = 1.0;
	uint32_t timestamp_valid_bits = 64u;
	std::string gpu_name;
	bool valid = false;

	PFN_vkCreateQueryPool fn_create_query_pool = nullptr;
	PFN_vkDestroyQueryPool fn_destroy_query_pool = nullptr;
	PFN_vkGetQueryPoolResults fn_get_query_pool_results = nullptr;
	PFN_vkCmdResetQueryPool fn_cmd_reset_query_pool = nullptr;
	PFN_vkCmdWriteTimestamp fn_cmd_write_timestamp = nullptr;

	std::array<SlotState, RING_SIZE> slots;
	uint32_t write_cursor = 0u;

	std::vector<FrameSample> history;
	FrameSample latest_sample;
	bool has_latest = false;

	bool _harvest_slot(uint32_t p_slot, bool p_wait);
	static StatSummary _compute_summary(const std::vector<double> &p_values);

public:
	HFGpuProfiler() = default;
	~HFGpuProfiler() { destroy(); }

	HFGpuProfiler(const HFGpuProfiler &) = delete;
	HFGpuProfiler &operator=(const HFGpuProfiler &) = delete;

	bool initialize(VkPhysicalDevice p_physical_device, VkDevice p_device, uint32_t p_queue_family_index);
	void destroy();

	bool is_valid() const noexcept { return valid; }
	const std::string &get_gpu_name() const noexcept { return gpu_name; }

	uint32_t begin_frame(const FrameMetadata &p_meta);

	luisa::unique_ptr<luisa::compute::Command> cmd_reset_and_begin(
			uint32_t p_slot,
			uint64_t p_dep_buf_handle = 0u,
			size_t p_dep_buf_size = 0u,
			uint64_t p_dep_tex_handle = 0u) const;
	luisa::unique_ptr<luisa::compute::Command> cmd_write_mark(
			uint32_t p_slot,
			TimestampMark p_mark,
			uint64_t p_dep_buf_handle = 0u,
			size_t p_dep_buf_size = 0u,
			uint64_t p_dep_tex_handle = 0u) const;

	void harvest_ready(bool p_wait = false);
	void clear_history();

	AggregatedReport build_report() const;
	bool export_json(const std::string &p_path, const ExportExtraInfo &p_extra) const;
	bool export_csv(const std::string &p_path) const;
};

#endif // HF_LUISA_RENDERER_ENABLED && VULKAN_ENABLED
