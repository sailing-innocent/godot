#pragma once

#include <array>
#include <cstdint>

// Pure POD types, constants, and cross-module contracts shared between:
// - HFSparseVoxelField (3-Cascade Clipmap WorldBrickField)
// - HFGBufferPipeline  (Unified G-Buffer & 4-Pass Strict-XIR Pipeline)
// - HFGpuProfiler      (Vulkan Timestamp Query Profiler)
// - HFLuisaRenderer    (Godot Singleton Bridge)
//
// Deliberately includes ZERO Godot and ZERO LuisaCompute DSL headers.

namespace hf {

static constexpr uint32_t kNumCascades = 3u;
static constexpr uint32_t kBrickDim = 8u;
static constexpr uint32_t kBrickPad = 10u; // 8^3 core + 1-voxel halo border on all 6 faces

// 3-Cascade Clipmap Brick Grid Dimensions (Spike 2 Section II.1):
//   Cascade 0:  24m x 12m x  24m @ 3.125cm/voxel (0.25m/brick) ->  96 x 48 x 96 = 442,368 bricks (226.49M voxels)
//   Cascade 1:  64m x 32m x  64m @ 12.50cm/voxel (1.00m/brick) ->  64 x 32 x 64 = 131,072 bricks ( 67.11M voxels)
//   Cascade 2: 192m x 96m x 192m @ 50.00cm/voxel (4.00m/brick) ->  48 x 24 x 48 =  55,296 bricks ( 28.31M voxels)
//   Total: 628,736 logical bricks = 321,912,832 logical voxels (> 3.21e8)
static constexpr uint32_t kC0BX = 96u, kC0BY = 48u, kC0BZ = 96u;
static constexpr uint32_t kC1BX = 64u, kC1BY = 32u, kC1BZ = 64u;
static constexpr uint32_t kC2BX = 48u, kC2BY = 24u, kC2BZ = 48u;

static constexpr uint32_t kC0Bricks = kC0BX * kC0BY * kC0BZ; // 442,368
static constexpr uint32_t kC1Bricks = kC1BX * kC1BY * kC1BZ; // 131,072
static constexpr uint32_t kC2Bricks = kC2BX * kC2BY * kC2BZ; //  55,296
static constexpr uint32_t kTotalLogicalBricks = kC0Bricks + kC1Bricks + kC2Bricks; // 628,736

static constexpr uint32_t kC0BrickOffset = 0u;
static constexpr uint32_t kC1BrickOffset = kC0Bricks;
static constexpr uint32_t kC2BrickOffset = kC0Bricks + kC1Bricks;

static constexpr uint64_t kTotalLogicalVoxels =
		uint64_t(kTotalLogicalBricks) * uint64_t(kBrickDim * kBrickDim * kBrickDim); // 321,912,832

// TopGrid 4x4x4 Macro Cell Dimensions:
static constexpr uint32_t kC0TX = kC0BX / 4u, kC0TY = kC0BY / 4u, kC0TZ = kC0BZ / 4u; // 24 x 12 x 24 = 6,912
static constexpr uint32_t kC1TX = kC1BX / 4u, kC1TY = kC1BY / 4u, kC1TZ = kC1BZ / 4u; // 16 x  8 x 16 = 2,048
static constexpr uint32_t kC2TX = kC2BX / 4u, kC2TY = kC2BY / 4u, kC2TZ = kC2BZ / 4u; // 12 x  6 x 12 =   864

static constexpr uint32_t kC0Top = kC0TX * kC0TY * kC0TZ; // 6,912
static constexpr uint32_t kC1Top = kC1TX * kC1TY * kC1TZ; // 2,048
static constexpr uint32_t kC2Top = kC2TX * kC2TY * kC2TZ; //   864
static constexpr uint32_t kTotalTopCells = kC0Top + kC1Top + kC2Top; // 9,824

static constexpr uint32_t kC0TopOffset = 0u;
static constexpr uint32_t kC1TopOffset = kC0Top;
static constexpr uint32_t kC2TopOffset = kC0Top + kC1Top;

// Shared Sparse Brick Pool Capacity (all 3 cascades draw from one dynamic pool):
//   48 x 32 x 64 = 98,304 surface bricks (480 x 320 x 640 padded texels)
//   SDF Atlas (HALF1):       187.5 MiB
//   AttrA Atlas (BYTE4):     375.0 MiB  (mat_id, wetness, snow_frost, paint_cover)
//   AttrB Atlas (BYTE4):     375.0 MiB  (thermal, dry_crack_scorch, paint_palette_idx, flags)
//   AttrA + AttrB combined = 750.0 MiB (<= 768 MB Spike 2 budget)
//   Total Atlas VRAM       = 937.5 MiB (total delta w/ 1440p G-Buffer ~= 1.1 GB << 2.0 GB redline)
static constexpr uint32_t kPoolBX = 48u;
static constexpr uint32_t kPoolBY = 32u;
static constexpr uint32_t kPoolBZ = 64u;
static constexpr uint32_t kPoolCapacity = kPoolBX * kPoolBY * kPoolBZ; // 98,304
static constexpr uint32_t kAtlasW = kPoolBX * kBrickPad; // 480
static constexpr uint32_t kAtlasH = kPoolBY * kBrickPad; // 320
static constexpr uint32_t kAtlasD = kPoolBZ * kBrickPad; // 640

static constexpr uint32_t kEditLogCapacity = 512u; // power of two ring buffer for persistent edits
static constexpr uint32_t kMaxPendingDirty = 131072u;
static constexpr uint32_t kMaxMarkBrushesPerFrame = 64u;
static constexpr uint32_t kDefaultDirtyBudget = 2048u;
static constexpr uint32_t kNumPriorityBuckets = 16u;

// Indirection table bit encoding (Spike 2 Section II.1):
//   High 2 bits: 00 = EMPTY_OUTSIDE, 01 = ALLOCATED, 10 = EMPTY_INSIDE
//   Low 30 bits: pool slot index (0 .. kPoolCapacity - 1)
static constexpr uint32_t kIndEmptyOutside = 0x00000000u;
static constexpr uint32_t kIndAllocatedBit = 0x40000000u;
static constexpr uint32_t kIndEmptyInside = 0x80000000u;
static constexpr uint32_t kIndSlotMask = 0x3FFFFFFFu;

// AttrB.flags bits
static constexpr uint32_t kFlagUserEdited = 1u << 0u;
static constexpr uint32_t kFlagSheltered = 1u << 1u;

// World Material Archetype IDs (compatible with Spike 4 9-material table)
enum HFWorldMatId : uint32_t {
	HF_WMAT_WASTELAND_EARTH = 0u,   // Porous mud / wasteland ground
	HF_WMAT_LIVE_CLAY = 1u,         // Sculpted live clay deposits
	HF_WMAT_PORCELAIN_SHARD = 2u,   // Broken porcelain slope (dense/non-porous)
	HF_WMAT_KILN_BRICK = 3u,        // Red kiln brick & arches (porous)
	HF_WMAT_IRON_TROUGH = 4u,       // Cast iron drainage trough & industrial girders (dense)
	HF_WMAT_FACTORY_STONE = 5u,     // Distant monolithic factory walls & Babel tower
};

// Brush geometry shapes (Spike 2 Section II.2)
enum HFVoxelBrushShape : uint32_t {
	HF_VBRUSH_SHAPE_SPHERE = 0u,
	HF_VBRUSH_SHAPE_CAPSULE = 1u,
	HF_VBRUSH_SHAPE_CONE = 2u,
	HF_VBRUSH_SHAPE_NOISE_BLOB = 3u,
};

// Brush operations (Spike 2 Section II.2)
enum HFVoxelBrushOp : uint32_t {
	HF_VBRUSH_OP_ADD = 0u,    // Hard union
	HF_VBRUSH_OP_SUB = 1u,    // Smooth/hard carve
	HF_VBRUSH_OP_SMIN = 2u,   // Soft mud fusion
	HF_VBRUSH_OP_PAINT = 3u,  // Paint cover + palette (e.g. pure white primer)
	HF_VBRUSH_OP_WET = 4u,    // Splash water / wet mud
	HF_VBRUSH_OP_HEAT = 5u,   // Kiln fire / heat scorch + dry crack
	HF_VBRUSH_OP_FREEZE = 6u, // Snow / frost + cold thermal
	HF_VBRUSH_OP_WATER = 7u,  // Deep water soak + cooling
	HF_VBRUSH_OP_REVERT = 8u, // Revert volume back to clean static terrain
	HF_VBRUSH_OP_ERASE_MARK = 99u, // Internal dirty-only footprint marker
};

// Spike 2 & Spike 3 Debug Overlay Visualization Modes
enum HFSpike2DebugView : uint32_t {
	HF_S2_DEBUG_LIT = 0u,
	HF_S2_DEBUG_NORMALS = 1u,
	HF_S2_DEBUG_BRICK_HEATMAP = 2u,
	HF_S2_DEBUG_RAY_STEPS = 3u,
	HF_S2_DEBUG_CASCADE_LOD = 4u,
	HF_S2_DEBUG_ENV_CHANNELS = 5u,
	HF_S2_DEBUG_CURVATURE_AO = 6u,
	HF_S2_DEBUG_SILHOUETTE = 7u,    // ART-BENCH-02 pure black dynamic entity silhouette
	HF_S2_DEBUG_ENTITY_ID = 8u,     // Per-entity & part_id vivid false color
	HF_S2_DEBUG_SILHOUETTE_64 = 9u, // 64x64 quantized thumbnail silhouette check
	HF_S2_DEBUG_SHADOW_AO = 10u,    // Spike 4 half-res bilateral shadow & Cone AO view
	HF_S2_DEBUG_ALBEDO_ROUGH = 11u, // Spike 4 procedural material albedo (left) & roughness (right)
	HF_S2_DEBUG_ENV_MODIFIER = 12u, // Spike 4 effective wet/snow/thermal/shelter env state
	HF_S2_DEBUG_PHASE_ID = 13u,     // PhaseTree: active multiphase ID (0..7) + crisp interface contour lines
	HF_S2_DEBUG_PHASE_PROX = 14u,   // PhaseTree: secondary phase distance d1 & cross-phase proximity channels
};

// Host POD for voxel brush submission from GDScript / self-tests
struct HFVoxelBrushPod {
	float px = 0.0f;
	float py = 0.0f;
	float pz = 0.0f;
	float radius = 0.75f;

