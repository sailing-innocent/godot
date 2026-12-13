#pragma once

#include "hf_voxel_types.h"

#include <cstdint>
#include <memory>

namespace luisa::compute {
class Command;
class CommandList;
class Device;
class Stream;
} // namespace luisa::compute

class HFSceneManager;

namespace hf {
struct HFWorldGpuView;
struct HFSceneGpuView;
struct HFWorldStampPod;
} // namespace hf

struct HFGpuStampDesc;

// Callback bridge matching Spike 1's HFGpuProfiler marker hooks.
struct HFS2MarkerHooks {
	void *user = nullptr;
	uint32_t slot = 0u;
	luisa::compute::Command *(*begin_cmd)(void *user, uint32_t slot, uint64_t dep_buf, size_t dep_buf_size, uint64_t dep_tex) = nullptr;
	luisa::compute::Command *(*mark_cmd)(void *user, uint32_t slot, uint32_t mark, uint64_t dep_buf, size_t dep_buf_size, uint64_t dep_tex) = nullptr;
};

// Render Spike 2 Global 3-Cascade Clipmap Sparse Brick Voxel Field (WorldBrickField).
//
// Owns:
//  - 3 nested clipmap cascades (24m @ 3.125cm, 64m @ 12.5cm, 192m @ 50cm -> 321.9M logical voxels)
//  - Shared 98,304-slot 10x10x10 padded Brick Pool (HALF1 SDF + 2x BYTE4 AttrA/AttrB)
//  - 3-level spatial index (IndirectionTable + 64-bit TopGrid occupancy + coarse distance lower-bound)
//  - Lock-free GPU FreeBrickStack with exact slot reclamation
//  - Camera-distance-prioritized frame-budgeted DirtyBrickQueue (default 2,048 bricks/frame)
//  - Strict-XIR Pass 0 (DirtyBrickUpdate) kernels
//
// Deliberately includes ZERO Godot headers.
class HFSparseVoxelField {
	struct Impl;
	std::unique_ptr<Impl> impl;

public:
	HFSparseVoxelField();
	~HFSparseVoxelField();

	HFSparseVoxelField(const HFSparseVoxelField &) = delete;
	HFSparseVoxelField &operator=(const HFSparseVoxelField &) = delete;

	bool initialize(luisa::compute::Device &p_device, luisa::compute::Stream &p_stream, double *r_compile_ms = nullptr);
	void release() noexcept;
	bool is_ready() const noexcept;

	// Build/reset the entire 3-cascade procedural world (TS-02) cleanly and reset edit history.
	void rebuild_world(luisa::compute::Stream &p_stream, const hf::HFSpike2Params &p_params);
	void ensure_world_ready(luisa::compute::Stream &p_stream, const hf::HFSpike2Params &p_params);

	// Submit a persistent sculpting / environment attribute brush into the incremental edit queue.
	void submit_brush(const hf::HFVoxelBrushPod &p_brush);

	// Clear all dynamic edits and reset cleanly to static baseline.
	void clear_dynamic_voxels(luisa::compute::Stream &p_stream, const hf::HFSpike2Params &p_params);

	// Spike 3 Static-World Stamping: bake (or revert) a compiled HF-DSL blueprint directly into WorldBrickField!
	// Zero per-frame traversal cost; returns GPU stamp time in ms.
	double stamp_blueprint_to_world(
			luisa::compute::Stream &p_stream,
			const hf::HFSceneGpuView &p_scene_view,
			const HFGpuStampDesc &p_stamp,
			const hf::HFSpike2Params &p_params);

	double stamp_world_from_scene(
			luisa::compute::Stream &p_stream,
			HFSceneManager &p_scene,
			const hf::HFWorldStampPod &p_stamp,
			const hf::HFSpike2Params &p_params);

	// Record Pass 0 (DirtyBrickUpdate + TopGrid coarse distance update) into p_cmd_list.
	// Returns true if any dirty work was dispatched this frame.
	bool record_pass0_dirty_update(
			luisa::compute::CommandList &p_cmd_list,
			const hf::HFSpike2Params &p_params,
			uint32_t p_screen_w,
			uint32_t p_screen_h,
			uint64_t p_frame_index);

	// Read back GPU brick/free-stack/reclaim counters (synchronizes stream; call on stats/self-test only).
	void refresh_gpu_counters(luisa::compute::Stream &p_stream);

	// Access GPU resource handles for HFGBufferPipeline Pass 1 & Pass 2.
	hf::HFWorldGpuView get_gpu_view() const noexcept;

	// Primary dependency anchors for Vulkan GPU timestamp barriers.
	uint64_t get_counters_handle() const noexcept;
	size_t get_counters_size_bytes() const noexcept;
	uint64_t get_sdf_atlas_handle() const noexcept;

	hf::HFWorldFieldStats get_stats() const noexcept;
};
