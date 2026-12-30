#include "hf_lighting_atmosphere.h"
#include "hf_deformation_gpu.h"
#include "hf_deformation_system.h"
#include "hf_material_library.h"
#include "hf_sdf_ir_dsl.h"
#include "hf_voxel_gpu_resources.h"

#ifdef HF_LUISA_RENDERER_ENABLED

#include <luisa/dsl/sugar.h>
#include <luisa/dsl/syntax.h>
#include <luisa/runtime/buffer.h>
#include <luisa/runtime/command_list.h>
#include <luisa/runtime/device.h>
#include <luisa/runtime/image.h>
#include <luisa/runtime/shader.h>
#include <luisa/runtime/stream.h>
#include <luisa/runtime/volume.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>

using namespace luisa;
using namespace luisa::compute;
using namespace hf;

// Spike 4C: Real-Time Sculpt IR Ceramic Weathering & Beer-Lambert Pooling Uniforms
struct HFGpuWeatherRtUniforms {
	luisa::float4 stain_col_str;    // xyz = stain linear RGB, w = stain_strength
	luisa::float4 rub_col_str;      // xyz = rub linear RGB, w = rub_strength
	luisa::float4 coat_tint_mottle; // xyz = coat_tint linear RGB, w = mottle_strength
	luisa::float4 groove_tau_ref;   // xyz = groove_tau_rgb, w = groove_ref_m
	luisa::float4 exp_grip_grv_en;  // x = exposure_strength, y = grip_strength, z = groove_strength, w = enabled (0/1)
	luisa::uint4 target_mat_pad;    // x = target_mat_id (0xFF=any), y = tex_w, z = tex_h, w = 0
};

LUISA_STRUCT(HFGpuWeatherRtUniforms,
		stain_col_str,
		rub_col_str,
		coat_tint_mottle,
		groove_tau_ref,
		exp_grip_grv_en,
		target_mat_pad) {};

// Spike 5B: Unified Ceramic Lookdev Prefiltered IBL + BRDF LUT + Offline-Baked Bent-Normal/AO Uniforms
struct HFGpuCeramicIblUniforms {
	luisa::uint4 flags_dims;    // x = enabled (0/1), y = stage_mask (S1..S5), z = env_w | (env_h << 16), w = mip_cnt | (has_aob << 8)
	luisa::uint4 lut_aob_dims;  // x = brdf_w, y = brdf_h, z = aob_w, w = aob_h
	luisa::float4 scales_maxrad;// x = env_max_radiance, y = diff_scale, z = spec_scale, w = coat_scale
	luisa::float4 ao_bounce_var;// x = bent_normal_str, y = baked_ao_str, z = interior_bounce_str, w = micro_rough_var
	luisa::float4 floor_albedo; // xyz = studio_floor_albedo, w = 0
	luisa::float4 dome_bg;      // xyz = studio dome bg linear RGB, w = 0
};

LUISA_STRUCT(HFGpuCeramicIblUniforms,
		flags_dims,
		lut_aob_dims,
		scales_maxrad,
		ao_bounce_var,
		floor_albedo,
		dome_bg) {};

namespace {

static constexpr float kPi = 3.14159265359f;

static inline float uint_to_float_bits_la(uint32_t u) {
	float f = 0.0f;
	std::memcpy(&f, &u, sizeof(float));
	return f;
}

static inline float bits_to_float_la(uint32_t u) {
	float f = 0.0f;
	std::memcpy(&f, &u, sizeof(float));
	return f;
}

static inline float srgb_to_lin(float c) {
	return std::pow(std::clamp(c, 0.0f, 1.0f), 2.2f);
}

static inline void set_srgb(float out[3], uint32_t hex) {
	float r = float((hex >> 16u) & 0xFFu) / 255.0f;
	float g = float((hex >> 8u) & 0xFFu) / 255.0f;
	float b = float(hex & 0xFFu) / 255.0f;
	out[0] = srgb_to_lin(r);
	out[1] = srgb_to_lin(g);
	out[2] = srgb_to_lin(b);
}

static inline void normalize3(float v[3]) {
	float len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
	if (len < 1e-6f) {
		v[0] = 0.4f;
		v[1] = 0.8f;
		v[2] = 0.4f;
		len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
	}
	v[0] /= len;
	v[1] /= len;
	v[2] /= len;
}

static inline float lerpf_la(float a, float b, float t) {
	return a + (b - a) * t;
}

static inline void lerp3_la(const float a[3], const float b[3], float t, float out[3]) {
	out[0] = lerpf_la(a[0], b[0], t);
	out[1] = lerpf_la(a[1], b[1], t);
	out[2] = lerpf_la(a[2], b[2], t);
}

static inline HFAtmosphereParamsPod blend_atmosphere(const HFAtmosphereParamsPod &a, const HFAtmosphereParamsPod &b, float t) {
	t = std::clamp(t, 0.0f, 1.0f);
	float s = t * t * (3.0f - 2.0f * t);
	HFAtmosphereParamsPod o = (s < 0.5f) ? a : b;
	lerp3_la(a.key_dir, b.key_dir, s, o.key_dir);
	normalize3(o.key_dir);
	o.key_intensity = lerpf_la(a.key_intensity, b.key_intensity, s);
	lerp3_la(a.key_color, b.key_color, s, o.key_color);
	lerp3_la(a.sky_zenith, b.sky_zenith, s, o.sky_zenith);
	lerp3_la(a.sky_horizon, b.sky_horizon, s, o.sky_horizon);
	lerp3_la(a.sky_ground, b.sky_ground, s, o.sky_ground);
	o.ambient_intensity = lerpf_la(a.ambient_intensity, b.ambient_intensity, s);
	lerp3_la(a.fog_color, b.fog_color, s, o.fog_color);
	o.fog_density = lerpf_la(a.fog_density, b.fog_density, s);
	o.fog_height_falloff = lerpf_la(a.fog_height_falloff, b.fog_height_falloff, s);
	o.fog_start_dist = lerpf_la(a.fog_start_dist, b.fog_start_dist, s);
	o.far_silhouette_preserve = lerpf_la(a.far_silhouette_preserve, b.far_silhouette_preserve, s);
	o.godray_strength = lerpf_la(a.godray_strength, b.godray_strength, s);
	lerp3_la(a.godray_color, b.godray_color, s, o.godray_color);
	o.starsea_intensity = lerpf_la(a.starsea_intensity, b.starsea_intensity, s);
	o.cloud_sea_height = lerpf_la(a.cloud_sea_height, b.cloud_sea_height, s);
	o.cloud_sea_strength = lerpf_la(a.cloud_sea_strength, b.cloud_sea_strength, s);
	o.storm_lightning = lerpf_la(a.storm_lightning, b.storm_lightning, s);
	o.night_rim_floor = lerpf_la(a.night_rim_floor, b.night_rim_floor, s);
	o.shadow_softness = lerpf_la(a.shadow_softness, b.shadow_softness, s);
	o.ao_strength = lerpf_la(a.ao_strength, b.ao_strength, s);
	return o;
}

static inline HFPostParamsPod blend_post(const HFPostParamsPod &a, const HFPostParamsPod &b, float t) {
	t = std::clamp(t, 0.0f, 1.0f);
	float s = t * t * (3.0f - 2.0f * t);
	HFPostParamsPod o;
	o.exposure = lerpf_la(a.exposure, b.exposure, s);
	o.bloom_strength = lerpf_la(a.bloom_strength, b.bloom_strength, s);
	o.bloom_threshold = lerpf_la(a.bloom_threshold, b.bloom_threshold, s);
	o.bloom_knee = lerpf_la(a.bloom_knee, b.bloom_knee, s);
	o.dof_strength = lerpf_la(a.dof_strength, b.dof_strength, s);
	o.dof_focus_y = lerpf_la(a.dof_focus_y, b.dof_focus_y, s);
	o.dof_band_width = lerpf_la(a.dof_band_width, b.dof_band_width, s);
	o.dof_max_radius = lerpf_la(a.dof_max_radius, b.dof_max_radius, s);
	o.saturation = lerpf_la(a.saturation, b.saturation, s);
	o.contrast = lerpf_la(a.contrast, b.contrast, s);
	o.vignette = lerpf_la(a.vignette, b.vignette, s);
	o.agx_shoulder = lerpf_la(a.agx_shoulder, b.agx_shoulder, s);
	lerp3_la(a.grade_lift, b.grade_lift, s, o.grade_lift);
	lerp3_la(a.grade_gamma, b.grade_gamma, s, o.grade_gamma);
	lerp3_la(a.grade_gain, b.grade_gain, s, o.grade_gain);
	return o;
}

static inline HFGpuMaterialDesc pack_material_gpu(const HFMaterialDescPod &m) {
	HFGpuMaterialDesc g = {};
	g.albedo_rough = make_float4(m.albedo[0], m.albedo[1], m.albedo[2], std::clamp(m.roughness, 0.04f, 0.98f));
	g.metal_cc_pore = make_float4(std::clamp(m.metallic, 0.0f, 1.0f), std::clamp(m.clearcoat, 0.0f, 1.0f), std::clamp(m.clearcoat_roughness, 0.03f, 0.8f), std::clamp(m.porosity, 0.0f, 1.0f));
	g.sss_col_str = make_float4(m.sss_color[0], m.sss_color[1], m.sss_color[2], std::clamp(m.sss_strength, 0.0f, 1.0f));
	g.accent_scale = make_float4(m.accent_color[0], m.accent_color[1], m.accent_color[2], std::clamp(m.detail_scale, 0.1f, 8.0f));
	g.detail_emis_wet_fl = make_float4(std::clamp(m.detail_strength, 0.0f, 3.0f), std::max(m.emissive_strength, 0.0f), std::clamp(m.wet_albedo_scale, 0.25f, 1.0f), uint_to_float_bits_la(m.flags));
	return g;
}

static inline HFGpuLightDesc pack_light_gpu(const HFLightDescPod &l, float p_time_sec, uint32_t idx) {
	HFGpuLightDesc g = {};
	float dir[3] = { l.dir[0], l.dir[1], l.dir[2] };
	normalize3(dir);
	float flick = 1.0f;
	if (l.flicker_amp > 1e-4f) {
		float ph = float(idx) * 2.17f;
		float f1 = std::sin(p_time_sec * l.flicker_freq + ph);
		float f2 = std::sin(p_time_sec * (l.flicker_freq * 1.73f) + ph * 2.3f) * 0.5f;
		float f3 = std::cos(p_time_sec * (l.flicker_freq * 0.43f) + ph * 0.7f) * 0.35f;
		flick = std::max(0.45f, 1.0f + l.flicker_amp * (f1 * 0.55f + f2 * 0.30f + f3 * 0.15f));
	}
	g.pos_radius = make_float4(l.pos[0], l.pos[1], l.pos[2], std::max(l.radius, 0.25f));
	g.col_intensity = make_float4(l.color[0], l.color[1], l.color[2], std::max(l.intensity, 0.0f) * flick);
	g.dir_cos_outer = make_float4(dir[0], dir[1], dir[2], std::clamp(l.spot_cos_outer, -1.0f, 0.999f));
	g.type_inner_flick = make_float4(uint_to_float_bits_la(l.type), std::clamp(l.spot_cos_inner, -1.0f, 0.9999f), l.flicker_amp, l.flicker_freq);
	return g;
}

static inline HFGpuEnvVolume pack_env_vol_gpu(const HFLocalEnvVolumePod &v) {
	HFGpuEnvVolume g = {};
	g.pos_type = make_float4(v.pos[0], v.pos[1], v.pos[2], uint_to_float_bits_la(v.type));
	g.ext_p0 = make_float4(v.extents[0], v.extents[1], v.extents[2], v.param0);
	g.p1_p2_p3_pad = make_float4(v.param1, v.param2, v.param3, 0.0f);
	g.aux_col_pad = make_float4(v.aux_color[0], v.aux_color[1], v.aux_color[2], 0.0f);
	return g;
}

static inline HFGpuCraftTintDesc pack_craft_tint_gpu(const HFCraftTintDescPod &t) {
	HFGpuCraftTintDesc g = {};
	g.albedo_rough = make_float4(t.albedo[0], t.albedo[1], t.albedo[2], std::clamp(t.rough_delta, -0.6f, 0.6f));
	g.mix_emis_metal_cc = make_float4(std::clamp(t.replace_mix, 0.0f, 1.0f), std::max(t.emissive_boost, 0.0f), std::clamp(t.metallic_bias, -1.0f, 1.0f), std::clamp(t.clearcoat_bias, -1.0f, 1.0f));
	return g;
}

static inline HFGpuVfxArc pack_vfx_arc_gpu(const HFVfxArcPod &a) {
	HFGpuVfxArc g = {};
	g.p0_sag = make_float4(a.p0[0], a.p0[1], a.p0[2], a.sag_height);
	g.p1_rad = make_float4(a.p1[0], a.p1[1], a.p1[2], std::clamp(a.radius, 0.015f, 0.45f));
	g.core_int = make_float4(a.core_color[0], a.core_color[1], a.core_color[2], std::max(a.intensity, 0.0f));
	g.halo_spd = make_float4(a.halo_color[0], a.halo_color[1], a.halo_color[2], a.flow_speed);
	g.ground_flags = make_float4(std::clamp(a.ground_light_strength, 0.0f, 3.0f), uint_to_float_bits_la(a.flags), 0.0f, 0.0f);
	return g;
}

// Continuous 24-hour Time-of-Day Solver (06:00 Dawn / 12:30 Noon / 17:45 Dusk / 23:30 Night)
// plus orthogonal Weather (Rain / Snow) modulation & Night Readability Exposure Guard!
static inline void apply_tod_and_weather(
		const HFGlobalEnvStatePod &env,
		float p_time_sec,
		HFAtmosphereParamsPod &io_atmo,
		float &r_night_exposure_mul) {
	r_night_exposure_mul = 1.0f;

	if (env.use_time_of_day) {
		float h = std::fmod(env.time_of_day_hours, 24.0f);
		if (h < 0.0f) {
			h += 24.0f;
		}
		// Piecewise smooth interpolation across the 4 official art anchor hours:
		//   0: 00:00 (Night), 1: 06:00 (Dawn), 2: 12:30 (Noon), 3: 17:45 (Dusk), 4: 23:30 (Night)
		struct Anchor {
			float hour;
			float elev_deg;
			float azim_deg;
			float key_int;
			float key_col[3];
			float sky_zen[3];
			float sky_hor[3];
			float sky_gnd[3];
			float amb_int;
			float fog_col[3];
			float star_int;
			float rim_floor;
			float exp_mul;
		};
		static constexpr Anchor kAnchors[6] = {
			// -0.5h (23:30 wrap): luminous cool indigo moonlight with clear dynamic silhouette separation & zero crushed-black mud!
			{ -0.5f, 38.0f, -45.0f, 0.78f, { 0.34f, 0.50f, 0.88f }, { 0.022f, 0.042f, 0.105f }, { 0.072f, 0.118f, 0.220f }, { 0.048f, 0.068f, 0.118f }, 0.44f, { 0.045f, 0.075f, 0.145f }, 0.98f, 0.65f, 1.32f },
			// 06:00 Dawn (14 deg, #FFD194)
			{ 6.0f, 14.0f, 68.0f, 2.35f, { 1.00f, 0.66f, 0.34f }, { 0.14f, 0.22f, 0.38f }, { 0.88f, 0.52f, 0.34f }, { 0.22f, 0.17f, 0.14f }, 0.56f, { 0.78f, 0.52f, 0.36f }, 0.18f, 0.16f, 1.04f },
			// 12:30 Noon (68 deg, #FFF4E0 - controlled intensity so pure white RGB==255 <= 2%!)
			{ 12.5f, 68.0f, 18.0f, 2.75f, { 1.00f, 0.92f, 0.78f }, { 0.18f, 0.40f, 0.76f }, { 0.56f, 0.70f, 0.86f }, { 0.28f, 0.24f, 0.20f }, 0.62f, { 0.58f, 0.66f, 0.74f }, 0.0f, 0.10f, 0.88f },
			// 17:45 Dusk (22 deg, #FFAE66)
			{ 17.75f, 22.0f, -52.0f, 2.55f, { 1.00f, 0.54f, 0.22f }, { 0.11f, 0.17f, 0.30f }, { 0.86f, 0.42f, 0.20f }, { 0.20f, 0.14f, 0.10f }, 0.52f, { 0.70f, 0.40f, 0.24f }, 0.08f, 0.16f, 1.02f },
			// 23:30 Night (38 deg moonlight, #5B78A8 + Starsea + Night Readability Guard!)
			{ 23.5f, 38.0f, -45.0f, 0.78f, { 0.34f, 0.50f, 0.88f }, { 0.022f, 0.042f, 0.105f }, { 0.072f, 0.118f, 0.220f }, { 0.048f, 0.068f, 0.118f }, 0.44f, { 0.045f, 0.075f, 0.145f }, 0.98f, 0.65f, 1.32f },
			// 30:00 (06:00 wrap)
			{ 30.0f, 14.0f, 68.0f, 2.35f, { 1.00f, 0.66f, 0.34f }, { 0.14f, 0.22f, 0.38f }, { 0.88f, 0.52f, 0.34f }, { 0.22f, 0.17f, 0.14f }, 0.56f, { 0.78f, 0.52f, 0.36f }, 0.18f, 0.16f, 1.04f },
		};

		int seg = 0;
		for (int i = 0; i < 5; ++i) {
			if (h >= kAnchors[i].hour && h <= kAnchors[i + 1].hour) {
				seg = i;
				break;
			}
		}
		const Anchor &a = kAnchors[seg];
		const Anchor &b = kAnchors[seg + 1];
		float u = std::clamp((h - a.hour) / std::max(b.hour - a.hour, 0.01f), 0.0f, 1.0f);
		float s = u * u * (3.0f - 2.0f * u);

		float elev = lerpf_la(a.elev_deg, b.elev_deg, s) * (kPi / 180.0f);
		float azim = lerpf_la(a.azim_deg, b.azim_deg, s) * (kPi / 180.0f);
		io_atmo.key_dir[0] = std::cos(elev) * std::sin(azim);
		io_atmo.key_dir[1] = std::sin(elev);
		io_atmo.key_dir[2] = std::cos(elev) * std::cos(azim);
		normalize3(io_atmo.key_dir);

		io_atmo.key_intensity = lerpf_la(a.key_int, b.key_int, s) * std::max(env.sun_intensity, 0.15f);
		lerp3_la(a.key_col, b.key_col, s, io_atmo.key_color);
		lerp3_la(a.sky_zen, b.sky_zen, s, io_atmo.sky_zenith);
		lerp3_la(a.sky_hor, b.sky_hor, s, io_atmo.sky_horizon);
		lerp3_la(a.sky_gnd, b.sky_gnd, s, io_atmo.sky_ground);
		io_atmo.ambient_intensity = lerpf_la(a.amb_int, b.amb_int, s);
		lerp3_la(a.fog_col, b.fog_col, s, io_atmo.fog_color);
		io_atmo.starsea_intensity = std::max(lerpf_la(a.star_int, b.star_int, s), env.moon_star_intensity);
		io_atmo.night_rim_floor = lerpf_la(a.rim_floor, b.rim_floor, s);
		r_night_exposure_mul = lerpf_la(a.exp_mul, b.exp_mul, s);
		if (io_atmo.starsea_intensity > 0.35f) {
			io_atmo.fog_start_dist = lerpf_la(io_atmo.fog_start_dist, 1.5f, std::clamp(io_atmo.starsea_intensity, 0.0f, 1.0f));
		}
	}

	// Orthogonal Weather (Rain & Snow) atmospheric coupling (works on top of presets AND 24h ToD!)
	float rain = std::clamp(env.rain_intensity, 0.0f, 1.0f);
	float snow = std::clamp(env.snow_intensity, 0.0f, 1.0f);
	if (rain > 0.02f) {
		// Wave 1: Rich moody storm indigo instead of washed-out milky grey fog!
		float storm_sky[3] = { 0.036f, 0.062f, 0.106f };
		float storm_hor[3] = { 0.072f, 0.106f, 0.158f };
		float storm_fog[3] = { 0.048f, 0.074f, 0.114f };
		float storm_key[3] = { 0.42f, 0.52f, 0.66f };
		lerp3_la(io_atmo.sky_zenith, storm_sky, rain * 0.72f, io_atmo.sky_zenith);
		lerp3_la(io_atmo.sky_horizon, storm_hor, rain * 0.75f, io_atmo.sky_horizon);
		lerp3_la(io_atmo.fog_color, storm_fog, rain * 0.78f, io_atmo.fog_color);
		lerp3_la(io_atmo.key_color, storm_key, rain * 0.65f, io_atmo.key_color);
		io_atmo.key_intensity *= lerpf_la(1.0f, 0.56f, rain);
		io_atmo.ambient_intensity = std::min(std::max(io_atmo.ambient_intensity, lerpf_la(0.36f, 0.44f, rain)), 0.54f);
		io_atmo.fog_density = std::max(io_atmo.fog_density, 0.0068f + rain * 0.0052f);
		io_atmo.fog_start_dist = std::max(io_atmo.fog_start_dist, 12.0f);
		io_atmo.shadow_softness = lerpf_la(io_atmo.shadow_softness, 2.6f, rain);
		io_atmo.starsea_intensity *= (1.0f - rain * 0.85f);
		// Occasional soft lightning flash in heavy rain
		if (rain > 0.65f) {
			float cyc = std::fmod(p_time_sec * 0.19f, 1.0f);
			float flash = (cyc > 0.96f) ? std::sin((cyc - 0.96f) / 0.04f * kPi) * 0.35f : 0.0f;
			io_atmo.storm_lightning = std::max(io_atmo.storm_lightning, flash);
		}
	}
	if (snow > 0.02f) {
		float snow_zen[3] = { 0.18f, 0.26f, 0.38f };
		float snow_hor[3] = { 0.44f, 0.54f, 0.66f };
		float snow_fog[3] = { 0.42f, 0.50f, 0.60f };
		float snow_key[3] = { 0.68f, 0.80f, 0.94f };
		lerp3_la(io_atmo.sky_zenith, snow_zen, snow * 0.62f, io_atmo.sky_zenith);
		lerp3_la(io_atmo.sky_horizon, snow_hor, snow * 0.65f, io_atmo.sky_horizon);
		lerp3_la(io_atmo.fog_color, snow_fog, snow * 0.68f, io_atmo.fog_color);
		lerp3_la(io_atmo.key_color, snow_key, snow * 0.50f, io_atmo.key_color);
		io_atmo.key_intensity *= lerpf_la(1.0f, 0.82f, snow);
		io_atmo.ambient_intensity = std::max(io_atmo.ambient_intensity, lerpf_la(0.45f, 0.62f, snow));
		io_atmo.fog_density = std::max(io_atmo.fog_density, 0.0075f + snow * 0.0065f);
		io_atmo.shadow_softness = lerpf_la(io_atmo.shadow_softness, 3.6f, snow);
		io_atmo.starsea_intensity *= (1.0f - snow * 0.65f);
	}
}

} // namespace

// ============================================================================
// Public Default Material Library & 6 Official Atmosphere Presets
// ============================================================================

