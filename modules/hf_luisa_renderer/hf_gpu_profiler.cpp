#if defined(HF_LUISA_RENDERER_ENABLED) && defined(VULKAN_ENABLED)

#include "hf_gpu_profiler.h"

#include <luisa/core/stl/memory.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <sstream>

using namespace luisa::compute;

namespace {

class HFTimestampCmd final : public VKCustomCmd {
	VkQueryPool pool = VK_NULL_HANDLE;
	uint32_t query_index = 0u;
	uint32_t reset_count = 0u;
	VkPipelineStageFlagBits stage = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
	PFN_vkCmdResetQueryPool fn_reset = nullptr;
	PFN_vkCmdWriteTimestamp fn_write = nullptr;
	luisa::vector<ResourceUsage> usages;

public:
	HFTimestampCmd(
			VkQueryPool p_pool,
			uint32_t p_query_index,
			uint32_t p_reset_count,
			VkPipelineStageFlagBits p_stage,
			PFN_vkCmdResetQueryPool p_fn_reset,
			PFN_vkCmdWriteTimestamp p_fn_write,
			uint64_t p_dep_buf_handle,
			size_t p_dep_buf_size,
			uint64_t p_dep_tex_handle) noexcept :
			pool(p_pool),
			query_index(p_query_index),
			reset_count(p_reset_count),
			stage(p_stage),
			fn_reset(p_fn_reset),
			fn_write(p_fn_write) {
		if (p_dep_buf_handle != 0u && p_dep_buf_size > 0u) {
			usages.emplace_back(
					Argument::Buffer{ .handle = p_dep_buf_handle, .offset = 0u, .size = p_dep_buf_size },
					ResourceUsageType::ComputeUAV);
		}
		if (p_dep_tex_handle != 0u) {
			usages.emplace_back(
					Argument::Texture{ .handle = p_dep_tex_handle, .level = 0u },
					ResourceUsageType::ComputeUAV);
		}
	}

	static void *operator new(size_t p_size) {
		return luisa::detail::allocator_allocate(p_size, alignof(HFTimestampCmd));
	}
	static void operator delete(void *p_ptr) {
		if (p_ptr) {
			luisa::detail::allocator_deallocate(p_ptr, alignof(HFTimestampCmd));
		}
	}
	static void operator delete(void *p_ptr, size_t p_size) {
		operator delete(p_ptr);
		(void)p_size;
	}

	[[nodiscard]] luisa::span<ResourceUsage> get_resource_usages() noexcept override {
		return usages;
	}

	[[nodiscard]] luisa::compute::StreamTag stream_tag() const noexcept override {
		return luisa::compute::StreamTag::COMPUTE;
	}

	void execute(
			VkPhysicalDevice p_physical_device,
			VkDevice p_device,
			VkQueue p_queue,
			VkCommandBuffer p_cmdbuffer,
			VkDescriptorPool p_desc_pool) const noexcept override {
		(void)p_physical_device;
		(void)p_device;
		(void)p_queue;
		(void)p_desc_pool;
		if (pool == VK_NULL_HANDLE || p_cmdbuffer == VK_NULL_HANDLE) {
			return;
		}
		if (reset_count > 0u && fn_reset) {
			fn_reset(p_cmdbuffer, pool, 0u, reset_count);
		}
		if (fn_write) {
			fn_write(p_cmdbuffer, stage, pool, query_index);
		}
	}
};

static const char *render_mode_name(uint32_t p_mode) {
	switch (p_mode) {
		case 0u:
			return "empty_gate1a";
		case 1u:
			return "sparse_raymarch";
		case 2u:
			return "tetra_splatting";
		case 3u:
			return "whitebox_analytic";
		default:
			return "unknown";
	}
}

static const char *scene_mode_name(uint32_t p_mode) {
	switch (p_mode) {
		case 0u:
			return "hero_gate1c";
		case 1u:
			return "stress_150m";
		case 2u:
			return "ts_02_sparse_voxel_sandbox";
		default:
			return "unknown";
	}
}

static std::string json_escape(const std::string &p_str) {
	std::string out;
	out.reserve(p_str.size() + 8u);
	for (unsigned char c : p_str) {
		switch (c) {
			case '"':
				out += "\\\"";
				break;
			case '\\':
				out += "\\\\";
				break;
			case '\n':
				out += "\\n";
				break;
			case '\r':
				out += "\\r";
				break;
			case '\t':
				out += "\\t";
				break;
			default:
				out.push_back(static_cast<char>(c));
				break;
		}
	}
	return out;
}

} // namespace

