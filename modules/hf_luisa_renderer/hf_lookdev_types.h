#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

// Render Spike 4 · Pure POD Types for 9-Material System, Local Lights,
// Unified Weather/Day-Night/Water-Fire Env Modifiers, 6 Atmosphere Presets,
// Cinematic Post-Processing (Bloom / Tilt-Shift DoF / AgX), and Diagnostics.
//
// Deliberately includes ZERO Godot and ZERO LuisaCompute DSL headers.

namespace hf {

static constexpr uint32_t kMaxMaterials = 32u;
static constexpr uint32_t kMaxCraftTints = 256u;
static constexpr uint32_t kMaxVfxArcs = 16u;
static constexpr uint32_t kMaxLocalLights = 64u;
static constexpr uint32_t kMaxLocalEnvVolumes = 128u;
static constexpr uint32_t kMaxLightsPerTile = 16u;

enum HFLightType : uint32_t {
	HF_LIGHT_POINT = 0u,
	HF_LIGHT_SPOT = 1u,      // Miner helmet spotlight cone / overhead searchlight
	HF_LIGHT_KILN_AREA = 2u, // Soft broad-radius kiln hearth / furnace glow
};

enum HFEnvVolumeType : uint32_t {
	HF_ENV_VOL_SHELTER = 0u,       // Old kiln roof / douli brim shelter box or cone
	HF_ENV_VOL_WATER = 1u,         // Shallow water basin / puddle (capillary wicking + Beer-Lambert surface)
	HF_ENV_VOL_FIRE_HEAT = 2u,     // Kiln fire / hearth (3-zone dry / melt-ring / scorch+ember + water-fire steam)
	HF_ENV_VOL_PAINT_SPRAY = 3u,   // Local paint / pure-white primer zone
	HF_ENV_VOL_GLASS_CONDUIT = 4u, // Transparent glass paint-siphoning tube or cleanroom incubation chamber
};

enum HFAtmospherePresetId : uint32_t {
	HF_ATMO_ACT1_SUNSET = 0u,
	HF_ATMO_ACT1_STORM = 1u,
	HF_ATMO_ACT2_FACTORY = 2u,
	HF_ATMO_ACT2_WORKSHOP = 3u,
	HF_ATMO_ACT3_CLEANROOM = 4u,
	HF_ATMO_FINALE_STARSEA = 5u,
	HF_ATMO_STUDIO_LOOKDEV = 6u,
	HF_ATMO_CLAY_STUDIO = 7u,
	HF_ATMO_PRESET_COUNT = 8u,
};

// Host POD for one parameterized procedural PBR material (16 slots)
struct HFMaterialDescPod {
	float albedo[3] = { 0.56f, 0.37f, 0.25f };
	float roughness = 0.80f;

	float metallic = 0.0f;
	float clearcoat = 0.0f;
	float clearcoat_roughness = 0.12f;
	float porosity = 1.0f; // >0.5 porous (capillary wicking + wet darkening); 0.0 dense/hydrophobic

	float sss_color[3] = { 0.88f, 0.48f, 0.31f };
	float sss_strength = 0.0f;

	float accent_color[3] = { 0.91f, 0.72f, 0.29f }; // Kintsugi gold / wet clay tint / brass highlight / rust
	float detail_scale = 1.0f;                       // Micro-surface frequency multiplier

	float detail_strength = 1.0f; // Micro-normal strength multiplier
	float emissive_strength = 0.0f;
	float wet_albedo_scale = 0.55f; // Albedo darkening factor at wetness=1 for porous mats
	uint32_t flags = 0u;            // bit 0: thin-leaf backlit SSS, bit 1: glass/fluid, bit 2: kintsugi veins
};

// Host POD for one local light (up to 64 active, culled per 16x16 screen tile)
struct HFLightDescPod {
	float pos[3] = { 0.0f, 1.5f, 0.0f };
	float radius = 6.0f;

	float color[3] = { 1.0f, 0.52f, 0.18f };
	float intensity = 6.0f;

	float dir[3] = { 0.0f, -1.0f, 0.0f }; // Spotlight direction (unit)
	float spot_cos_outer = 0.5f;

