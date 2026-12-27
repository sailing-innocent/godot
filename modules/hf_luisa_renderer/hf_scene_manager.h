#pragma once

#include "hf_sdf_ir.h"
#include "hf_voxel_types.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace luisa::compute {
class CommandList;
class Device;
class Stream;
} // namespace luisa::compute

namespace hf {
struct HFSceneGpuView;
} // namespace hf

struct HFGpuSdfOp;
struct HFGpuStampDesc;

// Render Spike 3 Dynamic Scene Graph Manager (HFSceneManager).
//
// Owns:
//  - Pure-Code Asset Blueprint Registry & GPU SDF IR SSBO (HFGpuSdfOp[] + HFGpuBlueprintDesc[])
//  - Object-Local Brick Auto-Cache (64 slots x 34^3 HALF1+BYTE4 atlas for rigid blueprints > 24 ops)
//  - 4-Level Socket Hierarchy Solver (up to 4,096 dynamic instances)
//  - GPU Screen 16x16 Tile Instance Culling Pass (k_clear_tiles -> k_project_instances -> k_scatter_tiles)
//  - Static World Stamp Builder (emits HFGpuStampDesc for HFSparseVoxelField::stamp_blueprints)
//
// Deliberately includes ZERO Godot headers.
class HFSceneManager {
	struct Impl;
	std::unique_ptr<Impl> impl;

public:
	HFSceneManager();
	~HFSceneManager();

	HFSceneManager(const HFSceneManager &) = delete;
	HFSceneManager &operator=(const HFSceneManager &) = delete;

	bool initialize(luisa::compute::Device &p_device, double *r_compile_ms = nullptr);
	void release() noexcept;
	bool is_ready() const noexcept;

	// Blueprint registration & hot reload
	bool register_blueprint(const hf::HFBlueprintPod &p_bp, std::string *r_err = nullptr);
	bool reload_blueprint(const hf::HFBlueprintPod &p_bp, uint32_t *r_affected_instances = nullptr, double *r_reload_ms = nullptr, std::string *r_err = nullptr);
	bool has_blueprint(const std::string &p_id) const;

	// Dynamic instance lifecycle & 4-level socket hierarchy
	uint32_t spawn_instance(const hf::HFInstanceDescPod &p_desc);
	bool remove_instance(uint32_t p_instance_id);
	void clear_instances();
	bool update_instance_transform(uint32_t p_instance_id, const float p_pos[3], const float p_rot_rad[3], float p_scale);
	bool update_instance_material(uint32_t p_instance_id, int32_t p_mat_override, uint32_t p_part_id, float p_smin_k);
	bool attach_to_socket(uint32_t p_instance_id, uint32_t p_parent_id, const std::string &p_socket_name, const float p_local_pos[3], const float p_local_rot_rad[3], float p_scale = 1.0f);

	// Spike 5 deformation & semantic bus helpers (zero gameplay rules)
	bool set_instance_pose_offset(
			uint32_t p_instance_id,
			const float p_pos_off[3],
			const float p_rot_off_rad[3],
			float p_scale_mul,
			bool p_hidden,
			float p_aabb_pad_extra = 0.0f);
	bool set_instance_smin_world_k(uint32_t p_instance_id, float p_smin_k);
	bool get_instance_world_info(
			uint32_t p_instance_id,
			hf::HFInstanceDescPod *r_desc,
			float r_world_pos[3],
			float r_world_rot_basis_up[3] = nullptr) const;
	bool get_socket_world_pos(uint32_t p_parent_id, const std::string &p_socket_name, float r_world_pos[3]) const;
	std::vector<uint32_t> get_children_of(uint32_t p_parent_id, const std::string &p_socket_filter = std::string()) const;
	std::vector<uint32_t> list_alive_instance_ids() const;

	// Build a GPU static-world stamp descriptor from a registered blueprint + world transform
	bool build_world_stamp_desc(const hf::HFWorldStampPod &p_stamp, HFGpuStampDesc &r_gpu_desc) const;
	void record_static_stamp_count(uint32_t p_delta, bool p_reset = false);

	// Sync dirty blueprints, bake any pending Object-Local Bricks, solve 4-level socket hierarchy,
	// upload dirty GPU SSBOs, and record GPU 16x16 Tile Culling into p_cmd_list.
	bool sync_and_record_tile_cull(
			luisa::compute::CommandList &p_cmd_list,
			const hf::HFSpike2Params &p_params,
			uint32_t p_screen_w,
			uint32_t p_screen_h);

	// Ensure ops_buf is uploaded immediately before synchronous static world stamping!
	void flush_ops_to_gpu(luisa::compute::Stream &p_stream);

	// Synchronously bake any pending PhaseTree Sparse 64^3 PhaseBricks and measure GPU bake latency (ms).
	double flush_phasetree_bakes_sync(luisa::compute::Stream &p_stream);

	// Read back visible_instances_last & PhaseBrick pool usage counters (call only in perf_report/self-tests).
	void refresh_gpu_counters(luisa::compute::Stream &p_stream);

	hf::HFSceneGpuView get_gpu_view() const noexcept;
	uint64_t get_tile_counts_handle() const noexcept;
	size_t get_tile_counts_size_bytes() const noexcept;
	hf::HFSceneManagerStats get_stats() const noexcept;
	double get_compile_ms() const noexcept;
};