namespace hf {

std::array<HFMaterialDescPod, kMaxMaterials> make_default_material_library() {
	std::array<HFMaterialDescPod, kMaxMaterials> lib = {};

	// 0: MAT_MUD_SLUDGE / Wasteland Earth (rich dark wet mud sheen vs matte terracotta baked crust)
	{
		HFMaterialDescPod &m = lib[HF_AMAT_WASTELAND_EARTH];
		set_srgb(m.albedo, 0x4A3D2D);
		set_srgb(m.accent_color, 0x6A543E);
		m.roughness = 0.82f;
		m.metallic = 0.0f;
		m.clearcoat = 0.0f;
		m.porosity = 1.0f;
		m.sss_strength = 0.05f;
		set_srgb(m.sss_color, 0x7A5638);
		m.wet_albedo_scale = 0.40f;
		m.detail_scale = 1.0f;
		m.detail_strength = 0.95f;
	}
	// 1: MAT_LIVE_CLAY (Protagonist & Living Clay: #C9A482 dry -> #6E513D wet, strong warm SSS #E07B4F)
	{
		HFMaterialDescPod &m = lib[HF_AMAT_LIVE_CLAY];
		set_srgb(m.albedo, 0xC9A482);
		set_srgb(m.accent_color, 0x6E513D);
		set_srgb(m.sss_color, 0xE07B4F);
		m.roughness = 0.86f;
		m.metallic = 0.0f;
		m.clearcoat = 0.0f;
		m.clearcoat_roughness = 0.12f;
		m.porosity = 1.0f;
		m.sss_strength = 0.38f;
		m.wet_albedo_scale = 0.52f;
		m.detail_scale = 1.0f;
		m.detail_strength = 1.05f;
	}
	// 2: MAT_FIRED_PORCELAIN (Over-Fired Porcelain: #ECEEEB, zero fingerprints, mold seam, dual Clearcoat)
	{
		HFMaterialDescPod &m = lib[HF_AMAT_PORCELAIN];
		set_srgb(m.albedo, 0xECEEEB);
		set_srgb(m.accent_color, 0xBAC4CA);
		set_srgb(m.sss_color, 0xCFE0EB);
		m.roughness = 0.34f;
		m.metallic = 0.0f;
		m.clearcoat = 0.92f;
		m.clearcoat_roughness = 0.072f;
		m.porosity = 0.0f; // Hydrophobic! Zero capillary wicking!
		m.sss_strength = 0.08f;
		m.wet_albedo_scale = 1.0f;
		m.detail_scale = 1.0f;
		m.detail_strength = 1.0f;
	}
	// 3: MAT_KILN_BRICK (Smoked Red Kiln Brick: #7A3E30 lifted slightly for AgX warmth, porous)
	{
		HFMaterialDescPod &m = lib[HF_AMAT_KILN_BRICK];
		set_srgb(m.albedo, 0x8C4737);
		set_srgb(m.accent_color, 0x4A3A34);
		set_srgb(m.sss_color, 0x9E4D36);
		m.roughness = 0.84f;
		m.metallic = 0.0f;
		m.clearcoat = 0.0f;
		m.porosity = 0.90f;
		m.sss_strength = 0.04f;
		m.wet_albedo_scale = 0.50f;
		m.detail_scale = 1.0f;
		m.detail_strength = 1.0f;
	}
	// 4: MAT_IRON_BRASS (Worn Brass Gears #C8963E / Cast Iron + Rust #7D4427, hydrophobic metal)
	{
		HFMaterialDescPod &m = lib[HF_AMAT_IRON_BRASS];
		set_srgb(m.albedo, 0xC8963E);
		set_srgb(m.accent_color, 0x7D4427);
		m.roughness = 0.30f;
		m.metallic = 0.88f;
		m.clearcoat = 0.08f;
		m.clearcoat_roughness = 0.22f;
		m.porosity = 0.0f;
		m.sss_strength = 0.0f;
		m.wet_albedo_scale = 1.0f;
		m.detail_scale = 1.0f;
		m.detail_strength = 0.85f;
	}
	// 5: MAT_FACTORY_STONE (Monolithic Industrial Concrete/Stone)
	{
		HFMaterialDescPod &m = lib[HF_AMAT_FACTORY_STONE];
		set_srgb(m.albedo, 0x565154);
		set_srgb(m.accent_color, 0x383436);
		m.roughness = 0.88f;
		m.porosity = 0.65f;
		m.wet_albedo_scale = 0.58f;
	}
	// 6: MAT_KINTSUGI_CLAY (Terracotta #9E533B + 3D Voronoi F2-F1 Warm Kiln Gold #E8B84B veins)
	{
		HFMaterialDescPod &m = lib[HF_AMAT_KINTSUGI_CLAY];
		set_srgb(m.albedo, 0x9E533B);
		set_srgb(m.accent_color, 0xE8B84B); // Warm kiln gold
		set_srgb(m.sss_color, 0xB56B45);
		m.roughness = 0.84f;
		m.metallic = 0.0f;
		m.clearcoat = 0.0f;
		m.porosity = 0.95f;
		m.sss_strength = 0.18f;
		m.emissive_strength = 0.15f;
		m.wet_albedo_scale = 0.52f;
		m.detail_scale = 1.0f;
		m.detail_strength = 1.0f;
		m.flags = 4u;
	}
	// 7: MAT_GLOSS_LACQUER (Paint Guild Clown: Crimson/Fake Gold/Cobalt + Orange Peel + Extreme Clearcoat)
	{
		HFMaterialDescPod &m = lib[HF_AMAT_GLOSS_LACQUER];
		set_srgb(m.albedo, 0xD92B2B);
		set_srgb(m.accent_color, 0xF0B913);
		m.roughness = 0.20f;
		m.metallic = 0.05f;
		m.clearcoat = 1.0f;
		m.clearcoat_roughness = 0.055f;
		m.porosity = 0.0f; // Hydrophobic!
		m.sss_strength = 0.0f;
		m.wet_albedo_scale = 1.0f;
		m.detail_scale = 1.0f;
		m.detail_strength = 1.0f;
	}
	// 8: MAT_BOTANICAL_GLAZE (Sprouts #48C764~#8DE36B + Ceramic Flowers & Gold Tips + Thin-Leaf SSS)
	{
		HFMaterialDescPod &m = lib[HF_AMAT_BOTANICAL_GLAZE];
		set_srgb(m.albedo, 0x48C764);
		set_srgb(m.accent_color, 0x8DE36B);
		set_srgb(m.sss_color, 0x7CF066);
		m.roughness = 0.34f;
		m.metallic = 0.0f;
		m.clearcoat = 0.24f;
		m.clearcoat_roughness = 0.18f;
		m.porosity = 0.15f;
		m.sss_strength = 0.68f;
		m.wet_albedo_scale = 0.85f;
		m.flags = 1u;
	}
	// 9: MAT_PRIMER_WHITE (P1 Pure White Primer #F5F6F7, brush-smooth coverage)
	{
		HFMaterialDescPod &m = lib[HF_AMAT_PRIMER_WHITE];
		set_srgb(m.albedo, 0xF5F6F7);
		set_srgb(m.accent_color, 0xE2E6EA);
		m.roughness = 0.44f;
		m.metallic = 0.0f;
		m.clearcoat = 0.14f;
		m.clearcoat_roughness = 0.16f;
		m.porosity = 0.05f;
		m.wet_albedo_scale = 0.96f;
	}
	// 10: MAT_WOOD_STRAW (Weathered Cedar Boardwalk & Straw Hat)
	{
		HFMaterialDescPod &m = lib[HF_AMAT_WOOD_STRAW];
		set_srgb(m.albedo, 0xB58D54);
		set_srgb(m.accent_color, 0x7A5A32);
		m.roughness = 0.82f;
		m.porosity = 0.78f;
		m.wet_albedo_scale = 0.56f;
	}
	// 11: MAT_EMISSIVE_LAMP (Miner Lamp / Kiln Hearth Core / Cultivate Light)
	{
		HFMaterialDescPod &m = lib[HF_AMAT_EMISSIVE_LAMP];
		set_srgb(m.albedo, 0xFFD27A);
		set_srgb(m.accent_color, 0xFFB040);
		m.roughness = 0.20f;
		m.clearcoat = 0.65f;
		m.porosity = 0.0f;
		m.emissive_strength = 3.2f;
	}
	// 12: MAT_GLASS_CONDUIT (Glass Paint Conduit / Incubation Dome fallback)
	{
		HFMaterialDescPod &m = lib[HF_AMAT_GLASS_CONDUIT];
		set_srgb(m.albedo, 0xDCEAF2);
		set_srgb(m.accent_color, 0x4DFF88);
		m.roughness = 0.08f;
		m.clearcoat = 1.0f;
		m.clearcoat_roughness = 0.04f;
		m.porosity = 0.0f;
		m.flags = 2u;
	}
	// 13: MAT_TAR_BLACK (P2 Tar Black #090A0D + Iridescent Oil-Slick Clearcoat)
	{
		HFMaterialDescPod &m = lib[HF_AMAT_TAR_BLACK];
		set_srgb(m.albedo, 0x090A0D);
		set_srgb(m.accent_color, 0x201830);
		m.roughness = 0.14f;
		m.metallic = 0.0f;
		m.clearcoat = 1.0f;
		m.clearcoat_roughness = 0.085f;
		m.porosity = 0.0f;
		m.wet_albedo_scale = 1.0f;
	}
	// 14: MAT_CELADON_GLAZE (Song Dynasty Celadon Jade Porcelain + Ice-Crackle + Fine Warm Kintsugi Gold!)
	{
		HFMaterialDescPod &m = lib[HF_AMAT_CELADON_GLAZE];
		set_srgb(m.albedo, 0x90C2B4);
		set_srgb(m.accent_color, 0xE8B84B); // Fine warm kiln gold kintsugi seams
		set_srgb(m.sss_color, 0x62E2BE);    // Translucent jade subsurface glow
		m.roughness = 0.22f;
		m.metallic = 0.0f;
		m.clearcoat = 0.92f;
		m.clearcoat_roughness = 0.082f;
		m.porosity = 0.0f; // Hydrophobic thick jade glaze
		m.sss_strength = 0.44f;
		m.emissive_strength = 0.18f;
		m.wet_albedo_scale = 1.0f;
		m.detail_scale = 1.0f;
		m.detail_strength = 1.0f;
		m.flags = 4u;
	}
	// 15: MAT_GLOWING_EMBERS_KILN (3D Charred Kiln Coals + Deep Incandescent Orange-Gold Crevices)
	{
		HFMaterialDescPod &m = lib[HF_AMAT_GLOWING_EMBERS_KILN];
		set_srgb(m.albedo, 0x241610);
		set_srgb(m.accent_color, 0xFF781C);
		m.roughness = 0.92f;
		m.metallic = 0.0f;
		m.clearcoat = 0.0f;
		m.porosity = 0.0f;
		m.emissive_strength = 1.0f;
		m.wet_albedo_scale = 0.85f;
		m.detail_scale = 1.0f;
		m.detail_strength = 1.0f;
	}
	// 16: MAT_TERRACOTTA_PAVING (Hand-sculpted Warm Terracotta Plaza & Dry Clay Ledge Slabs)
	{
		HFMaterialDescPod &m = lib[HF_AMAT_TERRACOTTA_PAVING];
		set_srgb(m.albedo, 0xC48A62);
		set_srgb(m.accent_color, 0x8F5E3F);
		set_srgb(m.sss_color, 0xD6784B);
		m.roughness = 0.82f;
		m.porosity = 0.42f; // Semi-fired kiln paving stays warm terracotta even in storm rain!
		m.sss_strength = 0.16f;
		m.wet_albedo_scale = 0.72f;
		m.detail_scale = 1.0f;
		m.detail_strength = 1.0f;
	}
	// 17: MAT_WOVEN_CRAFT (Oiled Bamboo / Waxy Straw / Woven Craft — retains warm golden storybook read in rain!)
	{
		HFMaterialDescPod &m = lib[HF_AMAT_WOVEN_CRAFT];
		set_srgb(m.albedo, 0xCCA464);
		set_srgb(m.accent_color, 0x8F683A);
		m.roughness = 0.72f;
		m.porosity = 0.22f;
		m.wet_albedo_scale = 0.78f;
		m.detail_scale = 1.0f;
		m.detail_strength = 1.0f;
	}
	// 18: MAT_STONEWARE_BISQUE (Fine matte sandy stoneware terracotta + dark kiln iron-oxide sesame speckles)
	{
		HFMaterialDescPod &m = lib[HF_AMAT_STONEWARE_BISQUE];
		set_srgb(m.albedo, 0xCEAC89);
		set_srgb(m.accent_color, 0x6E4C36);
		set_srgb(m.sss_color, 0xE29265);
		m.roughness = 0.87f;
		m.metallic = 0.0f;
		m.clearcoat = 0.0f;
		m.clearcoat_roughness = 0.25f;
		m.porosity = 0.92f;
		m.sss_strength = 0.24f;
		m.wet_albedo_scale = 0.56f;
		m.detail_scale = 1.0f;
		m.detail_strength = 0.90f;
	}
	// 19: MAT_CRACKLED_GLAZE (Hand-brushed satin antique stoneware glaze + fine hairline craquelure + umber chip rim patina)
	{
		HFMaterialDescPod &m = lib[HF_AMAT_CRACKLED_GLAZE];
		set_srgb(m.albedo, 0xEAE1D0);
		set_srgb(m.accent_color, 0x8F6D48);
		set_srgb(m.sss_color, 0xF0DFC6);
		m.roughness = 0.44f;
		m.metallic = 0.0f;
		m.clearcoat = 0.34f;
		m.clearcoat_roughness = 0.28f;
		m.porosity = 0.08f;
		m.sss_strength = 0.14f;
		m.wet_albedo_scale = 0.92f;
		m.detail_scale = 1.0f;
		m.detail_strength = 0.85f;
	}
	// 20: MAT_HAMMERED_BRONZE (Hand-hammered dimpled ritual bronze gong + oxidized hollows + burnished rim)
	{
		HFMaterialDescPod &m = lib[HF_AMAT_HAMMERED_BRONZE];
		set_srgb(m.albedo, 0xBE8C42);
		set_srgb(m.accent_color, 0x4E371C);
		m.roughness = 0.34f;
		m.metallic = 0.88f;
		m.clearcoat = 0.06f;
		m.clearcoat_roughness = 0.24f;
		m.porosity = 0.0f;
		m.sss_strength = 0.0f;
		m.wet_albedo_scale = 1.0f;
		m.detail_scale = 1.0f;
		m.detail_strength = 1.0f;
	}
	for (uint32_t i = 21u; i < kMaxMaterials; ++i) {
		lib[i] = lib[HF_AMAT_LIVE_CLAY];
	}
	return lib;
}

HFAtmosphereParamsPod make_atmosphere_preset(uint32_t p_preset_id, HFGlobalEnvStatePod *r_default_env, HFPostParamsPod *r_default_post) {
	HFAtmosphereParamsPod a;
	HFGlobalEnvStatePod e;
	HFPostParamsPod p;
	a.preset_id = p_preset_id;

	switch (p_preset_id) {
		case HF_ATMO_ACT1_STORM: {
			// Wave 1 ENV_ACT1_STORM: Crystal-clear near gameplay stage (fog_start=15.5m) + rich moody indigo storm vs warm kiln fires!
			a.key_dir[0] = 0.34f; a.key_dir[1] = 0.68f; a.key_dir[2] = 0.65f; normalize3(a.key_dir);
			a.key_intensity = 1.48f;
			set_srgb(a.key_color, 0x90ACC8);
			set_srgb(a.sky_zenith, 0x111A28);
			set_srgb(a.sky_horizon, 0x263547);
			set_srgb(a.sky_ground, 0x161D28);
			a.ambient_intensity = 0.44f;
			set_srgb(a.fog_color, 0x1E2B3B);
			a.fog_density = 0.0110f;
			a.fog_height_falloff = 0.085f;
			a.fog_start_dist = 15.5f;
			a.far_silhouette_preserve = 0.44f;
			a.godray_strength = 0.06f;
			set_srgb(a.godray_color, 0x9EB4C8);
			a.starsea_intensity = 0.0f;
			a.storm_lightning = 0.06f;
			a.night_rim_floor = 0.28f;
			a.shadow_softness = 2.8f;
			a.ao_strength = 0.78f;

			e.time_of_day_hours = 16.5f;
			e.rain_intensity = 0.88f;
			e.snow_intensity = 0.0f;
			e.ambient_temp = 0.35f;
			e.wind[0] = 1.35f; e.wind[1] = 0.0f; e.wind[2] = 0.45f;

			p.exposure = 1.14f;
			p.bloom_strength = 0.30f;
			p.bloom_threshold = 1.08f;
			p.dof_strength = 0.14f;
			p.saturation = 1.04f;
			p.contrast = 1.08f;
			p.vignette = 0.22f;
			p.grade_lift[0] = 0.002f; p.grade_lift[1] = 0.006f; p.grade_lift[2] = 0.014f;
			p.grade_gain[0] = 0.98f; p.grade_gain[1] = 1.00f; p.grade_gain[2] = 1.05f;
			break;
		}
		case HF_ATMO_ACT2_FACTORY: {
			// ENV_ACT2_FACTORY: Cold overhead skylight shafts (#CFE4FF) vs blazing bottom kiln fire (#FF5A1F)
			a.key_dir[0] = -0.18f; a.key_dir[1] = 0.94f; a.key_dir[2] = 0.28f; normalize3(a.key_dir);
			a.key_intensity = 2.15f;
			set_srgb(a.key_color, 0xCFE4FF);
			set_srgb(a.sky_zenith, 0x1E2A3C);
			set_srgb(a.sky_horizon, 0x3D2E28);
			set_srgb(a.sky_ground, 0x442116);
			a.ambient_intensity = 0.46f;
			set_srgb(a.fog_color, 0x4A362C);
			a.fog_density = 0.0125f;
			a.fog_height_falloff = 0.11f;
			a.fog_start_dist = 14.0f;
			a.far_silhouette_preserve = 0.46f;
			a.godray_strength = 0.62f;
			set_srgb(a.godray_color, 0xCFE4FF);
			a.starsea_intensity = 0.0f;
			a.night_rim_floor = 0.20f;
			a.shadow_softness = 5.2f;
			a.ao_strength = 0.78f;

			e.time_of_day_hours = 20.0f;
			e.rain_intensity = 0.0f;
			e.snow_intensity = 0.0f;
			e.ambient_temp = 0.72f;

			p.exposure = 1.08f;
			p.bloom_strength = 0.34f;
			p.bloom_threshold = 1.05f;
			p.dof_strength = 0.24f;
			p.saturation = 1.08f;
			p.contrast = 1.06f;
			p.vignette = 0.25f;
			p.grade_lift[0] = 0.015f; p.grade_lift[1] = 0.002f; p.grade_lift[2] = -0.006f; // Smoky copper shadows
			p.grade_gain[0] = 0.96f; p.grade_gain[1] = 1.00f; p.grade_gain[2] = 1.08f;     // Cold industrial highlights
			break;
		}
		case HF_ATMO_ACT2_WORKSHOP: {
			// ENV_ACT2_WORKSHOP: Cozy warm kerosene lamp interior vs cool blue door/window moonlight
			a.key_dir[0] = -0.52f; a.key_dir[1] = 0.58f; a.key_dir[2] = -0.62f; normalize3(a.key_dir);
			a.key_intensity = 1.15f;
			set_srgb(a.key_color, 0x8BAAD6);
			set_srgb(a.sky_zenith, 0x1A253A);
			set_srgb(a.sky_horizon, 0x354358);
			set_srgb(a.sky_ground, 0x3A291C);
			a.ambient_intensity = 0.48f;
			set_srgb(a.fog_color, 0x3E342C);
			a.fog_density = 0.0105f;
			a.fog_height_falloff = 0.14f;
			a.fog_start_dist = 14.0f;
			a.far_silhouette_preserve = 0.42f;
			a.godray_strength = 0.26f;
			set_srgb(a.godray_color, 0xFFBA66);
			a.starsea_intensity = 0.25f;
			a.night_rim_floor = 0.24f;
			a.shadow_softness = 3.8f;
			a.ao_strength = 0.72f;

			e.time_of_day_hours = 21.5f;
			e.rain_intensity = 0.0f;
			e.snow_intensity = 0.0f;
			e.ambient_temp = 0.56f;

			p.exposure = 1.15f;
			p.bloom_strength = 0.28f;
			p.bloom_threshold = 1.10f;
			p.dof_strength = 0.48f; // Prominent handcrafted diorama tilt-shift!
			p.saturation = 1.02f;
			p.contrast = 0.96f;     // Soft cozy filmic contrast
			p.vignette = 0.28f;
			p.grade_lift[0] = 0.012f; p.grade_lift[1] = 0.006f; p.grade_lift[2] = -0.004f;
			p.grade_gain[0] = 1.05f; p.grade_gain[1] = 0.99f; p.grade_gain[2] = 0.92f;
			break;
		}
		case HF_ATMO_ACT3_CLEANROOM: {
			// ENV_ACT3_CLEANROOM: Ultra-clean clinical cold-white overhead (#F0F5FA) with strict AgX anti-clipping!
			a.key_dir[0] = 0.22f; a.key_dir[1] = 0.92f; a.key_dir[2] = 0.32f; normalize3(a.key_dir);
			a.key_intensity = 1.95f;
			set_srgb(a.key_color, 0xF0F5FA);
			set_srgb(a.sky_zenith, 0xC6D2DE);
			set_srgb(a.sky_horizon, 0xDCE4EC);
			set_srgb(a.sky_ground, 0xB8C2CC);
			a.ambient_intensity = 0.72f;
			set_srgb(a.fog_color, 0xDCE4EC);
			a.fog_density = 0.0038f;
			a.fog_height_falloff = 0.04f;
			a.fog_start_dist = 24.0f;
			a.far_silhouette_preserve = 0.55f;
			a.godray_strength = 0.14f;
			set_srgb(a.godray_color, 0xE6F2FF);
			a.starsea_intensity = 0.0f;
			a.night_rim_floor = 0.08f;
			a.shadow_softness = 4.5f;
			a.ao_strength = 0.58f;

			e.time_of_day_hours = 12.0f;
			e.rain_intensity = 0.0f;
			e.snow_intensity = 0.0f;
			e.ambient_temp = 0.45f;

			p.exposure = 0.84f;      // Disciplined highlight headroom -> guarantees pure white RGB==255 <= 2.0%!
			p.bloom_strength = 0.16f;
			p.bloom_threshold = 1.55f;
			p.dof_strength = 0.18f;
			p.saturation = 0.96f;
			p.contrast = 0.98f;
			p.vignette = 0.10f;
			p.agx_shoulder = 1.28f;  // Extra soft AgX roll-off shoulder
			p.grade_gain[0] = 0.96f; p.grade_gain[1] = 0.99f; p.grade_gain[2] = 1.02f;
			break;
		}
		case HF_ATMO_FINALE_STARSEA: {
			// ENV_FINALE_STARSEA: Golden-pink dawn horizon slicing over cloud sea + vast deep-space Starsea above!
			a.key_dir[0] = 0.74f; a.key_dir[1] = 0.25f; a.key_dir[2] = -0.62f; normalize3(a.key_dir);
			a.key_intensity = 2.45f;
			set_srgb(a.key_color, 0xFFD194);
			set_srgb(a.sky_zenith, 0x050816);
			set_srgb(a.sky_horizon, 0xC87A68);
			set_srgb(a.sky_ground, 0x262034);
			a.ambient_intensity = 0.50f;
			set_srgb(a.fog_color, 0x9C6E66);
			a.fog_density = 0.0055f;
			a.fog_height_falloff = 0.15f;
			a.fog_start_dist = 22.0f;
			a.far_silhouette_preserve = 0.52f;
			a.godray_strength = 0.30f;
			set_srgb(a.godray_color, 0xFFD8A0);
			a.starsea_intensity = 1.0f;
			a.cloud_sea_height = -1.8f;
			a.cloud_sea_strength = 0.82f;
			a.night_rim_floor = 0.22f;
			a.shadow_softness = 5.5f;
			a.ao_strength = 0.64f;

			e.time_of_day_hours = 5.85f;
			e.rain_intensity = 0.0f;
			e.snow_intensity = 0.0f;
			e.ambient_temp = 0.48f;
			e.moon_star_intensity = 1.0f;

			p.exposure = 1.06f;
			p.bloom_strength = 0.30f;
			p.bloom_threshold = 1.12f;
			p.dof_strength = 0.22f;
			p.saturation = 1.08f;
			p.contrast = 1.04f;
			p.vignette = 0.16f;
			p.grade_lift[0] = 0.008f; p.grade_lift[1] = 0.004f; p.grade_lift[2] = 0.016f;
			p.grade_gain[0] = 1.04f; p.grade_gain[1] = 1.00f; p.grade_gain[2] = 0.98f;
			break;
		}
		case HF_ATMO_STUDIO_LOOKDEV: {
			// Clean kiln-atelier Look-Dev studio for ART-BENCH-01 & TS-03 Mode A
			a.key_dir[0] = 0.54f; a.key_dir[1] = 0.56f; a.key_dir[2] = 0.63f; normalize3(a.key_dir);
			a.key_intensity = 2.65f;
			set_srgb(a.key_color, 0xFFF0DC);
			set_srgb(a.sky_zenith, 0x4E5258);
			set_srgb(a.sky_horizon, 0x6A6762);
			set_srgb(a.sky_ground, 0x3D3935);
			a.ambient_intensity = 0.58f;
			set_srgb(a.fog_color, 0x5E5B57);
			a.fog_density = 0.0010f;
			a.fog_height_falloff = 0.05f;
			a.fog_start_dist = 32.0f;
			a.far_silhouette_preserve = 0.85f;
			a.godray_strength = 0.0f;
			a.starsea_intensity = 0.0f;
			a.night_rim_floor = 0.14f;
			a.shadow_softness = 6.5f;
			a.ao_strength = 0.68f;

			e.time_of_day_hours = 14.0f;
			e.rain_intensity = 0.0f;
			e.snow_intensity = 0.0f;
			e.ambient_temp = 0.52f;

			p.exposure = 0.98f;
			p.bloom_strength = 0.18f;
			p.bloom_threshold = 1.45f;
			p.dof_strength = 0.08f;
			p.saturation = 1.03f;
			p.contrast = 1.02f;
			p.vignette = 0.12f;
			break;
		}
		case HF_ATMO_CLAY_STUDIO: {
			// Bright warm-ivory ceramic figurine museum photography studio (Concept v2 N1/N2/H1 tabletop look!)
			a.key_dir[0] = -0.52f; a.key_dir[1] = 0.72f; a.key_dir[2] = 0.46f; normalize3(a.key_dir);
			a.key_intensity = 2.05f;
			set_srgb(a.key_color, 0xFFF7EB);
			set_srgb(a.sky_zenith, 0xF3ECE3);
			set_srgb(a.sky_horizon, 0xF7F1E9);
			set_srgb(a.sky_ground, 0xE5D9C9);
			a.ambient_intensity = 0.80f;
			set_srgb(a.fog_color, 0xF5EFE6);
			a.fog_density = 0.0005f;
			a.fog_height_falloff = 0.04f;
			a.fog_start_dist = 42.0f;
			a.far_silhouette_preserve = 0.90f;
			a.godray_strength = 0.0f;
			a.starsea_intensity = 0.0f;
			a.night_rim_floor = 0.05f;
			a.shadow_softness = 3.2f;
			a.ao_strength = 0.76f;

			e.time_of_day_hours = 13.5f;
			e.rain_intensity = 0.0f;
			e.snow_intensity = 0.0f;
			e.ambient_temp = 0.52f;

			p.exposure = 0.90f;
			p.bloom_strength = 0.04f;
			p.bloom_threshold = 1.85f;
			p.dof_strength = 0.0f;
			p.saturation = 1.04f;
			p.contrast = 1.04f;
			p.vignette = 0.04f;
			p.agx_shoulder = 1.15f;
			break;
		}
		case HF_ATMO_ACT1_SUNSET:
		default: {
			// Wave 1 ENV_ACT1_SUNSET: Crisp golden-hour 22 deg sunset (#FFA85A) + cool slate sky fill + clear foreground (fog_start=17.5m)!
			a.key_dir[0] = 0.62f; a.key_dir[1] = 0.39f; a.key_dir[2] = 0.68f; normalize3(a.key_dir);
			a.key_intensity = 2.85f;
			set_srgb(a.key_color, 0xFFA85A);
			set_srgb(a.sky_zenith, 0x263B58);
			set_srgb(a.sky_horizon, 0xE28E54);
			set_srgb(a.sky_ground, 0x38261B);
			a.ambient_intensity = 0.48f;
			set_srgb(a.fog_color, 0xAA6E48);
			a.fog_density = 0.0052f;
			a.fog_height_falloff = 0.095f;
			a.fog_start_dist = 17.5f;
			a.far_silhouette_preserve = 0.48f;
			a.godray_strength = 0.22f;
			set_srgb(a.godray_color, 0xFFC078);
			a.starsea_intensity = 0.05f;
			a.night_rim_floor = 0.16f;
			a.shadow_softness = 6.2f;
			a.ao_strength = 0.72f;

			e.time_of_day_hours = 17.75f;
			e.rain_intensity = 0.0f;
			e.snow_intensity = 0.0f;
			e.ambient_temp = 0.58f;

			p.exposure = 1.04f;
			p.bloom_strength = 0.22f;
			p.bloom_threshold = 1.25f;
			p.dof_strength = 0.16f;
			p.saturation = 1.08f;
			p.contrast = 1.06f;
			p.vignette = 0.16f;
			p.grade_lift[0] = 0.004f; p.grade_lift[1] = 0.001f; p.grade_lift[2] = -0.002f;
			p.grade_gain[0] = 1.04f; p.grade_gain[1] = 1.00f; p.grade_gain[2] = 0.95f;
			break;
		}
	}

	if (r_default_env) {
		*r_default_env = e;
	}
	if (r_default_post) {
		*r_default_post = p;
	}
	return a;
}

uint32_t parse_atmosphere_preset_id(const std::string &p_name) {
	std::string s = p_name;
	for (char &c : s) {
		c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
	}
	if (s == "ENV_ACT1_SUNSET" || s == "ACT1_SUNSET" || s == "SUNSET") return HF_ATMO_ACT1_SUNSET;
	if (s == "ENV_ACT1_STORM" || s == "ACT1_STORM" || s == "STORM") return HF_ATMO_ACT1_STORM;
	if (s == "ENV_ACT2_FACTORY" || s == "ACT2_FACTORY" || s == "FACTORY") return HF_ATMO_ACT2_FACTORY;
	if (s == "ENV_ACT2_WORKSHOP" || s == "ACT2_WORKSHOP" || s == "WORKSHOP") return HF_ATMO_ACT2_WORKSHOP;
	if (s == "ENV_ACT3_CLEANROOM" || s == "ACT3_CLEANROOM" || s == "CLEANROOM") return HF_ATMO_ACT3_CLEANROOM;
	if (s == "ENV_FINALE_STARSEA" || s == "FINALE_STARSEA" || s == "STARSEA" || s == "FINALE") return HF_ATMO_FINALE_STARSEA;
	if (s == "ENV_STUDIO_LOOKDEV" || s == "STUDIO" || s == "LOOKDEV") return HF_ATMO_STUDIO_LOOKDEV;
	if (s == "ENV_CLAY_STUDIO" || s == "CLAY_STUDIO" || s == "CERAMIC_STUDIO" || s == "MUSEUM_STUDIO") return HF_ATMO_CLAY_STUDIO;
	return HF_ATMO_ACT1_SUNSET;
}

const char *atmosphere_preset_name(uint32_t p_preset_id) {
	switch (p_preset_id) {
		case HF_ATMO_ACT1_SUNSET: return "ENV_ACT1_SUNSET";
		case HF_ATMO_ACT1_STORM: return "ENV_ACT1_STORM";
		case HF_ATMO_ACT2_FACTORY: return "ENV_ACT2_FACTORY";
		case HF_ATMO_ACT2_WORKSHOP: return "ENV_ACT2_WORKSHOP";
		case HF_ATMO_ACT3_CLEANROOM: return "ENV_ACT3_CLEANROOM";
		case HF_ATMO_FINALE_STARSEA: return "ENV_FINALE_STARSEA";
		case HF_ATMO_STUDIO_LOOKDEV: return "ENV_STUDIO_LOOKDEV";
		case HF_ATMO_CLAY_STUDIO: return "ENV_CLAY_STUDIO";
		default: return "ENV_ACT1_SUNSET";
	}
}

} // namespace hf

// ============================================================================
// Private GPU Resources & Strict-XIR Kernels
// ============================================================================

struct HFLightingAtmosphere::Impl {
	Buffer<HFGpuMaterialDesc> material_buf;
	Buffer<HFGpuCraftTintDesc> craft_tint_buf;
	Buffer<HFGpuVfxArc> vfx_arc_buf;
	Buffer<HFGpuLightDesc> light_buf;
	Buffer<HFGpuEnvVolume> env_vol_buf;
	Buffer<uint> tile_light_counts;
	Buffer<uint> tile_light_lists;
	Buffer<uint> sample_out_buf; // 24 uints for diagnostic 1-pixel surface & env readback

	Image<float> half_shadow_ao;     // W/2 x H/2 HALF4: (sun_sha, contact_ao, macro_ao, linear_depth)
	Image<float> volumetric_quarter; // W/4 x H/4 HALF4: (godray_steam_rgb, steam_alpha)
	Image<float> weather_rt_tex;     // Spike 4C: RGBA8 Sculpt IR weathering atlas (4x4 neutral dummy when off)
	Image<float> env_ibl_tex;        // Spike 5B: RGBM-encoded stacked equirectangular prefiltered studio IBL atlas
	Image<float> brdf_lut_tex;       // Spike 5B: RGBA8 split-sum GGX BRDF integration LUT
	Image<float> baked_ao_bent_tex;  // Spike 5B: RGBA8 offline-baked Bent Normal (RGB) + Multi-Scale AO (A)
	HFGpuWeatherRtUniforms cached_gpu_wu = {};
	HFGpuCeramicIblUniforms cached_gpu_cibl = {};

	uint32_t screen_w = 0u;
	uint32_t screen_h = 0u;
	uint32_t half_w = 0u;
	uint32_t half_h = 0u;
	uint32_t qtr_w = 0u;
	uint32_t qtr_h = 0u;
	double compile_ms = 0.0;
	bool ready = false;

	// Persistent host staging arrays (kept alive across async GPU commits!)
	std::array<HFGpuMaterialDesc, kMaxMaterials> host_gpu_materials = {};
	std::array<HFGpuCraftTintDesc, kMaxCraftTints> host_gpu_tints = {};
	std::array<HFGpuVfxArc, kMaxVfxArcs> host_gpu_vfx_arcs = {};
	std::array<HFGpuLightDesc, kMaxLocalLights> host_gpu_lights = {};
	std::array<HFGpuEnvVolume, kMaxLocalEnvVolumes> host_gpu_env_vols = {};