	uint32_t type = HF_LIGHT_POINT;
	float spot_cos_inner = 0.85f;
	float flicker_amp = 0.0f;  // 0..0.45 kiln fire flicker amplitude
	float flicker_freq = 5.5f; // Hz
};

// Host POD for one local environment volume (up to 128 active)
//   SHELTER:       pos=box_center, extents=half_extents (x,y,z), param0=softness, param1=shape(0=box,1=cone)
//   WATER:         pos=box_center, extents=half_extents (water_y = pos.y + extents.y), param0=turbidity, param1=ripple_amp, aux_rgb=water_tint
//   FIRE_HEAT:     pos=fire_center, extents.x=outer_radius, extents.y=core_radius, param0=intensity(0..1.5), param1=steam_boost
//   PAINT_SPRAY:   pos=center, extents.x=radius, param0=strength, param1=palette_idx
//   GLASS_CONDUIT: pos=base_a, extents=top_b, param0=outer_radius, param1=inner_fluid_radius, param2=fluid_mode(0=5color_paint,1=clear_pod,2=green_pod), param3=flow_speed
struct HFLocalEnvVolumePod {
	uint32_t type = HF_ENV_VOL_SHELTER;
	float pos[3] = { 0.0f, 0.0f, 0.0f };
	float extents[3] = { 1.0f, 1.0f, 1.0f };
	float param0 = 0.5f;
	float param1 = 0.0f;
	float param2 = 0.0f;
	float param3 = 1.0f;
	float aux_color[3] = { 0.18f, 0.24f, 0.20f };
};

// Global weather & 24-hour continuous time-of-day state (Spike 4 A6)
struct HFGlobalEnvStatePod {
	float time_of_day_hours = 17.75f; // [0..24): 06:00 Dawn, 12:30 Noon, 17:45 Dusk, 23:30 Night
	bool use_time_of_day = false;     // When true, 24h orbit overrides preset sun/sky/night curves
	float sun_intensity = 1.0f;
	float rain_intensity = 0.0f;      // 0..1
	float snow_intensity = 0.0f;      // 0..1
	float ambient_temp = 0.55f;       // 0=freezing(-10C), 0.5=temperate, 1.0=scorching sun
	float wind[3] = { 0.35f, 0.0f, 0.15f };
	float moon_star_intensity = 0.0f; // Auto-derived at night or boosted in Finale Starsea
};

// Atmosphere, fog, sky, volumetric & key lighting rig (smoothly blended across 6 presets)
struct HFAtmosphereParamsPod {
	uint32_t preset_id = HF_ATMO_ACT1_SUNSET;

	float key_dir[3] = { 0.58f, 0.38f, 0.72f };
	float key_intensity = 2.65f;
	float key_color[3] = { 1.00f, 0.69f, 0.42f };

	float sky_zenith[3] = { 0.12f, 0.19f, 0.32f };
	float sky_horizon[3] = { 0.86f, 0.50f, 0.28f };
	float sky_ground[3] = { 0.22f, 0.16f, 0.12f };
	float ambient_intensity = 0.55f;

	float fog_color[3] = { 0.72f, 0.46f, 0.30f };
	float fog_density = 0.0095f;
	float fog_height_falloff = 0.09f;
	float fog_start_dist = 15.0f;          // Wave 1: near-field crystal-clear protection zone (eliminates foreground fog washout!)
	float far_silhouette_preserve = 0.42f; // Preserves 55-160m landmark silhouette contrast

	float godray_strength = 0.18f;
	float godray_color[3] = { 1.00f, 0.76f, 0.48f };

	float starsea_intensity = 0.0f; // Deep-space multi-layer starsea + nebula (Night & Finale)
	float cloud_sea_height = -10.0f;
	float cloud_sea_strength = 0.0f;

	float storm_lightning = 0.0f;
	float night_rim_floor = 0.14f;
	float shadow_softness = 6.5f;
	float ao_strength = 0.68f;
};

// Cinematic Post-Processing stack parameters (Bloom + Tilt-Shift DoF + AgX + Act Grading)
struct HFPostParamsPod {
	float exposure = 1.05f;
	float bloom_strength = 0.22f;
	float bloom_threshold = 1.25f;
	float bloom_knee = 0.45f;

