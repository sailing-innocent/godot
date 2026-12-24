#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

// Render Spike 5 · Pure POD Types for:
// - Dual-track 12fps/Continuous Stop-Motion Clock & Articulated Bone-Free Rig (HFAnimRig)
// - Unified Environmental Physical Integrator (Pass 0B: Rain/Snow/Water/Fire/Freeze/Shelter)
// - 64-Chunk Voronoi Shell Peeling, Brittle Porcelain Radial Cracks, Kintsugi Split/Flow, Vine Growth
// - 512-Capacity GPU Physics SDF Debris Pool
// - Data-Driven Semantic Action & Skill Event Bus (HFSemanticBus)
//
// Deliberately includes ZERO Godot and ZERO LuisaCompute DSL headers.

namespace hf {

static constexpr uint32_t kMaxDeformEntities = 4096u;
static constexpr uint32_t kMaxDebrisSlots = 512u;
static constexpr uint32_t kMaxDebrisPerTile = 16u;
static constexpr uint32_t kMaxAutoEnvVolumes = 64u;
static constexpr uint32_t kMaxRoiDiffBoxes = 8u;

enum HFAnimClockMode : uint32_t {
	HF_CLOCK_CONTINUOUS_NATIVE = 0u, // Full 60/120fps mechanical brass gears, porcelain minions, rain/snow
	HF_CLOCK_STEPPED_12FPS = 1u,     // 12fps claymation stepping + 3-phase fingerprint swap
};

enum HFArmActionPose : uint32_t {
	HF_POSE_IDLE = 0u,
	HF_POSE_RAISE_HAT = 1u,
	HF_POSE_THROW = 2u,
	HF_POSE_REPAIR = 3u,
	HF_POSE_HIT_SHAKE = 4u,
	HF_POSE_SHIVER = 5u,
};

enum HFDebrisStyle : uint32_t {
	HF_DEBRIS_LACQUER_SHELL = 0u,   // Thick curved paint-guild shell chunk (crimson/gold/cobalt)
	HF_DEBRIS_BAKED_CRUST = 1u,     // Cracked matte baked sludge crust slab
	HF_DEBRIS_PORCELAIN_SHARD = 2u, // Thin hollow curved white fired-porcelain shard
	HF_DEBRIS_MUD_CLUMP = 3u,       // Wet mud/clay clump or water splash droplet
	HF_DEBRIS_SPARK_GLASS = 4u,     // Industrial glass / hot brass spark fragment
};

// Bit flags packed into HFGpuInstanceDeform::deform1.w (low 8 bits = crack_count 0..2)
static constexpr uint32_t kDeformFlag12Fps = 1u << 8u;
static constexpr uint32_t kDeformFlagFreezeLocked = 1u << 9u;
static constexpr uint32_t kDeformFlagShellVoronoi = 1u << 10u;
static constexpr uint32_t kDeformFlagHollowShell = 1u << 11u;
static constexpr uint32_t kDeformFlagHidden = 1u << 12u;
static constexpr uint32_t kDeformFlagGrowthEnabled = 1u << 13u;
static constexpr uint32_t kDeformFlagSlumpEnabled = 1u << 14u;
static constexpr uint32_t kDeformFlagShiverCore = 1u << 15u;

// Per-entity semantic pose & deformation configuration set from GDScript or HFSemanticBus
struct HFEntityPoseParamsPod {
	bool has_clock_mode = false;
	uint32_t anim_clock_mode = HF_CLOCK_STEPPED_12FPS;

	bool has_phase_offset = false;
	float phase_offset = 0.0f;

	bool has_hitstop = false;
	float hitstop_freeze_sec = 0.0f;

	bool has_move_vel = false;
	float move_vel[3] = { 0.0f, 0.0f, 0.0f };

	bool has_squash_y = false;
	float squash_y = 1.0f;

	bool has_squash_impulse = false;
	float squash_impulse = 0.0f;

	bool has_arm_pose = false;
	uint32_t arm_action_pose = HF_POSE_IDLE;
	float arm_action_phase = 0.0f;

	bool has_hat_spring_impulse = false;
	float hat_spring_impulse[3] = { 0.0f, 0.0f, 0.0f };

	bool has_hat_tilt = false;
	float hat_tilt_rad[3] = { 0.0f, 0.0f, 0.0f };

