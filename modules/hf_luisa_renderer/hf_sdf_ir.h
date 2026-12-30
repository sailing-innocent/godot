#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

// Render Spike 3 · HF-DSL v1 Pure-Code SDF IR & Scene Graph POD Types.
// Deliberately includes ZERO Godot and ZERO LuisaCompute DSL headers.

namespace hf {

static constexpr uint32_t kMaxBlueprints = 256u;
static constexpr uint32_t kMaxSdfOps = 65536u;
static constexpr uint32_t kMaxOpsPerBlueprint = 384u;
static constexpr uint32_t kMaxDynamicInstances = 4096u;
static constexpr uint32_t kMaxLocalBrickSlots = 64u;
static constexpr uint32_t kLocalBrickDim = 32u;
static constexpr uint32_t kLocalBrickPad = 34u; // 32^3 core + 1-voxel halo border
static constexpr uint32_t kLocalBrickAtlasGrid = 4u; // 4x4x4 = 64 slots -> 136x136x136 atlas (~15 MB!)
static constexpr uint32_t kLocalBrickAtlasDim = kLocalBrickAtlasGrid * kLocalBrickPad; // 136
static constexpr uint32_t kAutoBakeOpThreshold = 24u; // Spike 3 Section II.2: rigid blueprints > 24 ops auto-bake!

// PhaseTree Multiphase SDF & Sparse 64^3 Top-2 Object-Local PhaseBrick Constants (feat/phasetree-sdf)
static constexpr uint32_t kMaxPhaseSlots = 8u;
static constexpr uint32_t kMaxPtBrickBlueprints = 48u;
static constexpr uint32_t kPtSubBrickDim = 8u;         // 8^3 logical voxels per sub-brick
static constexpr uint32_t kPtSubBrickPad = 10u;        // 10^3 padded voxels (1-voxel halo)
static constexpr uint32_t kPtSubGridDim = 8u;          // 8x8x8 sub-bricks = 64^3 logical hero resolution!
static constexpr uint32_t kPtSubBricksPerBp = 512u;    // 8 * 8 * 8
static constexpr uint32_t kMaxPtPoolBricks = 4096u;    // 4096 * 1000 * 8B = 32.77 MB VRAM!

enum HFSdfBackendMode : uint32_t {
	HF_SDF_BACKEND_LEGACY = 0u,             // Classic HF-DSL v1 Scalar SDF + 32^3 LocalBrick (baseline parity)
	HF_SDF_BACKEND_PHASETREE_ANALYTIC = 1u, // Exact 1-Lipschitz Phase8 Analytic evaluation + Legacy compat
	HF_SDF_BACKEND_PHASETREE_BRICK = 2u,    // Exact Phase8 + Sparse 64^3 Top-2 PhaseBrick auto-cache
	HF_SDF_BACKEND_PHASETREE_HYBRID = 3u,   // Sparse 64^3 PhaseBrick empty-skip + Exact narrow-band Phase8 surface & normal (default)
};

// PhaseTree blueprint flags packed into HFGpuBlueprintDesc::brick_meta.z
static constexpr uint32_t kBpFlagRigid = 1u << 0u;
static constexpr uint32_t kBpFlagPhaseTree = 1u << 1u;
static constexpr uint32_t kBpFlagHasTransparent = 1u << 2u;

// Per-phase physical behavior flags packed into phase_palette[bp * 8 + ph] bits 16..23
static constexpr uint32_t kPtPhaseFlagGlass = 1u << 0u;    // Transparent borosilicate glass (IOR 1.50)
static constexpr uint32_t kPtPhaseFlagWater = 1u << 1u;    // Transparent water (IOR 1.333) + drives prox_water
static constexpr uint32_t kPtPhaseFlagEmber = 1u << 2u;    // Hot kiln ember -> drives prox_ember warmth
static constexpr uint32_t kPtPhaseFlagLacquer = 1u << 3u;  // Thick lacquer coat -> drives peel-edge contact AO
static constexpr uint32_t kPtPhaseFlagKintsugi = 1u << 4u; // Molten gold kintsugi seam accent

// Runtime feature flags in HFSpike2Params::pt_flags
static constexpr uint32_t kPtOptRefract = 1u << 0u;
static constexpr uint32_t kPtOptCrossPhaseShade = 1u << 1u;
static constexpr uint32_t kPtOptSkipNormal = 1u << 2u;   // Spike 5A: skip 4-tap gradient & hit UV to isolate normal cost
static constexpr uint32_t kPtOptTightEnv = 1u << 3u;     // Spike 5A: O(1) tight cylinder + cavity early-out & adaptive Lip step
static constexpr uint32_t kPtOptVisCounters = 1u << 4u;  // Spike 5A: accumulate per-pixel GPU step/eval anatomy counters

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
	HF_OP_SPLINE_RIBBON = 9u,   // Flattened/twisted quadratic Bezier ribbon (clay hair tufts, scarves, lapel folds)
	HF_OP_ARCH_VAULT = 10u,     // Parametric arched brick vault / kiln doorway
	HF_OP_CYLINDER = 11u,       // Exact 1-Lipschitz capped cylinder (top hats, bowls, glass spindles)
	HF_OP_HOLLOW_BELL = 12u,    // Parametric concave-flared pleated ceramic bell skirt / sleeve / brim

	// Hand-sculpted anti-plasticity & domain modifiers
	HF_OP_ASYM_WARP = 16u,
	HF_OP_THUMB_INDENT = 17u,
	HF_OP_CLAY_ROUND = 18u,
	HF_OP_SHELL_OFFSET = 19u,
	HF_OP_SYMMETRY_MIRROR = 20u,
	HF_OP_POLAR_REPEAT = 21u,
	HF_OP_LOCAL_XFORM = 22u,
	HF_OP_SCULPT_PRESS = 23u,
	HF_OP_SCULPT_REVOLVE_PROFILE = 28u,