	float dof_strength = 0.28f;    // 0..1 Tilt-Shift diorama blur intensity
	float dof_focus_y = 0.54f;     // Screen V focal band center (auto-aligned with camera pitch)
	float dof_band_width = 0.22f;  // Crisp in-focus vertical band half-width
	float dof_max_radius = 5.5f;   // Max bokeh radius in pixels at 1440p

	float saturation = 1.04f;
	float contrast = 1.02f;
	float vignette = 0.18f;
	float agx_shoulder = 1.0f;     // Soft highlight roll-off to keep Cleanroom & Noon RGB==255 <= 2%

	float grade_lift[3] = { 0.0f, 0.0f, 0.0f };
	float grade_gamma[3] = { 1.0f, 1.0f, 1.0f };
	float grade_gain[3] = { 1.0f, 1.0f, 1.0f };
};

// Interactive Look-Dev Overrides for ART-BENCH-01 / TS-04 HUD sliders
struct HFLookDevOverridePod {
	bool enabled = false;
	float wetness_bias = 0.0f;        // 0..1 added to dynamic actors
	float dry_crack_bias = 0.0f;      // 0..1 clay craze cracks
	float shell_integrity = 1.0f;     // 0..1 gloss lacquer shell intactness (0 = stripped showing grey clay core)
	float kintsugi_glow = 0.15f;      // 0..2 warm gold vein emissive pulse
	float paint_cover_bias = 0.0f;    // 0..1 global primer/paint override test
	uint32_t paint_palette = 0u;      // 0=primer white, 1=crimson, 2=gold, 3=cobalt, 4=tar black
	bool stop_motion_12fps = true;    // 12fps 3-phase fingerprint stepping on live clay
	bool key_override_active = false; // Rotate key light directly from Look-Dev HUD
	float key_yaw_deg = 38.0f;
	float key_pitch_deg = 32.0f;
};

// Output of GPU image histogram & ROI diagnostic pass (for Spike 4 automated gates)
struct HFHistogramReportPod {
	uint32_t pixel_count = 0u;
	float pure_white_pct = 0.0f;   // % pixels with RGB >= 254.5/255
	float crushed_black_pct = 0.0f; // % pixels with luma < 8/255
	float mean_r = 0.0f;
	float mean_g = 0.0f;
	float mean_b = 0.0f;
	float mean_luma = 0.0f;
	float p95_luma = 0.0f;
	float p99_luma = 0.0f;
	float max_luma = 0.0f;
	float entity_fg_luma = 0.0f;
	float entity_bg_luma = 0.0f;
	float entity_contrast = 0.0f;
};

// Output of 1-pixel extended surface & environmental state readback
struct HFSurfaceSamplePod {
	bool hit = false;
	float depth = -1.0f;
	float world_pos[3] = { 0.0f, 0.0f, 0.0f };
	float local_pos[3] = { 0.0f, 0.0f, 0.0f };
	float normal[3] = { 0.0f, 1.0f, 0.0f };
	uint32_t entity_id = 0u;
	uint32_t part_id = 0u;
	uint32_t mat_id = 0u;
	uint32_t porous = 0u;
	float eff_wetness = 0.0f;
	float eff_thermal = 0.5f;
	float eff_snow = 0.0f;
	float eff_scorch = 0.0f;
	float eff_shelter = 0.0f;
	float out_rgb[3] = { 0.0f, 0.0f, 0.0f };
};

// Spike 4C: Real-Time Sculpt IR Ceramic Weathering Atlas & Clearcoat Shading Parameters
struct HFWeatherRtParamsPod {
	bool enabled = false;
	uint32_t target_mat_id = 0xFFu; // 0xFF = apply to any dynamic parametric surface
	float stain_color[3] = { 0.068f, 0.026f, 0.004f };
	float rub_color[3] = { 0.125f, 0.118f, 0.098f };
	float coat_tint[3] = { 0.80f, 0.96f, 0.91f };
	float groove_tau_rgb[3] = { 2.40f, 0.55f, 0.65f };
	float groove_ref_m = 0.014f;
	float exposure_strength = 0.52f;
	float grip_strength = 0.92f;
	float stain_strength = 1.25f;
	float rub_strength = 0.72f;
	float mottle_strength = 0.52f;
	float groove_strength = 1.0f;
};

// Spike 5A: Per-Pixel Primary Visibility GPU Anatomy Counters
struct HFVisAnatomyStatsPod {
	uint32_t fg_hit_px = 0u;
	uint32_t fg_ray_steps = 0u;
	uint32_t fg_analytic_evals = 0u;
	uint32_t fg_brick_evals = 0u;
	uint32_t aabb_miss_px = 0u;
	uint32_t aabb_miss_steps = 0u;
	uint32_t aabb_miss_evals = 0u;
	uint32_t max_ray_steps = 0u;
	uint32_t normal_evals = 0u;
	uint32_t tight_env_skips = 0u;
};

// Spike 5B: Dual-End Unified Ceramic Lookdev IBL, BRDF LUT & Offline-Baked Bent-Normal/AO Parameters
struct HFCeramicIblParamsPod {
	bool enabled = false;
	uint32_t stage_mask = 0u; // b0=EnvDiffuse(S1), b1=PrefilteredSpec+LUT(S2), b2=BentNormal+AO+Bounce(S3), b3=WeatherHistory(S4), b4=DualLayerGlaze+MicroComp(S5)
	float env_max_radiance = 16.0f;
	float ibl_diffuse_scale = 1.0f;
	float ibl_spec_scale = 1.0f;
	float coat_ibl_scale = 1.0f;
	float bent_normal_strength = 1.0f;
	float baked_ao_strength = 1.0f;
	float interior_bounce_strength = 0.45f;
	float micro_rough_var = 0.04f;
	float studio_floor_albedo[3] = { 0.85f, 0.80f, 0.74f };
	float dome_bg_rgb[3] = { 0.1912f, 0.1793f, 0.1646f }; // Matches Psycles studio dome * strength!
	bool has_baked_ao_bent = false;
	uint32_t env_mip_count = 6u;
};

// Wave 1 / Spike 9 · Zero-VRAM-overhead Per-Op Craft Tint Descriptor (indexed by gbuf2_mat_id[8..14], 0 = identity)
struct HFCraftTintDescPod {
	float albedo[3] = { 1.0f, 1.0f, 1.0f }; // linear RGB tint or replacement color
	float rough_delta = 0.0f;               // additive roughness offset (-0.5..+0.5)
	float replace_mix = 0.0f;               // 0.0 = multiply tint, 1.0 = replace albedo cleanly
	float emissive_boost = 0.0f;            // optional additive glow
	float metallic_bias = 0.0f;             // optional additive metallic
	float clearcoat_bias = 0.0f;            // optional additive clearcoat
};

// Wave 1 / Spike 8 · Living 3D GPU Kintsugi Energy Arc / Tether Primitive (rendered in Pass 2C + ground light in Pass 2B)
struct HFVfxArcPod {
	float p0[3] = { 0.0f, 0.8f, 0.0f };
	float p1[3] = { 2.0f, 0.8f, 0.0f };
	float sag_height = 0.24f;
	float radius = 0.055f;
	float core_color[3] = { 1.0f, 0.96f, 0.78f };
	float halo_color[3] = { 1.0f, 0.68f, 0.16f };
	float intensity = 2.8f;
	float flow_speed = 3.4f;
	float ground_light_strength = 1.0f;
	uint32_t flags = 0u; // bit 0 = fiery scorching overdrive mode
};

// Default library & preset builders (implemented in hf_lighting_atmosphere.cpp)
std::array<HFMaterialDescPod, kMaxMaterials> make_default_material_library();
HFAtmosphereParamsPod make_atmosphere_preset(uint32_t p_preset_id, HFGlobalEnvStatePod *r_default_env = nullptr, HFPostParamsPod *r_default_post = nullptr);
uint32_t parse_atmosphere_preset_id(const std::string &p_name);
const char *atmosphere_preset_name(uint32_t p_preset_id);

} // namespace hf