	bool has_breathe_amp = false;
	float breathe_amp = 0.025f;

	bool has_slump_enabled = false;
	bool slump_enabled = false;

	bool has_slump_amount = false;
	float slump_amount = 0.0f;

	bool has_shiver_amp = false;
	float shiver_amp = 0.0f;

	bool has_shell_voronoi = false;
	bool shell_voronoi_enabled = false;

	bool has_shell_mask = false;
	uint64_t shell_chunk_bitmask = 0xFFFFFFFFFFFFFFFFull;

	bool has_hollow_shell = false;
	bool hollow_shell = false;

	bool has_split_offset = false;
	float split_offset = 0.0f;

	bool has_kintsugi_glow = false;
	float kintsugi_glow = 0.15f;

	bool has_kintsugi_wave_y = false;
	float kintsugi_wave_y = -1.0f;

	bool has_growth_t = false;
	float growth_t = 1.0f;

	bool has_shelter_brim = false;
	float shelter_brim_radius = 0.0f; // >0 auto-emits conical SHELTER_VOLUME below this hat!
	float shelter_brim_height = 1.65f;
	float shelter_y_offset = -0.02f;

	bool has_env_override = false;
	float init_wetness = 0.0f;
	float init_thermal = 0.5f;
	float init_snow_frost = 0.0f;
	float init_dry_crack = 0.0f;

	bool has_paint_override = false;
	float paint_cover = 0.0f;
	uint32_t paint_palette = 0u;

	bool has_hidden = false;
	bool hidden = false;

	bool has_porosity = false;
	float porosity = 1.0f; // 1.0 porous (live clay), 0.0 dense (porcelain/brass/lacquer)

	bool has_base_smin_k = false;
	float base_smin_k = 0.0f;

	// Architectural Canopy Peek Cutaway (Pass 1 camera-sightline cutaway only; Pass 2A shadows stay 100% solid!)
	bool has_canopy_peek = false;
	float canopy_peek_focus[3] = { 0.0f, 0.0f, 0.0f };
	float canopy_peek_radius = 0.0f;
};

// Host readback of one entity's integrated physical & deformation state
struct HFEntityPhysicalStatePod {
	uint32_t entity_id = 0u;
	bool valid = false;
	float wetness = 0.0f;
	float thermal = 0.5f;
	float snow_frost = 0.0f;
	float dry_crack_scorch = 0.0f;
	float shelter_factor = 0.0f;
	float slump_amount = 0.0f;
	float slump_rate = 0.0f;
	float freeze_ratio = 0.0f;
	bool freeze_locked = false;
	float shell_integrity = 1.0f;
	uint32_t intact_shell_chunks = 64u;
	float split_offset = 0.0f;
	float kintsugi_glow = 0.0f;
	float growth_t = 1.0f;
	float t_pose = 0.0f;
	uint32_t fingerprint_phase = 0u;
	uint32_t anim_clock_mode = HF_CLOCK_CONTINUOUS_NATIVE;
	uint32_t crack_count = 0u;
	bool hidden = false;
};

// Spawn request for GPU SDF debris fragments (512-slot pool)
struct HFDebrisSpawnRequestPod {
	float origin[3] = { 0.0f, 1.0f, 0.0f };
	float dir_bias[3] = { 0.0f, 1.0f, 0.0f };
	float spread_radius = 0.35f;
	float speed_min = 2.0f;
	float speed_max = 5.5f;
	float size_min = 0.06f;
	float size_max = 0.14f;
	float lifetime_sec = 4.5f;
	uint32_t count = 16u;
	uint32_t style = HF_DEBRIS_LACQUER_SHELL;
	uint32_t mat_id = 7u; // HF_AMAT_GLOSS_LACQUER
	uint32_t palette_idx = 1u;
	uint32_t seed = 1u;
};

// Runtime stats for deformation & debris pool (for Spike 5 Gate verification)
struct HFDeformationStatsPod {
	uint32_t tracked_entities = 0u;
	uint32_t stepped_12fps_entities = 0u;
	uint32_t continuous_entities = 0u;
	uint32_t auto_shelter_volumes = 0u;
	uint32_t debris_pool_capacity = kMaxDebrisSlots;
	uint32_t active_debris_count = 0u;
	uint32_t spawned_debris_total = 0u;
	uint32_t reclaimed_debris_total = 0u;
	float camera_shake_x = 0.0f;
	float camera_shake_y = 0.0f;
	uint32_t vram_deform_mb = 0u;
	double compile_ms = 0.0;
};

// Generic key-value payload for data-driven semantic events (zero Godot Variant dependency!)
struct HFSemanticEventPod {
	std::string name;
	uint32_t entity_id = 0u;
	uint32_t secondary_id = 0u; // e.g. hat_instance_id or core_entity_id
	uint32_t tertiary_id = 0u;  // e.g. 3rd gear id
	std::vector<uint32_t> entity_ids;