	mutable std::mutex state_mtx;
	std::array<HFMaterialDescPod, kMaxMaterials> host_materials;
	std::array<HFCraftTintDescPod, kMaxCraftTints> host_tints = {};
	std::vector<HFVfxArcPod> host_vfx_arcs;
	std::vector<HFLightDescPod> host_lights;
	std::vector<HFLocalEnvVolumePod> host_env_vols;
	std::vector<HFLocalEnvVolumePod> host_auto_env_vols;
	HFGlobalEnvStatePod global_env;
	HFLookDevOverridePod lookdev_ov;

	// Preset & smooth blending state
	bool custom_atmo_active = false;
	HFAtmosphereParamsPod atmo_from;
	HFAtmosphereParamsPod atmo_target;
	HFPostParamsPod post_from;
	HFPostParamsPod post_target;
	float blend_start_time = 0.0f;
	float blend_duration = 0.0f;
	float last_frame_time = 0.0f;

	bool materials_dirty = true;
	bool tints_dirty = true;
	bool vfx_arcs_dirty = true;
	bool env_vols_dirty = true;
	uint32_t active_light_count = 0u;
	uint32_t active_env_vol_count = 0u;
	uint32_t active_vfx_arc_count = 0u;
	HFGpuEnvLightingUniforms cached_gpu_eu = {};

	// Strict-XIR Kernels
	std::optional<Shader2D<
			Buffer<HFGpuLightDesc>, Buffer<uint>, Buffer<uint>,
			uint, HFSpike2Uniforms>>
			sh_cull_lights_tiles;

	std::optional<Shader2D<
			Volume<float>, Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>,
			Buffer<HFGpuSdfOp>, Buffer<HFGpuBlueprintDesc>, Buffer<HFGpuDynamicInstance>,
			Buffer<uint>, Buffer<uint>, Volume<float>, Volume<float>,
			Buffer<uint>, Buffer<uint>, Buffer<float>, Buffer<luisa::uint2>,
			Image<float>, Image<float>, Image<uint>,
			Image<float>, HFSpike2Uniforms, HFGpuEnvLightingUniforms, HFGpuPhaseTreeUniforms>>
			sh_half_shadow_ao;
	std::optional<Shader2D<
			Volume<float>, Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>,
			Buffer<HFGpuSdfOp>, Buffer<HFGpuBlueprintDesc>, Buffer<HFGpuDynamicInstance>,
			Buffer<uint>, Buffer<uint>, Volume<float>, Volume<float>,
			Buffer<uint>, Buffer<uint>, Buffer<float>, Buffer<luisa::uint2>,
			Image<float>, Image<float>, Image<uint>,
			Image<float>, HFSpike2Uniforms, HFGpuEnvLightingUniforms, HFGpuPhaseTreeUniforms>>
			sh_half_shadow_ao_pt;

	std::optional<Shader2D<
			Volume<float>, Buffer<uint>,
			Buffer<HFGpuDynamicInstance>, Buffer<uint>, Buffer<HFGpuInstanceDeform>,
			Buffer<HFGpuMaterialDesc>, Buffer<HFGpuCraftTintDesc>, Buffer<HFGpuVfxArc>,
			Buffer<HFGpuLightDesc>, Buffer<uint>, Buffer<uint>,
			Buffer<HFGpuEnvVolume>,
			Image<float>, Image<uint>, Image<float>, Image<float>, Image<uint>, Image<float>, Image<float>,
			Image<float>, Image<float>, Image<float>, Image<float>, Image<float>, Image<float>, Image<float>,
			HFSpike2Uniforms, HFGpuEnvLightingUniforms, HFGpuWeatherRtUniforms, HFGpuCeramicIblUniforms>>
			sh_deferred_pbr;

	std::optional<Shader2D<
			Volume<float>, Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>,
			Buffer<HFGpuEnvVolume>, Image<float>, Image<float>,
			HFSpike2Uniforms, HFGpuEnvLightingUniforms>>
			sh_volumetric_quarter;

	std::optional<Shader2D<
			Buffer<HFGpuLightDesc>, Buffer<HFGpuEnvVolume>, Buffer<HFGpuVfxArc>,
			Image<float>, Image<float>, Image<uint>, Image<float>, Image<float>, Image<float>,
			Image<float>, Image<float>, Image<float>,
			HFSpike2Uniforms, HFGpuEnvLightingUniforms, HFGpuPhaseTreeUniforms, HFGpuCeramicIblUniforms>>
			sh_transparent_atmo;

	std::optional<Shader1D<
			Buffer<HFGpuDynamicInstance>, Buffer<uint>, Buffer<HFGpuInstanceDeform>,
			Buffer<HFGpuMaterialDesc>, Buffer<HFGpuEnvVolume>,
			Image<float>, Image<uint>, Image<float>, Image<float>, Image<uint>, Image<float>, Image<float>, Image<float>,
			Buffer<uint>, uint, uint, HFSpike2Uniforms, HFGpuEnvLightingUniforms>>
			sh_sample_surface;

	Impl() {
		host_materials = make_default_material_library();
		atmo_target = make_atmosphere_preset(HF_ATMO_ACT1_SUNSET, &global_env, &post_target);
		atmo_from = atmo_target;
		post_from = post_target;
	}

	uint32_t vram_mb() const noexcept {
		uint64_t bytes = 0ull;
		bytes += uint64_t(half_w) * uint64_t(half_h) * 8ull;
		bytes += uint64_t(qtr_w) * uint64_t(qtr_h) * 8ull;
		bytes += uint64_t(kMaxTileX) * uint64_t(kMaxTileY) * (4ull + 4ull * kMaxLightsPerTile);
		bytes += 256ull * 1024ull;
		return static_cast<uint32_t>((bytes + (1024ull * 1024ull - 1ull)) / (1024ull * 1024ull));
	}
};

HFLightingAtmosphere::HFLightingAtmosphere() :
		impl(std::make_unique<Impl>()) {}

HFLightingAtmosphere::~HFLightingAtmosphere() {
	release();
}