bool HFGpuProfiler::initialize(VkPhysicalDevice p_physical_device, VkDevice p_device, uint32_t p_queue_family_index) {
	destroy();
	if (p_physical_device == VK_NULL_HANDLE || p_device == VK_NULL_HANDLE) {
		return false;
	}

	physical_device = p_physical_device;
	device = p_device;

	VkPhysicalDeviceProperties props = {};
	vkGetPhysicalDeviceProperties(physical_device, &props);
	gpu_name = props.deviceName;
	timestamp_period_ns = static_cast<double>(props.limits.timestampPeriod);
	if (timestamp_period_ns <= 0.0) {
		timestamp_period_ns = 1.0;
	}

	uint32_t qf_count = 0u;
	vkGetPhysicalDeviceQueueFamilyProperties(physical_device, &qf_count, nullptr);
	if (qf_count > 0u) {
		std::vector<VkQueueFamilyProperties> qf_props(qf_count);
		vkGetPhysicalDeviceQueueFamilyProperties(physical_device, &qf_count, qf_props.data());
		if (p_queue_family_index < qf_count) {
			timestamp_valid_bits = qf_props[p_queue_family_index].timestampValidBits;
		}
	}
	if (timestamp_valid_bits == 0u) {
		return false;
	}

	fn_create_query_pool = reinterpret_cast<PFN_vkCreateQueryPool>(vkGetDeviceProcAddr(device, "vkCreateQueryPool"));
	fn_destroy_query_pool = reinterpret_cast<PFN_vkDestroyQueryPool>(vkGetDeviceProcAddr(device, "vkDestroyQueryPool"));
	fn_get_query_pool_results = reinterpret_cast<PFN_vkGetQueryPoolResults>(vkGetDeviceProcAddr(device, "vkGetQueryPoolResults"));
	fn_cmd_reset_query_pool = reinterpret_cast<PFN_vkCmdResetQueryPool>(vkGetDeviceProcAddr(device, "vkCmdResetQueryPool"));
	fn_cmd_write_timestamp = reinterpret_cast<PFN_vkCmdWriteTimestamp>(vkGetDeviceProcAddr(device, "vkCmdWriteTimestamp"));

	if (!fn_create_query_pool) {
		fn_create_query_pool = vkCreateQueryPool;
	}
	if (!fn_destroy_query_pool) {
		fn_destroy_query_pool = vkDestroyQueryPool;
	}
	if (!fn_get_query_pool_results) {
		fn_get_query_pool_results = vkGetQueryPoolResults;
	}
	if (!fn_cmd_reset_query_pool) {
		fn_cmd_reset_query_pool = vkCmdResetQueryPool;
	}
	if (!fn_cmd_write_timestamp) {
		fn_cmd_write_timestamp = vkCmdWriteTimestamp;
	}
	if (!fn_create_query_pool || !fn_destroy_query_pool || !fn_get_query_pool_results || !fn_cmd_reset_query_pool || !fn_cmd_write_timestamp) {
		return false;
	}

	VkQueryPoolCreateInfo ci = {};
	ci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
	ci.queryType = VK_QUERY_TYPE_TIMESTAMP;
	ci.queryCount = QUERY_COUNT;

	for (uint32_t i = 0u; i < RING_SIZE; ++i) {
		slots[i] = SlotState{};
		if (fn_create_query_pool(device, &ci, nullptr, &slots[i].pool) != VK_SUCCESS) {
			destroy();
			return false;
		}
	}

	history.reserve(MAX_HISTORY);
	write_cursor = 0u;
	has_latest = false;
	valid = true;
	return true;
}

void HFGpuProfiler::destroy() {
	if (device != VK_NULL_HANDLE && fn_destroy_query_pool) {
		for (uint32_t i = 0u; i < RING_SIZE; ++i) {
			if (slots[i].pool != VK_NULL_HANDLE) {
				fn_destroy_query_pool(device, slots[i].pool, nullptr);
				slots[i].pool = VK_NULL_HANDLE;
			}
			slots[i].submitted = false;
			slots[i].harvested = false;
		}
	}
	physical_device = VK_NULL_HANDLE;
	device = VK_NULL_HANDLE;
	valid = false;
	has_latest = false;
	history.clear();
}