	float bx = 0.0f; // Capsule end point or cone axis/height
	float by = 0.0f;
	float bz = 0.0f;
	float smooth_k = 0.25f;

	uint32_t shape = HF_VBRUSH_SHAPE_SPHERE;
	uint32_t op = HF_VBRUSH_OP_SMIN;
	float strength = 1.0f;
	int32_t mat_id = -1; // -1 = auto / keep
	uint32_t paint_palette_idx = 0u; // 0 = pure white primer
};

// Runtime parameters for Spike 2 3-Cascade G-Buffer pipeline
struct HFSpike2Params {
	float time_sec = 0.0f;
	float camera_yaw = 0.52f;
	float camera_pitch_deg = 42.0f;
	float camera_dist = 18.0f;
	float camera_fov_deg = 0.0f; // <= 0 uses legacy focal=1.85; >0 computes focal = 1 / tan(fov_deg * 0.5)
	float camera_target_x = 0.0f;
	float camera_target_y = 0.4f;
	float camera_target_z = 0.0f;

	float clip_center_x = 0.0f;
	float clip_center_y = 0.0f;
	float clip_center_z = 0.0f;

	uint32_t debug_view = HF_S2_DEBUG_LIT;
	uint32_t stress_brushes_enabled = 0u;
	uint32_t dirty_budget_per_frame = kDefaultDirtyBudget;
	uint32_t scene_variant = 0u; // 0 = TS-02 160m wasteland

