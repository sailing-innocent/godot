#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace luisa::compute {
class Command;
class Device;
class Stream;
template <typename T>
class Image;
} // namespace luisa::compute

// Callback bridge so HFSparseVoxelPipeline emits Vulkan timestamp markers
// into the active CommandList without pulling Vulkan/Godot headers into the LC DSL TU.
struct HFPassMarkerHooks {
	void *user = nullptr;
	uint32_t slot = 0u;
	luisa::compute::Command *(*begin_cmd)(void *user, uint32_t slot, uint64_t dep_buf, size_t dep_buf_size, uint64_t dep_tex) = nullptr;
	luisa::compute::Command *(*mark_cmd)(void *user, uint32_t slot, uint32_t mark, uint64_t dep_buf, size_t dep_buf_size, uint64_t dep_tex) = nullptr;
};

// Render paths selectable at runtime (Spike 1 Gate 1A / 1B / 1C).
enum HFRenderMode : uint32_t {
	HF_RENDER_EMPTY_GATE1A = 0u,    // Lightweight zero-readback composite baseline (<1.0ms @ 1440p)
	HF_RENDER_SPARSE_RAYMARCH = 1u, // Path A: 2-level TopGrid bitmask DDA + hardware trilinear brick march
	HF_RENDER_TETRA_SPLATTING = 2u, // Path B: Frustum-culled active bricks + Kuhn 6-tetrahedra compute splatting + SDF resolve
	HF_RENDER_WHITEBOX_FALLBACK = 3u,
};

// World scenes selectable at runtime (both share the 768x256x768 = 150,994,944 logical voxel grid).
enum HFSceneMode : uint32_t {
	HF_SCENE_HERO_GATE1C = 0u,   // Gate 1C: 1.5cm/voxel kiln courtyard + pure-code DSL live-clay hero + HAT-01/HAT-02 + 4-faction materials
	HF_SCENE_STRESS_150M = 1u,   // Gate 1B: 8.0cm/voxel 151M-voxel sculpted canyon/kiln ruins + 12 moving dynamic clay brushes
};

enum HFHatType : uint32_t {
	HF_HAT_BLANK_CLAY_CAP = 0u,  // HAT-01 空白泥坯帽
	HF_HAT_CONICAL_DOULI = 1u,   // HAT-02 粗陶斗笠
};

enum HFFactionMaterial : uint32_t {
	HF_MAT_LIVE_CLAY = 0u,       // 活泥 (fingerprints, warm SSS, wetness slump/darkening, dry_crack)
	HF_MAT_KINTSUGI_CLAY = 1u,   // 金缮残像 (terracotta + Voronoi warm kiln gold veins)
	HF_MAT_FIRED_PORCELAIN = 2u, // 过烧脆瓷 (zero fingerprints, mold seam line, hard clearcoat)
	HF_MAT_GLOSS_LACQUER = 3u,   // 彩漆行会/油漆小丑 (thick multi-color lacquer drips + peeling inner clay)
};

enum HFDebugViewMode : uint32_t {
	HF_DEBUG_LIT_AGX = 0u,
	HF_DEBUG_NORMALS = 1u,
	HF_DEBUG_HEATMAP = 2u,       // Ray steps (Path A) or Splat density/depth (Path B)
	HF_DEBUG_BRICK_GRID = 3u,    // Sparse brick boundaries & pool occupancy
	HF_DEBUG_CURVATURE_AO = 4u,
};

enum HFBrushOpType : uint32_t {
	HF_BRUSH_ADD_SMIN = 0u,
	HF_BRUSH_SUB_CARVE = 1u,
	HF_BRUSH_PAINT_WET = 2u,
};

// Pure POD brush entry passed from GDScript / stress generator to GPU.
struct HFBrushPod {
	float px = 0.0f;
	float py = 0.0f;
	float pz = 0.0f;
	float radius = 0.35f;
	uint32_t op_type = HF_BRUSH_ADD_SMIN;
	float smooth_k = 0.14f;
	float wetness = 0.8f;
	float dry_crack = 0.0f;
};

// Unified runtime parameters for Spike 1 (Gate 1A + Gate 1B + Gate 1C).
struct HFSparseVoxelParams {
	float time_sec = 0.0f;
	float camera_yaw = 0.42f;
	float camera_pitch_deg = 55.0f;
	float camera_dist = 4.8f;
	float camera_target_x = 0.0f;
	float camera_target_y = 0.75f;
	float camera_target_z = 0.0f;

	float wetness = 0.22f;
	float dry_crack = 0.15f;
	float hat_tilt_deg = 10.0f;
	uint32_t hat_type = HF_HAT_BLANK_CLAY_CAP;
	uint32_t faction_material = HF_MAT_LIVE_CLAY;
	uint32_t stop_motion_12fps = 0u;
	uint32_t debug_view = HF_DEBUG_LIT_AGX;
	uint32_t render_mode = HF_RENDER_SPARSE_RAYMARCH;
	uint32_t scene_mode = HF_SCENE_HERO_GATE1C;
	uint32_t stress_brushes_enabled = 1u;
};

