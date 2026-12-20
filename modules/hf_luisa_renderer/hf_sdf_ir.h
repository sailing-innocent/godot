#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

// Render Spike 3 · HF-DSL v1 Pure-Code SDF IR & Scene Graph POD Types.
// Deliberately includes ZERO Godot and ZERO LuisaCompute DSL headers.

namespace hf {

static constexpr uint32_t kMaxBlueprints = 256u;
static constexpr uint32_t kMaxSdfOps = 16384u;
static constexpr uint32_t kMaxDynamicInstances = 4096u;
static constexpr uint32_t kMaxLocalBrickSlots = 64u;
static constexpr uint32_t kLocalBrickDim = 32u;
static constexpr uint32_t kLocalBrickPad = 34u; // 32^3 core + 1-voxel halo border
static constexpr uint32_t kLocalBrickAtlasGrid = 4u; // 4x4x4 = 64 slots -> 136x136x136 atlas (~15 MB!)
static constexpr uint32_t kLocalBrickAtlasDim = kLocalBrickAtlasGrid * kLocalBrickPad; // 136
static constexpr uint32_t kAutoBakeOpThreshold = 24u; // Spike 3 Section II.2: rigid blueprints > 24 ops auto-bake!

static constexpr uint32_t kTileSize = 16u;
static constexpr uint32_t kMaxTileX = 256u; // supports up to 4096px wide
static constexpr uint32_t kMaxTileY = 160u; // supports up to 2560px tall
static constexpr uint32_t kMaxInstancesPerTile = 32u;

// HF-DSL v1 Primitive & Hand-Sculpted Modifier OpCodes (Spike 3 Section II.1)
enum HFSdfOpCode : uint32_t {
	HF_OP_SPHERE = 0u,
	HF_OP_ELLIPSOID = 1u,
	HF_OP_CAPSULE = 2u,
	HF_OP_ROUNDED_CONE = 3u,
	HF_OP_ROUNDED_BOX = 4u,
	HF_OP_TORUS = 5u,
	HF_OP_HEX_PRISM = 6u,
	HF_OP_GEAR_WHEEL = 7u,
	HF_OP_SPLINE_TUBE = 8u,