bool HFLightingAtmosphere::initialize(Device &p_device, double *r_compile_ms) {
	using Clock = std::chrono::steady_clock;
	auto t0 = Clock::now();

	impl->material_buf = p_device.create_buffer<HFGpuMaterialDesc>(kMaxMaterials);
	impl->craft_tint_buf = p_device.create_buffer<HFGpuCraftTintDesc>(kMaxCraftTints);
	impl->vfx_arc_buf = p_device.create_buffer<HFGpuVfxArc>(kMaxVfxArcs);
	impl->light_buf = p_device.create_buffer<HFGpuLightDesc>(kMaxLocalLights);
	impl->env_vol_buf = p_device.create_buffer<HFGpuEnvVolume>(kMaxLocalEnvVolumes);
	const uint32_t max_tiles = kMaxTileX * kMaxTileY;
	impl->tile_light_counts = p_device.create_buffer<uint>(max_tiles);
	impl->tile_light_lists = p_device.create_buffer<uint>(max_tiles * kMaxLightsPerTile);
	impl->sample_out_buf = p_device.create_buffer<uint>(24u);
	// Allocate 4x4 neutral dummy textures so Pass 2B always has valid descriptors bound.
	impl->weather_rt_tex = p_device.create_image<float>(PixelStorage::BYTE4, 4u, 4u);
	impl->env_ibl_tex = p_device.create_image<float>(PixelStorage::BYTE4, 4u, 4u);
	impl->brdf_lut_tex = p_device.create_image<float>(PixelStorage::BYTE4, 4u, 4u);
	impl->baked_ao_bent_tex = p_device.create_image<float>(PixelStorage::BYTE4, 4u, 4u);
	impl->cached_gpu_wu = {};
	impl->cached_gpu_wu.stain_col_str = make_float4(0.068f, 0.026f, 0.004f, 0.0f);
	impl->cached_gpu_wu.rub_col_str = make_float4(0.125f, 0.118f, 0.098f, 0.0f);
	impl->cached_gpu_wu.coat_tint_mottle = make_float4(1.0f, 1.0f, 1.0f, 0.0f);
	impl->cached_gpu_wu.groove_tau_ref = make_float4(2.40f, 0.55f, 0.65f, 0.014f);
	impl->cached_gpu_wu.exp_grip_grv_en = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
	impl->cached_gpu_wu.target_mat_pad = make_uint4(0xFFu, 4u, 4u, 0u);
	impl->cached_gpu_cibl = {};
	impl->cached_gpu_cibl.flags_dims = make_uint4(0u, 0u, 4u | (4u << 16u), 1u);
	impl->cached_gpu_cibl.lut_aob_dims = make_uint4(4u, 4u, 4u, 4u);
	impl->cached_gpu_cibl.scales_maxrad = make_float4(16.0f, 1.0f, 1.0f, 1.0f);
	impl->cached_gpu_cibl.ao_bounce_var = make_float4(1.0f, 1.0f, 0.45f, 0.04f);
	impl->cached_gpu_cibl.floor_albedo = make_float4(0.85f, 0.80f, 0.74f, 0.0f);
	impl->cached_gpu_cibl.dome_bg = make_float4(0.1912f, 0.1793f, 0.1646f, 0.0f);

	// ========================================================================
	// Shared 3-Cascade Sampling Callables (strictly consistent with Pass 1)
	// ========================================================================
	Callable slot_to_atlas_origin = [](UInt slot) noexcept {
		UInt slice = kPoolBX * kPoolBZ;
		UInt py = slot / slice;
		UInt rem = slot - py * slice;
		UInt pz = rem / kPoolBX;
		UInt px = rem - pz * kPoolBX;
		return make_uint3(px * kBrickPad, py * kBrickPad, pz * kBrickPad);
	};

	Callable cascade_origin_vs = [](UInt c, Var<HFSpike2Uniforms> u) noexcept {
		return ite(c == 0u, u.c0_origin_vs, ite(c == 1u, u.c1_origin_vs, u.c2_origin_vs));
	};

	Callable cascade_grid_dims = [](UInt c) noexcept {
		return ite(c == 0u, make_uint3(kC0BX, kC0BY, kC0BZ),
				ite(c == 1u, make_uint3(kC1BX, kC1BY, kC1BZ), make_uint3(kC2BX, kC2BY, kC2BZ)));
	};

	Callable cascade_top_dims = [](UInt c) noexcept {
		return ite(c == 0u, make_uint3(kC0TX, kC0TY, kC0TZ),
				ite(c == 1u, make_uint3(kC1TX, kC1TY, kC1TZ), make_uint3(kC2TX, kC2TY, kC2TZ)));
	};

	Callable cascade_brick_offset = [](UInt c) noexcept {
		return ite(c == 0u, kC0BrickOffset, ite(c == 1u, kC1BrickOffset, kC2BrickOffset));
	};

	Callable cascade_top_offset = [](UInt c) noexcept {
		return ite(c == 0u, kC0TopOffset, ite(c == 1u, kC1TopOffset, kC2TopOffset));
	};

	Callable sample_slot_sdf = [&](Float3 p, UInt c, UInt3 ub, UInt slot, VolumeFloat sdf_tex, Var<HFSpike2Uniforms> u) noexcept {
		Float4 ovs = cascade_origin_vs(c, u);
		Float3 local_v = (p - ovs.xyz()) / ovs.w - make_float3(ub * kBrickDim);
		UInt3 atlas_orig = slot_to_atlas_origin(slot);
		Float3 inv_atlas = make_float3(1.0f / float(kAtlasW), 1.0f / float(kAtlasH), 1.0f / float(kAtlasD));
		Float3 uvw = (make_float3(atlas_orig) + 1.0f + clamp(local_v, -0.5f, float(kBrickDim) + 0.5f)) * inv_atlas;
		return sdf_tex.sample(uvw, 0.0f, SamplerFilter::LINEAR_POINT, SamplerAddress::EDGE).x;
	};

	Callable sample_world_sdf_3c = [&](Float3 p, UInt min_cascade, VolumeFloat sdf_tex, BufferUInt ind_grid, Var<HFSpike2Uniforms> u) noexcept {
		Float out_d = def(4.0f);
		Float out_flag = def(0.0f);
		Bool resolved = def(false);
		$for (ci, 3u) {
			$if (!resolved & ci >= min_cascade) {
				Float4 ovs = cascade_origin_vs(ci, u);
				UInt3 gdims = cascade_grid_dims(ci);
				Float vs = ovs.w;
				Float3 v_pos = (p - ovs.xyz()) / vs;
				Int3 b = make_int3(floor(v_pos * (1.0f / float(kBrickDim))));
				Bool in_b = (b.x >= 0) & (b.y >= 0) & (b.z >= 0) &
						(b.x < cast<int>(gdims.x)) & (b.y < cast<int>(gdims.y)) & (b.z < cast<int>(gdims.z));
				$if (in_b) {
					UInt3 ub = make_uint3(b);
					UInt b_idx = cascade_brick_offset(ci) + ub.x + ub.z * gdims.x + ub.y * (gdims.x * gdims.z);
					UInt ind = ind_grid.read(b_idx);
					$if ((ind & kIndAllocatedBit) != 0u) {
						out_d = sample_slot_sdf(p, ci, ub, ind & kIndSlotMask, sdf_tex, u);
						out_flag = 1.0f;
					}
					$elif ((ind & kIndEmptyInside) != 0u) {
						out_d = -vs * 4.5f;
						out_flag = -1.0f;
					}
					$else {
						out_d = vs * 4.5f;
						out_flag = 0.0f;
					};
					resolved = true;
				};
			};
		};
		return make_float2(out_d, out_flag);
	};

	Callable ray_aabb = [](Float3 ro, Float3 inv_rd, Float3 bmin, Float3 bmax) noexcept {
		Float3 t0 = (bmin - ro) * inv_rd;
		Float3 t1 = (bmax - ro) * inv_rd;
		Float3 tsmall = min(t0, t1);
		Float3 tlarge = max(t0, t1);
		return make_float2(max(tsmall.x, max(tsmall.y, tsmall.z)), min(tlarge.x, min(tlarge.y, tlarge.z)));
	};

	// ========================================================================
	// Pass 0.5B · 16x16 Screen-Tile Local Light Culling (up to 64 lights)
	// ========================================================================
	Kernel2D k_cull_lights_tiles = [&](BufferVar<HFGpuLightDesc> lights,
											   BufferUInt out_counts,
											   BufferUInt out_lists,
											   UInt light_cnt,
											   Var<HFSpike2Uniforms> u) noexcept {
		set_block_size(8u, 8u, 1u);
		UInt2 tid = dispatch_id().xy();
		UInt2 tdim = dispatch_size().xy();
		UInt t_idx = tid.y * tdim.x + tid.x;
		UInt cnt = def(0u);

		$if (light_cnt > 0u) {
			Float2 f_res = make_float2(cast<float>(u.view_screen.y), cast<float>(u.view_screen.z));
			Float2 t_min_px = make_float2(cast<float>(tid.x * kTileSize), cast<float>(tid.y * kTileSize));
			Float2 t_max_px = min(t_min_px + float(kTileSize), f_res);
			Float3 ro = u.cam_ro_focal.xyz();
			Float focal = u.cam_ro_focal.w;
			Float aspect = max(u.cam_right_aspect.w, 1e-4f);

			$for (li, light_cnt) {
				Var<HFGpuLightDesc> lg = lights.read(li);
				Float3 rel = lg.pos_radius.xyz() - ro;
				Float rad = lg.pos_radius.w;
				Float cz = dot(rel, u.cam_fwd_time.xyz());
				$if (cz + rad > 0.05f) {
					Float cx = dot(rel, u.cam_right_aspect.xyz());
					Float cy = dot(rel, u.cam_up_tmax.xyz());
					Float z_eff = max(cz - rad, 0.20f);
					Float rx_px = (rad * focal / (z_eff * aspect)) * (f_res.x * 0.5f) + 16.0f;
					Float ry_px = (rad * focal / z_eff) * (f_res.y * 0.5f) + 16.0f;
					Float px_c = ((cx * focal / (max(cz, 0.20f) * aspect)) * 0.5f + 0.5f) * f_res.x;
					Float py_c = (0.5f - (cy * focal / max(cz, 0.20f)) * 0.5f) * f_res.y;
					Bool hits = (cz - rad <= 0.25f) |
							((px_c + rx_px >= t_min_px.x) & (px_c - rx_px <= t_max_px.x) &
									(py_c + ry_px >= t_min_px.y) & (py_c - ry_px <= t_max_px.y));
					$if (hits & cnt < kMaxLightsPerTile) {
						out_lists.write(t_idx * kMaxLightsPerTile + cnt, li);
						cnt += 1u;
					};
				};
			};
		};
		out_counts.write(t_idx, cnt);
	};

	// ========================================================================
	// Pass 2A · Half-Resolution (W/2 x H/2) Soft Shadow + 2-Scale 5-Step Cone AO
	// ========================================================================
	Callable eval_ir_sha = dsl_ir::make_eval_sdf_ir_callable();
	Callable sample_lbrick_sha = dsl_ir::make_sample_local_brick_callable();

	Callable sparse_soft_shadow_3c = [&](Float3 ro, Float3 rd, UInt start_c, Float softness,
											 VolumeFloat sdf_tex, BufferUInt ind_grid,
											 BufferUInt top_lo, BufferUInt top_hi, BufferUInt top_dist,
											 Var<HFSpike2Uniforms> u) noexcept {
		Float res = def(1.0f);
		Float vs0 = cascade_origin_vs(start_c, u).w;
		Float t = def(vs0 * 2.4f);
		Float max_t = 68.0f;

		// TopGrid + CoarseDist empty skip -> <= 16 average steps!
		$for (step, 20u) {
			Float3 pos = ro + rd * t;
			UInt c = def(start_c);
			$if (t > 14.0f) {
				c = max(c, 2u);
			}
			$elif (t > 3.5f) {
				c = max(c, 1u);
			};

			Float4 ovs = cascade_origin_vs(c, u);
			Float vs = ovs.w;
			Float bw = vs * float(kBrickDim);
			UInt3 gdims = cascade_grid_dims(c);
			Int3 b = make_int3(floor((pos - ovs.xyz()) / bw));
			Bool in_b = (b.x >= 0) & (b.y >= 0) & (b.z >= 0) &
					(b.x < cast<int>(gdims.x)) & (b.y < cast<int>(gdims.y)) & (b.z < cast<int>(gdims.z));
			$if (!in_b & c < 2u) {
				c = 2u;
				ovs = u.c2_origin_vs;
				vs = ovs.w;
				bw = vs * float(kBrickDim);
				gdims = make_uint3(kC2BX, kC2BY, kC2BZ);
				b = make_int3(floor((pos - ovs.xyz()) / bw));
				in_b = (b.x >= 0) & (b.y >= 0) & (b.z >= 0) &
						(b.x < int(kC2BX)) & (b.y < int(kC2BY)) & (b.z < int(kC2BZ));
			};
			$if (!in_b) {
				$break;
			};

			UInt3 ub = make_uint3(b);
			UInt3 m = ub >> 2u;
			UInt3 tdims = cascade_top_dims(c);
			UInt m_idx = cascade_top_offset(c) + m.x + m.z * tdims.x + m.y * (tdims.x * tdims.z);
			UInt lo = top_lo.read(m_idx);
			UInt hi = top_hi.read(m_idx);

			$if ((lo | hi) == 0u) {
				UInt cdist = max(top_dist.read(m_idx), 1u);
				t += bw * (1.25f + cast<float>(cdist - 1u) * 2.2f);
			}
			$else {
				UInt3 sub = ub & 3u;
				UInt bit = sub.x + (sub.y << 2u) + (sub.z << 4u);
				UInt occ = ite(bit < 32u, (lo >> bit) & 1u, (hi >> (bit - 32u)) & 1u);
				$if (occ == 0u) {
					t += bw * 0.68f;
				}
				$else {
					UInt b_idx = cascade_brick_offset(c) + ub.x + ub.z * gdims.x + ub.y * (gdims.x * gdims.z);
					UInt ind = ind_grid.read(b_idx);
					$if ((ind & kIndAllocatedBit) != 0u) {
						Float h = sample_slot_sdf(pos, c, ub, ind & kIndSlotMask, sdf_tex, u);
						res = min(res, softness * h / max(t, 1e-3f));
						t += clamp(h, vs * 1.15f, bw * 0.92f);
					}
					$elif ((ind & kIndEmptyInside) != 0u) {
						res = 0.0f;
						$break;
					}
					$else {
						t += bw * 0.58f;
					};
				};
			};
			$if (res < 0.02f | t > max_t) {
				$break;
			};
		};
		return clamp(res, 0.0f, 1.0f);
	};

	auto make_half_shadow_ao_kernel = [&](bool p_enable_pt_brick) {
		return Kernel2D([&, p_enable_pt_brick](VolumeFloat sdf_tex,
										BufferUInt ind_grid,
										BufferUInt top_lo,
										BufferUInt top_hi,
										BufferUInt top_dist,
										BufferVar<HFGpuSdfOp> scene_ops,
										BufferVar<HFGpuBlueprintDesc> scene_bps,
										BufferVar<HFGpuDynamicInstance> scene_insts,
										BufferUInt tile_counts,
										BufferUInt tile_lists,
										VolumeFloat local_brick_sdf,
										VolumeFloat local_brick_mat,
										BufferUInt phase_palettes,
										BufferUInt pt_top_grid,
										BufferFloat pt_coarse_sdf,
										BufferVar<luisa::uint2> pt_brick_pool,
										ImageFloat in_depth,
										ImageFloat in_normal_curv,
										ImageUInt in_mat_id,
										ImageFloat out_half_shadow_ao,
										Var<HFSpike2Uniforms> u,
										Var<HFGpuEnvLightingUniforms> eu,
										Var<HFGpuPhaseTreeUniforms> ptu) noexcept {
		set_block_size(16u, 16u, 1u);
		UInt2 hpx = dispatch_id().xy();
		UInt2 full_res = make_uint2(u.view_screen.y, u.view_screen.z);
		UInt2 px = min(hpx * 2u, full_res - 1u);

		Float t_hit = in_depth.read(px).x;
		$if (t_hit <= 0.0f) {
			out_half_shadow_ao.write(hpx, make_float4(1.0f, 1.0f, 1.0f, -1.0f));
			$return();
		};

		Float2 f_res = make_float2(full_res);
		Float2 uv = (make_float2(px) + 0.5f) / f_res;
		Float2 ndc = make_float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
		ndc.x *= u.cam_right_aspect.w;
		Float3 ro = u.cam_ro_focal.xyz();
		Float3 rd = normalize(ndc.x * u.cam_right_aspect.xyz() + ndc.y * u.cam_up_tmax.xyz() + u.cam_ro_focal.w * u.cam_fwd_time.xyz());
		Float3 pos = ro + rd * t_hit;

		Float3 nor = normalize(in_normal_curv.read(px).xyz());
		UInt packed_mat = in_mat_id.read(px).x;
		UInt hit_c = (packed_mat >> 16u) & 3u;

		Float3 lig_dir = normalize(eu.key_dir_int.xyz());
		Float softness = max(eu.key_col_soft.w, 1.5f);
		Float vs_hit = cascade_origin_vs(hit_c, u).w;

		// 1. Multi-cascade WorldBrickField Soft Shadow
		Float sha = def(1.0f);
		$if (dot(nor, lig_dir) > -0.18f) {
			sha = sparse_soft_shadow_3c(pos + nor * (vs_hit * 1.5f), lig_dir, hit_c, softness,
					sdf_tex, ind_grid, top_lo, top_hi, top_dist, u);
		};

		// 2. Tiled Dynamic Instance Soft Shadow + Dynamic Contact AO!
		Float dyn_contact_occ = def(0.0f);
		UInt dyn_total_cnt = u.mark_offsets_cnt.z;
		$if (dyn_total_cnt > 0u) {
			UInt tile_x = max(u.mark_offsets_cnt.x, 1u);
			UInt tile_y = max(u.mark_offsets_cnt.y, 1u);
			UInt tx0 = min(px.x >> 4u, tile_x - 1u);
			UInt ty0 = min(px.y >> 4u, tile_y - 1u);
			UInt t0 = ty0 * tile_x + tx0;

			// Dynamic contact AO right in current tile (scales to object size & fades smoothly at AABB edges - zero floor box!)
			UInt c0_cnt = min(tile_counts.read(t0), 8u);
			$for (ci, c0_cnt) {
				UInt idx = tile_lists.read(t0 * kMaxInstancesPerTile + ci);
				Var<HFGpuDynamicInstance> inst = scene_insts.read(idx);
				Float3 inst_ext = max(inst.world_aabb_max.xyz() - inst.world_aabb_min.xyz(), make_float3(0.02f));
				Float inst_sz = max(inst_ext.x, max(inst_ext.y, inst_ext.z));
				Float ao_h = clamp(inst_sz * 0.28f, 0.025f, 0.14f);
				Float aabb_pad = ao_h * 1.45f;
				Float3 ao_p = pos + nor * ao_h;
				Float3 bmin = inst.world_aabb_min.xyz() - aabb_pad;
				Float3 bmax = inst.world_aabb_max.xyz() + aabb_pad;
				Bool near_aabb = (ao_p.x >= bmin.x) & (ao_p.x <= bmax.x) &
						(ao_p.y >= bmin.y) & (ao_p.y <= bmax.y) &
						(ao_p.z >= bmin.z) & (ao_p.z <= bmax.z);
				$if (near_aabb) {
					Var<HFGpuBlueprintDesc> bp = scene_bps.read(inst.ids_meta.y);
					Float3 lp = make_float3(
							dot(inst.inv_row0.xyz(), ao_p) + inst.inv_row0.w,
							dot(inst.inv_row1.xyz(), ao_p) + inst.inv_row1.w,
							dot(inst.inv_row2.xyz(), ao_p) + inst.inv_row2.w);
					UInt brick_slot = bp.brick_meta.x;
					Float2 ir = def(make_float2(1e4f, 0.0f));
					if (p_enable_pt_brick) {
						UInt bp_flags = bp.brick_meta.z;
						UInt pt_slot = bp.brick_meta.w;
						Bool is_pt = ((bp_flags & kBpFlagPhaseTree) != 0u) & (ptu.mode_flags.x > 0u) & (pt_slot != 0xFFFFFFFFu);
						$if (is_pt) {
							pt_dsl::HFSampledPhaseCell pc = pt_dsl::sample_pt_local_brick_dsl(
									lp, bp.bmin_op_off.xyz(), bp.bmax_op_cnt.xyz(), pt_slot, pt_top_grid, pt_coarse_sdf, pt_brick_pool);
							ir = make_float2(pc.d0, 0.0f);
						}
						$elif (brick_slot != 0xFFFFFFFFu) {
							ir = sample_lbrick_sha(lp, bp.bmin_op_off.xyz(), bp.bmax_op_cnt.xyz(), brick_slot, local_brick_sdf, local_brick_mat);
						}
						$else {
							ir = eval_ir_sha(lp, scene_ops, as<uint>(bp.bmin_op_off.w), as<uint>(bp.bmax_op_cnt.w));
						};
					} else {
						$if (brick_slot != 0xFFFFFFFFu) {
							ir = sample_lbrick_sha(lp, bp.bmin_op_off.xyz(), bp.bmax_op_cnt.xyz(), brick_slot, local_brick_sdf, local_brick_mat);
						}
						$else {
							ir = eval_ir_sha(lp, scene_ops, as<uint>(bp.bmin_op_off.w), as<uint>(bp.bmax_op_cnt.w));
						};
					}
					Float dw = ir.x * inst.fwd_row0.w;
					Float3 d_edge = min(ao_p - bmin, bmax - ao_p);
					Float edge_min = min(d_edge.x, min(d_edge.y, d_edge.z));
					Float edge_fade = smoothstep(0.0f, max(ao_h * 0.55f, 0.01f), edge_min);
					dyn_contact_occ = max(dyn_contact_occ, clamp((ao_h - dw) / max(ao_h, 0.01f), 0.0f, 0.72f) * edge_fade);
				};
			};

			// Dynamic cast soft shadows along projected sun ray (near-field grounded for small ceramics + up to 16.5m reach!)
			$if (sha > 0.05f & dot(nor, lig_dir) > -0.15f) {
				Float3 s_ro = pos + nor * 0.005f;
				Float3 s_inv_rd = 1.0f / make_float3(
						ite(abs(lig_dir.x) < 1e-6f, 1e-6f, lig_dir.x),
						ite(abs(lig_dir.y) < 1e-6f, 1e-6f, lig_dir.y),
						ite(abs(lig_dir.z) < 1e-6f, 1e-6f, lig_dir.z));

				auto project_sun_tile = [&](Float dist_m) {
					Float3 sun_probe = pos + lig_dir * dist_m;
					Float3 rel_sp = sun_probe - ro;
					Float sp_z = max(dot(rel_sp, u.cam_fwd_time.xyz()), 0.08f);
					Float sp_ndc_x = (dot(rel_sp, u.cam_right_aspect.xyz()) * u.cam_ro_focal.w) / (sp_z * max(u.cam_right_aspect.w, 1e-4f));
					Float sp_ndc_y = (dot(rel_sp, u.cam_up_tmax.xyz()) * u.cam_ro_focal.w) / sp_z;
					Int txp = clamp(cast<int>(floor((sp_ndc_x * 0.5f + 0.5f) * f_res.x * (1.0f / float(kTileSize)))), 0, cast<int>(tile_x) - 1);
					Int typ = clamp(cast<int>(floor((0.5f - sp_ndc_y * 0.5f) * f_res.y * (1.0f / float(kTileSize)))), 0, cast<int>(tile_y) - 1);
					return cast<uint>(typ) * tile_x + cast<uint>(txp);
				};

				auto trace_tile_shadow = [&](UInt t_idx) {
					UInt t_cnt = min(tile_counts.read(t_idx), 10u);
					$for (li, t_cnt) {
						$if (sha <= 0.05f) {
							$break;
						};
						UInt idx = tile_lists.read(t_idx * kMaxInstancesPerTile + li);
						Var<HFGpuDynamicInstance> inst = scene_insts.read(idx);
						Float2 w_iv = ray_aabb(s_ro, s_inv_rd, inst.world_aabb_min.xyz(), inst.world_aabb_max.xyz());
						Float wt0 = max(w_iv.x, 0.002f);
						Float wt1 = min(w_iv.y, 18.5f);
						$if (wt0 < wt1) {
							Var<HFGpuBlueprintDesc> bp = scene_bps.read(inst.ids_meta.y);
							Float3 l_ro = make_float3(
									dot(inst.inv_row0.xyz(), s_ro) + inst.inv_row0.w,
									dot(inst.inv_row1.xyz(), s_ro) + inst.inv_row1.w,
									dot(inst.inv_row2.xyz(), s_ro) + inst.inv_row2.w);
							Float3 l_rd = make_float3(
									dot(inst.inv_row0.xyz(), lig_dir),
									dot(inst.inv_row1.xyz(), lig_dir),
									dot(inst.inv_row2.xyz(), lig_dir));
							UInt brick_slot = bp.brick_meta.x;
							UInt bp_flags = bp.brick_meta.z;
							UInt pt_slot = bp.brick_meta.w;
							UInt lip_q_sh = (bp_flags >> 16u) & 0xFFu;
							Float inv_lip_sh = 1.0f / max(ite(lip_q_sh >= 32u, cast<float>(lip_q_sh) * (1.0f / 32.0f), 1.0f), 1.0f);
							Bool is_pt = ((bp_flags & kBpFlagPhaseTree) != 0u) & (ptu.mode_flags.x > 0u);
							UInt op_off = as<uint>(bp.bmin_op_off.w);
							UInt op_cnt = as<uint>(bp.bmax_op_cnt.w);
							Float3 bp_min = bp.bmin_op_off.xyz();
							Float3 bp_max = bp.bmax_op_cnt.xyz();
							Float scale_u = inst.fwd_row0.w;

							Float t_s = def(wt0);
							$for (ss, 24u) {
								Float3 lp = l_ro + l_rd * t_s;
								Float2 ir = def(make_float2(1e4f, 0.0f));
								if (p_enable_pt_brick) {
									$if (is_pt & pt_slot != 0xFFFFFFFFu) {
										pt_dsl::HFSampledPhaseCell pc = pt_dsl::sample_pt_local_brick_dsl(
												lp, bp_min, bp_max, pt_slot, pt_top_grid, pt_coarse_sdf, pt_brick_pool);
										Float ds = pc.d0;
										// Transparent glass/water phases let sunlight pass cleanly to interior/floor!
										UInt pflags = (phase_palettes.read(inst.ids_meta.y * kMaxPhaseSlots + min(pc.m0, kMaxPhaseSlots - 1u)) >> 16u) & 0xFFu;
										$if ((pflags & (kPtPhaseFlagGlass | kPtPhaseFlagWater)) != 0u) {
											ds = max(pc.d1, 0.03f);
										};
										ir = make_float2(ds, 0.0f);
									}
									$elif (brick_slot != 0xFFFFFFFFu) {
										ir = sample_lbrick_sha(lp, bp_min, bp_max, brick_slot, local_brick_sdf, local_brick_mat);
									}
									$else {
										ir = eval_ir_sha(lp, scene_ops, op_off, op_cnt);
									};
								} else {
									$if (brick_slot != 0xFFFFFFFFu) {
										ir = sample_lbrick_sha(lp, bp_min, bp_max, brick_slot, local_brick_sdf, local_brick_mat);
									}
									$else {
										ir = eval_ir_sha(lp, scene_ops, op_off, op_cnt);
									};
								}
								Float dw = ir.x * scale_u;
								sha = min(sha, clamp(softness * dw / max(t_s, 0.012f), 0.0f, 1.0f));
								t_s += max(dw * 0.85f * inv_lip_sh, 0.0035f);
								$if (sha <= 0.05f | t_s > wt1) {
									$break;
								};
							};
						};
					};
				};

				// Near-field ceramic shadow tiles (0.06m, 0.18m) + Wave 1 extended shadow reach (up to ~16.5m)!
				UInt tn0 = project_sun_tile(0.06f);
				UInt tn1 = project_sun_tile(0.18f);
				UInt t1 = project_sun_tile(0.55f);
				UInt t2 = project_sun_tile(1.35f);
				UInt t3 = project_sun_tile(2.55f);
				UInt t4 = project_sun_tile(4.20f);
				UInt t5 = project_sun_tile(6.40f);
				UInt t6 = project_sun_tile(9.20f);
				UInt t7 = project_sun_tile(12.60f);
				UInt t8 = project_sun_tile(16.50f);
				trace_tile_shadow(t0);
				$if (tn0 != t0 & sha > 0.05f) { trace_tile_shadow(tn0); };
				$if (tn1 != t0 & tn1 != tn0 & sha > 0.05f) { trace_tile_shadow(tn1); };
				$if (t1 != t0 & t1 != tn1 & sha > 0.05f) { trace_tile_shadow(t1); };
				$if (t2 != t0 & t2 != t1 & sha > 0.05f) { trace_tile_shadow(t2); };
				$if (t3 != t0 & t3 != t1 & t3 != t2 & sha > 0.05f) { trace_tile_shadow(t3); };
				$if (t4 != t3 & t4 != t2 & t4 != t0 & sha > 0.05f) { trace_tile_shadow(t4); };
				$if (t5 != t4 & t5 != t3 & sha > 0.05f) { trace_tile_shadow(t5); };
				$if (t6 != t5 & t6 != t4 & sha > 0.05f) { trace_tile_shadow(t6); };
				$if (t7 != t6 & t7 != t5 & sha > 0.05f) { trace_tile_shadow(t7); };
				$if (t8 != t7 & t8 != t6 & sha > 0.05f) { trace_tile_shadow(t8); };
			};
		};

		// 3. 2-Scale 5-Step Multi-Cascade Contact (0.07..0.22m) & Macro (0.48..1.85m) Cone AO
		Float occ_near = def(0.0f);
		Float occ_macro = def(0.0f);
		$for (i, 5u) {
			Float h = ite(i == 0u, 0.07f, ite(i == 1u, 0.22f, ite(i == 2u, 0.48f, ite(i == 3u, 0.96f, 1.85f))));
			UInt req_c = ite(h <= 0.13f, 0u, ite(h <= 0.52f, 1u, 2u));
			UInt sample_c = max(hit_c, req_c);
			Float2 sd = sample_world_sdf_3c(pos + nor * h, sample_c, sdf_tex, ind_grid, u);
			Float d = ite(sd.y > 0.5f, sd.x, ite(sd.y < -0.5f, -h, h));
			Float o_step = max(h * 0.94f - d, 0.0f) / max(h, 1e-4f);
			$if (i < 2u) {
				occ_near += o_step * ite(i == 0u, 0.58f, 0.42f);
			}
			$else {
				occ_macro += o_step * ite(i == 2u, 0.48f, ite(i == 3u, 0.32f, 0.20f));
			};
		};

		Float contact_ao = clamp(1.0f - (occ_near * 0.72f + dyn_contact_occ * 0.62f), 0.14f, 1.0f);
		Float macro_ao = clamp(1.0f - occ_macro * 0.65f, 0.22f, 1.0f);
		out_half_shadow_ao.write(hpx, make_float4(sha, contact_ao, macro_ao, t_hit));
		});
	};
	auto k_half_shadow_ao = make_half_shadow_ao_kernel(false);
	auto k_half_shadow_ao_pt = make_half_shadow_ao_kernel(true);

	// ========================================================================
	// Pass 2B · Full-Res 3x3 Joint Bilateral Upsample + 9-Material PBR +
	//           Unified Env Modifier + 64 Tiled Local Lights
	// ========================================================================
	Kernel2D k_deferred_pbr = [&](VolumeFloat sdf_tex,
									  BufferUInt ind_grid,
									  BufferVar<HFGpuDynamicInstance> scene_insts,
									  BufferUInt inst_id_to_idx,
									  BufferVar<HFGpuInstanceDeform> deform_buf,
									  BufferVar<HFGpuMaterialDesc> mat_buf,
									  BufferVar<HFGpuCraftTintDesc> craft_tint_buf_in,
									  BufferVar<HFGpuVfxArc> vfx_arc_buf_in,
									  BufferVar<HFGpuLightDesc> lights,
									  BufferUInt tile_light_counts_in,
									  BufferUInt tile_light_lists_in,
									  BufferVar<HFGpuEnvVolume> env_vols,
									  ImageFloat in_depth,
									  ImageUInt in_entity,
									  ImageFloat in_normal_curv,
									  ImageFloat in_local_pos,
									  ImageUInt in_mat_id,
									  ImageFloat in_gbuf3a,
									  ImageFloat in_gbuf3b,
									  ImageFloat in_surf_uv,
									  ImageFloat in_weather_rt,
									  ImageFloat in_env_ibl,
									  ImageFloat in_brdf_lut,
									  ImageFloat in_baked_ao_bent,
									  ImageFloat in_half_shadow_ao,
									  ImageFloat out_lit_hdr,
									  Var<HFSpike2Uniforms> u,
									  Var<HFGpuEnvLightingUniforms> eu,
									  Var<HFGpuWeatherRtUniforms> wu,
									  Var<HFGpuCeramicIblUniforms> cibl) noexcept {
		set_block_size(16u, 16u, 1u);
		UInt2 px = dispatch_id().xy();
		UInt2 res = dispatch_size().xy();
		Float t_hit = in_depth.read(px).x;

		$if (t_hit <= 0.0f) {
			out_lit_hdr.write(px, make_float4(0.0f, 0.0f, 0.0f, 1.0f));
			$return();
		};

		Float2 f_res = make_float2(res);
		Float2 uv = (make_float2(px) + 0.5f) / f_res;
		Float2 ndc = make_float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
		ndc.x *= u.cam_right_aspect.w;
		Float3 ro = u.cam_ro_focal.xyz();
		Float3 rd = normalize(ndc.x * u.cam_right_aspect.xyz() + ndc.y * u.cam_up_tmax.xyz() + u.cam_ro_focal.w * u.cam_fwd_time.xyz());
		Float3 pos = ro + rd * t_hit;
		Float3 view_dir = -rd;

		Float4 nc = in_normal_curv.read(px);
		Float3 geom_nor = normalize(nc.xyz());
		Float curv = nc.w;
		Float3 local_p = in_local_pos.read(px).xyz();

		UInt packed_mat = in_mat_id.read(px).x;
		UInt mat_id = packed_mat & 0xFFu;
		UInt tint_id = ((packed_mat >> 8u) & 0x7Fu) | (((packed_mat >> 19u) & 1u) << 7u);
		UInt hit_c = (packed_mat >> 16u) & 3u;
		UInt palette_idx = (packed_mat >> 20u) & 0xFFu;
		UInt mat_flags = (packed_mat >> 28u) & 0xFu;
		Bool is_dyn = (mat_flags & 8u) != 0u;

		// 1. O(1) Dynamic Instance Rotation Basis Lookup -> 0.000 px Local Normal Slip!
		Float3 fwd_r0 = def(make_float3(1.0f, 0.0f, 0.0f));
		Float3 fwd_r1 = def(make_float3(0.0f, 1.0f, 0.0f));
		Float3 fwd_r2 = def(make_float3(0.0f, 0.0f, 1.0f));
		UInt ent_id = in_entity.read(px).x & 0xFFFFFu;
		$if (is_dyn & ent_id > 0u & ent_id < kMaxDynamicInstances) {
			UInt slot_idx = inst_id_to_idx.read(ent_id);
			$if (slot_idx < kMaxDynamicInstances) {
				Var<HFGpuDynamicInstance> inst = scene_insts.read(slot_idx);
				fwd_r0 = inst.fwd_row0.xyz();
				fwd_r1 = inst.fwd_row1.xyz();
				fwd_r2 = inst.fwd_row2.xyz();
			};
		};

		// 2. 3x3 Joint Bilateral Upsample of Half-Res Soft Shadow + 2-Scale Cone AO (zero edge halos!)
		UInt2 h_res = max(res >> 1u, make_uint2(1u));
		Int2 hc = make_int2(px >> 1u);
		Float3 acc_sao = def(make_float3(0.0f));
		Float acc_w = def(0.0f);
		$for (oy, -1, 2) {
			$for (ox, -1, 2) {
				Int2 sp = clamp(hc + make_int2(ox, oy), make_int2(0), make_int2(h_res) - 1);
				UInt2 usp = make_uint2(sp);
				Float4 hs = in_half_shadow_ao.read(usp);
				$if (hs.w > 0.0f) {
					UInt2 fsp = min(usp * 2u, res - 1u);
					Float3 sn = normalize(in_normal_curv.read(fsp).xyz());
					Float d_rel = abs(t_hit - hs.w) / (0.045f * t_hit + 0.035f);
					Float w_d = exp(-d_rel * d_rel * 2.5f);
					Float w_n = pow(max(dot(geom_nor, sn), 0.0f), 14.0f);
					Float w_sp = ite(ox == 0 & oy == 0, 1.0f, ite(ox == 0 | oy == 0, 0.65f, 0.42f));
					Float w = w_d * w_n * w_sp;
					acc_sao += hs.xyz() * w;
					acc_w += w;
				};
			};
		};
		Float4 center_hs = in_half_shadow_ao.read(make_uint2(clamp(hc, make_int2(0), make_int2(h_res) - 1)));
		Float3 sao = ite(acc_w > 1e-4f, acc_sao / acc_w, center_hs.xyz());
		Float sha = clamp(sao.x, 0.0f, 1.0f);
		Float ao_str = eu.sky_hor_ao.w;
		Float ao = clamp(lerp(1.0f, sao.y * sao.z, ao_str), 0.14f, 1.0f);

		// 3. Evaluate Zero-Bitmap 9-Material Procedural PBR + Spike 5 Per-Entity Deformation & Env Modifier
		Float4 g3a = in_gbuf3a.read(px);
		Float4 g3b = in_gbuf3b.read(px);
		UInt ld_flags = as<uint>(eu.lookdev_pcov_pal_lt_sm.w);
		Bool ld_on = (ld_flags & 1u) != 0u;
		Bool sm_12fps = (ld_flags & 2u) != 0u;
		Float dry_in = clamp(max(g3a.w, ite(ld_on, eu.lookdev_wet_dry_sh_kg.y, 0.0f)), 0.0f, 1.0f);
		Float shell_in = clamp(min(g3b.y, ite(ld_on, eu.lookdev_wet_dry_sh_kg.z, 1.0f)), 0.0f, 1.0f);
		Float kint_glow = def(ite(ld_on, eu.lookdev_wet_dry_sh_kg.w, 0.22f));
		Float kint_wave = def(-2.0f);
		Float ent_fp_phase = def(-1.0f);
		Float eff_time = def(u.cam_fwd_time.w);
		Float4 ck0 = def(make_float4(0.0f));
		Float4 ck1 = def(make_float4(0.0f));
		UInt ck_cnt = def(0u);
		Float freeze_r = def(0.0f);

		$if (is_dyn & ent_id > 0u & ent_id < kMaxDeformEntities) {
			Var<HFGpuInstanceDeform> df = deform_buf.read(ent_id);
			UInt dflags = as<uint>(df.deform1.w);
			Bool is_12fps_ent = (dflags & kDeformFlag12Fps) != 0u;
			// Strictly lock 12fps entities to quantized fp_phase & t_pose so 60fps ROI diff is 0 on hold frames!
			ent_fp_phase = ite(is_12fps_ent, cast<float>((dflags >> 24u) & 0xFFu), 0.0f);
			eff_time = ite(is_12fps_ent, df.anim0.w, u.cam_fwd_time.w);
			kint_glow = max(df.deform1.x, ite(ld_on, eu.lookdev_wet_dry_sh_kg.w, 0.0f));
			kint_wave = df.deform1.y;
			ck0 = df.crack0;
			ck1 = df.crack1;
			ck_cnt = dflags & 0xFFu;
			freeze_r = df.coat_state.w;
		};

		Float pixel_cone = clamp(t_hit / max(u.cam_ro_focal.w * f_res.y, 1.0f), 0.0f, 0.25f);
		mat_lib::HFSurfaceBRDF surf = mat_lib::evaluate_material_brdf(
				mat_id, pos, local_p, geom_nor, curv, is_dyn,
				fwd_r0, fwd_r1, fwd_r2, eff_time,
				dry_in, shell_in, kint_glow, g3a.y, sm_12fps, mat_buf,
				ent_fp_phase, kint_wave, ck0, ck1, ck_cnt, freeze_r, pixel_cone);

		// Wave 1: Zero-VRAM-overhead Per-Op Craft Tint (8-bit 256-slot palette preserving stoneware/glaze/bronze micro-detail!)
		mat_lib::apply_craft_tint(tint_id, mat_id, mat_buf, craft_tint_buf_in, surf);

		// Spike 4C & 5B: Real-Time Sculpt IR Parametric Ceramic Weathering, Groove Pooling & Macro Roughness Zoning!
		Float3 ceramic_coat_tint = def(make_float3(1.0f));
		Bool ceramic_rt_active = def(false);
		Bool cibl_on = (cibl.flags_dims.x != 0u);
		UInt cibl_mask = cibl.flags_dims.y;
		Bool allow_weather_rt = (!cibl_on) | ((cibl_mask & 8u) != 0u);
		Float4 suv = in_surf_uv.read(px);
		Bool wu_mat_ok = (wu.target_mat_pad.x == 0xFFu) | (mat_id == wu.target_mat_pad.x);
		$if (is_dyn & allow_weather_rt & (wu.exp_grip_grv_en.w > 0.5f) & (suv.w > 0.5f) & wu_mat_ok) {
			ceramic_rt_active = true;
			// Bilinear sample weather_rt atlas (REPEAT in u_theta, clamped in s_arc_norm)
			Float u_w = fract(suv.x);
			Float v_w = clamp(suv.y, 0.002f, 0.998f);
			UInt tw = max(wu.target_mat_pad.y, 1u);
			UInt th = max(wu.target_mat_pad.z, 1u);
			Float fx = u_w * cast<float>(tw) - 0.5f;
			Float fy = v_w * cast<float>(th) - 0.5f;
			Int x0 = cast<int>(floor(fx));
			Int y0 = cast<int>(floor(fy));
			Float wx = fx - cast<float>(x0);
			Float wy = fy - cast<float>(y0);
			Int itw = cast<int>(tw);
			Int ith = cast<int>(th);
			UInt ux0 = cast<uint>((x0 % itw + itw) % itw);
			UInt ux1 = cast<uint>(((x0 + 1) % itw + itw) % itw);
			UInt uy0 = cast<uint>(clamp(y0, 0, ith - 1));
			UInt uy1 = cast<uint>(clamp(y0 + 1, 0, ith - 1));
			Float4 c00 = in_weather_rt.read(make_uint2(ux0, uy0));
			Float4 c10 = in_weather_rt.read(make_uint2(ux1, uy0));
			Float4 c01 = in_weather_rt.read(make_uint2(ux0, uy1));
			Float4 c11 = in_weather_rt.read(make_uint2(ux1, uy1));
			Float4 wr = lerp(lerp(c00, c10, wx), lerp(c01, c11, wx), wy);

			// Channel layout from tools/sculpt_ir/craft/revolve_weathering.py:
			//   R = exposure_age, G = hand_grip, B = deposit_stain (tea stain), A = rub_mottle (0.5 neutral)
			Float exp_v = wr.x;
			Float grip_v = wr.y;
			Float stain_v = wr.z;
			Float rub_m = wr.w;

			// 1. Groove / Well Beer-Lambert Glaze Pooling (deeper jade-celadon color in concavities & throwing grooves!)
			Float g_depth = max(suv.z, 0.0f);
			Float g_ref = max(wu.groove_tau_ref.w, 1.0e-4f);
			Float g_fac = clamp(g_depth / g_ref, 0.0f, 1.6f) * wu.exp_grip_grv_en.z;
			surf.albedo *= exp(-wu.groove_tau_ref.xyz() * g_fac);

			// 2. Kiln glaze mottle & localized rim/belly rub-through (restrained ceramic wear, no grey washout!)
			Float rub_pos = clamp((rub_m - 0.5f) * 2.0f, 0.0f, 1.0f) * wu.rub_col_str.w;
			Float mottle_neg = clamp((0.5f - rub_m) * 2.0f, 0.0f, 1.0f) * wu.coat_tint_mottle.w;
			surf.albedo *= (1.0f - mottle_neg * 0.22f);
			surf.albedo = lerp(surf.albedo, wu.rub_col_str.xyz(), clamp(rub_pos * 0.16f, 0.0f, 0.28f));

			// 3. Macro Roughness Zoning (exposure roughens belly/rim, grip polishes handling band)
			Float exp_str = wu.exp_grip_grv_en.x;
			Float grip_str = wu.exp_grip_grv_en.y;
			surf.roughness = clamp(surf.roughness + exp_v * 0.12f * exp_str - grip_v * 0.08f * grip_str + rub_pos * 0.14f, 0.05f, 0.94f);
			surf.clearcoat_rough = clamp(surf.clearcoat_rough + exp_v * 0.07f * exp_str - grip_v * 0.04f * grip_str, 0.03f, 0.42f);
			surf.clearcoat = clamp(surf.clearcoat * (1.0f - rub_pos * 0.32f), 0.0f, 1.0f);

			// 4. Residual Tea Stain / Iron Runoff Deposit (interior well & upper rim streaks)
			Float stain_mix = clamp(stain_v * wu.stain_col_str.w, 0.0f, 0.92f);
			Float runoff_mix = clamp(exp_v * exp_str * 0.35f * (1.0f - grip_v * 0.65f), 0.0f, 0.36f);
			surf.albedo = lerp(surf.albedo, wu.stain_col_str.xyz(), max(stain_mix, runoff_mix * 0.55f));
			surf.roughness = clamp(lerp(surf.roughness, 0.58f, stain_mix * 0.72f), 0.05f, 0.95f);
			surf.clearcoat *= (1.0f - stain_mix * 0.58f);
			surf.clearcoat_rough = clamp(lerp(surf.clearcoat_rough, 0.32f, stain_mix * 0.60f), 0.03f, 0.50f);

			// 5. Layered Ceramic Clearcoat Tint
			ceramic_coat_tint = lerp(make_float3(1.0f), wu.coat_tint_mottle.xyz(), clamp(surf.clearcoat, 0.0f, 1.0f));
		};

		// Seamless warm-ivory museum photography tabletop sweep when ENV_CLAY_STUDIO is active!
		$if (!is_dyn & mat_id == uint(HF_AMAT_FACTORY_STONE) & eu.wave1_fog_vfx.z > 0.5f) {
			Float r_tab = length(pos.xz());
			surf.albedo = make_float3(0.92f, 0.86f, 0.79f);
			surf.roughness = 0.94f;
			surf.metallic = 0.0f;
			surf.clearcoat = 0.0f;
			surf.normal = geom_nor;
			// Match lit tabletop sweep smoothly into bright cyclorama horizon beyond 4m!
			Float cyc_blend = smoothstep(3.8f, 11.5f, r_tab);
			surf.emissive += eu.sky_hor_ao.xyz() * (cyc_blend * 0.38f);
		};

		mat_lib::apply_env_material_modifier(
				pos, geom_nor, view_dir, eff_time,
				g3a, g3b, palette_idx, env_vols, eu, surf);

		// Diagnostic Look-Dev Debug Overrides (zero extra G-Buffer VRAM!)
		UInt dbg = u.view_screen.x;
		$if (dbg == uint(HF_S2_DEBUG_SHADOW_AO)) {
			out_lit_hdr.write(px, make_float4(make_float3(sha, sao.y, sao.z), ao));
			$return();
		};
		$if (dbg == uint(HF_S2_DEBUG_ALBEDO_ROUGH)) {
			Float3 vis = ite(uv.x < 0.55f, surf.albedo, make_float3(surf.roughness, surf.metallic, surf.clearcoat));
			out_lit_hdr.write(px, make_float4(vis, ao));
			$return();
		};
		$if (dbg == uint(HF_S2_DEBUG_ENV_MODIFIER)) {
			Float3 vis = make_float3(0.20f, 0.20f, 0.22f) * (0.4f + 0.6f * clamp(dot(geom_nor, eu.key_dir_int.xyz()), 0.0f, 1.0f));
			vis = lerp(vis, make_float3(0.04f, 0.55f, 0.98f), surf.eff_wetness);
			vis = lerp(vis, make_float3(0.90f, 0.96f, 1.00f), surf.eff_snow);
			vis = lerp(vis, make_float3(1.00f, 0.22f, 0.02f), surf.eff_scorch);
			// Green subtle tint for sheltered zones
			vis = lerp(vis, make_float3(0.20f, 0.78f, 0.35f), surf.eff_shelter * 0.45f);
			out_lit_hdr.write(px, make_float4(vis, ao));
			$return();
		};

		// Spike 5B: Dual-End Unified Ceramic Lookdev IBL + Offline-Baked Bent Normal/AO + Dual-Layer Glaze Ablation (S1..S5)!
		$if (cibl_on) {
			UInt env_w = max(cibl.flags_dims.z & 0xFFFFu, 1u);
			UInt env_h = max((cibl.flags_dims.z >> 16u) & 0xFFFFu, 1u);
			UInt mip_cnt = max(cibl.flags_dims.w & 0xFFu, 2u);
			Bool has_aob = ((cibl.flags_dims.w >> 8u) & 1u) != 0u;
			UInt band_h = max(env_h / mip_cnt, 1u);
			Float max_rad = max(cibl.scales_maxrad.x, 1.0f);

			auto decode_rgbm = [&](Float4 t) {
				return t.xyz() * (t.w * max_rad);
			};
			auto sample_env_band = [&](Float3 dir_in, UInt band_idx) {
				Float3 d = normalize(dir_in);
				Float ue = fract(atan2(d.x, d.z) * (1.0f / (2.0f * kPi)) + 0.5f);
				Float ve = clamp(acos(clamp(d.y, -1.0f, 1.0f)) * (1.0f / kPi), 0.002f, 0.998f);
				Float fx = ue * cast<float>(env_w) - 0.5f;
				Float fy = ve * cast<float>(band_h) - 0.5f;
				Int x0 = cast<int>(floor(fx));
				Int y0 = cast<int>(floor(fy));
				Float wx = fx - cast<float>(x0);
				Float wy = fy - cast<float>(y0);
				Int iw = cast<int>(env_w);
				Int ibh = cast<int>(band_h);
				UInt ux0 = cast<uint>((x0 % iw + iw) % iw);
				UInt ux1 = cast<uint>(((x0 + 1) % iw + iw) % iw);
				UInt y_base = min(band_idx, mip_cnt - 1u) * band_h;
				UInt uy0 = y_base + cast<uint>(clamp(y0, 0, ibh - 1));
				UInt uy1 = y_base + cast<uint>(clamp(y0 + 1, 0, ibh - 1));
				Float3 c00 = decode_rgbm(in_env_ibl.read(make_uint2(ux0, uy0)));
				Float3 c10 = decode_rgbm(in_env_ibl.read(make_uint2(ux1, uy0)));
				Float3 c01 = decode_rgbm(in_env_ibl.read(make_uint2(ux0, uy1)));
				Float3 c11 = decode_rgbm(in_env_ibl.read(make_uint2(ux1, uy1)));
				return lerp(lerp(c00, c10, wx), lerp(c01, c11, wx), wy);
			};
			auto sample_env_spec = [&](Float3 dir_in, Float r_in) {
				Float max_smip = max(cast<float>(mip_cnt) - 2.0f, 1.0f);
				Float mf = clamp(r_in * max_smip, 0.0f, max_smip);
				UInt m0 = min(cast<uint>(floor(mf)), mip_cnt - 2u);
				UInt m1 = min(m0 + 1u, mip_cnt - 2u);
				Float fr = mf - cast<float>(m0);
				return lerp(sample_env_band(dir_in, m0), sample_env_band(dir_in, m1), fr);
			};
			auto sample_lut = [&](Float ndv, Float r_in) {
				UInt lw = max(cibl.lut_aob_dims.x, 1u);
				UInt lh = max(cibl.lut_aob_dims.y, 1u);
				Float fx = clamp(ndv, 0.005f, 0.995f) * cast<float>(lw) - 0.5f;
				Float fy = clamp(r_in, 0.005f, 0.995f) * cast<float>(lh) - 0.5f;
				Int x0 = cast<int>(floor(fx));
				Int y0 = cast<int>(floor(fy));
				Float wx = fx - cast<float>(x0);
				Float wy = fy - cast<float>(y0);
				Int ilw = cast<int>(lw);
				Int ilh = cast<int>(lh);
				UInt ux0 = cast<uint>(clamp(x0, 0, ilw - 1));
				UInt ux1 = cast<uint>(clamp(x0 + 1, 0, ilw - 1));
				UInt uy0 = cast<uint>(clamp(y0, 0, ilh - 1));
				UInt uy1 = cast<uint>(clamp(y0 + 1, 0, ilh - 1));
				Float2 t00 = in_brdf_lut.read(make_uint2(ux0, uy0)).xy();
				Float2 t10 = in_brdf_lut.read(make_uint2(ux1, uy0)).xy();
				Float2 t01 = in_brdf_lut.read(make_uint2(ux0, uy1)).xy();
				Float2 t11 = in_brdf_lut.read(make_uint2(ux1, uy1)).xy();
				return lerp(lerp(t00, t10, wx), lerp(t01, t11, wx), wy);
			};

			Float3 N_c = surf.normal;
			Float NdotV_c = clamp(dot(N_c, view_dir), 0.005f, 1.0f);
			UInt diff_band = mip_cnt - 1u;

			$if (!is_dyn) {
				// Unified matte studio backdrop floor matching Psycles floor albedo + soft studio shadow/contact AO!
				Float3 fl_alb = cibl.floor_albedo.xyz();
				Float3 fl_irrad = sample_env_band(geom_nor, diff_band) * cibl.scales_maxrad.y;
				Float fl_sha = lerp(0.72f, 1.0f, sha);
				Float fl_ao = lerp(0.62f, 1.0f, sao.y);
				Float3 fl_col = fl_alb * fl_irrad * fl_sha * fl_ao;
				out_lit_hdr.write(px, make_float4(max(fl_col, make_float3(0.0f)), fl_ao));
				$return();
			};

			// Offline-baked Bent Normal + Multi-Scale AO (S3+)
			Float3 bent_N = def(N_c);
			Float baked_ao = def(ao);
			$if (((cibl_mask & 4u) != 0u) & has_aob & (suv.w > 0.5f)) {
				UInt aw = max(cibl.lut_aob_dims.z, 1u);
				UInt ah = max(cibl.lut_aob_dims.w, 1u);
				Float fx = fract(suv.x) * cast<float>(aw) - 0.5f;
				Float fy = clamp(suv.y, 0.002f, 0.998f) * cast<float>(ah) - 0.5f;
				Int x0 = cast<int>(floor(fx));
				Int y0 = cast<int>(floor(fy));
				Float wx = fx - cast<float>(x0);
				Float wy = fy - cast<float>(y0);
				Int iaw = cast<int>(aw);
				Int iah = cast<int>(ah);
				UInt ux0 = cast<uint>((x0 % iaw + iaw) % iaw);
				UInt ux1 = cast<uint>(((x0 + 1) % iaw + iaw) % iaw);
				UInt uy0 = cast<uint>(clamp(y0, 0, iah - 1));
				UInt uy1 = cast<uint>(clamp(y0 + 1, 0, iah - 1));
				Float4 a00 = in_baked_ao_bent.read(make_uint2(ux0, uy0));
				Float4 a10 = in_baked_ao_bent.read(make_uint2(ux1, uy0));
				Float4 a01 = in_baked_ao_bent.read(make_uint2(ux0, uy1));
				Float4 a11 = in_baked_ao_bent.read(make_uint2(ux1, uy1));
				Float4 aob = lerp(lerp(a00, a10, wx), lerp(a01, a11, wx), wy);
				Float3 bn_raw = aob.xyz() * 2.0f - 1.0f;
				Float bn_l = length(bn_raw);
				Float3 bn_loc = ite(bn_l > 1e-4f, bn_raw / bn_l, make_float3(0.0f, 1.0f, 0.0f));
				Float3 bn_w = normalize(make_float3(
						dot(fwd_r0, bn_loc),
						dot(fwd_r1, bn_loc),
						dot(fwd_r2, bn_loc)));
				bent_N = normalize(lerp(N_c, bn_w, clamp(cibl.ao_bounce_var.x, 0.0f, 1.0f)));
				baked_ao = clamp(lerp(1.0f, aob.w, clamp(cibl.ao_bounce_var.y, 0.0f, 1.0f)), 0.08f, 1.0f);
			};

			Float eff_ao = ite((cibl_mask & 4u) != 0u, baked_ao, 1.0f);
			Float3 diff_N = ite((cibl_mask & 4u) != 0u, bent_N, N_c);
			Float3 env_irrad = sample_env_band(diff_N, diff_band) * cibl.scales_maxrad.y;

			// S1: Diffuse Irradiance
			Float3 diff_c = surf.albedo * (1.0f - surf.metallic) * env_irrad * eff_ao;
			// S3: Interior Ceramic Multi-Bounce Interreflection
			$if ((cibl_mask & 4u) != 0u) {
				Float bounce_w = (1.0f - eff_ao) * eff_ao * cibl.ao_bounce_var.z * 2.4f;
				diff_c += surf.albedo * surf.albedo * (1.0f - surf.metallic) * env_irrad * bounce_w;
			};

			// S2: Prefiltered Specular Environment Reflection + Split-Sum GGX BRDF LUT
			Float3 spec_c = def(make_float3(0.0f));
			$if ((cibl_mask & 2u) != 0u) {
				Float base_r = clamp(surf.roughness, 0.03f, 0.98f);
				$if (((cibl_mask & 16u) != 0u) & (suv.w > 0.5f)) {
					Float mv = cibl.ao_bounce_var.w;
					base_r = clamp(sqrt(base_r * base_r + mv * mv), 0.03f, 0.98f);
				};
				Float3 R_s = reflect(-view_dir, N_c);
				Float3 env_s = sample_env_spec(R_s, base_r) * cibl.scales_maxrad.z;
				Float2 lut_b = sample_lut(NdotV_c, base_r);
				Float3 F0_b = lerp(make_float3(0.04f), surf.albedo, surf.metallic);
				Float3 brdf_b = F0_b * lut_b.x + lut_b.y;
				Float spec_occ = ite((cibl_mask & 4u) != 0u,
						clamp(pow(clamp(dot(R_s, bent_N) * 0.5f + 0.5f, 0.0f, 1.0f), 1.35f) * lerp(0.30f, 1.0f, eff_ao), 0.06f, 1.0f),
						1.0f);
				spec_c = env_s * brdf_b * spec_occ;
				diff_c *= clamp(make_float3(1.0f) - brdf_b, make_float3(0.0f), make_float3(1.0f));
			};

			// S5: Dual-Layer Dielectric Ceramic Clearcoat Glaze + Fresnel Transmission Attenuation
			Float3 coat_c = def(make_float3(0.0f));
			$if (((cibl_mask & 16u) != 0u) & (surf.clearcoat > 0.01f)) {
				Float mv = cibl.ao_bounce_var.w;
				Float cc_r = clamp(sqrt(surf.clearcoat_rough * surf.clearcoat_rough + mv * mv * 0.25f), 0.03f, 0.65f);
				Float3 R_cc = reflect(-view_dir, N_c);
				Float3 env_cc = sample_env_spec(R_cc, cc_r) * cibl.scales_maxrad.w;
				Float2 lut_c = sample_lut(NdotV_c, cc_r);
				Float F0_cc = 0.0453f;
				Float Fc_cc = F0_cc + (1.0f - F0_cc) * pow(1.0f - NdotV_c, 5.0f);
				Float cc_occ = ite((cibl_mask & 4u) != 0u,
						clamp(pow(clamp(dot(R_cc, bent_N) * 0.5f + 0.5f, 0.0f, 1.0f), 1.25f) * lerp(0.38f, 1.0f, eff_ao), 0.08f, 1.0f),
						1.0f);
				Float trans = clamp(1.0f - Fc_cc * surf.clearcoat, 0.15f, 1.0f);
				diff_c *= trans;
				spec_c *= trans;
				Float3 cc_tint_eff = ite(ceramic_rt_active, ceramic_coat_tint, wu.coat_tint_mottle.xyz());
				coat_c = env_cc * cc_tint_eff * ((F0_cc * lut_c.x + lut_c.y) * surf.clearcoat * cc_occ);
			};

			Float3 cibl_total = diff_c + spec_c + coat_c + surf.emissive;
			out_lit_hdr.write(px, make_float4(max(cibl_total, make_float3(0.0f)), eff_ao));
			$return();
		};

		// 4. Backlit Clay Thickness Approximation (single SDF probe along L*0.15m for Live Clay!)
		Float3 key_dir = normalize(eu.key_dir_int.xyz());
		Float clay_trans = def(0.0f);
		$if (surf.sss_strength > 0.24f & surf.thin_leaf_sss < 0.5f) {
			Float2 th_s = sample_world_sdf_3c(pos - key_dir * 0.15f, hit_c, sdf_tex, ind_grid, u);
			Float thick = clamp(-th_s.x / 0.18f, 0.0f, 1.0f);
			Float back_v = pow(clamp(dot(-view_dir, key_dir), 0.0f, 1.0f), 2.5f);
			clay_trans = (1.0f - thick * 0.7f) * (0.25f + 0.75f * back_v) * (0.35f + 0.65f * sha);
		};

		// 5. Direct Key Sun / Moon Lighting
		Float lightning_boost = 1.0f + eu.lookdev_pcov_pal_lt_sm.z * 2.5f;
		Float3 key_rad = eu.key_col_soft.xyz() * (eu.key_dir_int.w * lightning_boost);
		Float3 direct_key = mat_lib::eval_pbr_direct_light(surf, view_dir, key_dir, key_rad, clay_trans);
		// Keep subtle wrap SSS warm bleed even in penumbra shadow so clay feels alive, never flat grey!
		Float3 col = direct_key * sha + surf.sss_color * surf.albedo * key_rad * (surf.sss_strength * 0.045f * (1.0f - sha) * ao);

		// 6. Tile-Based Local Lights (up to 64 lights: Point / Miner Spotlight Cone / Kiln Area)
		UInt l_cnt_total = eu.counts_flags.x;
		$if (l_cnt_total > 0u) {
			UInt ltx = max(eu.counts_flags.z, 1u);
			UInt lty = max(eu.counts_flags.w, 1u);
			UInt tx = min(px.x >> 4u, ltx - 1u);
			UInt ty = min(px.y >> 4u, lty - 1u);
			UInt t_idx = ty * ltx + tx;
			UInt t_lcnt = min(tile_light_counts_in.read(t_idx), kMaxLightsPerTile);

			$for (li, t_lcnt) {
				UInt l_id = tile_light_lists_in.read(t_idx * kMaxLightsPerTile + li);
				Var<HFGpuLightDesc> lg = lights.read(l_id);
				Float3 to_l = lg.pos_radius.xyz() - pos;
				Float dist2 = dot(to_l, to_l);
				Float rad = max(lg.pos_radius.w, 0.25f);
				$if (dist2 < rad * rad) {
					Float dist = sqrt(max(dist2, 1e-4f));
					Float3 l_dir = to_l / dist;
					Float ratio = dist / rad;
					Float win = clamp(1.0f - ratio * ratio * ratio * ratio, 0.0f, 1.0f);
					Float atten = (win * win) / (dist2 + 0.35f);

					UInt ltype = as<uint>(lg.type_inner_flick.x);
					$if (ltype == uint(HF_LIGHT_SPOT)) {
						// Miner Helmet Spotlight Cone
						Float cos_a = dot(-l_dir, normalize(lg.dir_cos_outer.xyz()));
						Float spot_f = smoothstep(lg.dir_cos_outer.w, lg.type_inner_flick.y, cos_a);
						atten *= spot_f;
					}
					$elif (ltype == uint(HF_LIGHT_KILN_AREA)) {
						// Soft broad-radius Kiln Furnace Area Light approximation
						atten = (win * win) / (dist2 + 1.15f) * 1.45f;
					};

					$if (atten > 1e-4f) {
						Float3 l_rad = lg.col_intensity.xyz() * (lg.col_intensity.w * atten);
						// Contact AO softly grounds near-field lights without killing kiln hearth bounce
						Float l_ao = lerp(0.55f, 1.0f, sao.y);
						col += mat_lib::eval_pbr_direct_light(surf, view_dir, l_dir, l_rad, 0.25f) * l_ao;
					};
				};
			};
		};

		// 6B. Living 3D Kintsugi Energy Arc Warm Ground Light Spill (casts glowing golden band onto wet mud & crust!)
		UInt arc_cnt_lit = min(as<uint>(eu.wave1_fog_vfx.y), kMaxVfxArcs);
		$if (arc_cnt_lit > 0u) {
			$for (ai, arc_cnt_lit) {
				Var<HFGpuVfxArc> arc = vfx_arc_buf_in.read(ai);
				Float g_str = arc.ground_flags.x;
				$if (g_str > 0.01f) {
					Float3 ap0 = arc.p0_sag.xyz();
					Float3 ap1 = arc.p1_rad.xyz();
					Float3 ab = ap1 - ap0;
					Float ab_len2 = max(dot(ab, ab), 1e-4f);
					Float proj_t = clamp(dot(pos - ap0, ab) / ab_len2, 0.0f, 1.0f);
					Float sag = arc.p0_sag.w;
					Float3 arc_pt = lerp(ap0, ap1, proj_t) - make_float3(0.0f, 4.0f * sag * proj_t * (1.0f - proj_t), 0.0f);
					Float3 to_arc = arc_pt - pos;
					Float d2 = dot(to_arc, to_arc);
					$if (d2 < 12.25f) {
						Float dist_a = sqrt(max(d2, 1e-4f));
						Float3 l_dir_a = to_arc / dist_a;
						Float att_a = g_str * 2.2f * exp(-dist_a * 0.95f) / (d2 + 0.42f);
						Float3 l_rad_a = arc.halo_spd.xyz() * (arc.core_int.w * att_a);
						col += mat_lib::eval_pbr_direct_light(surf, view_dir, l_dir_a, l_rad_a, 0.15f);
					};
				};
			};
		};

		// 7. Hemisphere Split-Sum IBL (Sky + Ground Bounce + Specular/Clearcoat Environment Reflection!)
		Float3 N = surf.normal;
		Float NdotV = clamp(dot(N, view_dir), 0.0f, 1.0f);
		Float3 R = reflect(-view_dir, N);
		Float amb_i = eu.sky_zen_amb.w * lightning_boost;
		Float3 sky_z = eu.sky_zen_amb.xyz();
		Float3 sky_h = eu.sky_hor_ao.xyz();
		Float3 sky_g = eu.sky_gnd_rim.xyz();

		Float sky_up = clamp(0.5f + 0.5f * N.y, 0.0f, 1.0f);
		Float3 irrad = lerp(sky_g, lerp(sky_h, sky_z, clamp(N.y, 0.0f, 1.0f)), sky_up) * amb_i;
		Float3 F0 = lerp(make_float3(0.04f), surf.albedo, surf.metallic);
		Float3 F_ibl = F0 + (max(make_float3(1.0f - surf.roughness), F0) - F0) * pow(1.0f - NdotV, 5.0f);
		Float3 kD_ibl = (1.0f - F_ibl) * (1.0f - surf.metallic);

		// Sample procedural environment sky gradient along reflection vector R for crisp metal/porcelain/lacquer IBL!
		Float r_up = clamp(R.y * 0.5f + 0.5f, 0.0f, 1.0f);
		Float3 env_refl = lerp(sky_g * 0.85f, lerp(sky_h * 1.15f, sky_z * 1.25f, clamp(R.y, 0.0f, 1.0f)), r_up);
		// Add crisp key-sun reflection hotspot into IBL for metallic gold & glossy lacquer separation!
		Float r_sun = pow(clamp(dot(R, key_dir), 0.0f, 1.0f), lerp(6.0f, 96.0f, pow(1.0f - surf.roughness, 1.5f)));
		env_refl += key_rad * (r_sun * 0.35f * (0.25f + 0.75f * sha));
		Float spec_ao = clamp(pow(ao, 1.2f), 0.25f, 1.0f);

		Float3 indirect_diff = kD_ibl * surf.albedo * irrad * ao;
		Float3 indirect_spec = F_ibl * env_refl * (amb_i * (0.35f + 0.95f * (1.0f - surf.roughness))) * spec_ao;

		// Clearcoat environment reflection (gives Porcelain & Lacquer razor-sharp dual-layer specular sheen!)
		$if (surf.clearcoat > 0.01f) {
			Float Fc_ibl = 0.0465f + (1.0f - 0.0465f) * pow(1.0f - NdotV, 5.0f);
			Float cc_sun = pow(clamp(dot(R, key_dir), 0.0f, 1.0f), lerp(18.0f, 180.0f, 1.0f - surf.clearcoat_rough));
			Float3 cc_env = lerp(sky_g * 0.6f, lerp(sky_h * 1.25f, sky_z * 1.45f, clamp(R.y, 0.0f, 1.0f)), r_up) * (amb_i * 1.35f);
			cc_env += key_rad * (cc_sun * 0.65f * (0.2f + 0.8f * sha));
			$if (surf.iridescent_oil > 0.05f) {
				Float ph = (1.0f - NdotV) * 8.5f;
				Float3 oil_c = make_float3(0.55f + 0.45f * cos(ph), 0.55f + 0.45f * cos(ph + 2.1f), 0.55f + 0.45f * cos(ph + 4.2f));
				cc_env *= lerp(make_float3(1.0f), oil_c * 1.65f, surf.iridescent_oil);
			};
			$if (ceramic_rt_active & eu.wave1_fog_vfx.z > 0.5f) {
				// Studio softbox reflection cards for crisp ceramic glaze clearcoat highlights!
				Float3 sb_key = normalize(make_float3(0.58f, 0.62f, 0.53f));
				Float3 sb_fill = normalize(make_float3(-0.68f, 0.48f, 0.55f));
				Float sb1 = smoothstep(0.84f, 0.95f, dot(R, sb_key)) * max(1.0f - surf.clearcoat_rough * 1.4f, 0.15f);
				Float sb2 = smoothstep(0.80f, 0.93f, dot(R, sb_fill)) * max(1.0f - surf.clearcoat_rough * 1.4f, 0.15f);
				cc_env += make_float3(1.45f, 1.38f, 1.26f) * (sb1 * 1.35f) + make_float3(0.85f, 0.92f, 1.02f) * (sb2 * 0.65f);
			};
			indirect_spec += cc_env * ceramic_coat_tint * (Fc_ibl * surf.clearcoat * spec_ao);
		};

		// 8. Handcrafted Rim Light & Night Readability Silhouette Guard (A3 + A6!)
		// Ensures unlit midnight heroes retain >= 35% silhouette contrast & clay has tactile warm edge glow!
		Float rim_f = pow(1.0f - NdotV, 2.3f) * (0.45f + 0.55f * clamp(N.y * 0.5f + 0.5f, 0.0f, 1.0f));
		Float rim_floor = eu.sky_gnd_rim.w;
		Float star_w = clamp(eu.fog_h_sil_gr_st.w, 0.0f, 1.0f);
		Float3 rim_tint = lerp(sky_h * 1.35f, make_float3(0.68f, 0.82f, 1.08f), star_w);
		// Boost silhouette rim & gentle moonlit clay lift on dynamic actors at night so they read unmistakably;
		// keep static terrain rim subtle & vertical-edge only so flat horizontal ground never washes out to grey!
		Float static_edge_rim = (1.0f - clamp(abs(N.y), 0.0f, 1.0f)) * 0.08f;
		Float dyn_rim_boost = ite(is_dyn, 2.35f, static_edge_rim);
		Float3 rim_col = rim_tint * (rim_f * rim_floor * dyn_rim_boost * (0.45f + 0.55f * ao));
		$if (is_dyn & star_w > 0.35f) {
			// Gentle nocturnal ceramic-figure moonlight bounce lift so unlit actors clearly separate from dark earth!
			rim_col += surf.albedo * make_float3(0.34f, 0.44f, 0.65f) * (star_w * rim_floor * 0.88f * (0.45f + 0.55f * ao));
		};

		col += indirect_diff + indirect_spec + rim_col + surf.emissive;

		// Preserve G-Buffer explicit emissive accents strictly on dynamic non-terrain entities (zero flat terrain peach blobs!)
		$if (is_dyn & g3b.w > 0.02f & mat_id != uint(HF_AMAT_EMISSIVE_LAMP) & mat_id != uint(HF_AMAT_WASTELAND_EARTH) & mat_id != uint(HF_AMAT_GLOWING_EMBERS_KILN)) {
			col += make_float3(1.45f, 0.34f, 0.05f) * (g3b.w * 0.55f);
		};

		out_lit_hdr.write(px, make_float4(max(col, make_float3(0.0f)), ao));
	};

	// ========================================================================
	// Pass 2C-1 · Quarter-Resolution (W/4 x H/4) Volumetrics (God-Rays & Water-Fire Steam)
	// ========================================================================
	Kernel2D k_volumetric_quarter = [&](VolumeFloat sdf_tex,
											BufferUInt ind_grid,
											BufferUInt top_lo,
											BufferUInt top_hi,
											BufferUInt top_dist,
											BufferVar<HFGpuEnvVolume> env_vols,
											ImageFloat in_depth,
											ImageFloat out_vol_qtr,
											Var<HFSpike2Uniforms> u,
											Var<HFGpuEnvLightingUniforms> eu) noexcept {
		set_block_size(16u, 16u, 1u);
		UInt2 qpx = dispatch_id().xy();
		UInt2 full_res = make_uint2(u.view_screen.y, u.view_screen.z);
		UInt2 px = min(qpx * 4u + 1u, full_res - 1u);

		Float2 f_res = make_float2(full_res);
		Float2 uv = (make_float2(px) + 0.5f) / f_res;
		Float2 ndc = make_float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
		ndc.x *= u.cam_right_aspect.w;
		Float3 ro = u.cam_ro_focal.xyz();
		Float3 rd = normalize(ndc.x * u.cam_right_aspect.xyz() + ndc.y * u.cam_up_tmax.xyz() + u.cam_ro_focal.w * u.cam_fwd_time.xyz());

		Float t_hit = in_depth.read(px).x;
		Float max_dist = ite(t_hit > 0.0f, min(t_hit, 72.0f), 72.0f);
		Float gr_str = eu.fog_h_sil_gr_st.z;
		Float rain = eu.env_rain_snow_temp.x;
		UInt vol_cnt = min(eu.counts_flags.y, kMaxLocalEnvVolumes);

		// Interleaved gradient noise jitter for smooth low-step volumetrics
		Float jitter = fract(52.9829189f * fract(0.06711056f * cast<float>(qpx.x) + 0.00583715f * cast<float>(qpx.y) + fract(u.cam_fwd_time.w * 0.25f) * 17.0f));

		Float3 gr_accum = def(make_float3(0.0f));
		Float steam_accum = def(0.0f);
		Float steam_warm_accum = def(0.0f);
		Float3 key_dir = normalize(eu.key_dir_int.xyz());
		Float cos_theta = dot(rd, key_dir);
		// Henyey-Greenstein forward scattering phase (g=0.55)
		Float phase = (1.0f - 0.55f * 0.55f) / (4.0f * kPi * pow(max(1.0f + 0.55f * 0.55f - 2.0f * 0.55f * cos_theta, 0.05f), 1.5f));

		// 1. Sun / Factory Skylight God-Ray Volumetric March (10 steps)
		$if (gr_str > 0.02f) {
			Float dt = max_dist / 10.0f;
			Float3 gr_col = eu.gr_col_csea_h.xyz();
			$for (si, 10u) {
				Float t = (cast<float>(si) + jitter) * dt;
				Float3 p = ro + rd * t;
				// Coarse shadow test in C1/C2 along key_dir (only 1 probe 6m up-sun -> ultra fast!)
				Float2 sd_sun = sample_world_sdf_3c(p + key_dir * 4.5f, 1u, sdf_tex, ind_grid, u);
				Float lit = smoothstep(-0.3f, 0.7f, ite(sd_sun.y > 0.5f, sd_sun.x, ite(sd_sun.y < -0.5f, -2.0f, 2.0f)));
				// Height-based dust density (stronger near kiln floor & factory shafts)
				Float h_dens = exp(-max(p.y + 1.0f, 0.0f) * 0.085f);
				// Subtle volumetric shaft modulation for dramatic Act 2 top skylight beams!
				Float shaft = 0.65f + 0.35f * sin(p.x * 0.42f + p.z * 0.28f + 0.7f);
				gr_accum += gr_col * (lit * h_dens * shaft * (0.28f + phase * 1.4f) * dt * 0.015f * gr_str);
			};
		};

		// 2. Water-Fire Interaction & Factory Vent Rising White Steam Plumes!
		Float t_sec = u.cam_fwd_time.w;
		$for (vi, vol_cnt) {
			Var<HFGpuEnvVolume> fv = env_vols.read(vi);
			UInt vtype = as<uint>(fv.pos_type.w);
			$if (vtype == uint(HF_ENV_VOL_FIRE_HEAT)) {
				Float3 fc = fv.pos_type.xyz();
				Float outer_r = max(fv.ext_p0.x, 0.8f);
				Float steam_boost = fv.p1_p2_p3_pad.x;
				// Check whether rain > 0.35 OR any WATER_VOLUME is nearby OR explicit steam_boost!
				Float steam_str = def(max(steam_boost, smoothstep(0.32f, 0.75f, rain) * 0.92f));
				$if (steam_str < 0.85f) {
					$for (wi, vol_cnt) {
						Var<HFGpuEnvVolume> wv = env_vols.read(wi);
						$if (as<uint>(wv.pos_type.w) == uint(HF_ENV_VOL_WATER)) {
							Float d_wf = length(fc.xz() - wv.pos_type.xz()) - max(wv.ext_p0.x, wv.ext_p0.z);
							steam_str = max(steam_str, (1.0f - smoothstep(0.5f, outer_r + 2.8f, d_wf)) * 0.95f);
						};
					};
				};
				$if (steam_str > 0.05f) {
					// Ray-sphere bounding test for rising steam plume above fire rim
					Float3 plume_c = fc + make_float3(0.0f, 1.55f, 0.0f);
					Float plume_r = outer_r * 0.85f + 1.25f;
					Float3 oc = ro - plume_c;
					Float b_dot = dot(oc, rd);
					Float c_dot = dot(oc, oc) - plume_r * plume_r;
					Float disc = b_dot * b_dot - c_dot;
					$if (disc > 0.0f) {
						Float sq = sqrt(disc);
						Float ta = max(-b_dot - sq, 0.05f);
						Float tb = min(-b_dot + sq, max_dist);
						$if (ta < tb) {
							Float sdt = (tb - ta) / 10.0f;
							$for (si, 10u) {
								Float ts = ta + (cast<float>(si) + 0.5f) * sdt;
								Float3 sp = ro + rd * ts;
								Float3 rel = sp - fc;
								Float h_norm = clamp(rel.y / 3.2f, 0.0f, 1.0f);
								Float rad_h = length(rel.xz()) / (outer_r * (0.36f + 0.52f * h_norm));
								Float cyl = (1.0f - smoothstep(0.24f, 1.08f, rad_h)) * smoothstep(-0.06f, 0.28f, rel.y) * (1.0f - h_norm);
								// 2-octave curling wispy smoke plume instead of uniform grey sphere!
								Float3 drift = make_float3(eu.wind_csea_str.x * t_sec * 0.55f, t_sec * 1.35f, eu.wind_csea_str.z * t_sec * 0.55f);
								Float b1 = mat_lib::fbm2_f(sp * 1.35f - drift);
								Float b2 = mat_lib::noise3_f(sp * 3.10f - drift * 1.65f + make_float3(b1 * 1.8f, 0.0f, -b1 * 1.5f));
								Float wisp = smoothstep(0.28f, 0.82f, b1 * 0.65f + b2 * 0.35f);
								Float d_st = cyl * wisp * steam_str * sdt * 0.30f;
								steam_accum += d_st;
								// Bottom-lit warm amber kiln radiance fades smoothly upward into cool rain vapor!
								steam_warm_accum += d_st * pow(1.0f - h_norm, 1.75f) * clamp(fv.ext_p0.w, 0.25f, 1.35f);
							};
						};
					};
				};
			};
		};

		Float warm_ratio = clamp(steam_warm_accum / max(steam_accum, 1e-4f), 0.0f, 1.0f);
		Float3 steam_cool = lerp(eu.sky_hor_ao.xyz() * 1.15f, make_float3(0.76f, 0.84f, 0.92f), 0.58f);
		Float3 steam_warm = make_float3(1.18f, 0.52f, 0.16f);
		Float3 steam_col = lerp(steam_cool, steam_warm, warm_ratio * 0.82f);
		Float3 out_rgb = gr_accum + steam_col * min(steam_accum, 0.72f);
		out_vol_qtr.write(qpx, make_float4(out_rgb, clamp(steam_accum, 0.0f, 0.66f)));
	};

	// ========================================================================
	// Pass 2C-2 · Full-Res Transparent Glass/Water + 24h Sky/Starsea +
	//             Height Fog + Far Silhouette Preservation + Rain/Snow
	// ========================================================================
	Callable eval_sky_and_starsea = [&](Float3 rd, Float t_sec, Var<HFGpuEnvLightingUniforms> eu) noexcept {
		Float3 key_dir = normalize(eu.key_dir_int.xyz());
		Float3 sky_z = eu.sky_zen_amb.xyz();
		Float3 sky_h = eu.sky_hor_ao.xyz();
		Float3 sky_g = eu.sky_gnd_rim.xyz();
		Float star_int = eu.fog_h_sil_gr_st.w;
		Float csea_str = eu.wind_csea_str.w;

		Float up = clamp(rd.y, 0.0f, 1.0f);
		Float3 sky = ite(rd.y >= 0.0f,
				lerp(sky_h, sky_z, pow(up, 0.58f)),
				lerp(sky_h, sky_g, clamp(-rd.y * 3.5f, 0.0f, 1.0f)));

		// Pure serene warm-ivory studio cyclorama sweep when ENV_CLAY_STUDIO is active (luminance-matched to lit tabletop!)
		$if (eu.wave1_fog_vfx.z > 0.5f) {
			sky *= 1.48f;
		}
		$else {
			// Mie Sun / Moon halo + soft disc
			Float sun_cos = clamp(dot(rd, key_dir), 0.0f, 1.0f);
			Float halo = pow(sun_cos, 10.0f) * 0.42f + pow(sun_cos, 160.0f) * 1.85f;
			sky += eu.key_col_soft.xyz() * (halo * clamp(eu.key_dir_int.w * 0.35f, 0.15f, 1.2f) * (1.0f - eu.env_rain_snow_temp.x * 0.75f));

			// Soft drifting sky clouds (above horizon)
			$if (rd.y > 0.02f) {
				Float2 cloud_uv = rd.xz() / (rd.y + 0.22f) * 0.55f + make_float2(t_sec * 0.015f, t_sec * 0.008f);
				Float cn = mat_lib::fbm2_f(make_float3(cloud_uv.x * 2.2f, 1.5f, cloud_uv.y * 2.2f));
				Float c_mask = smoothstep(0.42f, 0.82f, cn) * smoothstep(0.02f, 0.22f, rd.y) * (1.0f - star_int * 0.65f);
				Float3 c_col = lerp(sky_h * 1.15f, eu.key_col_soft.xyz() * 0.95f, pow(sun_cos, 3.0f) * 0.65f);
				sky = lerp(sky, c_col, c_mask * 0.55f);
			};

			// Finale / S-03 Kiln Rim Horizon Cloud Sea (soft golden-rose billowing clouds along horizon)
			$if (csea_str > 0.05f) {
				Float band = exp(-abs(rd.y + 0.02f) * 11.0f);
				Float2 cs_uv = make_float2(atan2(rd.z, rd.x) * 2.4f + t_sec * 0.02f, rd.y * 8.0f);
				Float cs_n = mat_lib::fbm2_f(make_float3(cs_uv.x, cs_uv.y, 3.1f));
				Float3 cs_col = lerp(make_float3(0.68f, 0.36f, 0.44f), make_float3(1.18f, 0.78f, 0.48f), smoothstep(0.35f, 0.85f, cs_n));
				sky = lerp(sky, cs_col, band * smoothstep(0.25f, 0.78f, cs_n) * csea_str * 0.88f);
			};

			// Multi-Layer Anti-Flicker Deep-Space Starsea & Nebula (Night 23:30 & ENV_FINALE_STARSEA!)
			$if (star_int > 0.02f & rd.y > -0.08f) {
				Float horizon_fade = smoothstep(-0.04f, 0.16f, rd.y);
				// Deep nebula silk band
				Float neb_n = mat_lib::fbm2_f(rd * 3.4f + make_float3(1.2f, 0.5f, 2.7f));
				Float neb_m = smoothstep(0.45f, 0.88f, neb_n) * horizon_fade * star_int;
				Float3 neb_col = lerp(make_float3(0.06f, 0.12f, 0.32f), make_float3(0.26f, 0.14f, 0.38f), neb_n);
				sky += neb_col * (neb_m * 0.65f);

				// 2 angular star layers (spherical cell-centered Gaussian dots -> 0 aliasing / anti-flicker!)
				Float3 d_s1 = rd * 135.0f;
				Float3 c1 = floor(d_s1);
				Float3 f1 = fract(d_s1) - 0.5f;
				Float3 h1 = mat_lib::hash33_f(c1);
				Float sd1 = length(f1 - (h1 - 0.5f) * 0.65f);
				Float bright1 = smoothstep(0.22f, 0.03f, sd1) * smoothstep(0.76f, 0.98f, h1.x);
				Float twink1 = 0.78f + 0.22f * sin(t_sec * (1.8f + h1.y * 2.5f) + h1.z * 31.0f);
				Float3 scol1 = lerp(make_float3(0.72f, 0.84f, 1.0f), make_float3(1.0f, 0.86f, 0.64f), h1.z);

				Float3 d_s2 = rd * 240.0f;
				Float3 c2 = floor(d_s2);
				Float3 f2 = fract(d_s2) - 0.5f;
				Float3 h2 = mat_lib::hash33_f(c2 + 19.7f);
				Float sd2 = length(f2 - (h2 - 0.5f) * 0.65f);
				Float bright2 = smoothstep(0.20f, 0.04f, sd2) * smoothstep(0.84f, 0.99f, h2.x);

				sky += (scol1 * (bright1 * twink1 * 2.4f) + make_float3(0.82f, 0.88f, 1.0f) * (bright2 * 1.15f)) * (horizon_fade * star_int);
			};
		};

		return max(sky, make_float3(0.0f));
	};

	Kernel2D k_transparent_atmo = [&](BufferVar<HFGpuLightDesc> lights,
										  BufferVar<HFGpuEnvVolume> env_vols,
										  BufferVar<HFGpuVfxArc> vfx_arcs_in,
										  ImageFloat in_depth,
										  ImageFloat in_normal_curv,
										  ImageUInt in_mat_id,
										  ImageFloat in_gbuf3a,
										  ImageFloat in_gbuf3b,
										  ImageFloat in_pt_overlay,
										  ImageFloat in_lit_hdr,
										  ImageFloat in_vol_qtr,
										  ImageFloat out_lit_atmo,
										  Var<HFSpike2Uniforms> u,
										  Var<HFGpuEnvLightingUniforms> eu,
										  Var<HFGpuPhaseTreeUniforms> ptu,
										  Var<HFGpuCeramicIblUniforms> cibl) noexcept {
		set_block_size(16u, 16u, 1u);
		UInt2 px = dispatch_id().xy();
		UInt2 res = dispatch_size().xy();
		Float2 f_res = make_float2(res);
		Float2 uv = (make_float2(px) + 0.5f) / f_res;
		Float2 ndc = make_float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
		ndc.x *= u.cam_right_aspect.w;
		Float3 ro = u.cam_ro_focal.xyz();
		Float3 rd = normalize(ndc.x * u.cam_right_aspect.xyz() + ndc.y * u.cam_up_tmax.xyz() + u.cam_ro_focal.w * u.cam_fwd_time.xyz());
		Float t_sec = u.cam_fwd_time.w;
		UInt dbg = u.view_screen.x;

		Float4 lit_ao = in_lit_hdr.read(px);
		Float4 pt_ov = in_pt_overlay.read(px);
		Float t_hit = in_depth.read(px).x;

		// Pass through PhaseTree diagnostic views (13=PHASE_ID, 14=PHASE_PROX) directly from gbuf_pt_overlay!
		$if (dbg == uint(HF_S2_DEBUG_PHASE_ID) | dbg == uint(HF_S2_DEBUG_PHASE_PROX)) {
			Float3 dbg_c = pt_ov.xyz();
			Float sx = ptu.split_params.x;
			$if (sx > 0.01f & abs(uv.x - sx) * f_res.x < 1.6f) {
				dbg_c = make_float3(1.0f, 0.84f, 0.28f);
			};
			out_lit_atmo.write(px, make_float4(dbg_c, lit_ao.w));
			$return();
		};

		// Bypass atmosphere/transparency on other non-Lit diagnostic views!
		$if (dbg != uint(HF_S2_DEBUG_LIT)) {
			out_lit_atmo.write(px, lit_ao);
			$return();
		};

		Float3 sky_bg = ite(cibl.flags_dims.x != 0u, cibl.dome_bg.xyz(), eval_sky_and_starsea(rd, t_sec, eu));
		Float3 col = def(ite(t_hit > 0.0f, lit_ao.xyz(), sky_bg));
		$if (cibl.flags_dims.x != 0u) {
			out_lit_atmo.write(px, make_float4(max(col, make_float3(0.0f)), lit_ao.w));
			$return();
		};
		// Composite PhaseTree transparent glass/water Snell Fresnel & specular overlay over refracted interior / background!
		col = col * clamp(pt_ov.w, 0.0f, 1.0f) + pt_ov.xyz();
		Float t_scene = def(ite(t_hit > 0.0f, t_hit, u.cam_up_tmax.w));

		// Helper: bilinear read of opaque lit_hdr for crisp glass refraction!
		auto sample_lit_bilinear = [&](Float2 s_uv) {
			Float2 sc = clamp(s_uv, make_float2(0.001f), make_float2(0.999f)) * f_res - 0.5f;
			Int2 i0 = clamp(make_int2(floor(sc)), make_int2(0), make_int2(res) - 1);
			Int2 i1 = min(i0 + 1, make_int2(res) - 1);
			UInt2 u0 = make_uint2(i0);
			UInt2 u1 = make_uint2(i1);
			Float2 fr = clamp(fract(sc), 0.0f, 1.0f);
			Float3 c00 = in_lit_hdr.read(make_uint2(u0.x, u0.y)).xyz();
			Float3 c10 = in_lit_hdr.read(make_uint2(u1.x, u0.y)).xyz();
			Float3 c01 = in_lit_hdr.read(make_uint2(u0.x, u1.y)).xyz();
			Float3 c11 = in_lit_hdr.read(make_uint2(u1.x, u1.y)).xyz();
			return lerp(lerp(c00, c10, fr.x), lerp(c01, c11, fr.x), fr.y);
		};

		// 1. Pass 2B Inline: Transparent Water Surfaces (WATER_VOLUME) & Glass Conduits / Incubation Pods (GLASS_CONDUIT)
		UInt vol_cnt = min(eu.counts_flags.y, kMaxLocalEnvVolumes);
		Float rain = eu.env_rain_snow_temp.x;
		Float snow = eu.env_rain_snow_temp.y;
		Float3 key_dir = normalize(eu.key_dir_int.xyz());
		Float3 key_rad = eu.key_col_soft.xyz() * eu.key_dir_int.w;

		$for (vi, vol_cnt) {
			Var<HFGpuEnvVolume> vol = env_vols.read(vi);
			UInt vtype = as<uint>(vol.pos_type.w);

			$if (vtype == uint(HF_ENV_VOL_WATER)) {
				// Analytical horizontal water plane at y = vc.y + ve.y bounded by XZ box
				Float3 vc = vol.pos_type.xyz();
				Float3 ve = vol.ext_p0.xyz();
				Float water_y = vc.y + ve.y;
				$if (abs(rd.y) > 1e-4f) {
					Float tw = (water_y - ro.y) / rd.y;
					$if (tw > 0.05f & tw < t_scene) {
						Float3 wp = ro + rd * tw;
						Float2 d_xz = abs(wp.xz() - vc.xz()) - ve.xz();
						Float oval_mode = vol.p1_p2_p3_pad.y;
						Float2 oval_q = (wp.xz() - vc.xz()) / max(ve.xz(), make_float2(0.1f));
						Float oval_d = length(oval_q) - 1.0f;
						Bool in_water = ite(oval_mode > 0.5f, oval_d <= 0.0f, (d_xz.x <= 0.0f) & (d_xz.y <= 0.0f));
						$if (in_water) {
							Float depth_w = max(t_scene - tw, 0.0f);
							Float edge_in = ite(oval_mode > 0.5f, smoothstep(0.0f, 0.22f, -oval_d), smoothstep(0.0f, 0.12f, -max(d_xz.x, d_xz.y)));
							Float shore_feather = smoothstep(0.0f, 0.14f, depth_w) * edge_in;
							Float turb = max(vol.ext_p0.w, 0.25f);
							Float rip_amp = max(vol.p1_p2_p3_pad.x, 0.35f);

							// Animated water waves + concentric raindrop ripples!
							Float w1 = sin(wp.x * 6.2f + t_sec * 1.9f) * cos(wp.z * 5.8f - t_sec * 1.5f);
							Float w2 = sin((wp.x - wp.z) * 11.5f + t_sec * 2.7f) * 0.45f;
							Float2 wn_xz = make_float2(w1 * 0.032f + w2 * 0.022f, -w1 * 0.028f + w2 * 0.024f) * rip_amp;

							// Concentric raindrop & wading ripples
							Float rip_rate = 0.25f + rain * 1.25f;
							Float2 rc = floor(wp.xz() * 2.4f);
							Float2 rf = fract(wp.xz() * 2.4f) - 0.5f;
							Float r_ph = fract(t_sec * 1.15f + mat_lib::hash31_f(make_float3(rc.x, 2.0f, rc.y)));
							Float r_d = length(rf);
							Float r_wave = sin((r_d - r_ph * 0.48f) * 34.0f) * exp(-abs(r_d - r_ph * 0.48f) * 12.0f) * (1.0f - r_ph);
							wn_xz += (rf / max(r_d, 1e-3f)) * (r_wave * 0.14f * rip_rate);

							Float3 wn = normalize(make_float3(wn_xz.x, 1.0f, wn_xz.y));
							Float3 v_dir = -rd;
							Float NdotV = clamp(dot(wn, v_dir), 0.0f, 1.0f);
							Float fres = 0.025f + 0.975f * pow(1.0f - NdotV, 5.0f);

							// Underwater refraction + Beer-Lambert depth absorption & murky/kiln tint!
							Float2 refr_uv = uv + wn_xz * (0.018f * clamp(depth_w, 0.0f, 1.0f));
							Float3 under_col = sample_lit_bilinear(refr_uv);
							Float3 absorb = exp(-make_float3(1.65f, 1.15f, 0.95f) * (depth_w * turb * 1.8f));
							Float3 water_tint = vol.aux_col_pad.xyz();
							Float3 body_col = under_col * absorb + water_tint * (1.0f - absorb) * (0.35f + 0.65f * eu.sky_zen_amb.w);

							// Sky + Sun + Local Firelight Fresnel reflection on water!
							Float3 Rw = reflect(rd, wn);
							Float3 refl_col = eval_sky_and_starsea(Rw, t_sec, eu) * 0.92f;
							Float sun_sp = pow(clamp(dot(Rw, key_dir), 0.0f, 1.0f), 140.0f);
							refl_col += key_rad * (sun_sp * 1.6f);

							// Local firelight shimmer reflected in water!
							UInt lcnt = min(eu.counts_flags.x, 16u);
							$for (li, lcnt) {
								Var<HFGpuLightDesc> lg = lights.read(li);
								Float3 to_l = lg.pos_radius.xyz() - wp;
								Float d2 = dot(to_l, to_l);
								Float lr = lg.pos_radius.w;
								$if (d2 < lr * lr) {
									Float3 ld = normalize(to_l);
									Float lsp = pow(clamp(dot(Rw, ld), 0.0f, 1.0f), 52.0f);
									refl_col += lg.col_intensity.xyz() * (lg.col_intensity.w * lsp / (d2 + 0.8f));
								};
							};

							Float3 water_final = lerp(body_col, refl_col, clamp(fres * 1.15f, 0.04f, 0.92f));
							col = lerp(col, water_final, shore_feather);
							t_scene = tw;
						};
					};
				};
			}
			$elif (vtype == uint(HF_ENV_VOL_GLASS_CONDUIT)) {
				// Vertical transparent Glass Conduit (paint-siphoning tube) or Cleanroom Incubation Glass Dome!
				// pos = bottom center A, ext = top center B, param0 = outer_radius, param1 = inner_fluid_radius,
				// param2 = fluid_mode (0 = swirling 5-color paint column, 1 = clear cleanroom pod, 2 = glowing green pod), param3 = flow_speed
				Float3 pA = vol.pos_type.xyz();
				Float3 pB = vol.ext_p0.xyz();
				Float r_out = max(vol.ext_p0.w, 0.12f);
				Float r_in = clamp(vol.p1_p2_p3_pad.x, 0.0f, r_out * 0.88f);
				Float f_mode = vol.p1_p2_p3_pad.y;
				Float f_spd = vol.p1_p2_p3_pad.z;

				// Ray vs finite vertical cylinder centered at pA.xz, y in [pA.y, pB.y] + optional dome cap for cleanroom pod!
				Float2 oc = ro.xz() - pA.xz();
				Float2 rdxz = rd.xz();
				Float a_c = dot(rdxz, rdxz);
				Float b_c = dot(oc, rdxz);
				Float c_c = dot(oc, oc) - r_out * r_out;
				Float disc = b_c * b_c - a_c * c_c;
				Bool hit_glass = def(false);
				Float t_glass = def(t_scene);
				Float3 gp = def(make_float3(0.0f));
				Float3 gn = def(make_float3(0.0f, 1.0f, 0.0f));
				$if (a_c > 1e-6f & disc > 0.0f) {
					Float sq = sqrt(disc);
					Float tg0 = (-b_c - sq) / a_c;
					Float y0 = ro.y + rd.y * tg0;
					$if (tg0 > 0.05f & tg0 < t_glass & y0 >= pA.y & y0 <= pB.y) {
						hit_glass = true;
						t_glass = tg0;
						gp = ro + rd * tg0;
						gn = normalize(make_float3(gp.x - pA.x, 0.0f, gp.z - pA.z));
					};
				};
				// Hemispherical glass bell-jar dome cap for Cleanroom Incubation Pod (f_mode >= 0.5)
				$if (f_mode >= 0.5f) {
					Float3 dc = make_float3(pA.x, pB.y, pA.z);
					Float3 doc = ro - dc;
					Float db = dot(doc, rd);
					Float dd = db * db - (dot(doc, doc) - r_out * r_out);
					$if (dd > 0.0f) {
						Float td = -db - sqrt(dd);
						Float3 dp = ro + rd * td;
						$if (td > 0.05f & td < t_glass & dp.y >= pB.y) {
							hit_glass = true;
							t_glass = td;
							gp = dp;
							gn = normalize(dp - dc);
						};
					};
				};
				$if (hit_glass) {
					Float tg0 = t_glass;
					{
						Float ang = atan2(gn.z, gn.x);

						// Raindrop sliding streaks & snow frost rim distortion on outer glass wall!
						Float rain_dist = 0.0f;
						$if (rain > 0.05f) {
							Float st = sin(ang * 22.0f) * smoothstep(0.42f, 0.92f, mat_lib::noise3_f(make_float3(ang * 5.0f, gp.y * 4.5f + t_sec * 1.8f, 1.3f)));
							rain_dist = st * rain * 0.12f;
							gn = normalize(gn + make_float3(-gn.z * rain_dist, 0.0f, gn.x * rain_dist));
						};
						Float frost_edge = snow * (0.28f + 0.72f * pow(1.0f - abs(dot(gn, -rd)), 1.6f));

						Float NdotV = clamp(dot(gn, -rd), 0.0f, 1.0f);
						Float fres = 0.05f + 0.95f * pow(1.0f - NdotV, 4.2f);
						Float rim_thick = smoothstep(0.45f, 0.05f, NdotV);

						// Refract underlying opaque scene (exact Snell's law: plants inside pod, bricks behind tube!)
						Float eta_g = 0.78f;
						Float ni_g = dot(gn, rd);
						Float kr_g = 1.0f - eta_g * eta_g * (1.0f - ni_g * ni_g);
						Float3 refr_r = eta_g * rd - (eta_g * ni_g + sqrt(max(kr_g, 0.0f))) * gn;
						Float refr_amp = ite(gp.y > pB.y, 0.008f, 0.020f);
						Float2 refr_off = make_float2(dot(refr_r, u.cam_right_aspect.xyz()), -dot(refr_r, u.cam_up_tmax.xyz())) * (refr_amp + frost_edge * 0.014f);
						Float3 bg_refr = sample_lit_bilinear(uv + refr_off);
						// When refracting through glass against sky (depth<=0 -> lit_hdr==0), sample procedural sky/starsea!
						Float refr_depth = in_depth.read(px).x;
						$if (refr_depth <= 0.0f) {
							bg_refr = max(bg_refr, eval_sky_and_starsea(normalize(rd + refr_r * 0.12f), t_sec, eu));
						};
						// Subtle cyan-white borosilicate glass absorption + rim highlight
						Float3 glass_col = bg_refr * lerp(make_float3(0.92f, 0.97f, 1.00f), make_float3(0.78f, 0.90f, 0.96f), rim_thick * 0.58f);

						// If Paint-Siphoning Conduit (f_mode < 0.5 & r_in > 0.02), intersect inner swirling 5-color paint column!
						$if (f_mode < 0.5f & r_in > 0.02f) {
							Float ci = dot(oc, oc) - r_in * r_in;
							Float di = b_c * b_c - a_c * ci;
							$if (di > 0.0f) {
								Float ti = (-b_c - sqrt(di)) / a_c;
								Float yi = ro.y + rd.y * ti;
								$if (ti > 0.05f & ti < t_scene & yi >= pA.y & yi <= pB.y) {
									Float3 ip = ro + rd * ti;
									Float3 inor = normalize(make_float3(ip.x - pA.x, 0.0f, ip.z - pA.z));
									Float iang = atan2(inor.z, inor.x);
									// Scrolling swirling 5-color vibrant glossy paint core (crimson/gold/cobalt/emerald/violet)!
									Float swirl = ip.y * 3.8f - t_sec * (1.85f * f_spd) + iang * 1.6f +
											sin(ip.y * 7.0f + iang * 3.0f - t_sec * 2.4f) * 0.55f;
									Float sw = fract(swirl * 0.18f);
									Float3 p_c0 = make_float3(0.92f, 0.08f, 0.12f); // Crimson
									Float3 p_c1 = make_float3(0.96f, 0.64f, 0.04f); // Gold
									Float3 p_c2 = make_float3(0.06f, 0.34f, 0.92f); // Cobalt
									Float3 p_c3 = make_float3(0.10f, 0.82f, 0.38f); // Emerald
									Float3 p_c4 = make_float3(0.74f, 0.14f, 0.86f); // Magenta
									Float3 paint5 = ite(sw < 0.2f, lerp(p_c0, p_c1, sw * 5.0f),
											ite(sw < 0.4f, lerp(p_c1, p_c2, (sw - 0.2f) * 5.0f),
													ite(sw < 0.6f, lerp(p_c2, p_c3, (sw - 0.4f) * 5.0f),
															ite(sw < 0.8f, lerp(p_c3, p_c4, (sw - 0.6f) * 5.0f), lerp(p_c4, p_c0, (sw - 0.8f) * 5.0f)))));
									Float i_ndotl = 0.45f + 0.55f * clamp(dot(inor, key_dir), 0.0f, 1.0f);
									// Night-time strong self-illuminating anchor glow!
									Float night_boost = 0.65f + eu.fog_h_sil_gr_st.w * 1.15f;
									Float3 core_lit = paint5 * (i_ndotl * 1.15f + night_boost);
									glass_col = lerp(glass_col, core_lit, 0.86f);
								};
							};
						};

						// Glass outer Fresnel cold-white reflection + crisp vertical specular streak + frost scatter
						Float3 Rg = reflect(rd, gn);
						Float3 env_g = eval_sky_and_starsea(Rg, t_sec, eu) * 1.05f;
						Float sp_g = pow(clamp(dot(Rg, key_dir), 0.0f, 1.0f), 180.0f);
						Float3 spec_g = key_rad * (sp_g * 2.2f) + make_float3(0.78f, 0.88f, 0.96f) * (rim_thick * 0.32f);
						glass_col = lerp(glass_col, env_g, clamp(fres * 0.78f, 0.06f, 0.86f)) + spec_g;
						glass_col = lerp(glass_col, make_float3(0.78f, 0.85f, 0.92f) * (0.45f + 0.55f * eu.sky_zen_amb.w), frost_edge * 0.55f);

						// Subtle metallic flange rings at top & bottom of glass conduit/pod
						Float flange = smoothstep(0.055f, 0.015f, min(abs(gp.y - pA.y), abs(gp.y - pB.y)));
						glass_col = lerp(glass_col, make_float3(0.32f, 0.34f, 0.36f) * (0.45f + 0.55f * clamp(dot(gn, key_dir), 0.0f, 1.0f)), flange * 0.85f);

						col = glass_col;
						t_scene = tg0;
					};
				};
			};
		};

		// 2. Height Exponential Fog with Wave 1 Near-Clear Protection Band (fog_start_dist) & 55-160m Silhouette Preservation!
		Float fog_dens = eu.fog_col_dens.w;
		$if (t_hit > 0.0f & fog_dens > 1e-5f) {
			Float fog_start = max(eu.wave1_fog_vfx.x, 0.0f);
			Float t_fog = max(t_scene - fog_start, 0.0f);
			$if (t_fog > 0.001f) {
				Float3 hit_p = ro + rd * t_scene;
				Float h_fall = max(eu.fog_h_sil_gr_st.x, 0.01f);
				Float h_avg = max(0.5f * (ro.y + hit_p.y), -2.0f);
				Float h_fac = exp(-max(h_avg, 0.0f) * h_fall);
				Float opt_d = t_fog * fog_dens * (0.42f + 0.58f * h_fac);
				Float fog_t = 1.0f - exp(-opt_d * (1.0f + opt_d * 0.16f));
				// Preserve 55-160m far landmark silhouettes (Babel Tower / Steam Factory) so they stay bold & legible!
				Float max_fog = 1.0f - clamp(eu.fog_h_sil_gr_st.y, 0.08f, 0.85f) * smoothstep(32.0f, 95.0f, t_scene);
				fog_t = clamp(fog_t, 0.0f, max_fog);
				Float3 fog_c = lerp(eu.fog_col_dens.xyz(), sky_bg, smoothstep(45.0f, 145.0f, t_scene) * 0.45f);
				col = lerp(col, fog_c, fog_t);
			};
		};

		// 2B. Wave 1 Living 3D GPU Kintsugi Energy Arcs (drooping catenary curve + spiraling filigree strands + depth occlusion!)
		UInt arc_cnt = min(as<uint>(eu.wave1_fog_vfx.y), kMaxVfxArcs);
		$if (arc_cnt > 0u) {
			$for (ai, arc_cnt) {
				Var<HFGpuVfxArc> arc = vfx_arcs_in.read(ai);
				Float3 ap0 = arc.p0_sag.xyz();
				Float3 ap1 = arc.p1_rad.xyz();
				Float sag = arc.p0_sag.w;
				Float rad = max(arc.p1_rad.w, 0.018f);
				Float inten = arc.core_int.w;
				Float fspd = arc.halo_spd.w;
				UInt aflags = as<uint>(arc.ground_flags.y);
				Bool is_fiery = (aflags & 1u) != 0u;
				Float3 mid_c = (ap0 + ap1) * 0.5f - make_float3(0.0f, sag * 2.0f, 0.0f);

				// Evaluate closest ray distance across 10 Bezier catenary segments (with true 3D depth test vs t_scene!)
				Float best_d = def(1e5f);
				Float best_u = def(0.5f);
				Float best_t_ray = def(1e5f);
				Float3 best_off = def(make_float3(0.0f));
				Float3 seg_prev = ap0;
				$for (si, 10u) {
					Float u1 = cast<float>(si + 1u) * 0.1f;
					Float om = 1.0f - u1;
					Float3 seg_next = (om * om) * ap0 + (2.0f * om * u1) * mid_c + (u1 * u1) * ap1;
					Float3 seg_v = seg_next - seg_prev;
					Float3 w0 = ro - seg_prev;
					Float a_d = dot(rd, rd);
					Float b_d = dot(rd, seg_v);
					Float c_d = dot(seg_v, seg_v);
					Float d_d = dot(rd, w0);
					Float e_d = dot(seg_v, w0);
					Float denom = max(a_d * c_d - b_d * b_d, 1e-5f);
					Float s_c = clamp((a_d * e_d - b_d * d_d) / denom, 0.0f, 1.0f);
					Float t_r = max((b_d * s_c - d_d) / max(a_d, 1e-5f), 0.05f);
					Float3 pt_ray = ro + rd * t_r;
					Float3 pt_seg = seg_prev + seg_v * s_c;
					Float3 diff = pt_ray - pt_seg;
					Float dist_s = length(diff);
					$if (dist_s < best_d & t_r < t_scene + 0.18f) {
						best_d = dist_s;
						best_u = (cast<float>(si) + s_c) * 0.1f;
						best_t_ray = t_r;
						best_off = diff;
					};
					seg_prev = seg_next;
				};

				$if (best_d < rad * 7.5f & best_t_ray < t_scene + 0.18f) {
					// Delicate living Kintsugi golden silk ribbon + twin spiraling filigree sub-strands (Concept 10b!)
					Float end_taper = smoothstep(0.0f, 0.08f, best_u) * smoothstep(1.0f, 0.92f, best_u);
					Float pulse = 0.80f + 0.20f * sin(best_u * 14.0f - t_sec * fspd);
					Float spark_bead = pow(0.5f + 0.5f * sin(best_u * 28.0f - t_sec * (fspd * 1.9f)), 7.0f);

					// Organic shimmering S-wave + twin twisting golden silk filigree strands
					Float twist_ph = best_u * 22.0f - t_sec * (fspd * 1.25f);
					Float env_w = 0.35f + 0.65f * sin(best_u * 3.14159f);
					Float3 strand_off = make_float3(cos(twist_ph), sin(twist_ph) * 0.85f, sin(twist_ph * 0.73f)) * (rad * 2.15f * env_w);
					Float d_strand1 = length(best_off - strand_off);
					Float d_strand2 = length(best_off + strand_off * 0.82f);

					Float core_glow = exp(-(best_d * best_d) / max(rad * rad * 0.22f, 1e-5f));
					Float strand_glow = (exp(-(d_strand1 * d_strand1) / max(rad * rad * 0.14f, 1e-5f)) +
												exp(-(d_strand2 * d_strand2) / max(rad * rad * 0.14f, 1e-5f))) * 0.72f;
					Float halo_glow = exp(-best_d / max(rad * 2.15f, 1e-4f)) * 0.32f;

					Float3 c_core = arc.core_int.xyz();
					Float3 c_halo = arc.halo_spd.xyz();
					Float fiery_boost = ite(is_fiery, 1.32f, 1.0f);
					Float3 arc_rgb = (c_core * (core_glow * (1.15f + spark_bead * 0.80f)) +
											 c_halo * (strand_glow * 1.10f + halo_glow * 0.82f)) *
							(inten * pulse * fiery_boost * (0.35f + 0.65f * end_taper));
					col += arc_rgb;
				};
			};
		};

		// 3. Smooth Bilinear Upsample of Quarter-Res Volumetrics (God-Rays + Water-Fire Steam!)
		UInt2 q_res = max(res >> 2u, make_uint2(1u));
		Float2 qf = clamp(uv * make_float2(q_res) - 0.5f, make_float2(0.0f), make_float2(q_res) - 1.001f);
		Int2 qi0 = make_int2(floor(qf));
		Int2 qi1 = min(qi0 + 1, make_int2(q_res) - 1);
		UInt2 qu0 = make_uint2(qi0);
		UInt2 qu1 = make_uint2(qi1);
		Float2 qfr = fract(qf);
		Float4 v00 = in_vol_qtr.read(make_uint2(qu0.x, qu0.y));
		Float4 v10 = in_vol_qtr.read(make_uint2(qu1.x, qu0.y));
		Float4 v01 = in_vol_qtr.read(make_uint2(qu0.x, qu1.y));
		Float4 v11 = in_vol_qtr.read(make_uint2(qu1.x, qu1.y));
		Float4 vol_s = lerp(lerp(v00, v10, qfr.x), lerp(v01, v11, qfr.x), qfr.y);
		col = col * (1.0f - vol_s.w * 0.55f) + vol_s.xyz();

		// 4. Depth-aware 3-Layer Rain Streaks + Exposed Wet Ground Splash Ripples
		$if (rain > 0.05f) {
			Float wind_x = eu.wind_csea_str.x * 0.16f + 0.11f;
			Float rain_acc = def(0.0f);
			Float scene_d = ite(t_hit > 0.0f, t_scene, 140.0f);
			$for (rl, 3u) {
				Float layer_d = ite(rl == 0u, 5.5f, ite(rl == 1u, 14.0f, 30.0f));
				Float depth_vis = smoothstep(layer_d * 0.55f, layer_d * 1.15f, scene_d);
				Float sc = ite(rl == 0u, 22.0f, ite(rl == 1u, 42.0f, 72.0f));
				Float spd = ite(rl == 0u, 3.8f, ite(rl == 1u, 2.7f, 1.9f));
				Float2 ruv = make_float2((uv.x + uv.y * wind_x) * sc * u.cam_right_aspect.w, uv.y * (sc * 0.16f) - t_sec * spd);
				Float2 cid = floor(ruv);
				Float2 cf = fract(ruv);
				Float h = mat_lib::hash31_f(make_float3(cid.x, cid.y, cast<float>(rl) * 13.7f));
				Float x_line = 1.0f - smoothstep(0.0f, 0.045f, abs(cf.x - (0.2f + 0.6f * h)));
				Float y_fade = smoothstep(0.0f, 0.22f, cf.y) * smoothstep(1.0f, 0.30f, cf.y);
				Float w_l = ite(rl == 0u, 0.42f, ite(rl == 1u, 0.28f, 0.16f));
				rain_acc += x_line * y_fade * smoothstep(0.62f, 0.97f, h) * w_l * depth_vis;
			};
			Float3 rain_col = lerp(eu.sky_hor_ao.xyz(), make_float3(0.75f, 0.84f, 0.92f), 0.50f);
			col += rain_col * (rain_acc * rain * 0.32f);

			// Wave 1 Dry/Sheltered Zero-Ripple Gate: ripples ONLY on exposed flat wet mud (0.0% on dry brick/ledges/baked crust/shelter!)
			$if (t_hit > 0.0f & t_scene < 28.0f) {
				UInt p_mat_r = in_mat_id.read(px).x;
				UInt mat_r = p_mat_r & 0xFFu;
				Float4 g3a_r = in_gbuf3a.read(px);
				Float4 g3b_r = in_gbuf3b.read(px);
				Float3 g1_nor = in_normal_curv.read(px).xyz();
				// Strict wet exposed mud mask (excludes dry ledges, red brick, baked crust dry_crack>=0.22, hot cores, and sheltered roofs/brims!)
				Bool is_mud_floor = (mat_r == uint(HF_AMAT_WASTELAND_EARTH));
				Float wet_gate = smoothstep(0.48f, 0.78f, g3a_r.x) *
						(1.0f - smoothstep(0.14f, 0.30f, g3a_r.w)) *
						(1.0f - smoothstep(0.62f, 0.76f, g3a_r.y)) *
						(1.0f - smoothstep(0.18f, 0.45f, g3b_r.z)) *
						smoothstep(0.84f, 0.96f, g1_nor.y) *
						smoothstep(28.0f, 9.0f, t_scene);
				$if (is_mud_floor & wet_gate > 0.02f) {
					Float3 hit_p = ro + rd * t_scene;
					// Two non-aligned rotated octaves of delicate, sparse raindrop rings (never cartoony grid polka-dots!)
					auto eval_ripple_layer = [&](Float2 p_xz, Float freq, Float speed, Float seed_z) {
						Float2 rp = p_xz * freq;
						Float2 rc = floor(rp);
						Float2 rf = fract(rp) - 0.5f;
						Float rh = mat_lib::hash31_f(make_float3(rc.x, rc.y, seed_z));
						Float rh2 = fract(rh * 13.37f);
						Float ph = fract(t_sec * (speed + 0.45f * rh) + rh);
						Float r_dist = length(rf - (make_float2(rh, rh2) - 0.5f) * 0.56f);
						Float max_r = 0.22f + 0.20f * rh2;
						Float ring_w = smoothstep(0.028f, 0.0f, abs(r_dist - ph * max_r));
						Float life = (1.0f - ph) * (1.0f - ph) * smoothstep(0.0f, 0.10f, ph);
						// Sparse occurrence so ripples feel calm & poetic (concept 10b / Art Law 3!)
						Float sparse = smoothstep(0.56f, 0.86f, rh2);
						return ring_w * life * sparse;
					};
					Float2 rot_xz = make_float2(hit_p.x * 0.80f - hit_p.z * 0.60f, hit_p.x * 0.60f + hit_p.z * 0.80f);
					Float r1 = eval_ripple_layer(hit_p.xz(), 1.15f, 1.05f, 17.3f);
					Float r2 = eval_ripple_layer(rot_xz + make_float2(3.7f, -2.1f), 1.75f, 1.35f, 41.9f) * 0.72f;
					Float3 rip_tint = lerp(eu.sky_hor_ao.xyz() * 1.35f, make_float3(0.42f, 0.52f, 0.64f), 0.5f);
					col += rip_tint * ((r1 + r2) * wet_gate * rain * 0.085f);
				};
			};
		};

		// 5. GPU Procedural Falling Snowflakes (2 soft depth layers!)
		$if (snow > 0.05f) {
			Float snow_acc = def(0.0f);
			$for (sl, 2u) {
				Float sc = ite(sl == 0u, 22.0f, 40.0f);
				Float spd = ite(sl == 0u, 0.52f, 0.34f);
				Float sway = sin(uv.y * 6.0f + t_sec * 1.4f + cast<float>(sl) * 2.0f) * 0.18f;
				Float2 suv = make_float2((uv.x + sway * 0.08f) * sc * u.cam_right_aspect.w, uv.y * sc - t_sec * spd);
				Float2 cid = floor(suv);
				Float2 cf = fract(suv) - 0.5f;
				Float3 h = mat_lib::hash33_f(make_float3(cid.x, cid.y, cast<float>(sl) * 9.3f));
				Float d_fl = length(cf - (h.xy() - 0.5f) * 0.55f);
				Float dot_s = smoothstep(0.16f, 0.04f, d_fl) * smoothstep(0.45f, 0.95f, h.z);
				snow_acc += dot_s * ite(sl == 0u, 0.58f, 0.36f);
			};
			col += make_float3(0.84f, 0.90f, 0.96f) * (snow_acc * snow * 0.42f);
		};

		// Live A/B Split-Screen Divider Line (Legacy Scalar Left | PhaseTree Multiphase Right)
		Float sx_div = ptu.split_params.x;
		$if (sx_div > 0.01f & abs(uv.x - sx_div) * f_res.x < 1.6f) {
			col = make_float3(2.2f, 1.75f, 0.45f);
		};

		out_lit_atmo.write(px, make_float4(max(col, make_float3(0.0f)), lit_ao.w));
	};

	// ========================================================================
	// Diagnostic 1-Pixel Surface & Unified Env State Probe (for TS-04 Gates)
	// ========================================================================
	Kernel1D k_sample_surface = [&](BufferVar<HFGpuDynamicInstance> scene_insts,
										BufferUInt inst_id_to_idx,
										BufferVar<HFGpuInstanceDeform> deform_buf,
										BufferVar<HFGpuMaterialDesc> mat_buf,
										BufferVar<HFGpuEnvVolume> env_vols,
										ImageFloat in_depth,
										ImageUInt in_entity,
										ImageFloat in_normal_curv,
										ImageFloat in_local_pos,
										ImageUInt in_mat_id,
										ImageFloat in_gbuf3a,
										ImageFloat in_gbuf3b,
										ImageFloat in_final_output,
										BufferUInt out_buf,
										UInt target_x,
										UInt target_y,
										Var<HFSpike2Uniforms> u,
										Var<HFGpuEnvLightingUniforms> eu) noexcept {
		set_block_size(32u);
		$if (dispatch_id().x == 0u) {
			UInt2 px = make_uint2(target_x, target_y);
			Float t_hit = in_depth.read(px).x;
			UInt ent = in_entity.read(px).x;
			Float4 nc = in_normal_curv.read(px);
			Float4 lp_s = in_local_pos.read(px);
			UInt mat_p = in_mat_id.read(px).x;
			Float4 g3a = in_gbuf3a.read(px);
			Float4 g3b = in_gbuf3b.read(px);
			Float4 rgb = in_final_output.read(px);

			Float2 f_res = make_float2(cast<float>(u.view_screen.y), cast<float>(u.view_screen.z));
			Float2 uv = (make_float2(px) + 0.5f) / max(f_res, make_float2(1.0f));
			Float2 ndc = make_float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
			ndc.x *= u.cam_right_aspect.w;
			Float3 ro = u.cam_ro_focal.xyz();
			Float3 rd = normalize(ndc.x * u.cam_right_aspect.xyz() + ndc.y * u.cam_up_tmax.xyz() + u.cam_ro_focal.w * u.cam_fwd_time.xyz());
			Float3 wp = ro + rd * max(t_hit, 0.0f);

			Float eff_wet = def(0.0f);
			Float eff_therm = def(0.5f);
			Float eff_snow = def(0.0f);
			Float eff_scorch = def(0.0f);
			Float eff_shelt = def(0.0f);
			UInt eff_pore = def(0u);

			$if (t_hit > 0.0f) {
				UInt mat_id = mat_p & 0xFFu;
				UInt pal_idx = (mat_p >> 20u) & 0xFFu;
				Bool is_dyn = ((mat_p >> 28u) & 8u) != 0u;
				Float3 fwd_r0 = def(make_float3(1.0f, 0.0f, 0.0f));
				Float3 fwd_r1 = def(make_float3(0.0f, 1.0f, 0.0f));
				Float3 fwd_r2 = def(make_float3(0.0f, 0.0f, 1.0f));
				UInt eid = ent & 0xFFFFFu;
				$if (is_dyn & eid > 0u & eid < kMaxDynamicInstances) {
					UInt sidx = inst_id_to_idx.read(eid);
					$if (sidx < kMaxDynamicInstances) {
						Var<HFGpuDynamicInstance> inst = scene_insts.read(sidx);
						fwd_r0 = inst.fwd_row0.xyz();
						fwd_r1 = inst.fwd_row1.xyz();
						fwd_r2 = inst.fwd_row2.xyz();
					};
				};
				UInt ld_flags = as<uint>(eu.lookdev_pcov_pal_lt_sm.w);
				Bool ld_on = (ld_flags & 1u) != 0u;
				Bool sm_12 = (ld_flags & 2u) != 0u;
				Float dry_in = clamp(max(g3a.w, ite(ld_on, eu.lookdev_wet_dry_sh_kg.y, 0.0f)), 0.0f, 1.0f);
				Float shell_in = clamp(min(g3b.y, ite(ld_on, eu.lookdev_wet_dry_sh_kg.z, 1.0f)), 0.0f, 1.0f);
				Float kg = def(ite(ld_on, eu.lookdev_wet_dry_sh_kg.w, 0.22f));
				Float kw = def(-2.0f);
				Float efp = def(-1.0f);
				Float etime = def(u.cam_fwd_time.w);
				Float4 ck0 = def(make_float4(0.0f));
				Float4 ck1 = def(make_float4(0.0f));
				UInt ck_cnt = def(0u);
				Float fr = def(0.0f);
				$if (is_dyn & eid > 0u & eid < kMaxDeformEntities) {
					Var<HFGpuInstanceDeform> df = deform_buf.read(eid);
					UInt dflags = as<uint>(df.deform1.w);
					Bool is12 = (dflags & kDeformFlag12Fps) != 0u;
					efp = ite(is12, cast<float>((dflags >> 24u) & 0xFFu), 0.0f);
					etime = ite(is12, df.anim0.w, u.cam_fwd_time.w);
					kg = max(df.deform1.x, ite(ld_on, eu.lookdev_wet_dry_sh_kg.w, 0.0f));
					kw = df.deform1.y;
					ck0 = df.crack0;
					ck1 = df.crack1;
					ck_cnt = dflags & 0xFFu;
					fr = df.coat_state.w;
				};

				mat_lib::HFSurfaceBRDF surf = mat_lib::evaluate_material_brdf(
						mat_id, wp, lp_s.xyz(), normalize(nc.xyz()), nc.w, is_dyn,
						fwd_r0, fwd_r1, fwd_r2, etime,
						dry_in, shell_in, kg, g3a.y, sm_12, mat_buf,
						efp, kw, ck0, ck1, ck_cnt, fr);
				mat_lib::apply_env_material_modifier(
						wp, normalize(nc.xyz()), -rd, etime,
						g3a, g3b, pal_idx, env_vols, eu, surf);

				eff_wet = surf.eff_wetness;
				eff_therm = surf.eff_thermal;
				eff_snow = surf.eff_snow;
				eff_scorch = surf.eff_scorch;
				eff_shelt = surf.eff_shelter;
				eff_pore = ite(surf.porosity > 0.5f, 1u, 0u);
			};

			out_buf.write(0u, ite(t_hit > 0.0f, 1u, 0u));
			out_buf.write(1u, as<uint>(t_hit));
			out_buf.write(2u, as<uint>(wp.x));
			out_buf.write(3u, as<uint>(wp.y));
			out_buf.write(4u, as<uint>(wp.z));
			out_buf.write(5u, as<uint>(lp_s.x));
			out_buf.write(6u, as<uint>(lp_s.y));
			out_buf.write(7u, as<uint>(lp_s.z));
			out_buf.write(8u, as<uint>(nc.x));
			out_buf.write(9u, as<uint>(nc.y));
			out_buf.write(10u, as<uint>(nc.z));
			out_buf.write(11u, ent);
			out_buf.write(12u, mat_p);
			out_buf.write(13u, eff_pore);
			out_buf.write(14u, as<uint>(eff_wet));
			out_buf.write(15u, as<uint>(eff_therm));
			out_buf.write(16u, as<uint>(eff_snow));
			out_buf.write(17u, as<uint>(eff_scorch));
			out_buf.write(18u, as<uint>(eff_shelt));
			out_buf.write(19u, as<uint>(rgb.x));
			out_buf.write(20u, as<uint>(rgb.y));
			out_buf.write(21u, as<uint>(rgb.z));
		};
	};

	impl->sh_cull_lights_tiles.emplace(p_device.compile(k_cull_lights_tiles));
	impl->sh_half_shadow_ao.emplace(p_device.compile(k_half_shadow_ao));
	impl->sh_half_shadow_ao_pt.emplace(p_device.compile(k_half_shadow_ao_pt));
	impl->sh_deferred_pbr.emplace(p_device.compile(k_deferred_pbr));
	impl->sh_volumetric_quarter.emplace(p_device.compile(k_volumetric_quarter));
	impl->sh_transparent_atmo.emplace(p_device.compile(k_transparent_atmo));
	impl->sh_sample_surface.emplace(p_device.compile(k_sample_surface));

	auto t1 = Clock::now();
	impl->compile_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
	if (r_compile_ms) {
		*r_compile_ms = impl->compile_ms;
	}
	impl->ready = true;
	return true;
}