struct HFSparseVoxelStats {
	uint64_t logical_voxels = 0u;
	uint32_t logical_bricks = 0u;
	uint32_t pool_capacity = 0u;
	uint32_t active_bricks = 0u;
	uint32_t dirty_bricks_last = 0u;
	uint32_t visible_bricks_last = 0u;
	uint32_t splat_tris_last = 0u;
	uint32_t vram_brick_pool_mb = 0u;
	uint32_t vram_gbuffer_mb = 0u;
	uint32_t vram_splat_mb = 0u;
	uint32_t vram_total_mb = 0u;
	double compile_ms = 0.0;
};

// Pure LuisaCompute C++20 Embedded DSL / Strict-XIR Global Sparse Voxel SDF Pipeline.
// Deliberately includes ZERO Godot headers to avoid macro/type collisions with <luisa/dsl/sugar.h>.
class HFSparseVoxelPipeline {
	struct Impl;
	std::unique_ptr<Impl> impl;

public:
	static constexpr uint32_t BRICK_DIM = 8u;
	static constexpr uint32_t BRICK_PAD = 10u;
	static constexpr uint32_t GRID_BX = 96u;
	static constexpr uint32_t GRID_BY = 32u;
	static constexpr uint32_t GRID_BZ = 96u;
	static constexpr uint32_t TOTAL_LOGICAL_BRICKS = GRID_BX * GRID_BY * GRID_BZ; // 294,912
	static constexpr uint64_t TOTAL_LOGICAL_VOXELS =
			uint64_t(GRID_BX * BRICK_DIM) * uint64_t(GRID_BY * BRICK_DIM) * uint64_t(GRID_BZ * BRICK_DIM); // 150,994,944 (> 1.50e8)
	static constexpr uint32_t TOP_X = GRID_BX / 4u; // 24
	static constexpr uint32_t TOP_Y = GRID_BY / 4u; // 8
	static constexpr uint32_t TOP_Z = GRID_BZ / 4u; // 24
	static constexpr uint32_t POOL_BX = 40u;
	static constexpr uint32_t POOL_BY = 32u;
	static constexpr uint32_t POOL_BZ = 40u;
	static constexpr uint32_t POOL_CAPACITY = POOL_BX * POOL_BY * POOL_BZ; // 51,200 surface bricks
	static constexpr uint32_t MAX_PERSISTENT_BRUSHES = 64u;
	static constexpr uint32_t MAX_DYNAMIC_BRUSHES = 32u; // up to 16 active + 16 previous-frame erase footprints
	static constexpr uint32_t MAX_DIRTY_PER_FRAME = 6144u;

	HFSparseVoxelPipeline();
	~HFSparseVoxelPipeline();

	HFSparseVoxelPipeline(const HFSparseVoxelPipeline &) = delete;
	HFSparseVoxelPipeline &operator=(const HFSparseVoxelPipeline &) = delete;

	bool initialize(luisa::compute::Device &p_device, luisa::compute::Stream &p_stream, double *r_compile_ms = nullptr);
	bool ensure_screen_targets(luisa::compute::Device &p_device, uint32_t p_width, uint32_t p_height);

	// Rebuild static sparse voxel world for p_scene_mode and reset persistent brushes.
	void rebuild_world(luisa::compute::Stream &p_stream, uint32_t p_scene_mode, const HFSparseVoxelParams &p_params);
	// Ensures the static world matches p_params.scene_mode before an output-writing pass begins.
	void ensure_world_ready(luisa::compute::Stream &p_stream, const HFSparseVoxelParams &p_params);

	// Add a persistent sculpting brush (clamped to MAX_PERSISTENT_BRUSHES) and mark its AABB dirty.
	void add_persistent_brush(const HFBrushPod &p_brush);
	void clear_persistent_brushes();

	// Dispatch one complete frame (Dirty Brick Rebuild -> Visibility [Path A or Path B] -> Shading/AO/Shadow/AgX -> output_img).
	// Inserts GPU Timestamp markers into p_stream when p_markers is non-null.
	void dispatch_frame(
			luisa::compute::Stream &p_stream,
			luisa::compute::Image<float> &p_output,
			uint32_t p_width,
			uint32_t p_height,
			const HFSparseVoxelParams &p_params,
			uint64_t p_frame_index,
			const HFPassMarkerHooks *p_markers = nullptr,
			bool p_synchronize = false);

	// Read back GPU brick counters (synchronizes stream; call only in self-tests / periodic stats snapshots).
	void refresh_gpu_counters(luisa::compute::Stream &p_stream);

	HFSparseVoxelStats get_stats() const noexcept;
	bool is_ready() const noexcept;
	void release() noexcept;
};