bool HFGpuProfiler::_harvest_slot(uint32_t p_slot, bool p_wait) {
	if (!valid || p_slot >= RING_SIZE) {
		return false;
	}
	SlotState &st = slots[p_slot];
	if (!st.submitted || st.harvested || st.pool == VK_NULL_HANDLE) {
		return false;
	}

	const uint32_t q_cnt = std::clamp(st.meta.expected_queries, 7u, QUERY_COUNT);
	std::array<uint64_t, QUERY_COUNT * 2u> raw = {};
	VkQueryResultFlags flags = VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT;
	if (p_wait) {
		flags |= VK_QUERY_RESULT_WAIT_BIT;
	}
	VkResult res = fn_get_query_pool_results(
			device,
			st.pool,
			0u,
			q_cnt,
			sizeof(raw),
			raw.data(),
			sizeof(uint64_t) * 2u,
			flags);
	if (res != VK_SUCCESS) {
		return false;
	}

	for (uint32_t i = 0u; i < q_cnt; ++i) {
		if (raw[i * 2u + 1u] == 0u) {
			return false;
		}
	}

	const uint64_t mask = (timestamp_valid_bits >= 64u) ? ~uint64_t(0u) : ((uint64_t(1u) << timestamp_valid_bits) - 1u);
	auto delta_ms = [&](uint32_t a, uint32_t b) -> double {
		uint64_t ta = raw[a * 2u] & mask;
		uint64_t tb = raw[b * 2u] & mask;
		uint64_t diff = (tb >= ta) ? (tb - ta) : 0u;
		return (static_cast<double>(diff) * timestamp_period_ns) * 1e-6;
	};

	FrameSample sample;
	sample.meta = st.meta;
	sample.dirty_brick_rebuild_ms = delta_ms(MARK_FRAME_BEGIN, MARK_AFTER_DIRTY);
	sample.primary_prep_ms = delta_ms(MARK_AFTER_DIRTY, MARK_AFTER_PRIMARY_PREP);
	sample.primary_core_ms = delta_ms(MARK_AFTER_PRIMARY_PREP, MARK_AFTER_PRIMARY_CORE);
	sample.primary_resolve_ms = delta_ms(MARK_AFTER_PRIMARY_CORE, MARK_AFTER_PRIMARY_RESOLVE);
	sample.primary_visibility_ms = delta_ms(MARK_AFTER_DIRTY, MARK_AFTER_PRIMARY_RESOLVE);
	sample.base_shading_ms = delta_ms(MARK_AFTER_PRIMARY_RESOLVE, MARK_AFTER_SHADING);
	sample.debug_present_ms = delta_ms(MARK_AFTER_SHADING, MARK_AFTER_PRESENT);
	sample.shading_present_ms = delta_ms(MARK_AFTER_PRIMARY_RESOLVE, MARK_AFTER_PRESENT);
	sample.spatial_query_ms = (q_cnt >= 8u) ? delta_ms(MARK_AFTER_PRESENT, MARK_AFTER_QUERY) : 0.0;
	sample.total_gpu_ms = delta_ms(MARK_FRAME_BEGIN, (q_cnt >= 8u) ? MARK_AFTER_QUERY : MARK_AFTER_PRESENT);

	latest_sample = sample;
	has_latest = true;
	if (history.size() >= MAX_HISTORY) {
		history.erase(history.begin());
	}
	history.push_back(sample);

	st.harvested = true;
	return true;
}

uint32_t HFGpuProfiler::begin_frame(const FrameMetadata &p_meta) {
	if (!valid) {
		return 0u;
	}
	for (uint32_t i = 0u; i < RING_SIZE; ++i) {
		_harvest_slot(i, false);
	}

	uint32_t slot = write_cursor % RING_SIZE;
	write_cursor = (write_cursor + 1u) % RING_SIZE;

	if (slots[slot].submitted && !slots[slot].harvested) {
		_harvest_slot(slot, false);
	}

	slots[slot].meta = p_meta;
	slots[slot].submitted = true;
	slots[slot].harvested = false;
	return slot;
}