bool HFLightingAtmosphere::ensure_screen_targets(Device &p_device, uint32_t p_width, uint32_t p_height) {
	if (!impl || !impl->ready) {
		return false;
	}
	p_width = std::max(p_width, 64u);
	p_height = std::max(p_height, 64u);
	uint32_t hw = std::max((p_width + 1u) >> 1u, 32u);
	uint32_t hh = std::max((p_height + 1u) >> 1u, 32u);
	uint32_t qw = std::max((p_width + 3u) >> 2u, 16u);
	uint32_t qh = std::max((p_height + 3u) >> 2u, 16u);
	if (impl->screen_w == p_width && impl->screen_h == p_height && impl->half_shadow_ao && impl->volumetric_quarter) {
		return true;
	}
	impl->half_shadow_ao = p_device.create_image<float>(PixelStorage::HALF4, hw, hh);
	impl->volumetric_quarter = p_device.create_image<float>(PixelStorage::HALF4, qw, qh);
	impl->screen_w = p_width;
	impl->screen_h = p_height;
	impl->half_w = hw;
	impl->half_h = hh;
	impl->qtr_w = qw;
	impl->qtr_h = qh;
	return true;
}

void HFLightingAtmosphere::set_material_desc(uint32_t p_mat_id, const HFMaterialDescPod &p_desc) {
	if (!impl || p_mat_id >= kMaxMaterials) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->state_mtx);
	impl->host_materials[p_mat_id] = p_desc;
	impl->materials_dirty = true;
}

