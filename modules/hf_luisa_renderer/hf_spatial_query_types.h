#pragma once

#include <array>
#include <cstdint>
#include <vector>

// Render Spike 6 · Pure POD Types for GPU<->GDScript Bidirectional Spatial Queries,
// Capsule SDF Slide Collision (with Moving/Rotating Platform Carry), Area Coverage Reduction,
// and Zero-Stall 3-Frame Ring Async Readback.
//
// Deliberately includes ZERO Godot and ZERO LuisaCompute DSL headers.
// Zero gameplay rules live in C++; all gameplay/combat rules stay in GDScript!

namespace hf {

static constexpr uint32_t kQueryRingSize = 8u;
static constexpr uint32_t kMaxScreenPicks = 16u;
static constexpr uint32_t kMaxRaycasts = 256u;
static constexpr uint32_t kMaxSurfaceProbes = 512u;
static constexpr uint32_t kMaxCapsuleMoves = 128u;
static constexpr uint32_t kMaxAreaRegions = 8u;

// Layer/collision flags for spatial queries
enum HFQueryLayerMask : uint32_t {
	HF_QLAYER_WORLD = 1u << 0u,           // 3-Cascade WorldBrickField terrain & stamped static SDF
	HF_QLAYER_SOLID_INST = 1u << 1u,      // Dynamic solid instances (gears, columns, props, characters)
	HF_QLAYER_HATS = 1u << 2u,            // Dynamic hat instances (part_id == 2); default ON for rays, OFF for capsules
	HF_QLAYER_CHARACTERS = 1u << 3u,      // Dynamic character bodies (part_id == 1); optional capsule-vs-character push
};

// 1. PICK_SCREEN request & result
struct HFScreenPickReqPod {
	float x = 0.0f;           // pixel X (or normalized U in [0,1] if normalized_uv == true)
	float y = 0.0f;           // pixel Y (or normalized V in [0,1] if normalized_uv == true)
	bool normalized_uv = false;
};

struct HFScreenPickOutPod {
	bool hit = false;
	float depth = -1.0f;
	float world_pos[3] = { 0.0f, 0.0f, 0.0f };
	float normal[3] = { 0.0f, 1.0f, 0.0f };
	uint32_t entity_id = 0u;
	uint32_t part_id = 0u;
	uint32_t mat_id = 0u;
	float wetness = 0.0f;
	float thermal = 0.5f;
	float snow_frost = 0.0f;
	float paint_cover = 0.0f;
	float shelter_factor = 0.0f;
};

// 2. RAYCAST_BATCH request & result
struct HFRaycastReqPod {
	float origin[3] = { 0.0f, 1.0f, 0.0f };
	float dir[3] = { 0.0f, -1.0f, 0.0f };
	float max_dist = 50.0f;
	uint32_t ignore_entity_id = 0u;
	uint32_t layer_mask = HF_QLAYER_WORLD | HF_QLAYER_SOLID_INST | HF_QLAYER_HATS | HF_QLAYER_CHARACTERS;
};

struct HFRaycastOutPod {
	bool hit = false;
	float t = -1.0f;
	float world_pos[3] = { 0.0f, 0.0f, 0.0f };
	float normal[3] = { 0.0f, 1.0f, 0.0f };
	uint32_t entity_id = 0u;
	uint32_t part_id = 0u;
	uint32_t mat_id = 0u;
};

// 3. SURFACE_PROBE_BATCH request & result
struct HFSurfaceProbeReqPod {
	float world_pos[3] = { 0.0f, 0.0f, 0.0f };
	uint32_t ignore_entity_id = 0u;
	uint32_t layer_mask = HF_QLAYER_WORLD | HF_QLAYER_SOLID_INST | HF_QLAYER_CHARACTERS;
};

struct HFSurfaceProbeOutPod {
	float sdf_dist = 0.0f;
	float grad_normal[3] = { 0.0f, 1.0f, 0.0f };
	uint32_t mat_id = 0u;
	float wetness = 0.0f;
	float thermal = 0.5f;
	float snow_frost = 0.0f;
	float dry_crack_scorch = 0.0f;
	float paint_cover = 0.0f;
	float water_depth = 0.0f;
	float shelter_factor = 0.0f;
	uint32_t nearest_entity_id = 0u;
	uint32_t part_id = 0u;
};

// 4. CAPSULE_SLIDE_BATCH request & result
struct HFCapsuleMoveReqPod {
	float pos[3] = { 0.0f, 0.0f, 0.0f };         // Foot bottom center (world space)
	float delta_move[3] = { 0.0f, 0.0f, 0.0f };  // Desired displacement for this step
	float radius = 0.26f;
	float height = 1.15f;
	float max_slope_deg = 50.0f;
	uint32_t ignore_entity_id = 0u;
	uint32_t prev_standing_entity_id = 0u;
	uint32_t layer_mask = HF_QLAYER_WORLD | HF_QLAYER_SOLID_INST;
	uint32_t req_tag = 0u; // Echoed back in HFCapsuleMoveOutPod::req_tag for monotonic async reconciliation
};

struct HFCapsuleMoveOutPod {
	float resolved_pos[3] = { 0.0f, 0.0f, 0.0f };
	float velocity_out[3] = { 0.0f, 0.0f, 0.0f };
	bool grounded = false;
	float ground_normal[3] = { 0.0f, 1.0f, 0.0f };
	uint32_t standing_entity_id = 0u;
	float platform_delta_pos[3] = { 0.0f, 0.0f, 0.0f };
	float platform_delta_yaw = 0.0f;
	uint32_t foot_mat_id = 0u;
	float foot_wetness = 0.0f;
	float foot_thermal = 0.5f;
	float foot_snow_frost = 0.0f;
	float water_depth = 0.0f;
	float foot_paint_cover = 0.0f;
	float head_shelter_factor = 0.0f;
	uint32_t req_tag = 0u;
};

// 5. AREA_COVERAGE_REDUCE request & result
enum HFAreaShape : uint32_t {
	HF_AREA_SHAPE_CIRCLE = 0u,
	HF_AREA_SHAPE_AABB = 1u,
};

struct HFAreaCoverageReqPod {
	float center[3] = { 0.0f, 0.0f, 0.0f };
	float radius_or_half_x = 4.0f;
	float half_z = 4.0f;
	float step_m = 0.25f;
	float y_band_half = 2.5f;
	uint32_t shape = HF_AREA_SHAPE_CIRCLE;
};

struct HFAreaCoverageOutPod {
	uint32_t sample_count = 0u;
	float paint_cover_ratio = 0.0f;       // Fraction of surface with paint_cover > 0.5
	float scorch_crust_ratio = 0.0f;      // Fraction of surface with dry_crack_scorch > 0.5
	float mean_wetness = 0.0f;
	float mean_thermal = 0.5f;
	float mean_snow_frost = 0.0f;
	// Material breakdown across 6 primary world archetypes:
	// [0]=WastelandEarth, [1]=LiveClay, [2]=Porcelain, [3]=KilnBrick, [4]=IronBrass, [5]=FactoryStone/Other
	std::array<float, 6u> mat_ratios = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
};

// Runtime diagnostics for Spike 6 Pass Q & zero-stall ring readback
struct HFSpatialQueryStatsPod {
	uint64_t submitted_seq = 0u;
	uint64_t completed_seq = 0u;
	uint32_t last_pick_count = 0u;
	uint32_t last_ray_count = 0u;
	uint32_t last_probe_count = 0u;
	uint32_t last_capsule_count = 0u;
	uint32_t last_area_count = 0u;
	double last_cpu_consume_wait_ms = 0.0; // Must remain strictly 0.0ms in async mode!
	uint32_t vram_query_mb = 1u;
	double compile_ms = 0.0;
};

} // namespace hf