	std::string string_param0; // hat_blueprint_id / style / debris_style / paint_type
	std::string string_param1; // stage ("peel" / "crack" / "shatter") / socket_name

	float vec3_a[3] = { 0.0f, 0.0f, 0.0f }; // world_pos / impulse_vec3 / wind_dir
	float vec3_b[3] = { 0.0f, 0.0f, 0.0f }; // speeds[3] / hit_pos / extra_pos
	float radius = 1.0f;
	float intensity = 1.0f;
	float duration = 1.0f;
	float scalar0 = 0.0f; // rain / target_hour / progress_target / shelter_radius
	float scalar1 = 0.0f; // sun
	float scalar2 = 0.0f; // snow
	float scalar3 = 0.55f; // ambient_temp
	int32_t int_param0 = 0; // count / palette / chunk_count
	bool bool_param0 = false; // detach_bool / jam_trigger / instant
	bool has_vec3_a = false;
	bool has_vec3_b = false;
	bool has_scalar0 = false;
	bool has_scalar1 = false;
	bool has_scalar2 = false;
	bool has_scalar3 = false;
};

// Data-driven curve/tuning presets loaded from JSON (game/hat-factory/src/dsl/semantics/semantic_presets.json)
struct HFSemanticPresetConfigPod {
	// EQUIP_HAT
	float equip_squash_impulse = -0.34f;
	float equip_pop_height = 0.55f;
	float equip_duration = 0.24f;
	// KNOCK_HAT
	float knock_tilt_scale = 0.55f;
	float knock_detach_gravity = 14.5f;
	float knock_detach_bounce = 0.36f;
	// SHATTER_CRUST_OR_SHELL
	float shatter_hitstop_sec = 0.06f;
	float shatter_shake_amp = 0.24f;
	uint32_t peel_chunks_per_hit = 22u;
	uint32_t lacquer_debris_count = 20u;
	uint32_t crust_debris_count = 24u;
	uint32_t porcelain_debris_count = 20u;
	float debris_lifetime_sec = 5.0f;
	// HEAT_BAKE_PULSE
	float bake_default_duration = 1.5f;
	float bake_fire_volume_linger = 4.0f;
	// WATER_SOAK_SPLASH
	float splash_steam_boost = 1.25f;
	uint32_t splash_droplet_count = 14u;
	// KINTSUGI_REPAIR
	float kintsugi_default_duration = 1.8f;
	float kintsugi_peak_glow = 2.6f;
	float kintsugi_wakeup_squash = -0.26f;
	// GEAR_CONTROL
	float gear_jam_shake_sec = 0.45f;
	float gear_jam_shake_amp = 0.32f;
	uint32_t gear_jam_spark_count = 28u;
	// PLANT_BLOOM
	float plant_default_duration = 1.6f;
};

struct HFSemanticBusStatsPod {
	uint32_t queued_events = 0u;
	uint32_t active_timelines = 0u;
	uint64_t total_events_processed = 0u;
	uint64_t last_event_frame = 0u;
	uint32_t presets_revision = 0u;
};

// ROI frame-to-frame pixel difference result (for 60fps 12fps-vs-120fps dual-track verification)
struct HFRoiDiffBoxPod {
	float u0 = 0.0f;
	float v0 = 0.0f;
	float u1 = 1.0f;
	float v1 = 1.0f;
};

struct HFRoiDiffResultPod {
	uint32_t total_pixels = 0u;
	uint32_t changed_pixels = 0u;
	float changed_ratio = 0.0f;
	float mean_abs_diff = 0.0f;
	float max_abs_diff = 0.0f;
};

} // namespace hf