luisa::unique_ptr<Command> HFGpuProfiler::cmd_reset_and_begin(
		uint32_t p_slot,
		uint64_t p_dep_buf_handle,
		size_t p_dep_buf_size,
		uint64_t p_dep_tex_handle) const {
	if (!valid || p_slot >= RING_SIZE) {
		return nullptr;
	}
	return luisa::unique_ptr<Command>(new HFTimestampCmd(
			slots[p_slot].pool,
			MARK_FRAME_BEGIN,
			QUERY_COUNT,
			VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
			fn_cmd_reset_query_pool,
			fn_cmd_write_timestamp,
			p_dep_buf_handle,
			p_dep_buf_size,
			p_dep_tex_handle));
}

luisa::unique_ptr<Command> HFGpuProfiler::cmd_write_mark(
		uint32_t p_slot,
		TimestampMark p_mark,
		uint64_t p_dep_buf_handle,
		size_t p_dep_buf_size,
		uint64_t p_dep_tex_handle) const {
	if (!valid || p_slot >= RING_SIZE || static_cast<uint32_t>(p_mark) >= QUERY_COUNT) {
		return nullptr;
	}
	return luisa::unique_ptr<Command>(new HFTimestampCmd(
			slots[p_slot].pool,
			static_cast<uint32_t>(p_mark),
			0u,
			VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
			fn_cmd_reset_query_pool,
			fn_cmd_write_timestamp,
			p_dep_buf_handle,
			p_dep_buf_size,
			p_dep_tex_handle));
}

void HFGpuProfiler::harvest_ready(bool p_wait) {
	if (!valid) {
		return;
	}
	for (uint32_t i = 0u; i < RING_SIZE; ++i) {
		_harvest_slot(i, p_wait);
	}
}

void HFGpuProfiler::clear_history() {
	history.clear();
	has_latest = false;
}

HFGpuProfiler::StatSummary HFGpuProfiler::_compute_summary(const std::vector<double> &p_values) {
	StatSummary s;
	if (p_values.empty()) {
		return s;
	}
	std::vector<double> sorted = p_values;
	std::sort(sorted.begin(), sorted.end());

	double sum = 0.0;
	for (double v : sorted) {
		sum += v;
	}
	const size_t n = sorted.size();
	auto pct = [&](double q) -> double {
		size_t idx = static_cast<size_t>(std::floor(q * static_cast<double>(n - 1u)));
		if (idx >= n) {
			idx = n - 1u;
		}
		return sorted[idx];
	};

	s.avg = sum / static_cast<double>(n);
	s.min_val = sorted.front();
	s.p50 = pct(0.50);
	s.p95 = pct(0.95);
	s.p99 = pct(0.99);
	s.max_val = sorted.back();
	return s;
}

HFGpuProfiler::AggregatedReport HFGpuProfiler::build_report() const {
	AggregatedReport r;
	r.gpu_name = gpu_name;
	r.frames_sampled = static_cast<uint32_t>(history.size());
	if (!has_latest && history.empty()) {
		return r;
	}
	const FrameSample &ref = has_latest ? latest_sample : history.back();
	r.latest = ref;
	r.width = ref.meta.width;
	r.height = ref.meta.height;
	r.render_mode = ref.meta.render_mode;
	r.scene_mode = ref.meta.scene_mode;
	r.active_bricks = ref.meta.active_bricks;
	r.dirty_bricks = ref.meta.dirty_bricks;
	r.visible_bricks = ref.meta.visible_bricks;
	r.vram_total_mb = ref.meta.vram_total_mb;

	std::vector<double> v_total, v_dirty, v_prep, v_core, v_resolve, v_primary, v_base_shade, v_present, v_shading, v_query;
	v_total.reserve(history.size());
	v_dirty.reserve(history.size());
	v_prep.reserve(history.size());
	v_core.reserve(history.size());
	v_resolve.reserve(history.size());
	v_primary.reserve(history.size());
	v_base_shade.reserve(history.size());
	v_present.reserve(history.size());
	v_shading.reserve(history.size());
	v_query.reserve(history.size());
	for (const FrameSample &f : history) {
		v_total.push_back(f.total_gpu_ms);
		v_dirty.push_back(f.dirty_brick_rebuild_ms);
		v_prep.push_back(f.primary_prep_ms);
		v_core.push_back(f.primary_core_ms);
		v_resolve.push_back(f.primary_resolve_ms);
		v_primary.push_back(f.primary_visibility_ms);
		v_base_shade.push_back(f.base_shading_ms);
		v_present.push_back(f.debug_present_ms);
		v_shading.push_back(f.shading_present_ms);
		v_query.push_back(f.spatial_query_ms);
	}
	r.total_gpu_ms = _compute_summary(v_total);
	r.dirty_brick_rebuild_ms = _compute_summary(v_dirty);
	r.primary_prep_ms = _compute_summary(v_prep);
	r.primary_core_ms = _compute_summary(v_core);
	r.primary_resolve_ms = _compute_summary(v_resolve);
	r.primary_visibility_ms = _compute_summary(v_primary);
	r.base_shading_ms = _compute_summary(v_base_shade);
	r.debug_present_ms = _compute_summary(v_present);
	r.shading_present_ms = _compute_summary(v_shading);
	r.spatial_query_ms = _compute_summary(v_query);
	return r;
}

