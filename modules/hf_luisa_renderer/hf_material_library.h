#pragma once

#include "hf_lookdev_types.h"
#include "hf_sdf_ir.h"

#ifdef HF_LUISA_RENDERER_ENABLED

#include <luisa/dsl/struct.h>
#include <luisa/dsl/sugar.h>
#include <luisa/dsl/syntax.h>
#include <luisa/runtime/buffer.h>

// Render Spike 4 · Zero-Bitmap Procedural 9-Material PBR Library & Unified
// Weather / Day-Night / Water-Fire Material Modifier (Strict-XIR).
//
// Deliberately includes ZERO Godot headers. Included ONLY by Luisa shader TUs
// (hf_lighting_atmosphere.cpp).

struct HFGpuMaterialDesc {
	luisa::float4 albedo_rough;       // xyz = linear albedo, w = base roughness
	luisa::float4 metal_cc_pore;      // x = metallic, y = clearcoat, z = cc_roughness, w = porosity
	luisa::float4 sss_col_str;        // xyz = sss tint, w = sss_strength
	luisa::float4 accent_scale;       // xyz = accent linear color, w = detail_scale
	luisa::float4 detail_emis_wet_fl; // x = detail_strength, y = emissive_strength, z = wet_albedo_scale, w = as_float(flags)
};

struct HFGpuLightDesc {
	luisa::float4 pos_radius;        // xyz = world pos, w = radius
	luisa::float4 col_intensity;     // xyz = linear color, w = intensity (pre-flicker modulated on CPU/GPU)
	luisa::float4 dir_cos_outer;     // xyz = spot unit dir, w = cos_outer
	luisa::float4 type_inner_flick;  // x = as_float(type), y = cos_inner, z = flicker_amp, w = flicker_freq
};

struct HFGpuEnvVolume {
	luisa::float4 pos_type;       // xyz = center/posA, w = as_float(type)
	luisa::float4 ext_p0;         // xyz = half_extents/posB, w = param0
	luisa::float4 p1_p2_p3_pad;   // x = param1, y = param2, z = param3, w = reserved
	luisa::float4 aux_col_pad;    // xyz = linear aux color (water tint / etc), w = 0
};

struct HFGpuCraftTintDesc {
	luisa::float4 albedo_rough;         // xyz = linear RGB tint/color, w = rough_delta
	luisa::float4 mix_emis_metal_cc;    // x = replace_mix, y = emissive_boost, z = metallic_bias, w = clearcoat_bias
};

struct HFGpuVfxArc {
	luisa::float4 p0_sag;               // xyz = start world pos, w = sag_height
	luisa::float4 p1_rad;               // xyz = end world pos, w = radius
	luisa::float4 core_int;             // xyz = core linear color, w = intensity
	luisa::float4 halo_spd;             // xyz = halo linear color, w = flow_speed
	luisa::float4 ground_flags;         // x = ground_light_strength, y = as_float(flags), z = 0, w = 0
};

struct HFGpuEnvLightingUniforms {
	luisa::float4 key_dir_int;         // xyz = unit key dir, w = key_intensity
	luisa::float4 key_col_soft;        // xyz = linear key color, w = shadow_softness
	luisa::float4 sky_zen_amb;         // xyz = sky zenith, w = ambient_intensity
	luisa::float4 sky_hor_ao;          // xyz = sky horizon, w = ao_strength
	luisa::float4 sky_gnd_rim;         // xyz = sky ground bounce, w = night_rim_floor
	luisa::float4 fog_col_dens;        // xyz = fog color, w = fog_density
	luisa::float4 fog_h_sil_gr_st;     // x = fog_height_falloff, y = far_sil_preserve, z = godray_strength, w = starsea_intensity
	luisa::float4 gr_col_csea_h;       // xyz = godray color, w = cloud_sea_height
	luisa::float4 env_rain_snow_temp;  // x = rain, y = snow, z = ambient_temp, w = time_of_day_hours
	luisa::float4 wind_csea_str;       // xyz = wind, w = cloud_sea_strength
	luisa::float4 lookdev_wet_dry_sh_kg; // x = wet_bias, y = dry_crack_bias, z = shell_integrity, w = kintsugi_glow
	luisa::float4 lookdev_pcov_pal_lt_sm; // x = paint_cover_bias, y = as_float(paint_palette), z = storm_lightning, w = as_float(flags: b0=lookdev_on, b1=12fps, b2=use_tod)
	luisa::uint4 counts_flags;         // x = light_count, y = env_vol_count, z = tile_x, w = tile_y
	luisa::float4 wave1_fog_vfx;       // x = fog_start_dist, y = as_float(vfx_arc_count), z = 0, w = 0
};

LUISA_STRUCT(HFGpuMaterialDesc, albedo_rough, metal_cc_pore, sss_col_str, accent_scale, detail_emis_wet_fl) {};
LUISA_STRUCT(HFGpuLightDesc, pos_radius, col_intensity, dir_cos_outer, type_inner_flick) {};
LUISA_STRUCT(HFGpuEnvVolume, pos_type, ext_p0, p1_p2_p3_pad, aux_col_pad) {};
LUISA_STRUCT(HFGpuCraftTintDesc, albedo_rough, mix_emis_metal_cc) {};
LUISA_STRUCT(HFGpuVfxArc, p0_sag, p1_rad, core_int, halo_spd, ground_flags) {};
LUISA_STRUCT(HFGpuEnvLightingUniforms,
		key_dir_int,
		key_col_soft,
		sky_zen_amb,
		sky_hor_ao,
		sky_gnd_rim,
		fog_col_dens,
		fog_h_sil_gr_st,
		gr_col_csea_h,
		env_rain_snow_temp,
		wind_csea_str,
		lookdev_wet_dry_sh_kg,
		lookdev_pcov_pal_lt_sm,
		counts_flags,
		wave1_fog_vfx) {};