	// Hand-sculpted anti-plasticity & domain modifiers
	HF_OP_ASYM_WARP = 16u,
	HF_OP_THUMB_INDENT = 17u,
	HF_OP_CLAY_ROUND = 18u,
	HF_OP_SHELL_OFFSET = 19u,
	HF_OP_SYMMETRY_MIRROR = 20u,
	HF_OP_POLAR_REPEAT = 21u,
	HF_OP_LOCAL_XFORM = 22u,
};

// HF-DSL v1 CSG Combine Operators
enum HFSdfCombineOp : uint32_t {
	HF_CSG_UNION = 0u,
	HF_CSG_SUBTRACT = 1u,
	HF_CSG_INTERSECT = 2u,
	HF_CSG_SMIN = 3u,
	HF_CSG_SMAX = 4u,         // smooth subtract: smax(d, -prim, k)
	HF_CSG_CHAMFER_UNION = 5u,
	HF_CSG_SINTERSECT = 6u,   // smooth intersect: smax(d, prim, k)
};

// Material archetype IDs unifying Spike 2 world + Spike 3/4 9-material family
enum HFAssetMatId : uint32_t {
	HF_AMAT_WASTELAND_EARTH = 0u,
	HF_AMAT_LIVE_CLAY = 1u,
	HF_AMAT_PORCELAIN = 2u,
	HF_AMAT_KILN_BRICK = 3u,
	HF_AMAT_IRON_BRASS = 4u,
	HF_AMAT_FACTORY_STONE = 5u,
	HF_AMAT_KINTSUGI_CLAY = 6u,
	HF_AMAT_GLOSS_LACQUER = 7u,
	HF_AMAT_BOTANICAL_GLAZE = 8u,
	HF_AMAT_PRIMER_WHITE = 9u,
	HF_AMAT_WOOD_STRAW = 10u,
	HF_AMAT_EMISSIVE_LAMP = 11u,
	HF_AMAT_GLASS_CONDUIT = 12u,
	HF_AMAT_TAR_BLACK = 13u,
	// Wave 1 / Spike 9 storybook craft material expansion (100% backward compatible)
	HF_AMAT_CELADON_GLAZE = 14u,       // Song Celadon translucent jade glaze + ice-crackle + fine kintsugi gold
	HF_AMAT_GLOWING_EMBERS_KILN = 15u, // 3D charred kiln charcoal chunks + deep incandescent orange-gold ember bed
	HF_AMAT_TERRACOTTA_PAVING = 16u,   // Hand-sculpted terracotta plaza / radial stone brick paving
	HF_AMAT_WOVEN_CRAFT = 17u,         // Interlaced bamboo/straw/clay-cloth woven micro-relief
};

// Pure host POD for one compiled SDF IR instruction (matches GPU HFGpuSdfOp 1-to-1)
struct HFSdfOpPod {
	float p0[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	float p1[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	float p2[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	uint32_t op_code = HF_OP_SPHERE;
	uint32_t combine_op = HF_CSG_UNION;
	uint32_t mat_id = HF_AMAT_LIVE_CLAY;
	uint32_t aux = 0u;
};

struct HFSocketPod {
	std::string name;
	float pos[3] = { 0.0f, 0.0f, 0.0f };
	float rot_rad[3] = { 0.0f, 0.0f, 0.0f }; // Euler XYZ radians
};

struct HFBlueprintPod {
	std::string blueprint_id;
	std::string category = "prop"; // character / hat / prop / architecture
	float bounds_min[3] = { -1.0f, -1.0f, -1.0f };
	float bounds_max[3] = { 1.0f, 1.0f, 1.0f };
	bool rigid = true;
	bool allow_brick_cache = true;
	uint32_t default_mat_id = HF_AMAT_LIVE_CLAY;
	std::vector<HFSocketPod> sockets;
	std::vector<HFSdfOpPod> ops;
};

// Host-side dynamic instance descriptor (4-level socket hierarchy supported)
struct HFInstanceDescPod {
	uint32_t instance_id = 0u; // 1..4095 (0 = invalid)
	std::string blueprint_id;
	uint32_t parent_id = 0u;
	std::string socket_name;

	float pos[3] = { 0.0f, 0.0f, 0.0f };
	float rot_rad[3] = { 0.0f, 0.0f, 0.0f };
	float scale = 1.0f;

	int32_t material_override = -1;
	uint32_t part_id = 0u; // 1=body, 2=hat, 3=prop
	float smin_world_k = 0.0f;
	uint32_t flags = 0u; // bit 0 = stop_motion_12fps, bit 1 = visible (default 1)
};

// Static world stamp descriptor
struct HFWorldStampPod {
	std::string blueprint_id;
	float pos[3] = { 0.0f, 0.0f, 0.0f };
	float rot_rad[3] = { 0.0f, 0.0f, 0.0f };
	float scale = 1.0f;
	uint32_t combine_op = HF_CSG_SMIN;
	float smooth_k = 0.16f;
	int32_t mat_override = -1;
	bool revert_only = false;
};

struct HFSceneManagerStats {
	uint32_t blueprint_count = 0u;
	uint32_t total_ir_ops = 0u;
	uint32_t baked_local_bricks = 0u;
	uint32_t active_instances = 0u;
	uint32_t visible_instances_last = 0u;
	uint32_t static_stamp_count = 0u;
	double last_cpu_sync_ms = 0.0;
	double last_reload_ms = 0.0;
	uint32_t vram_scene_mb = 0u;
};

// Silhouette projection & 64x64 mask result for ART-BENCH-02 verification
struct HFSilhouetteAnalysisResult {
	uint32_t body_pixels = 0u;
	uint32_t hat_pixels = 0u;
	uint32_t total_pixels = 0u;
	float hat_area_ratio = 0.0f;
	uint32_t bbox_min_x = 0u, bbox_min_y = 0u;
	uint32_t bbox_max_x = 0u, bbox_max_y = 0u;
	std::array<uint8_t, 64u * 64u> mask_64x64 = {};
};

// Parsing & validation helpers (implemented in hf_sdf_ir.cpp)
uint32_t parse_sdf_op_code(const std::string &p_name);
uint32_t parse_sdf_combine_op(const std::string &p_name);
uint32_t parse_asset_mat_id(const std::string &p_name);
bool validate_blueprint_pod(const HFBlueprintPod &p_bp, std::string &r_error);

} // namespace hf