void HFLightingAtmosphere::reset_materials() {
	if (!impl) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->state_mtx);
	impl->host_materials = make_default_material_library();
	impl->materials_dirty = true;
}

void HFLightingAtmosphere::set_craft_tint(uint32_t p_tint_id, const HFCraftTintDescPod &p_desc) {
	if (!impl || p_tint_id >= kMaxCraftTints) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->state_mtx);
	impl->host_tints[p_tint_id] = p_desc;
	impl->tints_dirty = true;
}

void HFLightingAtmosphere::reset_craft_tints() {
	if (!impl) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->state_mtx);
	for (uint32_t i = 0u; i < kMaxCraftTints; ++i) {
		impl->host_tints[i] = HFCraftTintDescPod();
	}
	impl->tints_dirty = true;
}

void HFLightingAtmosphere::set_vfx_arcs(const std::vector<HFVfxArcPod> &p_arcs) {
	if (!impl) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->state_mtx);
	impl->host_vfx_arcs = p_arcs;
	if (impl->host_vfx_arcs.size() > kMaxVfxArcs) {
		impl->host_vfx_arcs.resize(kMaxVfxArcs);
	}
	impl->vfx_arcs_dirty = true;
}

void HFLightingAtmosphere::clear_vfx_arcs() {
	if (!impl) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->state_mtx);
	impl->host_vfx_arcs.clear();
	impl->vfx_arcs_dirty = true;
}