bool HFGpuProfiler::export_json(const std::string &p_path, const ExportExtraInfo &p_extra) const {
	std::ofstream ofs(p_path, std::ios::out | std::ios::trunc);
	if (!ofs.is_open()) {
		return false;
	}
	AggregatedReport r = build_report();
	const std::string scene_str = p_extra.scene_id.empty() ? std::string(scene_mode_name(r.scene_mode)) : p_extra.scene_id;
	const uint32_t act_b = (p_extra.active_bricks > 0u) ? p_extra.active_bricks : r.active_bricks;
	const double sparse_ratio = (p_extra.logical_bricks > 0u) ? (double(act_b) / double(p_extra.logical_bricks)) : 0.0;

	ofs << std::fixed << std::setprecision(4);
	ofs << "{\n";
	ofs << "  \"spike_id\": \"" << json_escape(p_extra.spike_id) << "\",\n";
	ofs << "  \"scene_id\": \"" << json_escape(scene_str) << "\",\n";
	ofs << "  \"render_mode\": \"" << render_mode_name(r.render_mode) << "\",\n";
	ofs << "  \"gpu_name\": \"" << json_escape(r.gpu_name) << "\",\n";
	ofs << "  \"resolution\": [" << r.width << ", " << r.height << "],\n";
	ofs << "  \"logical_voxels\": " << p_extra.logical_voxels << ",\n";
	ofs << "  \"logical_bricks\": " << p_extra.logical_bricks << ",\n";
	ofs << "  \"pool_capacity\": " << p_extra.pool_capacity << ",\n";
	ofs << "  \"active_bricks\": " << act_b << ",\n";
	ofs << "  \"active_bricks_cascade\": [" << p_extra.active_bricks_c0 << ", " << p_extra.active_bricks_c1 << ", " << p_extra.active_bricks_c2 << "],\n";
	ofs << "  \"free_bricks\": " << p_extra.free_bricks << ",\n";
	ofs << "  \"sparse_allocation_ratio\": " << sparse_ratio << ",\n";
	ofs << "  \"dirty_bricks\": " << r.dirty_bricks << ",\n";
	ofs << "  \"deferred_dirty_bricks\": " << p_extra.deferred_dirty_bricks << ",\n";
	ofs << "  \"reclaimed_bricks_total\": " << p_extra.reclaimed_bricks_total << ",\n";
	ofs << "  \"visible_bricks\": " << r.visible_bricks << ",\n";
	ofs << "  \"frames_sampled\": " << r.frames_sampled << ",\n";
	ofs << "  \"frame_ms\": { \"avg\": " << r.total_gpu_ms.avg
		<< ", \"p50\": " << r.total_gpu_ms.p50
		<< ", \"p95\": " << r.total_gpu_ms.p95
		<< ", \"p99\": " << r.total_gpu_ms.p99
		<< ", \"min\": " << r.total_gpu_ms.min_val
		<< ", \"max\": " << r.total_gpu_ms.max_val << " },\n";
	ofs << "  \"passes_ms\": {\n";
	ofs << "    \"dirty_brick_rebuild\": " << r.dirty_brick_rebuild_ms.avg << ",\n";
	ofs << "    \"dirty_brick_rebuild_p99\": " << r.dirty_brick_rebuild_ms.p99 << ",\n";
	ofs << "    \"primary_prep\": " << r.primary_prep_ms.avg << ",\n";
	ofs << "    \"primary_core\": " << r.primary_core_ms.avg << ",\n";
	ofs << "    \"primary_resolve\": " << r.primary_resolve_ms.avg << ",\n";
	ofs << "    \"primary_visibility\": " << r.primary_visibility_ms.avg << ",\n";
	ofs << "    \"primary_visibility_p99\": " << r.primary_visibility_ms.p99 << ",\n";
	ofs << "    \"base_shading_shadow\": " << r.base_shading_ms.avg << ",\n";
	ofs << "    \"base_shading_shadow_p99\": " << r.base_shading_ms.p99 << ",\n";
	ofs << "    \"debug_overlay_present\": " << r.debug_present_ms.avg << ",\n";
	ofs << "    \"debug_overlay_present_p99\": " << r.debug_present_ms.p99 << ",\n";
	ofs << "    \"shading_ao_shadow_agx\": " << r.shading_present_ms.avg << ",\n";
	ofs << "    \"shading_ao_shadow_agx_p99\": " << r.shading_present_ms.p99 << ",\n";
	ofs << "    \"spatial_query\": " << r.spatial_query_ms.avg << ",\n";
	ofs << "    \"spatial_query_p99\": " << r.spatial_query_ms.p99 << "\n";
	ofs << "  },\n";
	ofs << "  \"vram_mb\": {\n";
	ofs << "    \"brick_pool\": " << p_extra.vram_brick_pool_mb << ",\n";
	ofs << "    \"gbuffer_rt\": " << p_extra.vram_gbuffer_mb << ",\n";
	ofs << "    \"splat_buffers\": " << p_extra.vram_splat_mb << ",\n";
	ofs << "    \"total_delta\": " << (p_extra.vram_total_mb > 0u ? p_extra.vram_total_mb : r.vram_total_mb) << "\n";
	ofs << "  },\n";
	ofs << "  \"rtx3060_1080p_est_ms\": " << (r.total_gpu_ms.p95 * 1.95) << ",\n";
	ofs << "  \"rtx3060_est_note\": \"conservative_1.95x_heuristic_unverified_until_3060_hw_run\",\n";
	ofs << "  \"validation_errors_tracked\": false,\n";
	ofs << "  \"validation_errors\": 0\n";
	ofs << "}\n";
	ofs.flush();
	return ofs.good();
}