namespace hf {
namespace mat_lib {

// Evaluated surface BRDF state passed from 9-material evaluator -> unified env modifier -> PBR integrator.
struct HFSurfaceBRDF {
	luisa::compute::Float3 albedo;
	luisa::compute::Float3 normal;
	luisa::compute::Float roughness;
	luisa::compute::Float metallic;
	luisa::compute::Float clearcoat;
	luisa::compute::Float clearcoat_rough;
	luisa::compute::Float porosity;
	luisa::compute::Float3 sss_color;
	luisa::compute::Float sss_strength;
	luisa::compute::Float3 emissive;
	luisa::compute::Float thin_leaf_sss;
	luisa::compute::Float iridescent_oil;
	luisa::compute::Float sparkle_boost;
	luisa::compute::Float wet_albedo_scale;
	// Effective env channels after unified volume & weather resolution (useful for diagnostics & debug views!)
	luisa::compute::Float eff_wetness;
	luisa::compute::Float eff_thermal;
	luisa::compute::Float eff_snow;
	luisa::compute::Float eff_scorch;
	luisa::compute::Float eff_shelter;
};

// Lightweight 3D deterministic hash & smooth value noise (Strict-XIR inline helpers)
inline luisa::compute::Float3 hash33_f(luisa::compute::Float3 p) noexcept {
	using namespace luisa::compute;
	Float3 q = fract(p * make_float3(0.1031f, 0.1030f, 0.0973f));
	q += dot(q, q.yxz() + 33.33f);
	return fract((q.xxy() + q.yxx()) * q.zyx());
}

inline luisa::compute::Float hash31_f(luisa::compute::Float3 p) noexcept {
	using namespace luisa::compute;
	Float3 q = fract(p * 0.1031f);
	q += dot(q, q.zyx() + 31.32f);
	return fract((q.x + q.y) * q.z);
}

inline luisa::compute::Float noise3_f(luisa::compute::Float3 p) noexcept {
	using namespace luisa::compute;
	Float3 i = floor(p);
	Float3 f = fract(p);
	Float3 u = f * f * (3.0f - 2.0f * f);

	Float n000 = hash31_f(i + make_float3(0.0f, 0.0f, 0.0f));
	Float n100 = hash31_f(i + make_float3(1.0f, 0.0f, 0.0f));
	Float n010 = hash31_f(i + make_float3(0.0f, 1.0f, 0.0f));
	Float n110 = hash31_f(i + make_float3(1.0f, 1.0f, 0.0f));
	Float n001 = hash31_f(i + make_float3(0.0f, 0.0f, 1.0f));
	Float n101 = hash31_f(i + make_float3(1.0f, 0.0f, 1.0f));
	Float n011 = hash31_f(i + make_float3(0.0f, 1.0f, 1.0f));
	Float n111 = hash31_f(i + make_float3(1.0f, 1.0f, 1.0f));

	Float nx00 = lerp(n000, n100, u.x);
	Float nx10 = lerp(n010, n110, u.x);
	Float nx01 = lerp(n001, n101, u.x);
	Float nx11 = lerp(n011, n111, u.x);
	Float nxy0 = lerp(nx00, nx10, u.y);
	Float nxy1 = lerp(nx01, nx11, u.y);
	return lerp(nxy0, nxy1, u.z);
}

inline luisa::compute::Float fbm2_f(luisa::compute::Float3 p) noexcept {
	using namespace luisa::compute;
	return noise3_f(p) * 0.66f + noise3_f(p * 2.13f + make_float3(11.7f, 5.3f, 9.1f)) * 0.34f;
}

// Exact 3D Voronoi returning float3(F1_dist, F2_minus_F1_edge, cell_hash)
// Used strictly on-demand (Kintsugi gold veins, dry/heat cracks, lacquer shell chips).
inline luisa::compute::Float3 voronoi3_edge(luisa::compute::Float3 x) noexcept {
	using namespace luisa::compute;
	Float3 n = floor(x);
	Float3 f = fract(x);
	Float md1 = def(8.0f);
	Float md2 = def(8.0f);
	Float cell_id = def(0.0f);

	$for (k, -1, 2) {
		$for (j, -1, 2) {
			$for (i, -1, 2) {
				Float3 g = make_float3(cast<float>(i), cast<float>(j), cast<float>(k));
				Float3 o = hash33_f(n + g);
				Float3 r = g + o - f;
				Float d = dot(r, r);
				$if (d < md1) {
					md2 = md1;
					md1 = d;
					cell_id = o.x;
				}
				$elif (d < md2) {
					md2 = d;
				};
			};
		};
	};
	Float f1 = sqrt(max(md1, 1e-6f));
	Float f2 = sqrt(max(md2, 1e-6f));
	return make_float3(f1, f2 - f1, cell_id);
}

// Project a 3D height gradient into the surface tangent plane and perturb N without tangent flips.
inline luisa::compute::Float3 perturb_normal_from_grad(
		luisa::compute::Float3 nor_w,
		luisa::compute::Float3 grad_loc,
		luisa::compute::Float3 fwd_r0,
		luisa::compute::Float3 fwd_r1,
		luisa::compute::Float3 fwd_r2,
		luisa::compute::Bool is_dyn,
		luisa::compute::Float strength) noexcept {
	using namespace luisa::compute;
	Float3 gw = def(grad_loc);
	$if (is_dyn) {
		gw = make_float3(dot(fwd_r0, grad_loc), dot(fwd_r1, grad_loc), dot(fwd_r2, grad_loc));
	};
	Float3 tang_g = gw - nor_w * dot(gw, nor_w);
	return normalize(nor_w - tang_g * strength);
}

// ============================================================================
// 1. Handcrafted Anti-Plasticity Procedural Micro-Surface Generators (Local_p)
// ============================================================================

// `proc_fingerprint_normal`: 3-scale handcrafted clay micro-relief strictly locked to local_p:
//   - Macro sculptural thumb undulation (~7cm)
//   - Mid terracotta grog sand grains (~1cm)
//   - Micro spiral fingerprint ridges (~4.5-6mm, 12fps 3-phase seed switching!)
inline luisa::compute::Float eval_clay_fingerprint_height(
		luisa::compute::Float3 lp,
		luisa::compute::Float phase_seed,
		luisa::compute::Float detail_scale,
		luisa::compute::Float hf_att = 1.0f) noexcept {
	using namespace luisa::compute;
	Float3 p = lp * detail_scale + make_float3(phase_seed * 1.73f, phase_seed * 0.91f, -phase_seed * 1.37f);

	// 1. Macro hand-pinched clay waviness (dominant handmade sculptural unevenness, low aliasing)
	Float macro = (noise3_f(p * 8.5f) - 0.5f) * 0.68f;

	// 2. Patchy thumb-pressed organic ridges (softened & frequency-attenuated so closeups don't shimmer or look tattooed)
	Float3 cell = floor(p * 6.5f);
	Float3 cell_c = cell + 0.5f + (hash33_f(cell) - 0.5f) * 0.45f;
	Float3 d_cell = p * 6.5f - cell_c;
	Float r_swirl = length(d_cell);
	Float ang_swirl = atan2(d_cell.z + 0.35f * d_cell.y, d_cell.x + 1e-4f);
	Float patch_mask = smoothstep(0.56f, 0.14f, r_swirl);
	Float warp = noise3_f(p * 14.0f) * 2.4f;
	Float ridge = sin(r_swirl * 26.0f + ang_swirl * 1.0f + warp) * patch_mask * (0.17f * hf_att);

	// 3. Fine terracotta sand grog speckles (strongly band-limited by pixel_cone)
	Float grog = (noise3_f(p * 48.0f) - 0.5f) * (0.18f * hf_att * hf_att);
	return macro + ridge + grog;
}

inline luisa::compute::Float3 proc_fingerprint_normal(
		luisa::compute::Float3 nor_w,
		luisa::compute::Float3 lp,
		luisa::compute::Float phase_seed,
		luisa::compute::Float detail_scale,
		luisa::compute::Float strength,
		luisa::compute::Float3 fwd_r0,
		luisa::compute::Float3 fwd_r1,
		luisa::compute::Float3 fwd_r2,
		luisa::compute::Bool is_dyn,
		luisa::compute::Float pixel_cone = 0.0f) noexcept {
	using namespace luisa::compute;
	Float hf_att = 1.0f / (1.0f + pow(max(pixel_cone, 0.0f) * 95.0f, 1.75f));
	Float e = max(0.0032f / max(detail_scale, 0.25f), pixel_cone * 0.72f);
	Float h0 = eval_clay_fingerprint_height(lp, phase_seed, detail_scale, hf_att);
	Float hx = eval_clay_fingerprint_height(lp + make_float3(e, 0.0f, 0.0f), phase_seed, detail_scale, hf_att);
	Float hy = eval_clay_fingerprint_height(lp + make_float3(0.0f, e, 0.0f), phase_seed, detail_scale, hf_att);
	Float hz = eval_clay_fingerprint_height(lp + make_float3(0.0f, 0.0f, e), phase_seed, detail_scale, hf_att);
	Float3 grad = make_float3(hx - h0, hy - h0, hz - h0) / max(e, 1e-5f);
	return perturb_normal_from_grad(nor_w, grad * 0.0042f, fwd_r0, fwd_r1, fwd_r2, is_dyn, strength * (0.35f + 0.65f * hf_att));
}

// `proc_kintsugi_veins`: 3D Voronoi F2-F1 recessed fracture seams filled with warm kiln gold.
// Returns float4(gold_mask, groove_bevel_x, groove_bevel_y, groove_bevel_z)
inline luisa::compute::Float4 proc_kintsugi_veins(
		luisa::compute::Float3 lp,
		luisa::compute::Float detail_scale) noexcept {
	using namespace luisa::compute;
	Float3 w = lp * (3.15f * detail_scale);
	Float3 warp = make_float3(
			noise3_f(w * 1.4f + make_float3(1.2f, 3.4f, 5.6f)) - 0.5f,
			noise3_f(w * 1.4f + make_float3(7.1f, 2.3f, 8.9f)) - 0.5f,
			noise3_f(w * 1.4f + make_float3(4.5f, 9.2f, 1.8f)) - 0.5f) * 0.34f;
	Float3 wp = w + warp;
	Float3 v0 = voronoi3_edge(wp);
	Float edge = v0.y; // F2 - F1

	// Crisp 6-12mm gold seam + bevel trench gradient
	Float gold_mask = 1.0f - smoothstep(0.022f, 0.062f, edge);
	Float e = 0.014f;
	Float ex = voronoi3_edge(wp + make_float3(e, 0.0f, 0.0f)).y;
	Float ey = voronoi3_edge(wp + make_float3(0.0f, e, 0.0f)).y;
	Float ez = voronoi3_edge(wp + make_float3(0.0f, 0.0f, e)).y;
	// Recessed trench profile with slightly raised convex gold meniscus in center
	auto trench_h = [](Float d_e) {
		Float groove = -0.35f * (1.0f - smoothstep(0.015f, 0.085f, d_e));
		Float bead = 0.24f * (1.0f - smoothstep(0.0f, 0.036f, d_e));
		return groove + bead;
	};
	Float h0 = trench_h(edge);
	Float3 grad = make_float3(trench_h(ex) - h0, trench_h(ey) - h0, trench_h(ez) - h0) / e;
	return make_float4(gold_mask, grad.x, grad.y, grad.z);
}

// `proc_porcelain_seam`: Industrial mold casting seam at |local_p.x| < 1.5..4mm (ZERO fingerprints!)
inline luisa::compute::Float3 proc_porcelain_seam(
		luisa::compute::Float3 nor_w,
		luisa::compute::Float3 lp,
		luisa::compute::Float3 fwd_r0,
		luisa::compute::Float3 fwd_r1,
		luisa::compute::Float3 fwd_r2,
		luisa::compute::Bool is_dyn,
		luisa::compute::Float &r_seam_mask) noexcept {
	using namespace luisa::compute;
	Float ax = abs(lp.x);
	Float seam = 1.0f - smoothstep(0.0012f, 0.0042f, ax);
	r_seam_mask = seam;
	// Analytical raised seam ridge slope perpendicular to symmetry plane X=0
	Float slope_x = -sign(lp.x) * seam * (1.0f - seam) * 2.2f;
	Float3 grad_loc = make_float3(slope_x, 0.0f, 0.0f);
	return perturb_normal_from_grad(nor_w, grad_loc, fwd_r0, fwd_r1, fwd_r2, is_dyn, 0.65f);
}

// `proc_lacquer_coat`: Multi-layer garish thick paint + orange peel + gravity drips + chipped shell cross-section!
inline void proc_lacquer_coat(
		luisa::compute::Float3 lp,
		luisa::compute::Float shell_integrity,
		luisa::compute::Float thermal,
		luisa::compute::Float3 nor_w,
		luisa::compute::Float3 fwd_r0,
		luisa::compute::Float3 fwd_r1,
		luisa::compute::Float3 fwd_r2,
		luisa::compute::Bool is_dyn,
		luisa::compute::Float3 &io_albedo,
		luisa::compute::Float3 &io_nor,
		luisa::compute::Float &io_rough,
		luisa::compute::Float &io_metal,
		luisa::compute::Float &io_cc,
		luisa::compute::Float &io_cc_r,
		luisa::compute::Float &io_porosity,
		luisa::compute::Float pixel_cone = 0.0f) noexcept {
	using namespace luisa::compute;

	// Bold Paint-Guild layered splatter bands (Crimson #D92B2B / Fake Gold #F0B913 / Cobalt #1D63D4)
	Float drip_y = lp.y + 0.14f * sin(lp.x * 9.0f + lp.z * 7.5f) + 0.07f * sin(lp.x * 23.0f - lp.z * 19.0f);
	Float band_n = noise3_f(lp * 3.8f + make_float3(0.0f, drip_y * 2.5f, 0.0f));
	Float3 col_red = make_float3(0.69f, 0.028f, 0.028f);   // sRGB #D92B2B -> linear
	Float3 col_gold = make_float3(0.87f, 0.48f, 0.008f);   // sRGB #F0B913 -> linear
	Float3 col_blue = make_float3(0.015f, 0.125f, 0.66f);  // sRGB #1D63D4 -> linear

	Float m_gold = smoothstep(0.56f, 0.62f, band_n);
	Float m_blue = smoothstep(0.32f, 0.26f, band_n);
	Float3 paint_col = lerp(col_red, col_gold, m_gold);
	paint_col = lerp(paint_col, col_blue, m_blue);

	// Distinct thick cheap-paint texture: band-limited orange-peel + sluggish gravity drip ridges
	// Intentionally broader, oilier sheen than crisp glass-glazed porcelain!
	Float hf_att = 1.0f / (1.0f + pow(max(pixel_cone, 0.0f) * 85.0f, 1.75f));
	Float heat_blister = 1.0f + smoothstep(0.62f, 0.95f, thermal) * 2.4f;
	Float3 op_p = make_float3(lp.x * 22.0f, lp.y * 13.0f, lp.z * 22.0f);
	Float e = max(0.035f, pixel_cone * 12.0f);
	Float drip_wave = sin(lp.x * 24.0f + noise3_f(lp * 10.0f) * 3.0f);
	Float h0 = noise3_f(op_p) * 0.70f + drip_wave * (0.28f * hf_att);
	Float hx = noise3_f(op_p + make_float3(e, 0.0f, 0.0f)) * 0.70f + sin((lp.x + 0.003f) * 24.0f + noise3_f(lp * 10.0f) * 3.0f) * (0.28f * hf_att);
	Float hy = noise3_f(op_p + make_float3(0.0f, e, 0.0f)) * 0.70f + drip_wave * (0.28f * hf_att);
	Float hz = noise3_f(op_p + make_float3(0.0f, 0.0f, e)) * 0.70f + drip_wave * (0.28f * hf_att);
	Float3 g_op = make_float3(hx - h0, hy - h0, hz - h0) * (3.6f * heat_blister * (0.4f + 0.6f * hf_att));

	// Thick paint-pooling tint darkening at color-band boundaries
	Float band_lip = smoothstep(0.05f, 0.0f, abs(band_n - 0.59f)) + smoothstep(0.05f, 0.0f, abs(band_n - 0.29f));
	io_albedo = paint_col * (1.0f - clamp(band_lip, 0.0f, 1.0f) * 0.16f);
	io_nor = perturb_normal_from_grad(nor_w, g_op, fwd_r0, fwd_r1, fwd_r2, is_dyn, 0.38f);
	// Clearly separate cheap thick lacquer (gummy 0.30..0.38 base + broad 0.135 clearcoat) from hard crisp porcelain glaze!
	io_rough = clamp(lerp(0.30f, 0.38f, m_gold) + (1.0f - hf_att) * 0.10f, 0.24f, 0.58f);
	io_metal = lerp(0.02f, 0.62f, m_gold);
	io_cc = 0.94f;
	io_cc_r = clamp(0.135f + (1.0f - hf_att) * 0.08f, 0.11f, 0.28f);
	io_porosity = 0.0f;

	// Chipped thick paint shell when shell_integrity < 0.99: reveals dark thick cross-section rim + dull raw grey clay core!
	$if (shell_integrity < 0.99f) {
		Float3 vor = voronoi3_edge(lp * 3.6f + make_float3(2.1f, 0.7f, 4.3f));
		Float chip_field = vor.z * 0.72f + noise3_f(lp * 5.2f) * 0.28f;
		Float stripped = smoothstep(shell_integrity - 0.04f, shell_integrity + 0.04f, chip_field);
		Float rim_shadow = smoothstep(shell_integrity - 0.10f, shell_integrity - 0.01f, chip_field) * (1.0f - stripped);
		Float3 raw_clay_core = make_float3(0.20f, 0.175f, 0.155f); // sRGB #7B746C -> linear
		// Darken paint edge lip to simulate 3-8cm thick paint shell overhang shadow
		io_albedo = lerp(io_albedo * (1.0f - rim_shadow * 0.65f), raw_clay_core, stripped);
		io_rough = lerp(io_rough, 0.88f, stripped);
		io_metal = lerp(io_metal, 0.0f, stripped);
		io_cc = lerp(io_cc, 0.0f, stripped);
		io_porosity = lerp(0.0f, 0.92f, stripped);
		// Rough clay bump on exposed core
		$if (stripped > 0.35f) {
			io_nor = proc_fingerprint_normal(nor_w, lp, 0.0f, 1.1f, 0.85f * stripped, fwd_r0, fwd_r1, fwd_r2, is_dyn);
		};
	};
}

// `proc_primer_override`: Smooth pure-white primer (or guild paint) that FLATTENS underlying fingerprints/cracks
// leaving only ultra-fine paintbrush drag marks!
inline void proc_primer_override(
		luisa::compute::Float3 world_p,
		luisa::compute::Float3 geom_nor,
		luisa::compute::Float paint_cover,
		luisa::compute::UInt palette_idx,
		HFSurfaceBRDF &io_surf) noexcept {
	using namespace luisa::compute;
	$if (paint_cover > 0.005f) {
		Float brush = sin(world_p.x * 85.0f + world_p.z * 32.0f + noise3_f(world_p * 18.0f) * 2.5f) * 0.04f;
		Float3 brush_n = normalize(geom_nor + make_float3(brush, 0.0f, -brush * 0.6f));

		Float3 p_col = def(make_float3(0.91f, 0.92f, 0.93f)); // 0: P1 Pure White Primer (#F5F6F7 linear)
		Float p_rough = def(0.44f);
		Float p_metal = def(0.0f);
		Float p_cc = def(0.14f);
		Float p_cc_r = def(0.16f);
		Float p_oil = def(0.0f);

		$if (palette_idx == 1u) { // Guild Crimson
			p_col = make_float3(0.69f, 0.028f, 0.028f);
			p_rough = 0.20f;
			p_cc = 1.0f;
			p_cc_r = 0.06f;
		}
		$elif (palette_idx == 2u) { // Fake Gold
			p_col = make_float3(0.87f, 0.48f, 0.008f);
			p_rough = 0.24f;
			p_metal = 0.55f;
			p_cc = 0.95f;
			p_cc_r = 0.08f;
		}
		$elif (palette_idx == 3u) { // Cobalt
			p_col = make_float3(0.015f, 0.125f, 0.66f);
			p_rough = 0.20f;
			p_cc = 1.0f;
			p_cc_r = 0.06f;
		}
		$elif (palette_idx == 4u) { // P2 Tar Black
			p_col = make_float3(0.003f, 0.0035f, 0.005f);
			p_rough = 0.12f;
			p_cc = 1.0f;
			p_cc_r = 0.09f;
			p_oil = 1.0f;
		};

		Float w = clamp(paint_cover, 0.0f, 1.0f);
		io_surf.albedo = lerp(io_surf.albedo, p_col, w);
		// Key narrative metaphor: primer flattens handcrafted fingerprints/cracks to sterile brush-smooth!
		io_surf.normal = normalize(lerp(io_surf.normal, brush_n, w * 0.92f));
		io_surf.roughness = lerp(io_surf.roughness, p_rough, w);
		io_surf.metallic = lerp(io_surf.metallic, p_metal, w);
		io_surf.clearcoat = lerp(io_surf.clearcoat, p_cc, w);
		io_surf.clearcoat_rough = lerp(io_surf.clearcoat_rough, p_cc_r, w);
		io_surf.porosity = lerp(io_surf.porosity, 0.05f, w);
		io_surf.sss_strength = lerp(io_surf.sss_strength, 0.0f, w);
		io_surf.iridescent_oil = max(io_surf.iridescent_oil, p_oil * w);
	};
}

// ============================================================================
// 2. Main 9-Material Zero-Bitmap Procedural Evaluator (Strict-XIR)
// ============================================================================

inline HFSurfaceBRDF evaluate_material_brdf(
		luisa::compute::UInt mat_id,
		luisa::compute::Float3 world_p,
		luisa::compute::Float3 local_p,
		luisa::compute::Float3 geom_nor,
		luisa::compute::Float curv,
		luisa::compute::Bool is_dyn,
		luisa::compute::Float3 fwd_r0,
		luisa::compute::Float3 fwd_r1,
		luisa::compute::Float3 fwd_r2,
		luisa::compute::Float time_sec,
		luisa::compute::Float dry_crack_in,
		luisa::compute::Float shell_integrity_in,
		luisa::compute::Float kintsugi_glow_in,
		luisa::compute::Float thermal_in,
		luisa::compute::Bool stop_motion_12fps,
		const luisa::compute::BufferVar<HFGpuMaterialDesc> &mat_buf,
		luisa::compute::Float entity_fp_phase = -1.0f,
		luisa::compute::Float kintsugi_wave_y = -2.0f,
		luisa::compute::Float4 crack0 = luisa::make_float4(0.0f),
		luisa::compute::Float4 crack1 = luisa::make_float4(0.0f),
		luisa::compute::UInt crack_count = 0u,
		luisa::compute::Float freeze_ratio = 0.0f,
		luisa::compute::Float pixel_cone = 0.0f) noexcept {
	using namespace luisa::compute;

	UInt mid = min(mat_id, kMaxMaterials - 1u);
	Var<HFGpuMaterialDesc> md = mat_buf.read(mid);

	HFSurfaceBRDF s;
	s.albedo = md.albedo_rough.xyz();
	s.normal = geom_nor;
	s.roughness = md.albedo_rough.w;
	s.metallic = md.metal_cc_pore.x;
	s.clearcoat = md.metal_cc_pore.y;
	s.clearcoat_rough = md.metal_cc_pore.z;
	s.porosity = md.metal_cc_pore.w;
	s.sss_color = md.sss_col_str.xyz();
	s.sss_strength = md.sss_col_str.w;
	s.emissive = md.accent_scale.xyz() * md.detail_emis_wet_fl.y;
	s.thin_leaf_sss = 0.0f;
	s.iridescent_oil = 0.0f;
	s.sparkle_boost = 0.0f;
	s.wet_albedo_scale = md.detail_emis_wet_fl.z;
	s.eff_wetness = 0.0f;
	s.eff_thermal = thermal_in;
	s.eff_snow = 0.0f;
	s.eff_scorch = 0.0f;
	s.eff_shelter = 0.0f;

	Float det_scale = max(md.accent_scale.w, 0.25f);
	Float det_str = md.detail_emis_wet_fl.x;
	// Strictly lock dynamic objects to object-local coordinates (zero slip!), static terrain to FP32 world_p!
	Float3 sp = ite(is_dyn, local_p, world_p);
	// 12fps stop-motion 3-phase fingerprint stepping (uses per-entity exact quantized phase when >= 0!)
	Float fallback_phase = ite(stop_motion_12fps, floor(fmod(floor(time_sec * 12.0f + 1e-4f), 3.0f)), 0.0f);
	Float phase_seed = ite(entity_fp_phase >= 0.0f, entity_fp_phase, fallback_phase);

	$if (mid == uint(HF_AMAT_WASTELAND_EARTH)) {
		// MAT_MUD_SLUDGE / Wasteland Earth: organic mud lumps, subtle ochre variation & bubble pockets
		Float n1 = fbm2_f(sp * (1.25f * det_scale));
		Float n2 = noise3_f(sp * (4.8f * det_scale));
		s.albedo = lerp(s.albedo * 0.68f, md.accent_scale.xyz() * 0.85f, n1 * 0.58f) * (0.86f + 0.24f * curv);
		Float e = 0.028f;
		Float h0 = noise3_f(sp * 3.4f) * 0.7f + noise3_f(sp * 9.5f) * 0.3f;
		Float hx = noise3_f((sp + make_float3(e, 0.0f, 0.0f)) * 3.4f) * 0.7f + noise3_f((sp + make_float3(e, 0.0f, 0.0f)) * 9.5f) * 0.3f;
		Float hy = noise3_f((sp + make_float3(0.0f, e, 0.0f)) * 3.4f) * 0.7f + noise3_f((sp + make_float3(0.0f, e, 0.0f)) * 9.5f) * 0.3f;
		Float hz = noise3_f((sp + make_float3(0.0f, 0.0f, e)) * 3.4f) * 0.7f + noise3_f((sp + make_float3(0.0f, 0.0f, e)) * 9.5f) * 0.3f;
		Float3 gm = make_float3(hx - h0, hy - h0, hz - h0) / e;
		s.normal = perturb_normal_from_grad(geom_nor, gm * 0.12f, fwd_r0, fwd_r1, fwd_r2, is_dyn, det_str);
		s.roughness = clamp(s.roughness + (n2 - 0.5f) * 0.14f, 0.12f, 0.96f);

		// Wave 1 SEM-03: Concept-aligned polygonal hand-baked terracotta slabs + dark dry crevices + localized molten fissures!
		$if (dry_crack_in > 0.10f) {
			Float plate_freq = ite(is_dyn, 2.65f, 1.24f);
			Float3 pw_warp = make_float3(
					noise3_f(sp * (plate_freq * 0.85f) + make_float3(2.1f, 0.5f, 4.7f)) - 0.5f,
					0.0f,
					noise3_f(sp * (plate_freq * 0.85f) + make_float3(7.3f, 1.2f, 3.1f)) - 0.5f) * 0.26f;
			Float3 vp = sp * plate_freq + pw_warp + make_float3(0.9f, 0.3f, 1.7f);
			Float3 v_cr = voronoi3_edge(vp);
			// Organic polygonal slab boundary: snaps baked-mud bridge perimeter along chunky Voronoi clay plates!
			Float edge_macro = (noise3_f(sp * 0.62f + make_float3(4.1f, 0.0f, 1.9f)) - 0.5f) * 0.28f;
			Float edge_jit = ite(is_dyn, 0.0f, (v_cr.z - 0.5f) * 0.44f + edge_macro);
			Float crust_m = smoothstep(0.24f, 0.56f, dry_crack_in + edge_jit);
			// Damp mud shoreline ring right outside the cracked dry terracotta plates
			Float shore_damp = smoothstep(0.08f, 0.34f, dry_crack_in) * (1.0f - crust_m);
			s.albedo *= (1.0f - shore_damp * 0.32f);
			s.roughness = lerp(s.roughness, 0.14f, shore_damp * 0.75f);

			$if (crust_m > 0.01f) {
				// Crisp deep dark dry-clay fissure + beveled ceramic slab shoulder normal
				Float trench = (1.0f - smoothstep(0.022f, 0.095f, v_cr.y)) * crust_m;
				Float lip_bevel = smoothstep(0.03f, 0.16f, v_cr.y) * (1.0f - smoothstep(0.16f, 0.28f, v_cr.y)) * crust_m;
				Float ev = 0.034f;
				Float vx = voronoi3_edge(vp + make_float3(ev, 0.0f, 0.0f)).y;
				Float vz = voronoi3_edge(vp + make_float3(0.0f, 0.0f, ev)).y;
				auto slab_h = [](Float d_e) {
					return smoothstep(0.025f, 0.14f, d_e) * 0.46f;
				};
				Float h_c = slab_h(v_cr.y);
				Float3 g_cr = make_float3(slab_h(vx) - h_c, 0.0f, slab_h(vz) - h_c) / ev;
				s.normal = perturb_normal_from_grad(s.normal, g_cr * (0.30f * crust_m), fwd_r0, fwd_r1, fwd_r2, is_dyn, 1.0f);

				// Warm matte terracotta clay slabs (#B47C56 static / #6E4630 charred boss crust) with rich per-slab tone variation!
				Float3 slab_base = ite(is_dyn, make_float3(0.20f, 0.105f, 0.062f), make_float3(0.42f, 0.242f, 0.140f));
				Float slab_var = lerp(0.80f, 1.18f, v_cr.z) * (0.90f + 0.18f * n2);
				Float3 slab_col = slab_base * slab_var * (1.0f + lip_bevel * 0.18f);
				Float3 crack_dark = make_float3(0.012f, 0.007f, 0.005f);
				s.albedo = lerp(s.albedo, slab_col, crust_m * 0.95f);
				s.albedo = lerp(s.albedo, crack_dark, trench * 0.96f);
				s.roughness = lerp(s.roughness, 0.91f, crust_m * 0.94f);
				s.clearcoat *= (1.0f - crust_m * 0.96f);
				s.sss_strength = lerp(s.sss_strength, 0.15f, crust_m * 0.65f);
				s.sss_color = lerp(s.sss_color, make_float3(0.85f, 0.44f, 0.22f), crust_m * 0.65f);

				// Concept 10b fissure ember glow: dark dry-earth cracks across 70% of slabs, rich molten orange embers in hot inner pockets!
				// Dynamic baked Boss keeps full vivid glowing fissures for instant gameplay telegraph!
				Float deep_core = (1.0f - smoothstep(0.006f, 0.044f, v_cr.y)) * crust_m;
				Float flick = 0.78f + 0.22f * sin(time_sec * 5.2f + sp.x * 3.1f + sp.z * 2.7f);
				Float pocket_n = smoothstep(0.42f, 0.78f, fbm2_f(sp * 0.48f + make_float3(1.4f, 0.0f, 2.3f)));
				Float hot_static = smoothstep(0.75f, 0.96f, thermal_in) * (0.10f + 0.90f * pocket_n);
				Float hot_dyn = smoothstep(0.66f, 0.92f, thermal_in);
				Float hot_crack = ite(is_dyn, hot_dyn, hot_static);
				Float ember_str = ite(is_dyn, hot_crack * deep_core * 3.1f, hot_crack * deep_core * 1.65f) * flick;
				s.emissive += lerp(make_float3(0.95f, 0.14f, 0.012f), make_float3(1.0f, 0.44f, 0.045f), hot_crack * 0.80f) * ember_str;
			};
		};
	}
	$elif (mid == uint(HF_AMAT_LIVE_CLAY)) {
		// MAT_LIVE_CLAY: 3-scale handcrafted fingerprints (pixel_cone AA) + grog speckles + warm edge wear
		Float clay_hf_att = 1.0f / (1.0f + pow(max(pixel_cone, 0.0f) * 90.0f, 1.75f));
		s.normal = proc_fingerprint_normal(geom_nor, sp, phase_seed, det_scale, 0.85f * det_str, fwd_r0, fwd_r1, fwd_r2, is_dyn, pixel_cone);
		Float grog_var = lerp(0.5f, noise3_f(sp * (28.0f * det_scale)), clay_hf_att);
		Float clay_tone = fbm2_f(sp * (3.5f * det_scale));
		// Subtle terracotta warmth & lighter ridge wear from finger handling
		s.albedo = lerp(s.albedo * 0.90f, s.albedo * 1.12f, clay_tone) * (0.91f + 0.18f * curv);
		s.albedo = lerp(s.albedo, s.albedo * 0.78f, smoothstep(0.76f, 0.92f, grog_var) * 0.45f);
		s.roughness = clamp(s.roughness + (grog_var - 0.5f) * 0.12f + (1.0f - clay_hf_att) * 0.06f, 0.18f, 0.96f);

		// Dry craze cracks & pale chalky edges when dry_crack > 0.02
		$if (dry_crack_in > 0.02f) {
			Float3 v_cr = voronoi3_edge(sp * (5.2f * det_scale) + make_float3(0.4f, 1.1f, 2.3f));
			Float crack_m = (1.0f - smoothstep(0.012f, 0.055f, v_cr.y)) * smoothstep(0.02f, 0.45f, dry_crack_in);
			Float chalk_lip = (1.0f - smoothstep(0.04f, 0.16f, v_cr.y)) * (1.0f - crack_m) * dry_crack_in;
			s.albedo = lerp(s.albedo, s.albedo * 0.28f, crack_m * 0.85f);
			s.albedo = lerp(s.albedo, make_float3(0.74f, 0.62f, 0.48f), chalk_lip * 0.48f + dry_crack_in * 0.14f);
			s.roughness = lerp(s.roughness, 0.94f, dry_crack_in * 0.75f);
		};
	}
	$elif (mid == uint(HF_AMAT_PORCELAIN)) {
		// MAT_FIRED_PORCELAIN: ZERO fingerprints! Crisp industrial mold seam + stencil band + dual clearcoat
		Float seam_m = def(0.0f);
		s.normal = proc_porcelain_seam(geom_nor, sp, fwd_r0, fwd_r1, fwd_r2, is_dyn, seam_m);
		// Subtle industrial grey serial band on mid-torso/rim
		Float band = smoothstep(0.02f, 0.0f, abs(sp.y - 0.48f) - 0.025f);
		s.albedo = lerp(s.albedo, md.accent_scale.xyz(), band * 0.55f);
		s.albedo *= (1.0f - seam_m * 0.07f);
		// Thermal shock hairline crazing under extreme heat/damage
		Float craze = max(smoothstep(0.74f, 0.96f, thermal_in), dry_crack_in * 0.75f);
		$if (craze > 0.05f) {
			Float3 vc = voronoi3_edge(sp * 8.5f);
			Float hair = (1.0f - smoothstep(0.008f, 0.028f, vc.y)) * craze;
			s.albedo = lerp(s.albedo, make_float3(0.08f, 0.09f, 0.10f), hair * 0.85f);
			s.clearcoat *= (1.0f - hair * 0.7f);
		};
		// SEM-07: Sharp brittle radial impact star-cracks around hit points (ZERO soft clay dent!)
		$if (crack_count > 0u) {
			auto eval_radial_crack = [&](Float4 ck) {
				Float3 dvec = sp - ck.xyz();
				Float dist = length(dvec);
				Float rad = max(ck.w, 0.15f);
				Float falloff = 1.0f - smoothstep(rad * 0.12f, rad, dist);
				Float ang = atan2(dvec.y, dvec.x + 0.35f * dvec.z + 1e-4f);
				Float warp = noise3_f(sp * 16.0f) * 0.65f;
				Float spoke = abs(sin(ang * 4.5f + warp));
				Float line_m = (1.0f - smoothstep(0.02f, 0.14f, spoke)) * falloff;
				Float ring_m = (1.0f - smoothstep(0.008f, 0.032f, abs(dist - rad * 0.42f))) * falloff * 0.75f;
				Float core_chip = 1.0f - smoothstep(0.01f, 0.045f, dist);
				return clamp(max(max(line_m, ring_m), core_chip), 0.0f, 1.0f);
			};
			Float cm = def(eval_radial_crack(crack0));
			$if (crack_count > 1u) {
				cm = max(cm, eval_radial_crack(crack1));
			};
			$if (cm > 0.02f) {
				s.albedo = lerp(s.albedo, make_float3(0.025f, 0.028f, 0.035f), cm * 0.94f);
				s.roughness = lerp(s.roughness, 0.88f, cm * 0.85f);
				s.clearcoat *= (1.0f - cm * 0.95f);
			};
		};
	}
	$elif (mid == uint(HF_AMAT_KILN_BRICK)) {
		// MAT_INDUSTRIAL_BRICK_BRASS (Kiln Brick): 3D staggered running-bond brick mortar courses + soot
		Float3 bp = sp * (2.6f * det_scale);
		Float row = floor(bp.y * 2.2f);
		Float off_x = fmod(abs(row), 2.0f) * 0.5f;
		Float fx = fract(bp.x + off_x);
		Float fy = fract(bp.y * 2.2f);
		Float fz = fract(bp.z + off_x);
		Float m_x = smoothstep(0.06f, 0.0f, min(fx, 1.0f - fx));
		Float m_y = smoothstep(0.09f, 0.0f, min(fy, 1.0f - fy));
		Float m_z = smoothstep(0.06f, 0.0f, min(fz, 1.0f - fz));
		Float mortar = clamp(max(m_y, max(m_x * (1.0f - abs(geom_nor.x)), m_z * (1.0f - abs(geom_nor.z)))), 0.0f, 1.0f);

		Float brick_id = hash31_f(make_float3(floor(bp.x + off_x), row, floor(bp.z + off_x)));
		Float3 b_tint = lerp(s.albedo * 0.88f, s.albedo * 1.12f, brick_id);
		Float3 mortar_col = make_float3(0.24f, 0.21f, 0.18f);
		Float grain = (noise3_f(sp * 22.0f) - 0.5f) * 0.16f;
		s.albedo = lerp(b_tint * (1.0f + grain), mortar_col, mortar * 0.88f) * (0.86f + 0.24f * curv);
		// Soot darkening near concave crevices
		s.albedo *= lerp(0.72f, 1.0f, smoothstep(0.18f, 0.62f, curv));
		Float3 g_mortar = make_float3(
				ite(fx < 0.08f, -1.0f, ite(fx > 0.92f, 1.0f, 0.0f)),
				ite(fy < 0.11f, -1.2f, ite(fy > 0.89f, 1.2f, 0.0f)),
				ite(fz < 0.08f, -1.0f, ite(fz > 0.92f, 1.0f, 0.0f))) * mortar;
		s.normal = perturb_normal_from_grad(geom_nor, g_mortar * 0.35f, fwd_r0, fwd_r1, fwd_r2, is_dyn, det_str);
		s.roughness = lerp(0.84f, 0.95f, mortar);
	}
	$elif (mid == uint(HF_AMAT_IRON_BRASS)) {
		// MAT_INDUSTRIAL_BRICK_BRASS (Worn Brass Gears for dynamic / Cast Iron + Rust for static)
		Float wear = smoothstep(0.46f, 0.82f, curv);
		Float oil_n = fbm2_f(sp * (5.5f * det_scale));
		$if (is_dyn) {
			// Polished worn brass tooth edges + dark oiled gear roots
			Float3 brass_dark = make_float3(0.22f, 0.14f, 0.045f);
			Float3 brass_bright = md.albedo_rough.xyz(); // #C8963E linear
			s.albedo = lerp(brass_dark, brass_bright * 1.15f, clamp(wear * 0.78f + oil_n * 0.32f, 0.0f, 1.0f));
			s.metallic = 0.90f;
			s.roughness = lerp(0.46f, 0.22f, wear);
		}
		$else {
			// Industrial cast iron + crevice rust (#7D4427)
			Float3 iron_col = make_float3(0.042f, 0.045f, 0.050f);
			Float3 rust_col = md.accent_scale.xyz();
			Float rust_m = smoothstep(0.48f, 0.76f, oil_n * 0.75f + (1.0f - curv) * 0.45f);
			s.albedo = lerp(iron_col, rust_col, rust_m * 0.85f);
			s.metallic = lerp(0.74f, 0.14f, rust_m);
			s.roughness = lerp(0.38f, 0.82f, rust_m);
		};
		Float brushed = (noise3_f(sp * 36.0f) - 0.5f) * 0.14f;
		s.normal = perturb_normal_from_grad(geom_nor, make_float3(brushed, brushed * 0.5f, -brushed), fwd_r0, fwd_r1, fwd_r2, is_dyn, 0.45f * det_str);
	}
	$elif (mid == uint(HF_AMAT_FACTORY_STONE)) {
		Float n_st = fbm2_f(sp * 0.85f);
		Float form_lines = smoothstep(0.92f, 0.99f, abs(sin(sp.y * 1.8f)));
		s.albedo = s.albedo * (0.82f + 0.30f * n_st) * (1.0f - form_lines * 0.16f);
		s.roughness = clamp(0.84f + (0.5f - n_st) * 0.14f, 0.65f, 0.96f);
	}
	$elif (mid == uint(HF_AMAT_KINTSUGI_CLAY)) {
		// MAT_KINTSUGI_CLAY: Aged terracotta clay + 3D Voronoi F2-F1 recessed warm kiln gold veins!
		Float4 kv = proc_kintsugi_veins(sp, det_scale);
		Float gold_m = kv.x;
		Float3 clay_n = proc_fingerprint_normal(geom_nor, sp, phase_seed, det_scale * 0.9f, 0.55f * det_str, fwd_r0, fwd_r1, fwd_r2, is_dyn, pixel_cone);
		Float3 vein_n = perturb_normal_from_grad(clay_n, kv.yzw() * 0.12f, fwd_r0, fwd_r1, fwd_r2, is_dyn, 1.0f);

		Float clay_var = fbm2_f(sp * (4.0f * det_scale));
		Float3 clay_col = s.albedo * (0.84f + 0.28f * clay_var) * (0.90f + 0.18f * curv);
		Float3 gold_col = md.accent_scale.xyz(); // Warm kiln gold #E8B84B linear

		s.albedo = lerp(clay_col, gold_col, gold_m);
		s.normal = vein_n;
		s.roughness = lerp(0.84f, 0.16f, gold_m);
		s.metallic = lerp(0.0f, 0.96f, gold_m);
		// Gold veins are non-porous metal -> rain darkens clay while gold shines brighter!
		s.porosity = lerp(0.95f, 0.0f, gold_m);
		s.sss_strength = lerp(s.sss_strength, 0.0f, gold_m);

		// Traveling warm golden awakening pulse along kintsugi veins (SEM-05 vertical Y wave front!)
		Float pulse = 0.65f + 0.35f * sin(sp.y * 6.5f - time_sec * 3.2f + sp.x * 2.5f);
		Float wave_boost = ite(kintsugi_wave_y > -1.2f,
				1.0f + 2.4f * exp(-((sp.y - kintsugi_wave_y) * (sp.y - kintsugi_wave_y)) * 9.0f),
				1.0f);
		Float glow_amp = max(kintsugi_glow_in, md.detail_emis_wet_fl.y);
		s.emissive = gold_col * (gold_m * glow_amp * pulse * wave_boost * 2.2f);
	}
	$elif (mid == uint(HF_AMAT_GLOSS_LACQUER)) {
		// MAT_GLOSS_LACQUER: Paint Guild garish thick lacquer + orange-peel + chipped shell cross-section!
		proc_lacquer_coat(sp, shell_integrity_in, thermal_in, geom_nor, fwd_r0, fwd_r1, fwd_r2, is_dyn,
				s.albedo, s.normal, s.roughness, s.metallic, s.clearcoat, s.clearcoat_rough, s.porosity, pixel_cone);
	}
	$elif (mid == uint(HF_AMAT_BOTANICAL_GLAZE)) {
		// MAT_BOTANICAL_GLAZE: Lush translucent green sprouts + ceramic wildflower petals & kiln-gold tips!
		Float petal_n = noise3_f(sp * 6.5f);
		Float vein = sin(sp.x * 38.0f + abs(sp.z) * 28.0f) * 0.5f + 0.5f;
		Float is_blossom = smoothstep(0.64f, 0.78f, petal_n) * smoothstep(0.35f, 0.72f, curv);
		Float is_gold_tip = smoothstep(0.82f, 0.94f, curv) * smoothstep(0.55f, 0.75f, petal_n);
		Float3 leaf_col = lerp(s.albedo * 0.78f, md.accent_scale.xyz(), vein * 0.55f + curv * 0.35f);
		Float3 flower_col = lerp(make_float3(0.95f, 0.72f, 0.32f), make_float3(0.94f, 0.42f, 0.48f), fract(petal_n * 7.3f));
		Float3 gold_tip = make_float3(0.86f, 0.56f, 0.10f);

		s.albedo = lerp(leaf_col, flower_col, is_blossom * 0.65f);
		s.albedo = lerp(s.albedo, gold_tip, is_gold_tip * 0.8f);
		s.metallic = lerp(0.0f, 0.85f, is_gold_tip);
		s.roughness = lerp(0.36f, 0.22f, is_blossom);
		s.clearcoat = lerp(0.18f, 0.45f, is_blossom);
		s.thin_leaf_sss = 1.0f - is_gold_tip;
		s.sss_color = make_float3(0.35f, 0.92f, 0.26f);
		s.sss_strength = 0.68f;
		// Subtle gentle life breath emissive at night on glaze buds
		s.emissive = lerp(make_float3(0.08f, 0.24f, 0.10f), gold_tip * 0.55f, is_gold_tip) * 0.22f;
	}
	$elif (mid == uint(HF_AMAT_PRIMER_WHITE)) {
		// MAT_PRIMER_WHITE: Thick uniform pure white primer with fine brush drag
		Float brush = sin(sp.x * 78.0f + sp.y * 18.0f + noise3_f(sp * 14.0f) * 2.0f) * 0.035f;
		s.normal = perturb_normal_from_grad(geom_nor, make_float3(brush, 0.0f, -brush * 0.5f), fwd_r0, fwd_r1, fwd_r2, is_dyn, 0.5f);
		s.albedo = s.albedo * (0.97f + 0.03f * curv);
	}
	$elif (mid == uint(HF_AMAT_WOOD_STRAW)) {
		// Wave 1 refined straw / bamboo / woven timber: directional weave + subtle weft cross-shadowing
		Float hf_w = 1.0f / (1.0f + pow(max(pixel_cone, 0.0f) * 85.0f, 1.6f));
		Float ang_w = atan2(sp.z, sp.x);
		Float rad_w = length(sp.xz());
		Float warp_v = sin(ang_w * 32.0f) * 0.5f + 0.5f;
		Float weft_v = sin(rad_w * 42.0f + sp.y * 28.0f) * 0.5f + 0.5f;
		Float weave = lerp(warp_v, weft_v, step(0.5f, fract(ang_w * 5.0929f + floor(rad_w * 6.5f) * 0.5f)));
		Float grain = sin(sp.x * 34.0f + noise3_f(sp * 9.0f) * 4.5f) * 0.5f + 0.5f;
		Float fiber = lerp(0.5f, noise3_f(make_float3(sp.x * 48.0f, sp.y * 8.0f, sp.z * 48.0f)), hf_w);
		Float pat = lerp(grain * 0.65f + fiber * 0.35f, weave, 0.45f * hf_w);
		s.albedo = lerp(s.albedo * 0.74f, s.albedo * 1.18f, pat) * (0.88f + 0.20f * curv);
		s.normal = perturb_normal_from_grad(geom_nor, make_float3((pat - 0.5f) * 0.28f, (weft_v - 0.5f) * 0.14f, (fiber - 0.5f) * 0.20f) * hf_w, fwd_r0, fwd_r1, fwd_r2, is_dyn, det_str);
	}
	$elif (mid == uint(HF_AMAT_EMISSIVE_LAMP)) {
		s.emissive = s.albedo * 3.8f;
		s.roughness = 0.20f;
		s.clearcoat = 0.65f;
	}
	$elif (mid == uint(HF_AMAT_GLASS_CONDUIT)) {
		// Solid fallback when glass is placed as dynamic SDF geometry (main transparent glass runs in Pass 2C!)
		Float swirl = sin(sp.y * 10.0f - time_sec * 3.2f + atan2(sp.z, sp.x) * 3.0f) * 0.5f + 0.5f;
		Float3 c5 = lerp(make_float3(0.86f, 0.12f, 0.18f), make_float3(0.08f, 0.68f, 0.88f), swirl);
		s.albedo = lerp(make_float3(0.72f, 0.84f, 0.90f), c5, 0.55f);
		s.roughness = 0.08f;
		s.clearcoat = 1.0f;
		s.clearcoat_rough = 0.04f;
		s.emissive = c5 * 0.65f;
	}
	$elif (mid == uint(HF_AMAT_TAR_BLACK)) {
		// P2 Tar Black: ultra-low albedo + sticky glossy oil-slick iridescence!
		Float swirl = noise3_f(sp * 7.5f + make_float3(0.0f, time_sec * 0.18f, 0.0f));
		s.albedo = make_float3(0.0028f, 0.0032f, 0.0046f);
		s.roughness = 0.14f;
		s.clearcoat = 1.0f;
		s.clearcoat_rough = 0.085f;
		s.iridescent_oil = 0.85f + 0.15f * swirl;
		s.normal = perturb_normal_from_grad(geom_nor, make_float3(swirl - 0.5f, 0.0f, (noise3_f(sp * 11.0f) - 0.5f)) * 0.22f, fwd_r0, fwd_r1, fwd_r2, is_dyn, 0.8f);
	}
	$elif (mid == uint(HF_AMAT_CELADON_GLAZE)) {
		// Wave 1 / Spike 9 · MAT_CELADON_GLAZE: Song Dynasty jade-celadon porcelain + fine ice-crackle + delicate warm kintsugi gold veins!
		Float hf_cel = 1.0f / (1.0f + pow(max(pixel_cone, 0.0f) * 80.0f, 1.6f));
		Float jade_var = fbm2_f(sp * (2.8f * det_scale));
		// Deeper jade pooling in concave robe folds, paler luminous celadon on raised ridges
		Float3 jade_deep = s.albedo * make_float3(0.76f, 0.88f, 0.84f);
		Float3 jade_high = s.albedo * make_float3(1.12f, 1.14f, 1.10f);
		Float3 base_cel = lerp(jade_deep, jade_high, clamp(curv * 0.72f + jade_var * 0.35f, 0.0f, 1.0f));

		// Delicate Song ice-crackle glaze craze (band-limited so zero close-up shimmer)
		Float3 vc_ice = voronoi3_edge(sp * (6.8f * det_scale) + make_float3(0.7f, 1.9f, 0.4f));
		Float ice_cr = (1.0f - smoothstep(0.008f, 0.026f, vc_ice.y)) * 0.26f * hf_cel;
		base_cel = lerp(base_cel, base_cel * 0.62f, ice_cr);

		// Fine gleaming kiln-gold kintsugi seams running delicately across the celadon body
		Float4 kv = proc_kintsugi_veins(sp, det_scale * 0.85f);
		Float gold_m = smoothstep(0.28f, 0.78f, kv.x);
		Float3 gold_col = md.accent_scale.xyz(); // Warm kiln gold #E8B84B linear

		s.albedo = lerp(base_cel, gold_col, gold_m);
		s.normal = perturb_normal_from_grad(geom_nor, kv.yzw() * 0.09f, fwd_r0, fwd_r1, fwd_r2, is_dyn, 1.0f);
		s.roughness = lerp(0.22f, 0.14f, gold_m);
		s.metallic = lerp(0.0f, 0.96f, gold_m);
		s.clearcoat = lerp(0.92f, 0.15f, gold_m);
		s.clearcoat_rough = 0.082f;
		s.porosity = 0.0f;
		s.sss_color = md.sss_col_str.xyz();
		s.sss_strength = lerp(0.44f, 0.0f, gold_m);

		// Traveling luminous golden kintsugi awakening pulse + soft serene celadon aura
		Float pulse = 0.70f + 0.30f * sin(sp.y * 5.8f - time_sec * 2.8f + sp.x * 2.2f);
		Float wave_boost = ite(kintsugi_wave_y > -1.2f,
				1.0f + 2.4f * exp(-((sp.y - kintsugi_wave_y) * (sp.y - kintsugi_wave_y)) * 9.0f),
				1.0f);
		Float glow_amp = max(kintsugi_glow_in, md.detail_emis_wet_fl.y);
		s.emissive = gold_col * (gold_m * glow_amp * pulse * wave_boost * 2.4f) +
				md.sss_col_str.xyz() * (0.045f * (0.4f + 0.6f * curv));
	}
	$elif (mid == uint(HF_AMAT_GLOWING_EMBERS_KILN)) {
		// Wave 1 / Spike 9 · MAT_GLOWING_EMBERS_KILN: 3D charred kiln coal chunks x blazing incandescent orange-gold ember crevices!
		Float3 ep = sp * (5.2f * det_scale) + make_float3(0.4f, time_sec * 0.18f, 1.2f);
		Float3 vc = voronoi3_edge(ep);
		Float coal_chunk = smoothstep(0.045f, 0.19f, vc.y);
		Float crevice = 1.0f - coal_chunk;
		Float heat_w = 0.72f + 0.28f * sin(time_sec * 4.8f + sp.x * 6.5f - sp.z * 5.2f + vc.z * 6.28f);
		Float core_rad = 1.0f - smoothstep(0.08f, 0.68f, length(sp.xz()));
		Float ember_heat = clamp(crevice * 0.92f + core_rad * 0.48f + (1.0f - vc.z) * 0.22f, 0.0f, 1.0f) * heat_w;

		// Charred matte kiln charcoal top (#120B08) vs rich deep crimson->amber->orange-gold hearth core!
		Float3 char_col = make_float3(0.012f, 0.007f, 0.005f) * (0.75f + 0.50f * vc.z);
		Float3 c_red = make_float3(0.92f, 0.09f, 0.006f);
		Float3 c_amber = make_float3(1.00f, 0.34f, 0.022f);
		Float3 c_gold = make_float3(1.00f, 0.68f, 0.16f);
		Float3 flame_col = ite(ember_heat < 0.55f,
				lerp(c_red, c_amber, ember_heat / 0.55f),
				lerp(c_amber, c_gold, (ember_heat - 0.55f) / 0.45f));

		s.albedo = lerp(char_col, flame_col * 0.28f, crevice * 0.45f);
		s.roughness = 0.94f;
		s.clearcoat = 0.0f;
		s.porosity = 0.0f;
		// Self-luminous coal fissures (deep fiery amber-orange without flat-clipping entire bowl white!)
		s.emissive = flame_col * (pow(ember_heat, 1.55f) * (1.85f + core_rad * 1.10f));
	}
	$elif (mid == uint(HF_AMAT_TERRACOTTA_PAVING)) {
		// Wave 1 / Spike 9 · MAT_TERRACOTTA_PAVING: Hand-sculpted warm terracotta plaza / stepping slabs
		Float3 pv = sp * (1.55f * det_scale);
		Float3 v_p = voronoi3_edge(pv + make_float3(0.3f, 0.0f, 0.8f));
		Float mortar = 1.0f - smoothstep(0.016f, 0.058f, v_p.y);
		Float n_t = fbm2_f(sp * 3.4f);
		s.albedo = s.albedo * lerp(0.86f, 1.14f, v_p.z) * (0.90f + 0.18f * n_t) * (0.92f + 0.16f * curv);
		s.albedo = lerp(s.albedo, make_float3(0.08f, 0.052f, 0.038f), mortar * 0.72f);
		s.roughness = lerp(0.82f, 0.94f, mortar);
	}
	$elif (mid == uint(HF_AMAT_WOVEN_CRAFT)) {
		// Wave 1 / Spike 9 · MAT_WOVEN_CRAFT: Smooth band-limited organic bamboo/straw radial fiber weave (zero checkerboard aliasing!)
		Float hf_w = 1.0f / (1.0f + pow(max(pixel_cone, 0.0f) * 145.0f, 1.85f));
		Float ang_w = atan2(sp.z, sp.x);
		Float rad_w = length(sp.xz());
		Float strand = sin(ang_w * 20.0f + noise3_f(sp * 7.5f) * 1.6f) * 0.5f + 0.5f;
		Float coil = sin((rad_w + sp.y * 0.55f) * 34.0f) * 0.5f + 0.5f;
		Float grain = fbm2_f(sp * 9.0f);
		Float pat = lerp(0.50f, strand * 0.50f + coil * 0.30f + grain * 0.20f, hf_w);
		Float weave_ao = lerp(0.84f, 1.09f, pat);
		s.albedo = s.albedo * weave_ao * (0.92f + 0.14f * curv);
		s.normal = perturb_normal_from_grad(geom_nor, make_float3((strand - 0.5f) * 0.16f, 0.0f, (coil - 0.5f) * 0.16f) * hf_w, fwd_r0, fwd_r1, fwd_r2, is_dyn, det_str);
		s.roughness = clamp(s.roughness + (1.0f - pat) * 0.08f, 0.28f, 0.94f);
	}
	$elif (mid == uint(HF_AMAT_STONEWARE_BISQUE)) {
		// Concept v2 High-Craft MAT_STONEWARE_BISQUE: Fine matte sandy ceramic clay + dark kiln iron-oxide sesame
		// speckles (铁锈芝麻点) + warm toasted-umber sculptural crevice staining!
		Float hf_sw = 1.0f / (1.0f + pow(max(pixel_cone, 0.0f) * 115.0f, 1.75f));
		Float clay_mottle = fbm2_f(sp * (4.2f * det_scale) + make_float3(0.7f, 1.3f, 2.1f));
		Float fine_grog = lerp(0.5f, noise3_f(sp * (38.0f * det_scale)), hf_sw);

		// Authentic sparse dark iron-oxide sesame flecks baked into stoneware body!
		Float3 sc_p = sp * (36.0f * det_scale);
		Float3 sc_cell = floor(sc_p);
		Float3 sc_f = fract(sc_p) - 0.5f;
		Float3 sc_h = hash33_f(sc_cell + make_float3(3.1f, 7.7f, 1.9f));
		Float dot_d = length(sc_f - (sc_h - 0.5f) * 0.62f);
		Float sesame = smoothstep(0.19f, 0.04f, dot_d) * smoothstep(0.62f, 0.92f, sc_h.z) * hf_sw;

		// Subtle silky-matte fine stoneware sandy micro-grain (gentle! never bumpy walnut wrinkles on faces!)
		Float e_sw = 0.008f;
		Float h0_sw = noise3_f(sp * (9.5f * det_scale)) * 0.45f + noise3_f(sp * (42.0f * det_scale)) * (0.55f * hf_sw);
		Float hx_sw = noise3_f((sp + make_float3(e_sw, 0.0f, 0.0f)) * (9.5f * det_scale)) * 0.45f + noise3_f((sp + make_float3(e_sw, 0.0f, 0.0f)) * (42.0f * det_scale)) * (0.55f * hf_sw);
		Float hy_sw = noise3_f((sp + make_float3(0.0f, e_sw, 0.0f)) * (9.5f * det_scale)) * 0.45f + noise3_f((sp + make_float3(0.0f, e_sw, 0.0f)) * (42.0f * det_scale)) * (0.55f * hf_sw);
		Float hz_sw = noise3_f((sp + make_float3(0.0f, 0.0f, e_sw)) * (9.5f * det_scale)) * 0.45f + noise3_f((sp + make_float3(0.0f, 0.0f, e_sw)) * (42.0f * det_scale)) * (0.55f * hf_sw);
		Float3 g_sw = make_float3(hx_sw - h0_sw, hy_sw - h0_sw, hz_sw - h0_sw) / e_sw;
		s.normal = perturb_normal_from_grad(geom_nor, g_sw * 0.0085f, fwd_r0, fwd_r1, fwd_r2, is_dyn, det_str);

		// Warm kiln-toasted umber crevice staining + pale chalky convex highlights
		Float crevice_st = 1.0f - smoothstep(0.18f, 0.50f, curv);
		Float ridge_lift = smoothstep(0.58f, 0.88f, curv);
		Float3 base_sw = s.albedo * lerp(0.92f, 1.08f, clay_mottle) * (1.0f + (fine_grog - 0.5f) * 0.07f);
		base_sw = lerp(base_sw, base_sw * make_float3(0.52f, 0.39f, 0.30f), crevice_st * 0.65f);
		base_sw *= (1.0f + ridge_lift * 0.06f);
		base_sw = lerp(base_sw, base_sw * make_float3(0.28f, 0.20f, 0.16f), sesame * 0.72f);
		s.albedo = base_sw;
		s.roughness = clamp(s.roughness + (fine_grog - 0.5f) * 0.08f + crevice_st * 0.08f, 0.70f, 0.96f);
		s.clearcoat = 0.0f;
	}
	$elif (mid == uint(HF_AMAT_CRACKLED_GLAZE)) {
		// Concept v2 High-Craft MAT_CRACKLED_GLAZE: Satin hand-brushed antique stoneware glaze (N1 ivory coat &
		// ochre-yellow hat!) with subtle glaze pooling, delicate tea-stained hairline craquelure, sparse iron flecks,
		// and warm antique-umber rim patina along crevices & chipped glaze borders!
		Float hf_cg = 1.0f / (1.0f + pow(max(pixel_cone, 0.0f) * 110.0f, 1.75f));
		Float pool_n = fbm2_f(sp * (3.6f * det_scale) + make_float3(2.3f, 0.8f, 5.1f));
		Float brush_n = noise3_f(make_float3(sp.x * 16.0f, sp.y * 42.0f, sp.z * 16.0f) * det_scale);

		// Delicate antique stoneware hairline craquelure (开片)
		Float3 vc_cg = voronoi3_edge(sp * (10.5f * det_scale) + make_float3(1.4f, 3.2f, 0.9f));
		Float crack_line = (1.0f - smoothstep(0.006f, 0.020f, vc_cg.y)) * 0.17f * hf_cg;

		// Subtle iron specks peeking through semi-opaque stoneware glaze
		Float3 sp_c = sp * (32.0f * det_scale);
		Float3 sp_h = hash33_f(floor(sp_c) + make_float3(5.2f, 2.7f, 8.1f));
		Float speck = smoothstep(0.16f, 0.04f, length(fract(sp_c) - 0.5f - (sp_h - 0.5f) * 0.55f)) *
				smoothstep(0.72f, 0.95f, sp_h.x) * 0.48f * hf_cg;

		// Ultra-soft ceramic glaze undulation (gentle handmade kiln sheen, never noisy!)
		Float e_cg = 0.012f;
		Float h0_cg = fbm2_f(sp * (7.5f * det_scale)) + brush_n * (0.10f * hf_cg);
		Float hx_cg = fbm2_f((sp + make_float3(e_cg, 0.0f, 0.0f)) * (7.5f * det_scale)) + brush_n * (0.10f * hf_cg);
		Float hy_cg = fbm2_f((sp + make_float3(0.0f, e_cg, 0.0f)) * (7.5f * det_scale)) + brush_n * (0.10f * hf_cg);
		Float hz_cg = fbm2_f((sp + make_float3(0.0f, 0.0f, e_cg)) * (7.5f * det_scale)) + brush_n * (0.10f * hf_cg);
		s.normal = perturb_normal_from_grad(geom_nor, make_float3(hx_cg - h0_cg, hy_cg - h0_cg, hz_cg - h0_cg) / e_cg * 0.014f, fwd_r0, fwd_r1, fwd_r2, is_dyn, det_str);

		// Crevice & chipped-glaze border warm tea-umber antique stain (works hand-in-hand with PhaseTree seam_ao!)
		Float crevice_cg = 1.0f - smoothstep(0.16f, 0.48f, curv);
		Float rim_thin = smoothstep(0.66f, 0.92f, curv);
		Float3 gl_col = s.albedo * lerp(0.92f, 1.07f, pool_n);
		gl_col = lerp(gl_col, gl_col * make_float3(0.54f, 0.41f, 0.29f), crevice_cg * 0.62f);
		gl_col = lerp(gl_col, gl_col * make_float3(0.86f, 0.74f, 0.60f), rim_thin * 0.24f);
		gl_col = lerp(gl_col, gl_col * make_float3(0.54f, 0.42f, 0.30f), crack_line);
		gl_col = lerp(gl_col, gl_col * make_float3(0.32f, 0.23f, 0.17f), speck);
		s.albedo = gl_col;
		s.roughness = clamp(s.roughness + (0.5f - pool_n) * 0.10f + crack_line * 0.24f + crevice_cg * 0.14f, 0.24f, 0.85f);
		s.clearcoat = clamp(s.clearcoat * (1.0f - crevice_cg * 0.65f - crack_line * 0.75f), 0.0f, 0.65f);
	}
	$elif (mid == uint(HF_AMAT_HAMMERED_BRONZE)) {
		// Concept v2 High-Craft MAT_HAMMERED_BRONZE: Hand-hammered Voronoi dimples + oxidized patina hollows + burnished rim!
		Float hf_br = 1.0f / (1.0f + pow(max(pixel_cone, 0.0f) * 105.0f, 1.75f));
		Float3 bp_h = sp * (22.0f * det_scale);
		Float e_b = 0.025f;
		Float d0_b = voronoi3_edge(bp_h).x;
		Float dx_b = voronoi3_edge(bp_h + make_float3(e_b, 0.0f, 0.0f)).x;
		Float dy_b = voronoi3_edge(bp_h + make_float3(0.0f, e_b, 0.0f)).x;
		Float dz_b = voronoi3_edge(bp_h + make_float3(0.0f, 0.0f, e_b)).x;
		// Concave peen dimple gradient (dimple center is depressed, rim ridge is raised)
		Float3 g_peen = make_float3(dx_b - d0_b, dy_b - d0_b, dz_b - d0_b) / e_b;
		s.normal = perturb_normal_from_grad(geom_nor, g_peen * (0.14f * hf_br), fwd_r0, fwd_r1, fwd_r2, is_dyn, det_str);

		Float patina_n = fbm2_f(sp * (7.5f * det_scale));
		Float burnish = clamp(smoothstep(0.46f, 0.80f, curv) * 0.72f + smoothstep(0.32f, 0.68f, d0_b) * 0.35f, 0.0f, 1.0f);
		Float3 dark_pat = md.accent_scale.xyz(); // Oxidized bronze #52391E
		Float3 bright_br = s.albedo * 1.18f;
		s.albedo = lerp(dark_pat, bright_br, clamp(burnish * 0.75f + patina_n * 0.32f, 0.0f, 1.0f));
		s.metallic = lerp(0.68f, 0.94f, burnish);
		s.roughness = lerp(0.52f, 0.24f, burnish);
	};

	// Freeze-lock pale crystalline ice crust sheen when entity is frozen solid (wetness>0.30 & thermal<0.28)!
	$if (freeze_ratio > 0.05f) {
		Float fr = clamp(freeze_ratio, 0.0f, 1.0f);
		Float ice_n = noise3_f(sp * 14.0f);
		Float3 ice_col = make_float3(0.72f, 0.84f, 0.94f);
		s.albedo = lerp(s.albedo, ice_col, fr * (0.28f + 0.24f * ice_n));
		s.roughness = lerp(s.roughness, 0.52f, fr * 0.72f);
		s.clearcoat = max(s.clearcoat, fr * 0.38f);
		s.clearcoat_rough = lerp(s.clearcoat_rough, 0.24f, fr * 0.65f);
		s.sss_color = lerp(s.sss_color, make_float3(0.45f, 0.72f, 0.96f), fr * 0.65f);
	};

	return s;
}

// Wave 1 / Spike 9 · Zero-VRAM-overhead Per-Op Craft Tint application (preserves procedural stoneware/glaze/bronze micro-detail!)
inline void apply_craft_tint(
		luisa::compute::UInt tint_id,
		luisa::compute::UInt mat_id,
		const luisa::compute::BufferVar<HFGpuMaterialDesc> &mat_buf,
		const luisa::compute::BufferVar<HFGpuCraftTintDesc> &tint_buf,
		HFSurfaceBRDF &io_surf) noexcept {
	using namespace luisa::compute;
	$if (tint_id > 0u & tint_id < kMaxCraftTints) {
		Var<HFGpuCraftTintDesc> td = tint_buf.read(tint_id);
		Float3 tcol = td.albedo_rough.xyz();
		Float r_mix = clamp(td.mix_emis_metal_cc.x, 0.0f, 1.0f);
		// Recover procedural detail ratio (speckles, craquelure, kiln mottling, crevice staining) relative to base material albedo!
		Float3 base_alb = mat_buf.read(min(mat_id, kMaxMaterials - 1u)).albedo_rough.xyz();
		Float ref_luma = dot(base_alb, make_float3(0.299f, 0.587f, 0.114f));
		Float cur_luma = dot(io_surf.albedo, make_float3(0.299f, 0.587f, 0.114f));
		Float luma_mod = ite(ref_luma > 0.025f, clamp(cur_luma / max(ref_luma, 0.025f), 0.34f, 1.48f), 1.0f);
		Float3 ch_mod = clamp(io_surf.albedo / max(base_alb, make_float3(0.04f)), make_float3(0.40f), make_float3(1.45f));
		Float min_base = min(base_alb.x, min(base_alb.y, base_alb.z));
		Float3 detail_mod = ite(min_base > 0.04f, lerp(make_float3(luma_mod), ch_mod, 0.58f), make_float3(luma_mod));
		io_surf.albedo = lerp(io_surf.albedo * tcol, tcol * detail_mod, r_mix);
		io_surf.roughness = clamp(io_surf.roughness + td.albedo_rough.w, 0.04f, 0.98f);
		io_surf.metallic = clamp(io_surf.metallic + td.mix_emis_metal_cc.z, 0.0f, 1.0f);
		io_surf.clearcoat = clamp(io_surf.clearcoat + td.mix_emis_metal_cc.w, 0.0f, 1.0f);
		io_surf.emissive += tcol * max(td.mix_emis_metal_cc.y, 0.0f);
	};
}

// ============================================================================
// 3. Unified Weather, Day/Night & Water/Fire Environmental Material Modifier
//    (Zero special-case material explosion — Spike 4 Section II.1B & A6)
// ============================================================================

inline void apply_env_material_modifier(
		luisa::compute::Float3 world_p,
		luisa::compute::Float3 geom_nor,
		luisa::compute::Float3 view_dir,
		luisa::compute::Float time_sec,
		luisa::compute::Float4 gbuf3a, // voxel wetness, thermal, snow_frost, dry_crack_scorch
		luisa::compute::Float4 gbuf3b, // paint_cover, shell_integrity, shelter, emissive_acc
		luisa::compute::UInt palette_idx,
		const luisa::compute::BufferVar<HFGpuEnvVolume> &env_vols,
		const luisa::compute::Var<HFGpuEnvLightingUniforms> &eu,
		HFSurfaceBRDF &io_surf) noexcept {
	using namespace luisa::compute;

	Float rain = eu.env_rain_snow_temp.x;
	Float snow_g = eu.env_rain_snow_temp.y;
	Float amb_temp = eu.env_rain_snow_temp.z;
	UInt vol_cnt = min(eu.counts_flags.y, kMaxLocalEnvVolumes);

	UInt ld_flags = as<uint>(eu.lookdev_pcov_pal_lt_sm.w);
	Bool ld_on = (ld_flags & 1u) != 0u;
	Float ld_wet = ite(ld_on, eu.lookdev_wet_dry_sh_kg.x, 0.0f);
	Float ld_paint = ite(ld_on, eu.lookdev_pcov_pal_lt_sm.x, 0.0f);
	UInt ld_pal = as<uint>(eu.lookdev_pcov_pal_lt_sm.y);

	// 1. Apply Primer / Paint Override first (flattens underlying normals before weather hits it!)
	Float eff_paint = clamp(max(gbuf3b.x, ld_paint), 0.0f, 1.0f);
	UInt eff_pal = ite(ld_paint > gbuf3b.x, ld_pal, palette_idx);
	proc_primer_override(world_p, geom_nor, eff_paint, eff_pal, io_surf);

	// 2. Accumulate LocalEnvVolume[] fields (Shelter, Water capillary, Fire 3-zone thermal, Paint spray)
	Float shelter = def(gbuf3b.z);
	Float water_submerged = def(0.0f);
	Float water_capillary = def(0.0f);
	Float fire_thermal = def(0.0f);
	Float local_paint = def(0.0f);
	UInt local_paint_pal = def(0u);

	$for (vi, vol_cnt) {
		Var<HFGpuEnvVolume> vol = env_vols.read(vi);
		UInt vtype = as<uint>(vol.pos_type.w);
		Float3 vc = vol.pos_type.xyz();
		Float3 ve = vol.ext_p0.xyz();

		$if (vtype == uint(HF_ENV_VOL_SHELTER)) {
			// Box or conical roof shelter protecting everything inside & below roof Y!
			Float shape = vol.p1_p2_p3_pad.x;
			Float soft = max(vol.ext_p0.w, 0.05f);
			$if (shape > 0.5f) {
				// Conical brim shelter (e.g. Ceramic Douli hat brim)
				Float horiz = length(world_p.xz() - vc.xz());
				Float in_r = 1.0f - smoothstep(ve.x - soft, ve.x + soft, horiz);
				Float under_roof = smoothstep(vc.y + 0.08f, vc.y - 0.12f, world_p.y) * smoothstep(vc.y - ve.y - 0.2f, vc.y - ve.y + 0.1f, world_p.y);
				shelter = max(shelter, in_r * under_roof);
			}
			$else {
				// Box roof shelter (e.g. Old Brick Kiln shed)
				Float3 dbox = abs(world_p - vc) - ve;
				Float m_xz = 1.0f - smoothstep(-soft, soft, max(dbox.x, dbox.z));
				// Shelters floor and interior up to roof underside (leaves roof TOP exposed to snow/rain!)
				Float m_y = smoothstep(vc.y + ve.y + 0.05f, vc.y + ve.y - 0.15f, world_p.y) *
						smoothstep(vc.y - ve.y - 0.25f, vc.y - ve.y + 0.05f, world_p.y);
				shelter = max(shelter, m_xz * m_y);
			};
		}
		$elif (vtype == uint(HF_ENV_VOL_WATER)) {
			// Shallow water basin: water_y = vc.y + ve.y
			Float water_y = vc.y + ve.y;
			Float2 d_xz = abs(world_p.xz() - vc.xz()) - ve.xz();
			Float dist_xz = max(d_xz.x, d_xz.y);
			// Footprints + 0.45m horizontal shore margin for capillary absorption on edge columns/bricks
			Float horiz_in = 1.0f - smoothstep(-0.08f, 0.45f, dist_xz);
			$if (horiz_in > 0.001f) {
				Float h_above = world_p.y - water_y;
				$if (h_above <= 0.015f & world_p.y >= vc.y - ve.y - 0.35f) {
					water_submerged = max(water_submerged, horiz_in);
				}
				$elif (h_above > 0.015f & h_above < 0.38f) {
					// Monotonic exponential vertical capillary wicking band (0..0.35m -> r < -0.95!)
					Float cap = exp(-h_above / 0.135f) * smoothstep(0.36f, 0.02f, h_above);
					water_capillary = max(water_capillary, cap * horiz_in);
				};
			};
		}
		$elif (vtype == uint(HF_ENV_VOL_FIRE_HEAT)) {
			// Radial 3-zone kiln fire thermal field
			Float outer_r = max(ve.x, 0.5f);
			Float core_r = max(ve.y, 0.25f);
			Float inten = max(vol.ext_p0.w, 0.0f);
			Float d_f = length(world_p - vc);
			$if (d_f < outer_r * 1.15f) {
				// Maps d=0..core_r -> thermal 0.85..1.0; core_r..outer_r -> thermal 0.78..0.0
				Float t_core = 1.0f - smoothstep(core_r * 0.55f, core_r * 1.15f, d_f);
				Float t_mid = 1.0f - smoothstep(core_r * 0.45f, outer_r, d_f);
				Float f_val = clamp((t_mid * 0.78f + t_core * 0.32f) * inten, 0.0f, 1.0f);
				fire_thermal = max(fire_thermal, f_val);
			};
		}
		$elif (vtype == uint(HF_ENV_VOL_PAINT_SPRAY)) {
			Float rad = max(ve.x, 0.2f);
			Float d_p = length(world_p - vc);
			Float m_p = (1.0f - smoothstep(rad * 0.65f, rad, d_p)) * vol.ext_p0.w;
			$if (m_p > local_paint) {
				local_paint = m_p;
				local_paint_pal = cast<uint>(floor(vol.p1_p2_p3_pad.x + 0.5f));
			};
		};
	};

	$if (local_paint > 0.01f) {
		proc_primer_override(world_p, geom_nor, local_paint, local_paint_pal, io_surf);
	};

	Float exposed = 1.0f - clamp(shelter, 0.0f, 1.0f);

	// 3. Resolve unified physical state (wetness, thermal, snow_frost, scorch)
	Float base_thermal = clamp(max(gbuf3a.y, lerp(amb_temp, 0.5f, 0.35f)), 0.0f, 1.0f);
	// Combine fire_thermal: maps fire_thermal in [0..1] onto thermal [0.50 .. 1.0]
	Float thermal = clamp(max(base_thermal, 0.45f + fire_thermal * 0.58f), 0.0f, 1.0f);
	// Submerged water cools down heat
	thermal = lerp(thermal, 0.28f, water_submerged * 0.85f);

	// Rain wetness (blocked by shelter!)
	Float rain_wet = rain * exposed * smoothstep(-0.25f, 0.55f, geom_nor.y + 0.25f);
	Float pore_f = smoothstep(0.15f, 0.65f, io_surf.porosity);

	// Capillary wicking ONLY applies to porous materials (porosity > 0.5)!
	// Dense/hydrophobic materials (porcelain, gloss lacquer, brass, glass) get ZERO capillary above waterline!
	Float eff_capillary = water_capillary * pore_f;
	Float wetness = clamp(max(max(gbuf3a.x, ld_wet), max(rain_wet, max(water_submerged, eff_capillary))), 0.0f, 1.0f);

	// Pre-fire snow accumulation: upward-facing weight * exposed * (global snow + voxel snow)
	Float snow_edge_n = noise3_f(world_p * 2.8f) * 0.14f;
	Float up_snow_w = clamp((geom_nor.y - 0.44f + snow_edge_n) * 3.1f, 0.0f, 1.0f);
	Float raw_snow_field = clamp(max(gbuf3a.z, snow_g), 0.0f, 1.0f) * exposed;
	Float pre_fire_snow = clamp(raw_snow_field * up_snow_w * 1.18f, 0.0f, 1.0f);
	// Vertical/side thin hoarfrost in heavy snow
	Float raw_frost = raw_snow_field * (1.0f - up_snow_w) * 0.52f;
	// Submerged water melts snow immediately
	pre_fire_snow *= (1.0f - water_submerged);
	raw_frost *= (1.0f - water_submerged);

	// 4. Fire 3-Zone Interaction (Core Scorch / Melt-Ring / Dry-Out)!
	//    - Core (thermal > 0.78): snow=0, wetness=0, scorch & ember glow!
	//    - Mid  (0.55 < thermal <= 0.78): snow retreats sharply; IF snow was present, MELTWATER surges wetness > 0.65!
	Float melt_cut = smoothstep(0.54f, 0.76f, thermal);
	Float core_scorch = smoothstep(0.76f, 0.94f, thermal);
	Float snow_after_fire = pre_fire_snow * (1.0f - smoothstep(0.52f, 0.72f, thermal));
	Float frost_after_fire = raw_frost * (1.0f - smoothstep(0.50f, 0.68f, thermal));

	// Dark glossy Melt Ring right where fire melts snow (thermal in 0.55..0.80 & pre_fire_snow > 0.05)!
	Float melt_ring_band = smoothstep(0.52f, 0.64f, thermal) * (1.0f - smoothstep(0.76f, 0.87f, thermal));
	Float snow_source_near = clamp(max(raw_snow_field, gbuf3a.z), 0.0f, 1.0f);
	Float melt_ring_wet = melt_ring_band * snow_source_near * 0.92f;

	// Core heat dries out baseline wetness, while melt ring & Pass 0B dynamic melt surge inject rich dark meltwater!
	Float dyn_melt_surge = ite(gbuf3a.x > 0.25f & gbuf3a.z > 0.02f, gbuf3a.x * 0.94f, 0.0f);
	wetness = wetness * (1.0f - smoothstep(0.68f, 0.86f, thermal));
	wetness = clamp(max(wetness, max(melt_ring_wet, dyn_melt_surge)), 0.0f, 1.0f);

	// 5. Apply Water & Rain Response (Porous Darkening vs Hydrophobic Beads/Drips)
	$if (wetness > 0.005f) {
		// Porous: strong physical darkening (lowest ~0.48-0.55) + lowered roughness + water film clearcoat
		Float dark_mul = lerp(1.0f, io_surf.wet_albedo_scale, wetness * pore_f);
		io_surf.albedo *= dark_mul;
		io_surf.roughness = lerp(io_surf.roughness, 0.20f, wetness * lerp(0.45f, 0.86f, pore_f));
		io_surf.clearcoat = max(io_surf.clearcoat, wetness * lerp(0.55f, 0.48f, pore_f));
		io_surf.clearcoat_rough = lerp(io_surf.clearcoat_rough, 0.10f, wetness * 0.75f);

		// Hydrophobic materials in rain: high-tension beads & scrolling vertical gravity drip streaks!
		$if (pore_f < 0.35f & rain_wet > 0.05f) {
			Float drip_t = time_sec * 1.45f;
			Float streak = sin(world_p.x * 46.0f + world_p.z * 42.0f) *
					smoothstep(0.45f, 0.92f, noise3_f(make_float3(world_p.x * 16.0f, world_p.y * 5.0f + drip_t, world_p.z * 16.0f)));
			Float beads = smoothstep(0.66f, 0.95f, noise3_f(world_p * 52.0f));
			Float side_w = 1.0f - abs(geom_nor.y);
			Float3 drip_n = make_float3(streak * 0.12f, -beads * 0.08f, -streak * 0.10f) * (rain_wet * (0.4f + 0.6f * side_w));
			io_surf.normal = normalize(io_surf.normal + drip_n);
		};
		// Horizontal raindrop concentric ripples strictly on low exposed wet mud/water basin floor (never dry ledges or baked crust!)
		$if (wetness > 0.45f & thermal < 0.60f & rain_wet > 0.20f & geom_nor.y > 0.85f & world_p.y < 0.35f) {
			Float2 rc = floor(world_p.xz() * 2.6f);
			Float2 rf = fract(world_p.xz() * 2.6f) - 0.5f;
			Float r_ph = fract(time_sec * 1.15f + hash31_f(make_float3(rc.x, 0.0f, rc.y)));
			Float r_d = length(rf);
			Float ring = sin((r_d - r_ph * 0.44f) * 34.0f) * exp(-abs(r_d - r_ph * 0.44f) * 16.0f) * (1.0f - r_ph);
			Float2 r_dir = rf / max(r_d, 1e-3f);
			io_surf.normal = normalize(io_surf.normal + make_float3(r_dir.x, 0.0f, r_dir.y) * (ring * rain_wet * 0.06f));
		};
	};

	// 6. Apply Fire Scorch, Baked Cracks & Blackbody Ember Glow (thermal > 0.78)
	// Note: Preserve warm matte terracotta plates on baked mud while keeping crisp scorched cracks & ember crevices!
	$if (core_scorch > 0.01f) {
		Float3 v_sc = voronoi3_edge(world_p * 1.85f + make_float3(1.7f, 0.3f, 2.9f));
		Float deep_cr = (1.0f - smoothstep(0.018f, 0.072f, v_sc.y)) * core_scorch;
		// Gentle localized char near extreme core (thermal > 0.86) without turning entire warm bridge pitch black
		Float extreme_core = smoothstep(0.84f, 0.98f, thermal);
		Float3 soot_col = make_float3(0.045f, 0.026f, 0.018f);
		io_surf.albedo = lerp(io_surf.albedo, soot_col, extreme_core * lerp(0.32f, 0.52f, pore_f));
		io_surf.albedo = lerp(io_surf.albedo, make_float3(0.010f, 0.006f, 0.004f), deep_cr * 0.85f);
		io_surf.roughness = lerp(io_surf.roughness, 0.92f, core_scorch * 0.75f);
		io_surf.clearcoat *= (1.0f - core_scorch * 0.78f);

		// Warm kiln-ember glow strictly inside deep cracks & incandescent core edges (never flat-washing plates!)
		Float ember_flick = 0.76f + 0.24f * sin(time_sec * 6.2f + world_p.x * 4.5f + world_p.z * 3.8f);
		Float ember_m = smoothstep(0.84f, 0.99f, thermal) * (0.06f + 0.94f * deep_cr) * ember_flick;
		io_surf.emissive += make_float3(1.00f, 0.14f, 0.012f) * (ember_m * 2.1f);
	};

	// 7. Apply Snow & Hoarfrost (Fluffy micro-normal + cool blue SSS + View-Dependent Ice Sparkle Glint!)
	$if (snow_after_fire > 0.01f) {
		Float3 snow_albedo = make_float3(0.76f, 0.82f, 0.89f); // Crisp cool-white linear snow (won't clip under AgX!)
		Float snow_bump = (noise3_f(world_p * 18.0f) - 0.5f) * 0.16f;
		Float3 snow_n = normalize(geom_nor + make_float3(snow_bump, 0.0f, -snow_bump * 0.8f));

		io_surf.albedo = lerp(io_surf.albedo, snow_albedo, snow_after_fire * 0.94f);
		io_surf.normal = normalize(lerp(io_surf.normal, snow_n, snow_after_fire * 0.85f));
		io_surf.roughness = lerp(io_surf.roughness, 0.50f, snow_after_fire * 0.85f);
		io_surf.metallic = lerp(io_surf.metallic, 0.0f, snow_after_fire);
		io_surf.clearcoat = lerp(io_surf.clearcoat, 0.18f, snow_after_fire);
		io_surf.sss_color = lerp(io_surf.sss_color, make_float3(0.45f, 0.68f, 0.95f), snow_after_fire * 0.85f);
		io_surf.sss_strength = lerp(io_surf.sss_strength, 0.26f, snow_after_fire);

		// View-dependent high-frequency Ice Crystal Sparkle Glint (delicate 1px micro-facets!)
		Float3 cell_s = floor(world_p * 96.0f);
		Float3 micro_n = normalize(hash33_f(cell_s) * 2.0f - 1.0f + geom_nor * 1.4f);
		Float3 h_sp = normalize(view_dir + eu.key_dir_int.xyz());
		Float glint = pow(clamp(dot(micro_n, h_sp), 0.0f, 1.0f), 112.0f);
		io_surf.sparkle_boost = max(io_surf.sparkle_boost, glint * snow_after_fire * 3.8f);
	}
	$elif (frost_after_fire > 0.01f) {
		// Translucent white hoarfrost on vertical / cold surfaces
		io_surf.albedo = lerp(io_surf.albedo, make_float3(0.70f, 0.78f, 0.86f), frost_after_fire * 0.38f);
		io_surf.roughness = lerp(io_surf.roughness, 0.64f, frost_after_fire * 0.65f);
		io_surf.clearcoat *= (1.0f - frost_after_fire * 0.45f);
	};

	io_surf.eff_wetness = wetness;
	io_surf.eff_thermal = thermal;
	io_surf.eff_snow = snow_after_fire;
	io_surf.eff_scorch = core_scorch;
	io_surf.eff_shelter = clamp(shelter, 0.0f, 1.0f);
}

// ============================================================================
// 4. Physical Microfacet GGX + Clearcoat + Wrap SSS + Oil Iridescence BRDF
// ============================================================================

inline luisa::compute::Float3 eval_pbr_direct_light(
		const HFSurfaceBRDF &s,
		luisa::compute::Float3 V,
		luisa::compute::Float3 L,
		luisa::compute::Float3 light_rad,
		luisa::compute::Float clay_backlit_trans) noexcept {
	using namespace luisa::compute;
	Float3 N = s.normal;
	Float3 H = normalize(V + L);
	Float NdotL = clamp(dot(N, L), 0.0f, 1.0f);
	Float NdotV = max(dot(N, V), 1e-4f);
	Float NdotH = clamp(dot(N, H), 0.0f, 1.0f);
	Float VdotH = clamp(dot(V, H), 0.0f, 1.0f);

	// Energy-conserving Wrap Diffuse for living clay & organic terracotta warmth!
	Float wrap = s.sss_strength * 0.92f; // Live clay sss=0.38 -> wrap ~= 0.35!
	Float raw_ndotl = dot(N, L);
	Float wrap_diff = clamp((raw_ndotl + wrap) / ((1.0f + wrap) * (1.0f + wrap)), 0.0f, 1.0f);
	// Warm subsurface bleed right along terminator band (where clay scatters light internally)
	Float terminator = smoothstep(-wrap, 0.28f, raw_ndotl) * smoothstep(0.68f, 0.05f, raw_ndotl);
	Float3 sss_term = s.sss_color * (terminator * s.sss_strength * 0.55f + clay_backlit_trans * s.sss_strength * 0.65f);

	// Two-sided thin-leaf botanical backlit translucency: pow(saturate(dot(-V, L + N*0.3)), 3.0)
	$if (s.thin_leaf_sss > 0.05f) {
		Float back_l = pow(clamp(dot(-V, normalize(L + N * 0.30f)), 0.0f, 1.0f), 3.0f);
		sss_term += s.sss_color * (back_l * s.thin_leaf_sss * 0.95f);
	};

	// Base GGX specular lobe
	Float a = max(s.roughness * s.roughness, 0.015f);
	Float a2 = a * a;
	Float denom_d = NdotH * NdotH * (a2 - 1.0f) + 1.0f;
	Float D = a2 / max(3.14159265f * denom_d * denom_d, 1e-5f);
	Float k_g = (s.roughness + 1.0f);
	k_g = (k_g * k_g) * 0.125f;
	Float G_v = NdotV / (NdotV * (1.0f - k_g) + k_g);
	Float G_l = max(NdotL, 1e-4f) / (max(NdotL, 1e-4f) * (1.0f - k_g) + k_g);
	Float G = G_v * G_l;

	Float3 F0 = lerp(make_float3(0.04f), s.albedo, s.metallic);
	Float fres_p = pow(1.0f - VdotH, 5.0f);
	Float3 F = F0 + (1.0f - F0) * fres_p;

	Float3 spec_base = (D * G * F) / max(4.0f * NdotV * max(NdotL, 1e-4f), 1e-4f);
	Float3 kD = (1.0f - F) * (1.0f - s.metallic);
	Float3 diff_col = kD * s.albedo * (wrap_diff / 3.14159265f) + (1.0f - s.metallic) * sss_term * (1.0f / 3.14159265f);

	// Top Dual-Layer Clearcoat Lobe (IOR=1.55 -> F0=0.0465, crisp glazed porcelain & glossy lacquer!)
	Float3 spec_cc = def(make_float3(0.0f));
	$if (s.clearcoat > 0.01f) {
		Float ac = max(s.clearcoat_rough * s.clearcoat_rough, 0.004f);
		Float ac2 = ac * ac;
		Float dc_den = NdotH * NdotH * (ac2 - 1.0f) + 1.0f;
		Float Dc = ac2 / max(3.14159265f * dc_den * dc_den, 1e-5f);
		Float Fc = 0.0465f + (1.0f - 0.0465f) * fres_p;
		Float Gc = 0.25f / max(VdotH * VdotH, 0.12f);
		Float cc_val = Dc * Fc * Gc * s.clearcoat;
		Float3 cc_tint = make_float3(1.0f);
		// P2 Tar Black iridescent thin-film oil slick sheen!
		$if (s.iridescent_oil > 0.05f) {
			Float phase = (1.0f - NdotV) * 9.5f;
			Float3 oil_rgb = make_float3(0.55f + 0.45f * cos(phase), 0.55f + 0.45f * cos(phase + 2.1f), 0.55f + 0.45f * cos(phase + 4.2f));
			cc_tint = lerp(cc_tint, oil_rgb * 1.45f, s.iridescent_oil * (0.45f + 0.55f * (1.0f - NdotV)));
		};
		spec_cc = cc_tint * cc_val;
		// Attenuate under-layer slightly by clearcoat Fresnel
		diff_col *= (1.0f - Fc * s.clearcoat * 0.65f);
	};

	Float3 total = (diff_col + (spec_base + spec_cc) * NdotL) * light_rad;
	total += make_float3(s.sparkle_boost * NdotL) * light_rad;
	return total;
}

} // namespace mat_lib
} // namespace hf

#endif // HF_LUISA_RENDERER_ENABLED