void HFLightingAtmosphere::set_lights(const std::vector<HFLightDescPod> &p_lights) {
	if (!impl) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->state_mtx);
	impl->host_lights = p_lights;
	if (impl->host_lights.size() > kMaxLocalLights) {
		impl->host_lights.resize(kMaxLocalLights);
	}
}

void HFLightingAtmosphere::set_env_volumes(const std::vector<HFLocalEnvVolumePod> &p_volumes) {
	if (!impl) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->state_mtx);
	impl->host_env_vols = p_volumes;
	if (impl->host_env_vols.size() > kMaxLocalEnvVolumes) {
		impl->host_env_vols.resize(kMaxLocalEnvVolumes);
	}
	impl->env_vols_dirty = true;
}

void HFLightingAtmosphere::set_auto_env_volumes(const std::vector<HFLocalEnvVolumePod> &p_auto_volumes) {
	if (!impl) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->state_mtx);
	impl->host_auto_env_vols = p_auto_volumes;
	impl->env_vols_dirty = true;
}

bool HFLightingAtmosphere::has_fire_volume_near(float p_x, float p_y, float p_z, float p_radius) const {
	if (!impl) {
		return false;
	}
	std::lock_guard<std::mutex> lock(impl->state_mtx);
	auto check_list = [&](const std::vector<HFLocalEnvVolumePod> &vols) {
		for (const HFLocalEnvVolumePod &v : vols) {
			if (v.type == HF_ENV_VOL_FIRE_HEAT && v.param0 > 0.1f) {
				float dx = v.pos[0] - p_x;
				float dy = v.pos[1] - p_y;
				float dz = v.pos[2] - p_z;
				float r = v.extents[0] + p_radius;
				if (dx * dx + dy * dy + dz * dz <= r * r) {
					return true;
				}
			}
		}
		return false;
	};
	return check_list(impl->host_env_vols) || check_list(impl->host_auto_env_vols);
}

void HFLightingAtmosphere::set_global_env_state(const HFGlobalEnvStatePod &p_env) {
	if (!impl) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->state_mtx);
	impl->global_env = p_env;
}

void HFLightingAtmosphere::set_atmosphere_preset(uint32_t p_preset_id, float p_blend_sec) {
	if (!impl) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->state_mtx);
	HFGlobalEnvStatePod def_env;
	HFPostParamsPod def_post;
	HFAtmosphereParamsPod next_a = make_atmosphere_preset(p_preset_id, &def_env, &def_post);

	if (p_blend_sec > 0.005f) {
		// Capture current blended state as new blend origin
		float cur_t = 1.0f;
		if (impl->blend_duration > 1e-4f) {
			cur_t = std::clamp((impl->last_frame_time - impl->blend_start_time) / impl->blend_duration, 0.0f, 1.0f);
		}
		impl->atmo_from = blend_atmosphere(impl->atmo_from, impl->atmo_target, cur_t);
		impl->post_from = blend_post(impl->post_from, impl->post_target, cur_t);
		impl->atmo_target = next_a;
		impl->post_target = def_post;
		impl->blend_start_time = impl->last_frame_time;
		impl->blend_duration = p_blend_sec;
	} else {
		impl->atmo_from = next_a;
		impl->atmo_target = next_a;
		impl->post_from = def_post;
		impl->post_target = def_post;
		impl->blend_duration = 0.0f;
	}
	// Apply preset default rain/snow when switching presets (orthogonal override via set_global_env_state still works!)
	impl->global_env.rain_intensity = def_env.rain_intensity;
	impl->global_env.snow_intensity = def_env.snow_intensity;
	impl->global_env.ambient_temp = def_env.ambient_temp;
	impl->global_env.moon_star_intensity = def_env.moon_star_intensity;
	impl->global_env.time_of_day_hours = def_env.time_of_day_hours;
	impl->global_env.use_time_of_day = false;
	impl->custom_atmo_active = true;
}

void HFLightingAtmosphere::set_atmosphere_params(const HFAtmosphereParamsPod &p_atmo) {
	if (!impl) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->state_mtx);
	impl->atmo_from = p_atmo;
	impl->atmo_target = p_atmo;
	impl->blend_duration = 0.0f;
	impl->custom_atmo_active = true;
}

void HFLightingAtmosphere::set_lookdev_overrides(const HFLookDevOverridePod &p_ld) {
	if (!impl) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->state_mtx);
	impl->lookdev_ov = p_ld;
}

void HFLightingAtmosphere::set_weather_rt_texture(
		Device &p_device,
		Stream &p_stream,
		const std::vector<uint8_t> &p_rgba8,
		uint32_t p_w,
		uint32_t p_h,
		const HFWeatherRtParamsPod &p_params) {
	if (!impl || !impl->ready || p_w == 0u || p_h == 0u || p_rgba8.size() < size_t(p_w) * size_t(p_h) * 4u) {
		return;
	}
	impl->weather_rt_tex = p_device.create_image<float>(PixelStorage::BYTE4, p_w, p_h);
	p_stream << impl->weather_rt_tex.copy_from(p_rgba8.data()) << synchronize();
	HFGpuWeatherRtUniforms wu = {};
	wu.stain_col_str = make_float4(p_params.stain_color[0], p_params.stain_color[1], p_params.stain_color[2], p_params.stain_strength);
	wu.rub_col_str = make_float4(p_params.rub_color[0], p_params.rub_color[1], p_params.rub_color[2], p_params.rub_strength);
	wu.coat_tint_mottle = make_float4(p_params.coat_tint[0], p_params.coat_tint[1], p_params.coat_tint[2], p_params.mottle_strength);
	wu.groove_tau_ref = make_float4(p_params.groove_tau_rgb[0], p_params.groove_tau_rgb[1], p_params.groove_tau_rgb[2], std::max(p_params.groove_ref_m, 1.0e-4f));
	wu.exp_grip_grv_en = make_float4(p_params.exposure_strength, p_params.grip_strength, p_params.groove_strength, p_params.enabled ? 1.0f : 0.0f);
	wu.target_mat_pad = make_uint4(p_params.target_mat_id & 0xFFu, p_w, p_h, 0u);
	std::lock_guard<std::mutex> lock(impl->state_mtx);
	impl->cached_gpu_wu = wu;
}

void HFLightingAtmosphere::clear_weather_rt_texture() {
	if (!impl) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->state_mtx);
	impl->cached_gpu_wu.exp_grip_grv_en.w = 0.0f;
}

void HFLightingAtmosphere::set_ceramic_ibl_textures(
		Device &p_device,
		Stream &p_stream,
		const std::vector<uint8_t> &p_env_rgba8, uint32_t p_env_w, uint32_t p_env_h,
		const std::vector<uint8_t> &p_brdf_rgba8, uint32_t p_brdf_w, uint32_t p_brdf_h,
		const std::vector<uint8_t> &p_aob_rgba8, uint32_t p_aob_w, uint32_t p_aob_h,
		const HFCeramicIblParamsPod &p_params) {
	if (!impl || !impl->ready) {
		return;
	}
	uint32_t ew = 4u, eh = 4u, bw = 4u, bh = 4u, aw = 4u, ah = 4u;
	bool has_aob = false;
	if (p_env_w > 0u && p_env_h > 0u && p_env_rgba8.size() >= size_t(p_env_w) * size_t(p_env_h) * 4u) {
		impl->env_ibl_tex = p_device.create_image<float>(PixelStorage::BYTE4, p_env_w, p_env_h);
		p_stream << impl->env_ibl_tex.copy_from(p_env_rgba8.data());
		ew = p_env_w;
		eh = p_env_h;
	} else {
		ew = impl->env_ibl_tex.size().x;
		eh = impl->env_ibl_tex.size().y;
	}
	if (p_brdf_w > 0u && p_brdf_h > 0u && p_brdf_rgba8.size() >= size_t(p_brdf_w) * size_t(p_brdf_h) * 4u) {
		impl->brdf_lut_tex = p_device.create_image<float>(PixelStorage::BYTE4, p_brdf_w, p_brdf_h);
		p_stream << impl->brdf_lut_tex.copy_from(p_brdf_rgba8.data());
		bw = p_brdf_w;
		bh = p_brdf_h;
	} else {
		bw = impl->brdf_lut_tex.size().x;
		bh = impl->brdf_lut_tex.size().y;
	}
	if (p_aob_w > 0u && p_aob_h > 0u && p_aob_rgba8.size() >= size_t(p_aob_w) * size_t(p_aob_h) * 4u) {
		impl->baked_ao_bent_tex = p_device.create_image<float>(PixelStorage::BYTE4, p_aob_w, p_aob_h);
		p_stream << impl->baked_ao_bent_tex.copy_from(p_aob_rgba8.data());
		aw = p_aob_w;
		ah = p_aob_h;
		has_aob = p_params.has_baked_ao_bent;
	} else {
		aw = impl->baked_ao_bent_tex.size().x;
		ah = impl->baked_ao_bent_tex.size().y;
		has_aob = p_params.has_baked_ao_bent && aw > 4u;
	}
	p_stream << synchronize();

	HFGpuCeramicIblUniforms cu = {};
	uint32_t mips = std::clamp(p_params.env_mip_count, 2u, 16u);
	cu.flags_dims = make_uint4(
			p_params.enabled ? 1u : 0u,
			p_params.stage_mask,
			(ew & 0xFFFFu) | ((eh & 0xFFFFu) << 16u),
			(mips & 0xFFu) | ((has_aob ? 1u : 0u) << 8u));
	cu.lut_aob_dims = make_uint4(bw, bh, aw, ah);
	cu.scales_maxrad = make_float4(p_params.env_max_radiance, p_params.ibl_diffuse_scale, p_params.ibl_spec_scale, p_params.coat_ibl_scale);
	cu.ao_bounce_var = make_float4(p_params.bent_normal_strength, p_params.baked_ao_strength, p_params.interior_bounce_strength, p_params.micro_rough_var);
	cu.floor_albedo = make_float4(p_params.studio_floor_albedo[0], p_params.studio_floor_albedo[1], p_params.studio_floor_albedo[2], 0.0f);
	cu.dome_bg = make_float4(p_params.dome_bg_rgb[0], p_params.dome_bg_rgb[1], p_params.dome_bg_rgb[2], 0.0f);
	std::lock_guard<std::mutex> lock(impl->state_mtx);
	impl->cached_gpu_cibl = cu;
}