bool HFGpuProfiler::export_csv(const std::string &p_path) const {
	std::ofstream ofs(p_path, std::ios::out | std::ios::trunc);
	if (!ofs.is_open()) {
		return false;
	}
	ofs << "frame_index,scene_mode,render_mode,width,height,dirty_brick_rebuild_ms,primary_prep_ms,primary_core_ms,primary_resolve_ms,primary_visibility_ms,base_shading_ms,debug_present_ms,shading_present_ms,spatial_query_ms,total_gpu_ms,active_bricks,dirty_bricks,visible_bricks,vram_total_mb\n";
	ofs << std::fixed << std::setprecision(4);
	for (const FrameSample &f : history) {
		ofs << f.meta.frame_index << ","
			<< scene_mode_name(f.meta.scene_mode) << ","
			<< render_mode_name(f.meta.render_mode) << ","
			<< f.meta.width << ","
			<< f.meta.height << ","
			<< f.dirty_brick_rebuild_ms << ","
			<< f.primary_prep_ms << ","
			<< f.primary_core_ms << ","
			<< f.primary_resolve_ms << ","
			<< f.primary_visibility_ms << ","
			<< f.base_shading_ms << ","
			<< f.debug_present_ms << ","
			<< f.shading_present_ms << ","
			<< f.spatial_query_ms << ","
			<< f.total_gpu_ms << ","
			<< f.meta.active_bricks << ","
			<< f.meta.dirty_bricks << ","
			<< f.meta.visible_bricks << ","
			<< f.meta.vram_total_mb << "\n";
	}
	ofs.flush();
	return ofs.good();
}

#endif // HF_LUISA_RENDERER_ENABLED && VULKAN_ENABLED