	// PhaseTree Multiphase SDF backend & live A/B comparison controls (feat/phasetree-sdf)
	uint32_t sdf_backend = 3u;     // 0=legacy scalar, 1=phasetree_analytic, 2=phasetree_brick (64^3), 3=phasetree_hybrid (Brick+Exact narrow band)
	uint32_t pt_flags = 3u;        // bit 0 = refract_enabled, bit 1 = cross_phase_shading
	float compare_split_x = 0.0f;  // 0.0 = off; (0..1) = live split screen (left=Legacy Scalar, right=PhaseTree)
};

// Aggregated stats for Spike 2 sparse voxel field + G-Buffer
struct HFWorldFieldStats {
	uint64_t logical_voxels = kTotalLogicalVoxels;
	uint32_t logical_bricks = kTotalLogicalBricks;
	uint32_t pool_capacity = kPoolCapacity;

	uint32_t active_bricks_total = 0u;
	std::array<uint32_t, kNumCascades> active_bricks_cascade = { 0u, 0u, 0u };
	uint32_t free_bricks = kPoolCapacity;
	uint32_t dirty_bricks_last = 0u;
	uint32_t deferred_dirty_bricks = 0u;
	uint32_t reclaimed_bricks_total = 0u;
	uint32_t allocated_bricks_total = 0u;

	uint32_t vram_sdf_atlas_mb = 0u;
	uint32_t vram_attr_atlas_mb = 0u;
	uint32_t vram_index_queues_mb = 0u;
	uint32_t vram_gbuffer_mb = 0u;
	uint32_t vram_total_mb = 0u;

	double compile_ms = 0.0;
};

// Result of a 1-pixel G-Buffer screen pick
struct HFPickResult {
	bool hit = false;
	float depth = -1.0f;
	float px = 0.0f, py = 0.0f, pz = 0.0f;
	float nx = 0.0f, ny = 1.0f, nz = 0.0f;
	uint32_t cascade_id = 0u;
	uint32_t mat_id = 0u;
	uint32_t entity_id = 0u;
	uint32_t part_id = 0u;
};

// Result of automated G-Buffer brick & cascade seam continuity verification
struct HFSeamContinuityReport {
	uint32_t brick_boundary_pairs = 0u;
	uint32_t brick_seam_violations = 0u;
	float brick_max_normal_angle_deg = 0.0f;
	float brick_p95_normal_angle_deg = 0.0f;

	uint32_t cascade_boundary_pairs = 0u;
	uint32_t cascade_hole_count = 0u;
	float cascade_max_normal_angle_deg = 0.0f;
	float cascade_max_depth_jump_m = 0.0f;
};

} // namespace hf