	// PhaseTree Multiphase Tree & Procedural Surface Operators (SIGGRAPH 2026 Galin et al.)
	HF_OP_PT_LAYERED = 32u,        // Uniform coating layer L(A, t, m_new)
	HF_OP_PT_SMOOTH_LAYERED = 33u, // Smooth flowing thick coat L*(A, t, r, m_new)
	HF_OP_PT_SHRINK = 34u,         // Shrink all phases by r
	HF_OP_PT_REMOVE = 35u,         // Remove single phase m
	HF_OP_PT_INTERFACE = 36u,      // Extract thin interface between phase i and j (e.g. gold seam)
	HF_OP_PT_PUSH = 37u,           // Push active Phase8 onto register stack (depth 3)
	HF_OP_PT_POP_OVER = 38u,       // Pop parent A; cur = Over(A, cur)
	HF_OP_PT_POP_UNDER = 39u,      // Pop parent A; cur = Under(A, cur)
	HF_OP_PT_VORONOI_CHIP = 40u,   // 3D Voronoi organic glaze chip / fBm flake (PhaseDiff) or Kintsugi veins (Change)
	HF_OP_PT_DRIP_MASK = 41u,      // Gravity-warped wavy lacquer drip skirt trim on target phase
	HF_OP_PT_BOUND_SKIP = 42u,     // 1-Lipschitz bounding sphere early-out for hierarchical anatomical part groups
};

// HF-DSL v1/v2 CSG & PhaseTree Combine Operators
enum HFSdfCombineOp : uint32_t {
	HF_CSG_UNION = 0u,
	HF_CSG_SUBTRACT = 1u,
	HF_CSG_INTERSECT = 2u,
	HF_CSG_SMIN = 3u,
	HF_CSG_SMAX = 4u,         // smooth subtract: smax(d, -prim, k)
	HF_CSG_CHAMFER_UNION = 5u,
	HF_CSG_SINTERSECT = 6u,   // smooth intersect: smax(d, prim, k)

	// PhaseTree exact 1-Lipschitz multiphase combine modes on geometric primitives
	HF_CSG_PT_OVER = 8u,              // Over(cur, Set(pd, ph))
	HF_CSG_PT_UNDER = 9u,             // Under(cur, Set(pd, ph)) - strictly behind/inside existing phases
	HF_CSG_PT_PHASE_SMOOTH_OVER = 10u,// PhaseSmoothOver(cur, pd, ph, k) - blends within ph, crisp cut over others
	HF_CSG_PT_CONTACT_SMOOTH = 11u,   // Smooth outer fillet + sharp internal separation ratio c
	HF_CSG_PT_PHASE_DIFF = 12u,       // PhaseDifference(cur, pd, target_ph) - carves ONLY target_ph
	HF_CSG_PT_CHANGE = 13u,           // Change(cur, pd, from_ph, to_ph) - localized phase conversion
	HF_CSG_PT_PHASE_INTERSECT = 14u,  // PhaseIntersect(cur, pd, target_ph)
	HF_CSG_PT_THIN_SHELL = 15u,       // Over(cur, ThinShell(pd, thickness, outer_ph, inner_ph))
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
	// Concept v2 High-Craft Artisan Ceramic / Stoneware / Bronze Expansion
	HF_AMAT_STONEWARE_BISQUE = 18u,    // Fine matte sandy stoneware terracotta + kiln iron-oxide sesame speckles + umber crevice patina
	HF_AMAT_CRACKLED_GLAZE = 19u,      // Hand-brushed satin antique stoneware glaze + fine hairline craquelure + warm brown rim/chip patina
	HF_AMAT_HAMMERED_BRONZE = 20u,     // Hand-hammered Voronoi dimpled ritual bronze + oxidized valleys + burnished golden rim wear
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
	bool is_phasetree = false;
	bool has_transparent_phase = false;
	float lip_bound = 1.0f;
	uint32_t default_mat_id = HF_AMAT_LIVE_CLAY;
	// Up to 8 logical phases -> packed (mat_id & 0xFF) | ((tint_id & 0xFF) << 8) | ((phase_flags & 0xFF) << 16)
	std::array<uint32_t, kMaxPhaseSlots> phase_palette = {
		HF_AMAT_LIVE_CLAY, HF_AMAT_GLOSS_LACQUER, HF_AMAT_KINTSUGI_CLAY, HF_AMAT_PORCELAIN,
		HF_AMAT_GLASS_CONDUIT, HF_AMAT_WASTELAND_EARTH, HF_AMAT_GLOWING_EMBERS_KILN, HF_AMAT_IRON_BRASS
	};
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

	// PhaseTree Sparse 64^3 Top-2 PhaseBrick stats
	uint32_t pt_blueprint_count = 0u;
	uint32_t pt_baked_blueprints = 0u;
	uint32_t pt_pool_used_bricks = 0u;
	uint32_t pt_pool_capacity = kMaxPtPoolBricks;
	uint32_t pt_logical_bricks = 0u;
	uint32_t pt_vram_mb = 0u;
	double pt_last_bake_ms = 0.0;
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
uint32_t parse_sdf_backend_mode(const std::string &p_name);
const char *sdf_backend_mode_name(uint32_t p_mode);
bool validate_blueprint_pod(const HFBlueprintPod &p_bp, std::string &r_error);

} // namespace hf