void HFLightingAtmosphere::clear_ceramic_ibl_textures() {
	if (!impl) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->state_mtx);
	impl->cached_gpu_cibl.flags_dims.x = 0u;
}

HFGlobalEnvStatePod HFLightingAtmosphere::get_global_env_state() const {
	if (!impl) {
		return {};
	}
	std::lock_guard<std::mutex> lock(impl->state_mtx);
	return impl->global_env;
}

HFAtmosphereParamsPod HFLightingAtmosphere::get_resolved_atmosphere(
		float p_time_sec,
		uint32_t p_scene_variant,
		float *r_night_exposure,
		HFPostParamsPod *r_preset_post) {
	std::lock_guard<std::mutex> lock(impl->state_mtx);
	impl->last_frame_time = p_time_sec;

	HFAtmosphereParamsPod atmo;
	HFPostParamsPod ppost;
	if (!impl->custom_atmo_active && p_scene_variant == 1u) {
		atmo = make_atmosphere_preset(HF_ATMO_STUDIO_LOOKDEV, nullptr, &ppost);
	} else {
		float bt = 1.0f;
		if (impl->blend_duration > 1e-4f) {
			bt = std::clamp((p_time_sec - impl->blend_start_time) / impl->blend_duration, 0.0f, 1.0f);
		}
		atmo = blend_atmosphere(impl->atmo_from, impl->atmo_target, bt);
		ppost = blend_post(impl->post_from, impl->post_target, bt);
	}

	float night_exp = 1.0f;
	apply_tod_and_weather(impl->global_env, p_time_sec, atmo, night_exp);

	// Optional real-time Look-Dev key light rotation override (ART-BENCH-01)
	if (impl->lookdev_ov.enabled && impl->lookdev_ov.key_override_active) {
		float yaw_r = impl->lookdev_ov.key_yaw_deg * (kPi / 180.0f);
		float pitch_r = std::clamp(impl->lookdev_ov.key_pitch_deg, 6.0f, 84.0f) * (kPi / 180.0f);
		atmo.key_dir[0] = std::cos(pitch_r) * std::sin(yaw_r);
		atmo.key_dir[1] = std::sin(pitch_r);
		atmo.key_dir[2] = std::cos(pitch_r) * std::cos(yaw_r);
		normalize3(atmo.key_dir);
	}

	if (r_night_exposure) {
		*r_night_exposure = night_exp;
	}
	if (r_preset_post) {
		*r_preset_post = ppost;
	}
	return atmo;
}

void HFLightingAtmosphere::sync_and_record_light_cull(
		CommandList &p_cmd_list,
		const HFSpike2Uniforms &p_u,
		uint32_t p_width,
		uint32_t p_height,
		float p_time_sec,
		uint32_t p_scene_variant) {
	if (!impl || !impl->ready) {
		return;
	}

	float night_exp = 1.0f;
	HFAtmosphereParamsPod atmo = get_resolved_atmosphere(p_time_sec, p_scene_variant, &night_exp, nullptr);
	(void)night_exp;

	bool upload_mats = false;
	bool upload_tints = false;
	bool upload_arcs = false;
	bool upload_vols = false;
	uint32_t l_cnt = 0u;
	uint32_t v_cnt = 0u;
	uint32_t a_cnt = 0u;
	HFGlobalEnvStatePod env_copy;
	HFLookDevOverridePod ld_copy;

	{
		std::lock_guard<std::mutex> lock(impl->state_mtx);
		if (impl->materials_dirty) {
			for (uint32_t i = 0u; i < kMaxMaterials; ++i) {
				impl->host_gpu_materials[i] = pack_material_gpu(impl->host_materials[i]);
			}
			impl->materials_dirty = false;
			upload_mats = true;
		}
		if (impl->tints_dirty) {
			for (uint32_t i = 0u; i < kMaxCraftTints; ++i) {
				impl->host_gpu_tints[i] = pack_craft_tint_gpu(impl->host_tints[i]);
			}
			impl->tints_dirty = false;
			upload_tints = true;
		}
		if (impl->vfx_arcs_dirty) {
			a_cnt = static_cast<uint32_t>(std::min(impl->host_vfx_arcs.size(), size_t(kMaxVfxArcs)));
			for (uint32_t i = 0u; i < a_cnt; ++i) {
				impl->host_gpu_vfx_arcs[i] = pack_vfx_arc_gpu(impl->host_vfx_arcs[i]);
			}
			impl->active_vfx_arc_count = a_cnt;
			impl->vfx_arcs_dirty = false;
			upload_arcs = true;
		} else {
			a_cnt = impl->active_vfx_arc_count;
		}
		l_cnt = static_cast<uint32_t>(std::min(impl->host_lights.size(), size_t(kMaxLocalLights)));
		for (uint32_t i = 0u; i < l_cnt; ++i) {
			impl->host_gpu_lights[i] = pack_light_gpu(impl->host_lights[i], p_time_sec, i);
		}
		impl->active_light_count = l_cnt;

		if (impl->env_vols_dirty) {
			v_cnt = 0u;
			for (const HFLocalEnvVolumePod &v : impl->host_env_vols) {
				if (v_cnt >= kMaxLocalEnvVolumes) break;
				impl->host_gpu_env_vols[v_cnt++] = pack_env_vol_gpu(v);
			}
			for (const HFLocalEnvVolumePod &v : impl->host_auto_env_vols) {
				if (v_cnt >= kMaxLocalEnvVolumes) break;
				impl->host_gpu_env_vols[v_cnt++] = pack_env_vol_gpu(v);
			}
			impl->active_env_vol_count = v_cnt;
			impl->env_vols_dirty = false;
			upload_vols = true;
		} else {
			v_cnt = impl->active_env_vol_count;
		}
		env_copy = impl->global_env;
		ld_copy = impl->lookdev_ov;
	}

	if (upload_mats) {
		p_cmd_list << impl->material_buf.copy_from(impl->host_gpu_materials.data());
	}
	if (upload_tints) {
		p_cmd_list << impl->craft_tint_buf.copy_from(impl->host_gpu_tints.data());
	}
	if (upload_arcs && a_cnt > 0u) {
		p_cmd_list << impl->vfx_arc_buf.view(0u, a_cnt).copy_from(impl->host_gpu_vfx_arcs.data());
	}
	if (l_cnt > 0u) {
		p_cmd_list << impl->light_buf.view(0u, l_cnt).copy_from(impl->host_gpu_lights.data());
	}
	if (upload_vols && v_cnt > 0u) {
		p_cmd_list << impl->env_vol_buf.view(0u, v_cnt).copy_from(impl->host_gpu_env_vols.data());
	}

	uint32_t tx = std::min((p_width + kTileSize - 1u) / kTileSize, kMaxTileX);
	uint32_t ty = std::min((p_height + kTileSize - 1u) / kTileSize, kMaxTileY);

	HFGpuEnvLightingUniforms eu = {};
	eu.key_dir_int = make_float4(atmo.key_dir[0], atmo.key_dir[1], atmo.key_dir[2], atmo.key_intensity);
	eu.key_col_soft = make_float4(atmo.key_color[0], atmo.key_color[1], atmo.key_color[2], atmo.shadow_softness);
	eu.sky_zen_amb = make_float4(atmo.sky_zenith[0], atmo.sky_zenith[1], atmo.sky_zenith[2], atmo.ambient_intensity);
	eu.sky_hor_ao = make_float4(atmo.sky_horizon[0], atmo.sky_horizon[1], atmo.sky_horizon[2], atmo.ao_strength);
	eu.sky_gnd_rim = make_float4(atmo.sky_ground[0], atmo.sky_ground[1], atmo.sky_ground[2], atmo.night_rim_floor);
	eu.fog_col_dens = make_float4(atmo.fog_color[0], atmo.fog_color[1], atmo.fog_color[2], atmo.fog_density);
	eu.fog_h_sil_gr_st = make_float4(atmo.fog_height_falloff, atmo.far_silhouette_preserve, atmo.godray_strength, atmo.starsea_intensity);
	eu.gr_col_csea_h = make_float4(atmo.godray_color[0], atmo.godray_color[1], atmo.godray_color[2], atmo.cloud_sea_height);
	eu.env_rain_snow_temp = make_float4(env_copy.rain_intensity, env_copy.snow_intensity, env_copy.ambient_temp, env_copy.time_of_day_hours);
	eu.wind_csea_str = make_float4(env_copy.wind[0], env_copy.wind[1], env_copy.wind[2], atmo.cloud_sea_strength);
	eu.lookdev_wet_dry_sh_kg = make_float4(ld_copy.wetness_bias, ld_copy.dry_crack_bias, ld_copy.shell_integrity, ld_copy.kintsugi_glow);
	uint32_t ld_flags = (ld_copy.enabled ? 1u : 0u) | (ld_copy.stop_motion_12fps ? 2u : 0u) | (env_copy.use_time_of_day ? 4u : 0u);
	eu.lookdev_pcov_pal_lt_sm = make_float4(ld_copy.paint_cover_bias, uint_to_float_bits_la(ld_copy.paint_palette), atmo.storm_lightning, uint_to_float_bits_la(ld_flags));
	eu.counts_flags = make_uint4(l_cnt, v_cnt, tx, ty);
	float clay_studio_flag = (atmo.preset_id == HF_ATMO_CLAY_STUDIO) ? 1.0f : 0.0f;
	eu.wave1_fog_vfx = make_float4(std::max(atmo.fog_start_dist, 0.0f), uint_to_float_bits_la(a_cnt), clay_studio_flag, 0.0f);
	impl->cached_gpu_eu = eu;

	p_cmd_list << (*impl->sh_cull_lights_tiles)(
			impl->light_buf,
			impl->tile_light_counts,
			impl->tile_light_lists,
			l_cnt,
			p_u)
			.dispatch(tx, ty);
}

void HFLightingAtmosphere::record_pass2a_half_shadow_ao(
		CommandList &p_cmd_list,
		const HFWorldGpuView &p_wv,
		const HFSceneGpuView &p_sv,
		Image<float> &p_gbuf0_depth,
		Image<float> &p_gbuf1_normal_curv,
		Image<uint32_t> &p_gbuf2_mat_id,
		const HFSpike2Uniforms &p_u,
		const HFGpuPhaseTreeUniforms &p_ptu,
		uint32_t p_width,
		uint32_t p_height) {
	(void)p_width;
	(void)p_height;
	if (!impl || !impl->ready || !impl->half_shadow_ao) {
		return;
	}
	const bool use_pt_sha = (p_ptu.mode_flags.x > 0u) && (p_sv.pt_instance_count > 0u);
	auto &sha_shader = use_pt_sha ? *impl->sh_half_shadow_ao_pt : *impl->sh_half_shadow_ao;
	p_cmd_list << sha_shader(
			*p_wv.sdf_atlas,
			*p_wv.indirection_grid,
			*p_wv.top_grid_lo,
			*p_wv.top_grid_hi,
			*p_wv.top_coarse_dist,
			*p_sv.ops_buf,
			*p_sv.blueprints_buf,
			*p_sv.instances_buf,
			*p_sv.tile_counts_buf,
			*p_sv.tile_lists_buf,
			*p_sv.local_brick_sdf,
			*p_sv.local_brick_mat,
			*p_sv.phase_palette_buf,
			*p_sv.pt_top_grid_buf,
			*p_sv.pt_coarse_sdf_buf,
			*p_sv.pt_brick_pool_buf,
			p_gbuf0_depth,
			p_gbuf1_normal_curv,
			p_gbuf2_mat_id,
			impl->half_shadow_ao,
			p_u,
			impl->cached_gpu_eu,
			p_ptu)
			.dispatch(impl->half_w, impl->half_h);
}

void HFLightingAtmosphere::record_pass2b_deferred_pbr(
		CommandList &p_cmd_list,
		const HFWorldGpuView &p_wv,
		const HFSceneGpuView &p_sv,
		const HFDeformGpuView &p_dv,
		Image<float> &p_gbuf0_depth,
		Image<uint32_t> &p_gbuf0_entity,
		Image<float> &p_gbuf1_normal_curv,
		Image<float> &p_gbuf2_local_pos,
		Image<uint32_t> &p_gbuf2_mat_id,
		Image<float> &p_gbuf3a,
		Image<float> &p_gbuf3b,
		Image<float> &p_gbuf_surf_uv,
		Image<float> &p_out_lit_hdr,
		const HFSpike2Uniforms &p_u,
		uint32_t p_width,
		uint32_t p_height) {
	if (!impl || !impl->ready || !impl->half_shadow_ao || !p_dv.deform_buf) {
		return;
	}
	HFGpuWeatherRtUniforms wu_copy;
	HFGpuCeramicIblUniforms cibl_copy;
	{
		std::lock_guard<std::mutex> lock(impl->state_mtx);
		wu_copy = impl->cached_gpu_wu;
		cibl_copy = impl->cached_gpu_cibl;
	}
	p_cmd_list << (*impl->sh_deferred_pbr)(
			*p_wv.sdf_atlas,
			*p_wv.indirection_grid,
			*p_sv.instances_buf,
			*p_sv.inst_id_to_idx_buf,
			*p_dv.deform_buf,
			impl->material_buf,
			impl->craft_tint_buf,
			impl->vfx_arc_buf,
			impl->light_buf,
			impl->tile_light_counts,
			impl->tile_light_lists,
			impl->env_vol_buf,
			p_gbuf0_depth,
			p_gbuf0_entity,
			p_gbuf1_normal_curv,
			p_gbuf2_local_pos,
			p_gbuf2_mat_id,
			p_gbuf3a,
			p_gbuf3b,
			p_gbuf_surf_uv,
			impl->weather_rt_tex,
			impl->env_ibl_tex,
			impl->brdf_lut_tex,
			impl->baked_ao_bent_tex,
			impl->half_shadow_ao,
			p_out_lit_hdr,
			p_u,
			impl->cached_gpu_eu,
			wu_copy,
			cibl_copy)
			.dispatch(p_width, p_height);
}

void HFLightingAtmosphere::record_pass2c_transparent_and_atmo(
		CommandList &p_cmd_list,
		const HFWorldGpuView &p_wv,
		Image<float> &p_gbuf0_depth,
		Image<float> &p_gbuf1_normal_curv,
		Image<uint32_t> &p_gbuf2_mat_id,
		Image<float> &p_gbuf3a,
		Image<float> &p_gbuf3b,
		Image<float> &p_gbuf_pt_overlay,
		Image<float> &p_in_lit_hdr,
		Image<float> &p_out_lit_atmo,
		const HFSpike2Uniforms &p_u,
		const HFGpuPhaseTreeUniforms &p_ptu,
		uint32_t p_width,
		uint32_t p_height) {
	if (!impl || !impl->ready || !impl->volumetric_quarter) {
		return;
	}
	p_cmd_list << (*impl->sh_volumetric_quarter)(
			*p_wv.sdf_atlas,
			*p_wv.indirection_grid,
			*p_wv.top_grid_lo,
			*p_wv.top_grid_hi,
			*p_wv.top_coarse_dist,
			impl->env_vol_buf,
			p_gbuf0_depth,
			impl->volumetric_quarter,
			p_u,
			impl->cached_gpu_eu)
			.dispatch(impl->qtr_w, impl->qtr_h);

	HFGpuCeramicIblUniforms cibl_atmo_copy;
	{
		std::lock_guard<std::mutex> lock(impl->state_mtx);
		cibl_atmo_copy = impl->cached_gpu_cibl;
	}
	p_cmd_list << (*impl->sh_transparent_atmo)(
			impl->light_buf,
			impl->env_vol_buf,
			impl->vfx_arc_buf,
			p_gbuf0_depth,
			p_gbuf1_normal_curv,
			p_gbuf2_mat_id,
			p_gbuf3a,
			p_gbuf3b,
			p_gbuf_pt_overlay,
			p_in_lit_hdr,
			impl->volumetric_quarter,
			p_out_lit_atmo,
			p_u,
			impl->cached_gpu_eu,
			p_ptu,
			cibl_atmo_copy)
			.dispatch(p_width, p_height);
}

HFSurfaceSamplePod HFLightingAtmosphere::sample_surface_uv(
		Stream &p_stream,
		const HFSceneGpuView &p_sv,
		const HFDeformGpuView &p_dv,
		Image<float> &p_gbuf0_depth,
		Image<uint32_t> &p_gbuf0_entity,
		Image<float> &p_gbuf1_normal_curv,
		Image<float> &p_gbuf2_local_pos,
		Image<uint32_t> &p_gbuf2_mat_id,
		Image<float> &p_gbuf3a,
		Image<float> &p_gbuf3b,
		Image<float> &p_final_output,
		float p_u,
		float p_v,
		const HFSpike2Uniforms &p_uni) {
	HFSurfaceSamplePod out;
	if (!impl || !impl->ready || !p_dv.deform_buf || impl->screen_w == 0u || impl->screen_h == 0u) {
		return out;
	}
	uint32_t tx = static_cast<uint32_t>(std::clamp(int(std::floor(p_u * float(impl->screen_w))), 0, int(impl->screen_w) - 1));
	uint32_t ty = static_cast<uint32_t>(std::clamp(int(std::floor(p_v * float(impl->screen_h))), 0, int(impl->screen_h) - 1));

	std::array<uint32_t, 24u> raw = {};
	p_stream
			<< (*impl->sh_sample_surface)(
					   *p_sv.instances_buf,
					   *p_sv.inst_id_to_idx_buf,
					   *p_dv.deform_buf,
					   impl->material_buf,
					   impl->env_vol_buf,
					   p_gbuf0_depth,
					   p_gbuf0_entity,
					   p_gbuf1_normal_curv,
					   p_gbuf2_local_pos,
					   p_gbuf2_mat_id,
					   p_gbuf3a,
					   p_gbuf3b,
					   p_final_output,
					   impl->sample_out_buf,
					   tx,
					   ty,
					   p_uni,
					   impl->cached_gpu_eu)
					   .dispatch(1u)
			<< impl->sample_out_buf.copy_to(raw.data())
			<< synchronize();

	out.hit = (raw[0] != 0u);
	out.depth = bits_to_float_la(raw[1]);
	out.world_pos[0] = bits_to_float_la(raw[2]);
	out.world_pos[1] = bits_to_float_la(raw[3]);
	out.world_pos[2] = bits_to_float_la(raw[4]);
	out.local_pos[0] = bits_to_float_la(raw[5]);
	out.local_pos[1] = bits_to_float_la(raw[6]);
	out.local_pos[2] = bits_to_float_la(raw[7]);
	out.normal[0] = bits_to_float_la(raw[8]);
	out.normal[1] = bits_to_float_la(raw[9]);
	out.normal[2] = bits_to_float_la(raw[10]);
	out.entity_id = raw[11] & 0xFFFFFu;
	out.part_id = (raw[11] >> 20u) & 0xFFFu;
	out.mat_id = raw[12] & 0xFFu;
	out.porous = raw[13];
	out.eff_wetness = bits_to_float_la(raw[14]);
	out.eff_thermal = bits_to_float_la(raw[15]);
	out.eff_snow = bits_to_float_la(raw[16]);
	out.eff_scorch = bits_to_float_la(raw[17]);
	out.eff_shelter = bits_to_float_la(raw[18]);
	out.out_rgb[0] = bits_to_float_la(raw[19]);
	out.out_rgb[1] = bits_to_float_la(raw[20]);
	out.out_rgb[2] = bits_to_float_la(raw[21]);
	return out;
}

Buffer<HFGpuEnvVolume> *HFLightingAtmosphere::get_env_vols_buffer() noexcept {
	return (impl && impl->ready) ? &impl->env_vol_buf : nullptr;
}

const HFGpuEnvLightingUniforms &HFLightingAtmosphere::get_cached_env_uniforms() const noexcept {
	static HFGpuEnvLightingUniforms kEmpty = {};
	return impl ? impl->cached_gpu_eu : kEmpty;
}

Image<float> *HFLightingAtmosphere::get_half_shadow_ao_image() noexcept {
	return (impl && impl->half_shadow_ao) ? &impl->half_shadow_ao : nullptr;
}

uint64_t HFLightingAtmosphere::get_half_shadow_ao_handle() const noexcept {
	return (impl && impl->half_shadow_ao) ? impl->half_shadow_ao.handle() : 0u;
}

uint32_t HFLightingAtmosphere::get_vram_mb() const noexcept {
	return impl ? impl->vram_mb() : 0u;
}

double HFLightingAtmosphere::get_compile_ms() const noexcept {
	return impl ? impl->compile_ms : 0.0;
}

bool HFLightingAtmosphere::is_ready() const noexcept {
	return impl && impl->ready;
}

void HFLightingAtmosphere::release() noexcept {
	if (!impl) {
		return;
	}
	impl->sh_cull_lights_tiles.reset();
	impl->sh_half_shadow_ao.reset();
	impl->sh_half_shadow_ao_pt.reset();
	impl->sh_deferred_pbr.reset();
	impl->sh_volumetric_quarter.reset();
	impl->sh_transparent_atmo.reset();
	impl->sh_sample_surface.reset();

	impl->material_buf = {};
	impl->craft_tint_buf = {};
	impl->vfx_arc_buf = {};
	impl->light_buf = {};
	impl->env_vol_buf = {};
	impl->tile_light_counts = {};
	impl->tile_light_lists = {};
	impl->sample_out_buf = {};
	impl->half_shadow_ao = {};
	impl->volumetric_quarter = {};
	impl->weather_rt_tex = {};
	impl->env_ibl_tex = {};
	impl->brdf_lut_tex = {};
	impl->baked_ao_bent_tex = {};
	impl->screen_w = 0u;
	impl->screen_h = 0u;
	impl->ready = false;
}

#else

struct HFLightingAtmosphere::Impl {};
HFLightingAtmosphere::HFLightingAtmosphere() = default;
HFLightingAtmosphere::~HFLightingAtmosphere() = default;
bool HFLightingAtmosphere::initialize(luisa::compute::Device &, double *) { return false; }
bool HFLightingAtmosphere::ensure_screen_targets(luisa::compute::Device &, uint32_t, uint32_t) { return false; }
void HFLightingAtmosphere::release() noexcept {}
bool HFLightingAtmosphere::is_ready() const noexcept { return false; }
void HFLightingAtmosphere::set_material_desc(uint32_t, const hf::HFMaterialDescPod &) {}
void HFLightingAtmosphere::reset_materials() {}
void HFLightingAtmosphere::set_craft_tint(uint32_t, const hf::HFCraftTintDescPod &) {}
void HFLightingAtmosphere::reset_craft_tints() {}
void HFLightingAtmosphere::set_vfx_arcs(const std::vector<hf::HFVfxArcPod> &) {}
void HFLightingAtmosphere::clear_vfx_arcs() {}
void HFLightingAtmosphere::set_lights(const std::vector<hf::HFLightDescPod> &) {}
void HFLightingAtmosphere::set_env_volumes(const std::vector<hf::HFLocalEnvVolumePod> &) {}
void HFLightingAtmosphere::set_auto_env_volumes(const std::vector<hf::HFLocalEnvVolumePod> &) {}
bool HFLightingAtmosphere::has_fire_volume_near(float, float, float, float) const { return false; }
void HFLightingAtmosphere::set_global_env_state(const hf::HFGlobalEnvStatePod &) {}
void HFLightingAtmosphere::set_atmosphere_preset(uint32_t, float) {}
void HFLightingAtmosphere::set_atmosphere_params(const hf::HFAtmosphereParamsPod &) {}
void HFLightingAtmosphere::set_lookdev_overrides(const hf::HFLookDevOverridePod &) {}
void HFLightingAtmosphere::set_weather_rt_texture(luisa::compute::Device &, luisa::compute::Stream &, const std::vector<uint8_t> &, uint32_t, uint32_t, const hf::HFWeatherRtParamsPod &) {}
void HFLightingAtmosphere::clear_weather_rt_texture() {}
void HFLightingAtmosphere::set_ceramic_ibl_textures(luisa::compute::Device &, luisa::compute::Stream &, const std::vector<uint8_t> &, uint32_t, uint32_t, const std::vector<uint8_t> &, uint32_t, uint32_t, const std::vector<uint8_t> &, uint32_t, uint32_t, const hf::HFCeramicIblParamsPod &) {}
void HFLightingAtmosphere::clear_ceramic_ibl_textures() {}
hf::HFAtmosphereParamsPod HFLightingAtmosphere::get_resolved_atmosphere(float, uint32_t, float *, hf::HFPostParamsPod *) { return {}; }
hf::HFGlobalEnvStatePod HFLightingAtmosphere::get_global_env_state() const { return {}; }
void HFLightingAtmosphere::sync_and_record_light_cull(luisa::compute::CommandList &, const HFSpike2Uniforms &, uint32_t, uint32_t, float, uint32_t) {}
void HFLightingAtmosphere::record_pass2a_half_shadow_ao(luisa::compute::CommandList &, const hf::HFWorldGpuView &, const hf::HFSceneGpuView &, luisa::compute::Image<float> &, luisa::compute::Image<float> &, luisa::compute::Image<uint32_t> &, const HFSpike2Uniforms &, const HFGpuPhaseTreeUniforms &, uint32_t, uint32_t) {}
void HFLightingAtmosphere::record_pass2b_deferred_pbr(luisa::compute::CommandList &, const hf::HFWorldGpuView &, const hf::HFSceneGpuView &, const hf::HFDeformGpuView &, luisa::compute::Image<float> &, luisa::compute::Image<uint32_t> &, luisa::compute::Image<float> &, luisa::compute::Image<float> &, luisa::compute::Image<uint32_t> &, luisa::compute::Image<float> &, luisa::compute::Image<float> &, luisa::compute::Image<float> &, luisa::compute::Image<float> &, const HFSpike2Uniforms &, uint32_t, uint32_t) {}
void HFLightingAtmosphere::record_pass2c_transparent_and_atmo(luisa::compute::CommandList &, const hf::HFWorldGpuView &, luisa::compute::Image<float> &, luisa::compute::Image<float> &, luisa::compute::Image<uint32_t> &, luisa::compute::Image<float> &, luisa::compute::Image<float> &, luisa::compute::Image<float> &, luisa::compute::Image<float> &, luisa::compute::Image<float> &, const HFSpike2Uniforms &, const HFGpuPhaseTreeUniforms &, uint32_t, uint32_t) {}
hf::HFSurfaceSamplePod HFLightingAtmosphere::sample_surface_uv(luisa::compute::Stream &, const hf::HFSceneGpuView &, const hf::HFDeformGpuView &, luisa::compute::Image<float> &, luisa::compute::Image<uint32_t> &, luisa::compute::Image<float> &, luisa::compute::Image<float> &, luisa::compute::Image<uint32_t> &, luisa::compute::Image<float> &, luisa::compute::Image<float> &, luisa::compute::Image<float> &, float, float, const HFSpike2Uniforms &) { return {}; }
luisa::compute::Buffer<HFGpuEnvVolume> *HFLightingAtmosphere::get_env_vols_buffer() noexcept { return nullptr; }
const HFGpuEnvLightingUniforms &HFLightingAtmosphere::get_cached_env_uniforms() const noexcept {
	return *reinterpret_cast<const HFGpuEnvLightingUniforms *>(0);
}
luisa::compute::Image<float> *HFLightingAtmosphere::get_half_shadow_ao_image() noexcept { return nullptr; }
uint64_t HFLightingAtmosphere::get_half_shadow_ao_handle() const noexcept { return 0u; }
uint32_t HFLightingAtmosphere::get_vram_mb() const noexcept { return 0u; }
double HFLightingAtmosphere::get_compile_ms() const noexcept { return 0.0; }

#endif // HF_LUISA_RENDERER_ENABLED
