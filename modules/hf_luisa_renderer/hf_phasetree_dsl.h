#pragma once

#include "hf_sdf_ir.h"

#ifdef HF_LUISA_RENDERER_ENABLED

#include <luisa/dsl/struct.h>
#include <luisa/dsl/sugar.h>
#include <luisa/dsl/syntax.h>
#include <luisa/runtime/buffer.h>

// ============================================================================
// The PhaseTree: Multiphase Signed Distance Fields (Galin et al., SIGGRAPH 2026)
// HatFactory Modded Godot 4.8-rc · Strict-XIR C++20 Embedded Luisa DSL Module
//
// Features:
//  - Exact 1-Lipschitz 8-Phase Algebra (Phase8 in registers, ZERO local spills)
//  - All core paper operators: Set, ThinShell, Over, Under, ContactSmooth,
//    Layered, SmoothLayered, PhaseDifference, PhaseIntersect, Change,
//    PhaseSmoothOver, Shrink, Remove, Interface, Push/Pop subtree stack
//  - Procedural Voronoi Chip / Kintsugi Veins & Gravity Lacquer Drip Mask ops
//  - Shared High-Craft Primitive Library (incl. SPLINE_RIBBON, ARCH_VAULT,
//    CYLINDER, and crisp trapezoidal GEAR_WHEEL v2)
//  - Compact 8-Byte Top-2 PhaseVoxel Packing & Sparse 64^3 Object-Local
//    PhaseBrick Dual-Path Trilinear Reconstruction (sub-voxel sharp interfaces
//    + exact single-phase normal evaluation + cross-phase proximity channels)
//
// Deliberately includes ZERO Godot headers.
// ============================================================================

struct HFGpuSdfOp;

// 32-byte PhaseTree runtime uniforms passed to Pass 1 / Pass 2A / Pass 2C / Pass 3
struct HFGpuPhaseTreeUniforms {
	luisa::uint4 mode_flags;   // x = sdf_backend (0=legacy, 1=pt_analytic, 2=pt_brick), y = pt_flags (b0=refract, b1=cross_shade), z = reserved, w = reserved
	luisa::float4 split_params; // x = compare_split_x (0=off, 0..1=left legacy / right phasetree), yzw = reserved
};

LUISA_STRUCT(HFGpuPhaseTreeUniforms, mode_flags, split_params) {};

namespace hf {
namespace pt_dsl {

static constexpr float kPtInf = 1e4f;
static constexpr uint32_t kPtEmptyPhase = 255u;
static constexpr float kPtLocalDistRange = 8.0f;
static constexpr float kPtLocalDistScale = 4095.0f; // 8 * 4095 = 32760 <= 32767 (0.244mm precision)
static constexpr float kPtLocalDistInv = 1.0f / 4095.0f;

// Pure register 8-phase vector (ZERO stack/local-memory spills on Vulkan Strict-XIR!)
struct HFPhase8 {
	luisa::compute::Float4 lo; // phases 0..3
	luisa::compute::Float4 hi; // phases 4..7
};

struct HFUnpackedPhaseVoxel {
	luisa::compute::Float d0;
	luisa::compute::Float d1;
	luisa::compute::UInt m0;
	luisa::compute::UInt m1;
	luisa::compute::Float prox_a; // [0..1] water / moisture proximity
	luisa::compute::Float prox_b; // [0..1] ember / lacquer-lip proximity
};

struct HFSampledPhaseCell {
	luisa::compute::Float d0;
	luisa::compute::Float d1;
	luisa::compute::UInt m0;
	luisa::compute::UInt m1;
	luisa::compute::Float prox_a;
	luisa::compute::Float prox_b;
	luisa::compute::Bool is_uniform;
	luisa::compute::Float safe_step;
};

// ============================================================================
// 1. 1-Lipschitz Primitives & Smooth Boolean Primitives (Paper App 9.3)
// ============================================================================

inline luisa::compute::Float pt_op_su(luisa::compute::Float a, luisa::compute::Float b, luisa::compute::Float r) noexcept {
	using namespace luisa::compute;
	// Exact 1-Lipschitz IQ cubic polynomial smooth-min with blend bandwidth `r` (matches HF-DSL `smin` scale, zero 6x balloon bloat!)
	Float kk = max(r, 1e-4f);
	Float h = max(kk - abs(a - b), 0.0f) / kk;
	Float su = min(a, b) - h * h * h * kk * (1.0f / 6.0f);
	return ite(r > 1e-5f, su, min(a, b));
}

inline luisa::compute::Float pt_op_sd(luisa::compute::Float a, luisa::compute::Float b, luisa::compute::Float r) noexcept {
	using namespace luisa::compute;
	Float kk = max(r, 1e-4f);
	Float h = max(kk - abs(a + b), 0.0f) / kk;
	Float sd = max(a, -b) + h * h * h * kk * (1.0f / 6.0f);
	return ite(r > 1e-5f, sd, max(a, -b));
}

inline luisa::compute::Float3 pt_refract(luisa::compute::Float3 I, luisa::compute::Float3 N, luisa::compute::Float eta) noexcept {
	using namespace luisa::compute;
	Float ndoti = dot(N, I);
	Float k = 1.0f - eta * eta * (1.0f - ndoti * ndoti);
	return ite(k < 0.0f, make_float3(0.0f), eta * I - (eta * ndoti + sqrt(max(k, 0.0f))) * N);
}

inline luisa::compute::Float pt_sd_capsule(luisa::compute::Float3 p, luisa::compute::Float3 a, luisa::compute::Float3 b, luisa::compute::Float r) noexcept {
	using namespace luisa::compute;
	Float3 pa = p - a;
	Float3 ba = b - a;
	Float h = clamp(dot(pa, ba) / max(dot(ba, ba), 1e-6f), 0.0f, 1.0f);
	return length(pa - ba * h) - r;
}

inline luisa::compute::Float pt_sd_cylinder(luisa::compute::Float3 p, luisa::compute::Float3 a, luisa::compute::Float3 b, luisa::compute::Float r, luisa::compute::Float round_r) noexcept {
	using namespace luisa::compute;
	Float3 ba = b - a;
	Float3 pa = p - a;
	Float baba = max(dot(ba, ba), 1e-6f);
	Float paba = dot(pa, ba);
	Float x = length(pa * baba - ba * paba) - r * baba;
	Float y = abs(paba - baba * 0.5f) - baba * 0.5f;
	Float x2 = x * x;
	Float y2 = y * y * baba;
	Float d = ite(max(x, y) < 0.0f, -min(x2, y2), ite(x > 0.0f, x2, 0.0f) + ite(y > 0.0f, y2, 0.0f));
	Float sgn = ite(d < 0.0f, -1.0f, ite(d > 0.0f, 1.0f, 0.0f));
	return (sgn * sqrt(abs(d)) / baba) - round_r;
}

inline luisa::compute::Float pt_sd_capped_cone(luisa::compute::Float3 p, luisa::compute::Float h, luisa::compute::Float r1, luisa::compute::Float r2) noexcept {
	using namespace luisa::compute;
	Float2 q = make_float2(length(p.xz()), p.y);
	Float2 k1 = make_float2(r2, h);
	Float2 k2 = make_float2(r2 - r1, 2.0f * h);
	Float ca_x = q.x - min(q.x, ite(q.y < 0.0f, r1, r2));
	Float ca_y = abs(q.y) - h;
	Float2 ca = make_float2(ca_x, ca_y);
	Float2 cb = q - k1 + k2 * clamp(dot(k1 - q, k2) / max(dot(k2, k2), 1e-6f), 0.0f, 1.0f);
	Float s = ite(cb.x < 0.0f & ca.y < 0.0f, -1.0f, 1.0f);
	return s * sqrt(min(dot(ca, ca), dot(cb, cb)));
}

// Flattened / twisted 4-segment quadratic Bezier ribbon (clay hair tufts, scarves, lapel bands!)
inline luisa::compute::Float pt_sd_spline_ribbon(
		luisa::compute::Float3 q,
		luisa::compute::Float3 pA,
		luisa::compute::Float3 pB,
		luisa::compute::Float3 pC,
		luisa::compute::Float w0,
		luisa::compute::Float t0,
		luisa::compute::Float w1,
		luisa::compute::Float t1,
		luisa::compute::Float twist_rad,
		luisa::compute::Float grow_t,
		luisa::compute::Bool grow_active,
		luisa::compute::Float op_frac) noexcept {
	using namespace luisa::compute;
	Float t_max_seg = ite(grow_active, clamp((grow_t - op_frac * 0.35f) / max(1.0f - op_frac * 0.35f, 0.15f), 0.0f, 1.0f), 1.0f);
	Float best_d = def(1e5f);
	$if (t_max_seg > 0.015f) {
		Float3 prev_pt = pA;
		$for (seg, 4u) {
			Float t_next = cast<float>(seg + 1u) * 0.25f * t_max_seg;
			Float om = 1.0f - t_next;
			Float3 next_pt = (om * om) * pA + (2.0f * om * t_next) * pB + (t_next * t_next) * pC;
			Float seg_mid = (cast<float>(seg) + 0.5f) * 0.25f * t_max_seg;
			Float3 seg_v = next_pt - prev_pt;
			Float seg_len = max(length(seg_v), 1e-4f);
			Float3 fwd = seg_v / seg_len;
			// Build deterministic ribbon frame (right, normal) perpendicular to fwd
			Float3 up_ref = ite(abs(fwd.y) < 0.92f, make_float3(0.0f, 1.0f, 0.0f), make_float3(1.0f, 0.0f, 0.0f));
			Float3 right0 = normalize(cross(up_ref, fwd));
			Float3 up0 = cross(fwd, right0);
			Float ang = twist_rad * seg_mid;
			Float ca = cos(ang), sa = sin(ang);
			Float3 right = right0 * ca + up0 * sa;
			Float3 normal = -right0 * sa + up0 * ca;

			Float3 rel = q - (prev_pt + next_pt) * 0.5f;
			Float lx = dot(rel, right);
			Float ly = dot(rel, normal);
			Float lz = dot(rel, fwd);

			Float half_w = max(lerp(w0, w1, seg_mid), 0.004f);
			Float half_t = max(lerp(t0, t1, seg_mid), 0.002f);
			Float half_l = seg_len * 0.52f;
			Float r_bevel = min(half_t, half_w) * 0.85f;
			Float3 box_e = make_float3(max(half_w - r_bevel, 0.001f), max(half_t - r_bevel, 0.0005f), half_l);
			Float3 bv = abs(make_float3(lx, ly, lz)) - box_e;
			Float d_seg = length(max(bv, make_float3(0.0f))) + min(max(bv.x, max(bv.y, bv.z)), 0.0f) - r_bevel;
			best_d = pt_op_su(best_d, d_seg, min(half_t, 0.015f));
			prev_pt = next_pt;
		};
	};
	return best_d;
}

// Parametric arched vault / kiln opening (p0.xyz=pos, p0.w=span_w, p1.x=wall_h, p1.y=depth, p1.z=arch_r, p1.w=round, p2.x=thickness)
inline luisa::compute::Float pt_sd_arch_vault(
		luisa::compute::Float3 p,
		luisa::compute::Float span_w,
		luisa::compute::Float wall_h,
		luisa::compute::Float depth,
		luisa::compute::Float arch_r,
		luisa::compute::Float round_r) noexcept {
	using namespace luisa::compute;
	// Outer masonry block with rounded arch crown
	Float3 outer_b = abs(p - make_float3(0.0f, wall_h * 0.5f, 0.0f)) - make_float3(span_w, wall_h * 0.5f, depth);
	Float d_outer = length(max(outer_b, make_float3(0.0f))) + min(max(outer_b.x, max(outer_b.y, outer_b.z)), 0.0f) - round_r;
	// Inner arched tunnel cutout (rectangular lower passage + semicircular top barrel)
	Float arch_cy = max(wall_h - arch_r * 1.25f, arch_r * 0.45f);
	Float d_rect = max(abs(p.x) - arch_r, p.y - arch_cy);
	Float d_cyl = length(make_float2(p.x, p.y - arch_cy)) - arch_r;
	Float d_tunnel_2d = min(d_rect, d_cyl);
	Float d_tunnel = max(d_tunnel_2d, abs(p.z) - (depth + 0.08f));
	return max(d_outer, -d_tunnel);
}

// Deterministic 3D hash, value noise & Voronoi F2-F1 for procedural PhaseTree ops (Kintsugi & glaze chips!)
inline luisa::compute::Float3 pt_hash33(luisa::compute::Float3 p) noexcept {
	using namespace luisa::compute;
	Float3 q = fract(p * make_float3(0.1031f, 0.1030f, 0.0973f));
	q += dot(q, q.yxz() + 33.33f);
	return fract((q.xxy() + q.yxx()) * q.zyx());
}

inline luisa::compute::Float pt_hash31(luisa::compute::Float3 p) noexcept {
	using namespace luisa::compute;
	Float3 q = fract(p * 0.1031f);
	q += dot(q, q.zyx() + 31.32f);
	return fract((q.x + q.y) * q.z);
}

inline luisa::compute::Float pt_noise3(luisa::compute::Float3 p) noexcept {
	using namespace luisa::compute;
	Float3 i = floor(p);
	Float3 f = fract(p);
	Float3 u = f * f * (3.0f - 2.0f * f);
	Float n000 = pt_hash31(i + make_float3(0.0f, 0.0f, 0.0f));
	Float n100 = pt_hash31(i + make_float3(1.0f, 0.0f, 0.0f));
	Float n010 = pt_hash31(i + make_float3(0.0f, 1.0f, 0.0f));
	Float n110 = pt_hash31(i + make_float3(1.0f, 1.0f, 0.0f));
	Float n001 = pt_hash31(i + make_float3(0.0f, 0.0f, 1.0f));
	Float n101 = pt_hash31(i + make_float3(1.0f, 0.0f, 1.0f));
	Float n011 = pt_hash31(i + make_float3(0.0f, 1.0f, 1.0f));
	Float n111 = pt_hash31(i + make_float3(1.0f, 1.0f, 1.0f));
	Float nx00 = lerp(n000, n100, u.x);
	Float nx10 = lerp(n010, n110, u.x);
	Float nx01 = lerp(n001, n101, u.x);
	Float nx11 = lerp(n011, n111, u.x);
	return lerp(lerp(nx00, nx10, u.y), lerp(nx01, nx11, u.y), u.z);
}

inline luisa::compute::Float pt_fbm2(luisa::compute::Float3 p) noexcept {
	using namespace luisa::compute;
	return pt_noise3(p) * 0.65f + pt_noise3(p * 2.09f + make_float3(11.3f, 5.7f, 8.9f)) * 0.35f;
}

inline luisa::compute::Float pt_fbm3(luisa::compute::Float3 p) noexcept {
	using namespace luisa::compute;
	return pt_noise3(p) * 0.54f +
			pt_noise3(p * 2.11f + make_float3(11.3f, 5.7f, 8.9f)) * 0.30f +
			pt_noise3(p * 4.33f + make_float3(23.1f, 14.9f, 3.7f)) * 0.16f;
}

// Parametric concave-flared, pleated, open-bottom ceramic bell robe / sleeve / hat brim!
inline luisa::compute::Float pt_sd_hollow_bell(
		luisa::compute::Float3 p,
		luisa::compute::Float h,
		luisa::compute::Float r_bot,
		luisa::compute::Float r_top,
		luisa::compute::Float wall_t,
		luisa::compute::Float round_r,
		luisa::compute::Float flare_pow,
		luisa::compute::Float pleat_amp,
		luisa::compute::Float pleat_freq,
		luisa::compute::Float ellip_z,
		luisa::compute::Float hem_wave) noexcept {
	using namespace luisa::compute;
	Float hh = max(h, 0.01f);
	Float fp = max(flare_pow, 0.25f);
	Float ez = max(ellip_z, 0.35f);
	Float2 pxz = make_float2(p.x, p.z / ez);
	Float r_cur = length(pxz);
	Float ang = atan2(pxz.y, pxz.x);
	Float h_bot_off = hem_wave * sin(ang * 2.0f - 0.6f);
	Float y_bot = -hh + h_bot_off;
	Float u = clamp((p.y - y_bot) / max(hh - y_bot, 0.02f), 0.0f, 1.0f);
	Float t_bell = pow(1.0f - u, fp);
	Float pleat = pleat_amp * t_bell * sin(ang * max(pleat_freq, 1.0f) + 0.45f);
	Float target_r = lerp(r_top, r_bot, t_bell) + pleat;
	Float dr_dy = abs(r_bot - r_top) * fp / max(2.0f * hh, 0.02f);
	Float lip = 1.0f / sqrt(1.0f + dr_dy * dr_dy + abs(pleat_amp) * max(pleat_freq, 1.0f) * 0.65f);
	Float d_rad = (r_cur - target_r) * lip * min(ez, 1.0f);
	Float d_y = max(y_bot - p.y, p.y - hh);
	Float d_solid = min(max(d_rad, d_y), 0.0f) + length(max(make_float2(d_rad, d_y), make_float2(0.0f)));
	// Carve wall thickness strictly INWARD from target_r so outer radius == r_bot/r_top exactly (zero outward bloat!)
	Float d_side = max(d_rad, -(d_rad + wall_t));
	Float d_shell = min(max(d_side, d_y), 0.0f) + length(max(make_float2(d_side, d_y), make_float2(0.0f)));
	Float d_top = max(d_rad, abs(p.y - (hh - wall_t * 0.55f)) - wall_t * 0.55f);
	Float d_hollow = min(d_shell, d_top);
	return ite(wall_t > 0.001f, d_hollow, d_solid) - round_r;
}

// Returns float3(F1, F2 - F1 edge_dist, cell_hash)
inline luisa::compute::Float3 pt_voronoi3_edge(luisa::compute::Float3 x) noexcept {
	using namespace luisa::compute;
	Float3 n = floor(x);
	Float3 f = fract(x);
	Float md1 = def(8.0f);
	Float md2 = def(8.0f);
	Float cid = def(0.0f);
	$for (k, -1, 2) {
		$for (j, -1, 2) {
			$for (i, -1, 2) {
				Float3 g = make_float3(cast<float>(i), cast<float>(j), cast<float>(k));
				Float3 o = pt_hash33(n + g) * 0.80f + 0.10f;
				Float3 r = g + o - f;
				Float d = dot(r, r);
				$if (d < md1) {
					md2 = md1;
					md1 = d;
					cid = o.x;
				}
				$elif (d < md2) {
					md2 = d;
				};
			};
		};
	};
	Float f1 = sqrt(max(md1, 1e-6f));
	Float f2 = sqrt(max(md2, 1e-6f));
	return make_float3(f1, f2 - f1, cid);
}

// ============================================================================
// 2. Exact 1-Lipschitz Phase8 Algebra (Galin et al., SIGGRAPH 2026)
// ============================================================================

inline HFPhase8 pt8_inf() noexcept {
	using namespace luisa::compute;
	HFPhase8 p;
	p.lo = make_float4(kPtInf);
	p.hi = make_float4(kPtInf);
	return p;
}

inline luisa::compute::Float pt4_get(luisa::compute::Float4 v, luisa::compute::UInt i) noexcept {
	using namespace luisa::compute;
	Float r = v.x;
	r = ite(i == 1u, v.y, r);
	r = ite(i == 2u, v.z, r);
	r = ite(i == 3u, v.w, r);
	return r;
}

inline luisa::compute::Float4 pt4_set_lane(luisa::compute::Float4 v, luisa::compute::UInt i, luisa::compute::Float val) noexcept {
	using namespace luisa::compute;
	return make_float4(
			ite(i == 0u, val, v.x),
			ite(i == 1u, val, v.y),
			ite(i == 2u, val, v.z),
			ite(i == 3u, val, v.w));
}

inline luisa::compute::Float pt4_min_phase(luisa::compute::Float4 v) noexcept {
	return min(min(v.x, v.y), min(v.z, v.w));
}

inline luisa::compute::UInt pt4_min_index(luisa::compute::Float4 v) noexcept {
	using namespace luisa::compute;
	UInt i01 = ite(v.y < v.x, 1u, 0u);
	Float v01 = min(v.x, v.y);
	UInt i23 = ite(v.w < v.z, 3u, 2u);
	Float v23 = min(v.z, v.w);
	return ite(v23 < v01, i23, i01);
}

inline luisa::compute::Float pt8_get(const HFPhase8 &v, luisa::compute::UInt i) noexcept {
	using namespace luisa::compute;
	return ite(i < 4u, pt4_get(v.lo, i), pt4_get(v.hi, i - 4u));
}

inline HFPhase8 pt8_set_lane(const HFPhase8 &v, luisa::compute::UInt i, luisa::compute::Float val) noexcept {
	using namespace luisa::compute;
	HFPhase8 out = v;
	out.lo = ite(i < 4u, pt4_set_lane(v.lo, i, val), v.lo);
	out.hi = ite(i >= 4u, pt4_set_lane(v.hi, i - 4u, val), v.hi);
	return out;
}

inline HFPhase8 pt8_set(luisa::compute::Float d, luisa::compute::UInt m) noexcept {
	return pt8_set_lane(pt8_inf(), m, d);
}

inline HFPhase8 pt8_thin_shell(luisa::compute::Float f, luisa::compute::Float t, luisa::compute::UInt m_shell, luisa::compute::UInt m_inner) noexcept {
	using namespace luisa::compute;
	HFPhase8 v = pt8_inf();
	v = pt8_set_lane(v, m_shell, abs(f) - t);
	$if (m_inner < kMaxPhaseSlots & m_inner != m_shell) {
		v = pt8_set_lane(v, m_inner, f + t);
	};
	return v;
}

inline luisa::compute::Float pt8_min_phase(const HFPhase8 &v) noexcept {
	return min(pt4_min_phase(v.lo), pt4_min_phase(v.hi));
}

inline luisa::compute::UInt pt8_min_index(const HFPhase8 &v) noexcept {
	using namespace luisa::compute;
	Float ml = pt4_min_phase(v.lo);
	Float mh = pt4_min_phase(v.hi);
	return ite(mh < ml, pt4_min_index(v.hi) + 4u, pt4_min_index(v.lo));
}

inline luisa::compute::UInt pt8_active_phase(const HFPhase8 &v) noexcept {
	using namespace luisa::compute;
	Float m = pt8_min_phase(v);
	return ite(m < 0.0f, pt8_min_index(v), kPtEmptyPhase);
}

inline luisa::compute::Float pt8_min_abs_interface(const HFPhase8 &v) noexcept {
	using namespace luisa::compute;
	Float phi0 = -pt8_min_phase(v);
	Float ml = min(min(abs(v.lo.x), abs(v.lo.y)), min(abs(v.lo.z), abs(v.lo.w)));
	Float mh = min(min(abs(v.hi.x), abs(v.hi.y)), min(abs(v.hi.z), abs(v.hi.w)));
	return min(min(ml, mh), abs(phi0));
}

// Compute Top-2 smallest phases: returns float4(d0, d1, float(m0), float(m1))
inline luisa::compute::Float4 pt8_top2(const HFPhase8 &v) noexcept {
	using namespace luisa::compute;
	Float d0 = def(kPtInf);
	Float d1 = def(kPtInf);
	UInt m0 = def(0u);
	UInt m1 = def(1u);
	auto fold = [&](Float val, uint idx) {
		Bool lt0 = val < d0;
		Bool lt1 = (!lt0) & (val < d1);
		d1 = ite(lt0, d0, ite(lt1, val, d1));
		m1 = ite(lt0, m0, ite(lt1, idx, m1));
		d0 = ite(lt0, val, d0);
		m0 = ite(lt0, idx, m0);
	};
	fold(v.lo.x, 0u);
	fold(v.lo.y, 1u);
	fold(v.lo.z, 2u);
	fold(v.lo.w, 3u);
	fold(v.hi.x, 4u);
	fold(v.hi.y, 5u);
	fold(v.hi.z, 6u);
	fold(v.hi.w, 7u);
	return make_float4(d0, d1, cast<float>(m0), cast<float>(m1));
}

// O(N) Pairwise-Tree-Reduction Under(a, b) = max(min(a, b), -other(a))
inline HFPhase8 pt8_under(const HFPhase8 &a, const HFPhase8 &b) noexcept {
	using namespace luisa::compute;
	Float4 al = a.lo;
	Float4 ah = a.hi;
	Float4 bl = b.lo;
	Float4 bh = b.hi;
	Float a01 = luisa::compute::min(al.x, al.y);
	Float a23 = luisa::compute::min(al.z, al.w);
	Float a45 = luisa::compute::min(ah.x, ah.y);
	Float a67 = luisa::compute::min(ah.z, ah.w);
	Float alo = luisa::compute::min(a01, a23);
	Float ahi = luisa::compute::min(a45, a67);

	Float4 o_lo = make_float4(
			luisa::compute::min(luisa::compute::min(al.y, a23), ahi),
			luisa::compute::min(luisa::compute::min(al.x, a23), ahi),
			luisa::compute::min(luisa::compute::min(a01, al.w), ahi),
			luisa::compute::min(luisa::compute::min(a01, al.z), ahi));
	Float4 o_hi = make_float4(
			luisa::compute::min(luisa::compute::min(ah.y, a67), alo),
			luisa::compute::min(luisa::compute::min(ah.x, a67), alo),
			luisa::compute::min(luisa::compute::min(a45, ah.w), alo),
			luisa::compute::min(luisa::compute::min(a45, ah.z), alo));

	HFPhase8 res;
	res.lo = luisa::compute::max(luisa::compute::min(al, bl), -o_lo);
	res.hi = luisa::compute::max(luisa::compute::min(ah, bh), -o_hi);
	return res;
}

inline HFPhase8 pt8_over(const HFPhase8 &a, const HFPhase8 &b) noexcept {
	return pt8_under(b, a);
}

inline HFPhase8 pt8_under_single(const HFPhase8 &a, luisa::compute::Float b, luisa::compute::UInt m) noexcept {
	return pt8_under(a, pt8_set(b, m));
}

inline HFPhase8 pt8_over_single(const HFPhase8 &a, luisa::compute::Float b, luisa::compute::UInt m) noexcept {
	return pt8_under(pt8_set(b, m), a);
}

// Paper Sec 5.3: Phase-specific Smooth Union over other phases!
// Smoothly blends `f` into existing phase `k` (1-Lipschitz C^1 cubic) while cutting all other phases cleanly.
inline HFPhase8 pt8_phase_smooth_over(const HFPhase8 &a, luisa::compute::Float f, luisa::compute::UInt k, luisa::compute::Float r) noexcept {
	using namespace luisa::compute;
	Float fk = pt_op_su(pt8_get(a, k), f, r);
	HFPhase8 res;
	res.lo = max(a.lo, make_float4(-fk));
	res.hi = max(a.hi, make_float4(-fk));
	return pt8_set_lane(res, k, fk);
}

// Paper Sec 4.4 generalization: Smooth silhouette contact between existing multiphase solid A and new primitive b (phase mb)
// with crisp internal separation plane controlled by ratio c in (0, 1).
// Uses local fillet delta `delta_u = u - min(d_a, b) <= 0` (strictly ZERO outside 6*blend_r!) so existing phases never inflate!
inline HFPhase8 pt8_contact_smooth_into(const HFPhase8 &a, luisa::compute::Float b, luisa::compute::UInt mb, luisa::compute::Float blend_r, luisa::compute::Float c) noexcept {
	using namespace luisa::compute;
	Float d_a = pt8_min_phase(a);
	Float s = d_a * c - b * (1.0f - c);
	Float u = pt_op_su(d_a, b, blend_r);
	// Local C^1 fillet displacement (strictly <= 0 inside the narrow |d_a - b| < 6*blend_r band, 0 elsewhere!)
	Float delta_u = luisa::compute::min(u - luisa::compute::min(d_a, b), 0.0f);
	Float new_phase_d = luisa::compute::max(u, -s);

	HFPhase8 res;
	res.lo = luisa::compute::max(a.lo + delta_u, make_float4(s));
	res.hi = luisa::compute::max(a.hi + delta_u, make_float4(s));
	// Preserve existing geometry already in phase `mb` smoothly while clipping other phases cleanly along `s`
	Float prev_mb = pt8_get(a, mb);
	Float merged_mb = luisa::compute::min(prev_mb, new_phase_d);
	return pt8_set_lane(res, mb, merged_mb);
}

// Paper Sec 4.5: Uniform coating layer L(A, t, m_new)
inline HFPhase8 pt8_layered(const HFPhase8 &a, luisa::compute::Float t, luisa::compute::UInt m_new) noexcept {
	using namespace luisa::compute;
	Float phi0 = -pt8_min_phase(a);
	Float layer = max(-phi0 - t, phi0);
	return pt8_under_single(a, layer, m_new);
}

// Paper Sec 4.5: Smooth flowing thick coating layer L*(A, t, r, m_new)
inline HFPhase8 pt8_smooth_layered(const HFPhase8 &a, luisa::compute::Float t, luisa::compute::Float r, luisa::compute::UInt m_new) noexcept {
	using namespace luisa::compute;
	Float ul = pt_op_su(pt_op_su(a.lo.x, a.lo.y, r), pt_op_su(a.lo.z, a.lo.w, r), r);
	Float uh = pt_op_su(pt_op_su(a.hi.x, a.hi.y, r), pt_op_su(a.hi.z, a.hi.w, r), r);
	Float u = pt_op_su(ul, uh, r);
	Float phi0 = -pt8_min_phase(a);
	Float layer = max(u - t, phi0);
	return pt8_under_single(a, layer, m_new);
}

inline HFPhase8 pt8_difference(const HFPhase8 &a, luisa::compute::Float b) noexcept {
	using namespace luisa::compute;
	HFPhase8 res;
	res.lo = max(a.lo, make_float4(-b));
	res.hi = max(a.hi, make_float4(-b));
	return res;
}

inline HFPhase8 pt8_intersect(const HFPhase8 &a, luisa::compute::Float b) noexcept {
	using namespace luisa::compute;
	HFPhase8 res;
	res.lo = max(a.lo, make_float4(b));
	res.hi = max(a.hi, make_float4(b));
	return res;
}

inline HFPhase8 pt8_phase_difference(const HFPhase8 &a, luisa::compute::Float b, luisa::compute::UInt k) noexcept {
	using namespace luisa::compute;
	return pt8_set_lane(a, k, max(pt8_get(a, k), -b));
}

inline HFPhase8 pt8_phase_intersect(const HFPhase8 &a, luisa::compute::Float b, luisa::compute::UInt k) noexcept {
	using namespace luisa::compute;
	return pt8_set_lane(a, k, max(pt8_get(a, k), b));
}

// Paper Sec 5.2: Localized Phase Change C_{ma -> mb}(A, b)
inline HFPhase8 pt8_change(const HFPhase8 &a, luisa::compute::Float b, luisa::compute::UInt ma, luisa::compute::UInt mb) noexcept {
	using namespace luisa::compute;
	Float ama = pt8_get(a, ma);
	Float amb = pt8_get(a, mb);
	HFPhase8 c = pt8_set_lane(a, ma, max(ama, -b));
	return pt8_set_lane(c, mb, min(amb, max(ama, b)));
}

inline HFPhase8 pt8_shrink(const HFPhase8 &a, luisa::compute::Float r) noexcept {
	HFPhase8 res;
	res.lo = a.lo + r;
	res.hi = a.hi + r;
	return res;
}

inline HFPhase8 pt8_remove(const HFPhase8 &a, luisa::compute::UInt m) noexcept {
	return pt8_set_lane(a, m, kPtInf);
}

inline HFPhase8 pt8_interface_pair(const HFPhase8 &a, luisa::compute::UInt i, luisa::compute::UInt j, luisa::compute::Float eps) noexcept {
	using namespace luisa::compute;
	Float f = max(pt8_get(a, i) - eps, pt8_get(a, j) - eps);
	HFPhase8 res = pt8_inf();
	res = pt8_set_lane(res, i, max(f, pt8_get(a, i)));
	res = pt8_set_lane(res, j, max(f, pt8_get(a, j)));
	return res;
}

// ============================================================================
// 3. Compact 8-Byte Top-2 PhaseVoxel Packing (Sparse 64^3 Object-Local Brick)
// ============================================================================

inline luisa::compute::UInt pack_snorm16_pt(luisa::compute::Float d) noexcept {
	using namespace luisa::compute;
	Float c = clamp(d, -kPtLocalDistRange, kPtLocalDistRange);
	Int q = cast<int>(round(c * kPtLocalDistScale));
	return cast<uint>(q + 32768) & 0xFFFFu;
}

inline luisa::compute::Float unpack_snorm16_pt(luisa::compute::UInt u) noexcept {
	using namespace luisa::compute;
	Int q = cast<int>(u & 0xFFFFu) - 32768;
	return cast<float>(q) * kPtLocalDistInv;
}

inline luisa::compute::UInt2 pack_pt_voxel(
		luisa::compute::Float d0,
		luisa::compute::Float d1,
		luisa::compute::UInt m0,
		luisa::compute::UInt m1,
		luisa::compute::Float prox_a,
		luisa::compute::Float prox_b) noexcept {
	using namespace luisa::compute;
	UInt h0 = pack_snorm16_pt(d0);
	UInt h1 = pack_snorm16_pt(d1);
	UInt pa = cast<uint>(clamp(prox_a, 0.0f, 1.0f) * 255.0f + 0.5f) & 0xFFu;
	UInt pb = cast<uint>(clamp(prox_b, 0.0f, 1.0f) * 255.0f + 0.5f) & 0xFFu;
	UInt w0 = h0 | (h1 << 16u);
	UInt w1 = (m0 & 0xFFu) | ((m1 & 0xFFu) << 8u) | (pa << 16u) | (pb << 24u);
	return make_uint2(w0, w1);
}

inline HFUnpackedPhaseVoxel unpack_pt_voxel(luisa::compute::UInt2 packed) noexcept {
	using namespace luisa::compute;
	HFUnpackedPhaseVoxel u;
	u.d0 = unpack_snorm16_pt(packed.x & 0xFFFFu);
	u.d1 = unpack_snorm16_pt((packed.x >> 16u) & 0xFFFFu);
	u.m0 = packed.y & 0xFFu;
	u.m1 = (packed.y >> 8u) & 0xFFu;
	u.prox_a = cast<float>((packed.y >> 16u) & 0xFFu) * (1.0f / 255.0f);
	u.prox_b = cast<float>((packed.y >> 24u) & 0xFFu) * (1.0f / 255.0f);
	return u;
}

inline luisa::compute::Float corner_pt_dist(const HFUnpackedPhaseVoxel &v, luisa::compute::UInt target_m) noexcept {
	using namespace luisa::compute;
	// Exact 1-Lipschitz lower bound for non-Top-2 phases: d2 >= max(d1, |d0|) with ZERO false +voxel_sz void inflation!
	Float d_other = max(v.d1, abs(v.d0));
	return ite(v.m0 == target_m, v.d0, ite(v.m1 == target_m, v.d1, d_other));
}

// ============================================================================
// 4. Shared High-Craft Geometric Primitive Evaluator (used by Scalar & PhaseTree)
// ============================================================================

inline luisa::compute::Float eval_hf_primitive_dsl(
		luisa::compute::UInt code,
		luisa::compute::Float3 q,
		const luisa::compute::Float4 &p0,
		const luisa::compute::Float4 &p1,
		const luisa::compute::Float4 &p2,
		luisa::compute::UInt aux,
		luisa::compute::Bool grow_active,
		luisa::compute::Float g_clamped,
		luisa::compute::Float bloom_s,
		luisa::compute::Float op_frac) noexcept {
	using namespace luisa::compute;
	Float pd = def(1e5f);

	$if (code == uint(HF_OP_SPHERE)) {
		$if (grow_active & bloom_s < 0.02f) {
			pd = 1e4f;
		}
		$else {
			pd = length(q - p0.xyz()) - p0.w * bloom_s;
		};
	}
	$elif (code == uint(HF_OP_ELLIPSOID)) {
		$if (grow_active & bloom_s < 0.02f) {
			pd = 1e4f;
		}
		$else {
			Float3 rad = max(p1.xyz() * bloom_s, make_float3(0.004f));
			Float3 ep = q - p0.xyz();
			Float k0 = length(ep / rad);
			Float k1 = length(ep / (rad * rad));
			pd = ite(k0 > 1e-5f, k0 * (k0 - 1.0f) / max(k1, 1e-5f), -min(rad.x, min(rad.y, rad.z)));
		};
	}
	$elif (code == uint(HF_OP_CAPSULE)) {
		pd = pt_sd_capsule(q, p0.xyz(), p1.xyz(), p0.w * bloom_s);
	}
	$elif (code == uint(HF_OP_ROUNDED_CONE)) {
		pd = pt_sd_capped_cone(q - p0.xyz(), p0.w, p1.x, p1.y) - p1.w;
	}
	$elif (code == uint(HF_OP_ROUNDED_BOX)) {
		Float3 bv = abs(q - p0.xyz()) - p1.xyz();
		pd = length(max(bv, make_float3(0.0f))) + min(max(bv.x, max(bv.y, bv.z)), 0.0f) - p1.w;
	}
	$elif (code == uint(HF_OP_TORUS)) {
		Float3 tp = q - p0.xyz();
		Float t_scale = ite(grow_active, max(smoothstep(0.0f, 0.38f, g_clamped), 0.01f), 1.0f);
		Float2 tq = make_float2(length(tp.xz()) - p0.w * t_scale, tp.y);
		pd = ite(grow_active & g_clamped < 0.01f, 1e4f, length(tq) - p1.x * t_scale);
	}
	$elif (code == uint(HF_OP_HEX_PRISM)) {
		Float3 hp = abs(q - p0.xyz());
		Float2 k_hex = make_float2(-0.8660254f, 0.5f);
		Float2 pxz = make_float2(hp.x, hp.z);
		pxz -= 2.0f * min(dot(k_hex, pxz), 0.0f) * k_hex;
		Float h_r = p0.w;
		Float2 d2 = make_float2(
				length(pxz - make_float2(clamp(pxz.x, -0.57735027f * h_r, 0.57735027f * h_r), h_r)) * ite(pxz.y < h_r, -1.0f, 1.0f),
				hp.y - p1.x);
		pd = min(max(d2.x, d2.y), 0.0f) + length(max(d2, make_float2(0.0f))) - p1.w;
	}
	$elif (code == uint(HF_OP_GEAR_WHEEL)) {
		// Upgraded crisp trapezoidal tooth profile (backward compatible with v1; sharp trapezoidal when aux bit 16 set or teeth >= 8!)
		Float3 gp = q - p0.xyz();
		Float pitch_r = p0.w;
		Float half_th = max(p1.x, 0.01f);
		Float tooth_d = p1.y;
		Float bore_r = p1.z;
		Float n_teeth = max(p1.w, 4.0f);
		Float bevel = max(p2.w, 0.004f);
		Float rad = length(gp.xz());
		Float ang = atan2(gp.z, gp.x);
		// Crisp involute-style trapezoidal tooth wave (steep flanks, flat tooth crests & roots!)
		Float sector = 6.2831853f / n_teeth;
		Float local_a = abs(fmod(ang + 6.2831853f + sector * 0.5f, sector) - sector * 0.5f) / (sector * 0.5f);
		Float trap_w = clamp((0.56f - local_a) * 5.2f, 0.0f, 1.0f);
		Float cos_w = clamp(cos(ang * n_teeth) * 2.2f, -1.0f, 1.0f) * 0.5f + 0.5f;
		Bool use_trap = ((aux & (1u << 16u)) != 0u);
		Float tooth_w = ite(use_trap, trap_w, cos_w);
		Float outer_r = pitch_r + tooth_w * tooth_d;
		Float d_rad = max((rad - outer_r) * ite(use_trap, 0.62f, 0.72f), bore_r - rad);
		Float d_ax = abs(gp.y) - half_th;
		Float2 gw = make_float2(d_rad, d_ax);
		pd = min(max(gw.x, gw.y), 0.0f) + length(max(gw, make_float2(0.0f))) - bevel;
	}
	$elif (code == uint(HF_OP_SPLINE_TUBE)) {
		Float3 pA = p0.xyz();
		Float3 pB = p1.xyz();
		Float3 pC = p2.xyz();
		Float r0 = p0.w;
		Float r1 = ite(p1.w > 1e-4f, p1.w, r0);
		Float t_max_seg = ite(grow_active, clamp((g_clamped - op_frac * 0.35f) / max(1.0f - op_frac * 0.35f, 0.15f), 0.0f, 1.0f), 1.0f);
		$if (t_max_seg <= 0.015f) {
			pd = 1e4f;
		}
		$else {
			Float3 prev_pt = pA;
			Float best_t = def(1e5f);
			$for (seg, 4u) {
				Float t1 = cast<float>(seg + 1u) * 0.25f * t_max_seg;
				Float omt = 1.0f - t1;
				Float3 next_pt = (omt * omt) * pA + (2.0f * omt * t1) * pB + (t1 * t1) * pC;
				Float seg_mid = (cast<float>(seg) + 0.5f) * 0.25f;
				Float tip_taper = ite(grow_active, lerp(1.0f, 0.45f, smoothstep(0.65f, 1.0f, seg_mid)), 1.0f);
				Float r_seg = lerp(r0, r1, seg_mid * t_max_seg) * tip_taper;
				best_t = min(best_t, pt_sd_capsule(q, prev_pt, next_pt, max(r_seg, 0.004f)));
				prev_pt = next_pt;
			};
			pd = best_t;
		};
	}
	$elif (code == uint(HF_OP_SPLINE_RIBBON)) {
		// p0=(a.xyz, w0), p1=(b.xyz, t0), p2=(c.xyz, k), aux bits 16..23=w1_ratio(0..255->0..2), bits 24..31=twist(0..255->-pi..pi)
		Float w0 = max(p0.w, 0.006f);
		Float t0 = max(p1.w, 0.003f);
		UInt w1_q = (aux >> 16u) & 0xFFu;
		UInt tw_q = (aux >> 24u) & 0xFFu;
		Float w1_ratio = ite(w1_q > 0u, cast<float>(w1_q) * (2.0f / 255.0f), 1.0f);
		Float twist_rad = ite(tw_q > 0u, (cast<float>(tw_q) * (1.0f / 255.0f) - 0.5f) * 6.2831853f, 0.0f);
		Float w1 = w0 * w1_ratio;
		Float t1 = t0 * (0.45f + 0.55f * w1_ratio);
		pd = pt_sd_spline_ribbon(q, p0.xyz(), p1.xyz(), p2.xyz(), w0 * bloom_s, t0 * bloom_s, w1 * bloom_s, t1 * bloom_s, twist_rad, g_clamped, grow_active, op_frac);
	}
	$elif (code == uint(HF_OP_ARCH_VAULT)) {
		pd = pt_sd_arch_vault(q - p0.xyz(), max(p0.w, 0.05f), max(p1.x, 0.05f), max(p1.y, 0.05f), max(p1.z, 0.02f), max(p1.w, 0.005f));
	}
	$elif (code == uint(HF_OP_CYLINDER)) {
		pd = pt_sd_cylinder(q, p0.xyz(), p1.xyz(), max(p0.w * bloom_s, 0.004f), max(p1.w, 0.0f));
	}
	$elif (code == uint(HF_OP_HOLLOW_BELL)) {
		UInt ez_q = (aux >> 16u) & 0xFFu;
		UInt hw_q = (aux >> 24u) & 0xFFu;
		Float ellip_z = ite(ez_q > 0u, cast<float>(ez_q) * (2.0f / 255.0f), 1.0f);
		Float hem_wave = cast<float>(hw_q) * 0.001f;
		pd = pt_sd_hollow_bell(q - p0.xyz(), p0.w * bloom_s, p1.x * bloom_s, p1.y * bloom_s, p1.z, p1.w,
				ite(p2.x > 0.01f, p2.x, 1.0f), p2.y, ite(p2.z > 0.5f, p2.z, 4.0f), ellip_z, hem_wave);
	}
	$elif (code == uint(HF_OP_THUMB_INDENT)) {
		pd = length(q - p0.xyz()) - p0.w;
	};

	return pd;
}

// ============================================================================
// 4B. Spike 4C: Native Closed 2D RevolveProfile SDF (1-to-1 with Psycles!)
// ============================================================================

inline luisa::compute::Float4 pt_read_poly4d_v3(
		const luisa::compute::BufferVar<HFGpuSdfOp> &ops,
		luisa::compute::UInt base_op,
		luisa::compute::UInt idx) noexcept {
	using namespace luisa::compute;
	UInt op_idx = base_op + (idx / 3u);
	UInt lane = idx - (idx / 3u) * 3u;
	Var<HFGpuSdfOp> op = ops.read(op_idx);
	return ite(lane == 2u, op.p2, ite(lane == 1u, op.p1, op.p0));
}

// Evaluates SCULPT_REVOLVE_PROFILE in true physical meters with axis_fade & surf_fade parity.
// Spike 5A: When use_tight_env is true, uses O(1) outer bounding cylinder & inscribed cavity air skip!
// Returns Float4(d_raw_m, u_theta, s_arc_norm, pool_depth_m); r_did_skip = 1u if polyline loop was skipped.
inline luisa::compute::Float4 pt_eval_revolve_profile_dsl(
		luisa::compute::Float3 pw,
		const luisa::compute::BufferVar<HFGpuSdfOp> &ops,
		luisa::compute::UInt h_idx,
		luisa::compute::Bool use_tight_env,
		luisa::compute::UInt &r_did_skip) noexcept {
	using namespace luisa::compute;
	constexpr float kTwoPi = 6.28318530718f;
	r_did_skip = 0u;
	Var<HFGpuSdfOp> hdr0 = ops.read(h_idx);
	Var<HFGpuSdfOp> hdr1 = ops.read(h_idx + 1u);
	Var<HFGpuSdfOp> hdr2 = ops.read(h_idx + 2u);
	UInt n_verts = (hdr0.meta.z >> 8u) & 0xFFu;
	Float3 lp = pw - hdr1.p0.xyz();
	Float r = length(lp.xz());

	// O(1) Tight Bounding Cylinder & Inscribed Hollow-Cavity Early-Out (100% 1-Lipschitz safe!)
	Float4 early_out = def(make_float4(0.0f));
	Bool took_skip = def(false);
	$if (use_tight_env) {
		Float r_bb = max(hdr2.p0.z, 0.005f);
		Float y_lo_bb = hdr2.p0.w;
		Float y_hi_bb = hdr2.p1.x;
		Float env_pad = max(hdr2.p2.z, 0.005f);
		Float dr_out = max(r - r_bb, 0.0f);
		Float dy_out = max(max(y_lo_bb - lp.y, lp.y - y_hi_bb), 0.0f);
		Float d_cyl_out = sqrt(dr_out * dr_out + dy_out * dy_out);
		$if (d_cyl_out > env_pad) {
			early_out = make_float4(d_cyl_out, 0.0f, 0.0f, 0.0f);
			took_skip = true;
			r_did_skip = 1u;
		}
		$else {
			Float r_air = hdr2.p2.x;
			Float y_air = hdr2.p2.y;
			$if (r_air > 0.008f) {
				Float d_air = min(r_air - r, lp.y - y_air);
				$if (d_air > env_pad) {
					early_out = make_float4(d_air, 0.0f, 0.5f, 0.0f);
					took_skip = true;
					r_did_skip = 1u;
				};
			};
		};
	};

	Float4 out_res = def(early_out);
	$if (!took_skip) {
	Float theta = ite(r > 1.0e-7f, atan2(lp.x, lp.z), 0.0f);
	Float u_theta = clamp(theta * (1.0f / kTwoPi) + 0.5f, 0.0f, 1.0f);

	Float r_env = max(hdr0.p2.x, 1.0e-4f);
	Float env_r = smoothstep(0.0f, r_env, r);
	Float dr = (hdr0.p0.x * cos(2.0f * theta - hdr0.p0.y) +
					   hdr0.p0.z * cos(3.0f * theta - hdr0.p0.w)) *
			env_r;
	Float r_eff = max(r - dr, 0.0f);

	Float y_lo = hdr0.p2.y;
	Float y_hi = max(hdr0.p2.z, y_lo + 1.0e-4f);
	Float env_y = smoothstep(y_lo, y_hi, lp.y);
	Float axis_fade_r = max(ite(hdr2.p1.y > 1.0e-5f, hdr2.p1.y, r_env), 1.0e-4f);
	Float axis_fade = smoothstep(0.0f, axis_fade_r, r);
	Float dy = (hdr0.p1.x * cos(2.0f * theta - hdr0.p1.y) +
					   hdr0.p1.z * cos(3.0f * theta - hdr0.p1.w)) *
			env_y * axis_fade;
	Float y_eff = lp.y - dy;

	UInt poly_base = h_idx + 3u;
	Float2 q = make_float2(r_eff, y_eff);
	Float r_wind = max(r_eff, 1.0e-6f);
	Float d2_min = def(1.0e12f);
	Float best_s = def(0.0f);
	Float best_pool = def(0.0f);
	Float sgn = def(1.0f);
	Float4 v_prev = pt_read_poly4d_v3(ops, poly_base, n_verts - 1u);
	$for (vi, n_verts) {
		Float4 v_cur = pt_read_poly4d_v3(ops, poly_base, vi);
		Float2 e = v_cur.xy() - v_prev.xy();
		Float2 a = q - v_prev.xy();
		Bool is_axis_edge = (v_prev.x <= 1.0e-5f) & (v_cur.x <= 1.0e-5f);
		$if (!is_axis_edge) {
			Float t = clamp(dot(a, e) / max(dot(e, e), 1.0e-12f), 0.0f, 1.0f);
			Float2 b = a - e * t;
			Float d2 = dot(b, b);
			Float s_cur = ite(vi == 0u, 1.0f, v_cur.z);
			$if (d2 < d2_min) {
				d2_min = d2;
				best_s = lerp(v_prev.z, s_cur, t);
				best_pool = lerp(v_prev.w, v_cur.w, t);
			};
		};
		Float ax_w = r_wind - v_prev.x;
		Bool c1 = q.y >= v_prev.y;
		Bool c2 = q.y < v_cur.y;
		Bool c3 = (e.x * a.y) > (e.y * ax_w);
		$if ((c1 & c2 & c3) | ((!c1) & (!c2) & (!c3))) {
			sgn = -sgn;
		};
		v_prev = v_cur;
	};
	Float d_poly = sgn * sqrt(d2_min);
	Float d = def(d_poly);
	Float total_arc = max(hdr1.p0.w, 1.0e-4f);
	Float s_m = best_s * total_arc;
	Float relief_shell = max(ite(hdr2.p1.z > 1.0e-5f, hdr2.p1.z, 0.0025f), 5.0e-4f);
	Float surf_fade = 1.0f - smoothstep(0.0f, relief_shell, abs(d_poly));
	Float relief_env = axis_fade * surf_fade;

	Float th_amp = hdr1.p1.y;
	$if ((th_amp > 1.0e-7f) & (hdr1.p1.w > hdr1.p1.z) & (relief_env > 1.0e-6f)) {
		Float m_th = smoothstep(hdr1.p1.z, hdr1.p1.z + 0.025f, best_s) *
				(1.0f - smoothstep(hdr1.p1.w - 0.025f, hdr1.p1.w, best_s)) *
				relief_env;
		$if (m_th > 1.0e-6f) {
			Float th_sp = max(hdr1.p1.x, 1.0e-4f);
			Float ph = (kTwoPi / th_sp) * s_m + theta + 0.28f * sin(s_m * 36.0f + theta * 2.0f);
			d -= th_amp * m_th * (0.72f * sin(ph) + 0.28f * sin(2.0f * ph + 0.9f));
		};
	};

	Float tr_amp = hdr1.p2.y;
	$if ((tr_amp > 1.0e-7f) & (hdr1.p2.w > hdr1.p2.z) & (relief_env > 1.0e-6f)) {
		Float m_tr = smoothstep(hdr1.p2.z, hdr1.p2.z + 0.018f, best_s) *
				(1.0f - smoothstep(hdr1.p2.w - 0.018f, hdr1.p2.w, best_s)) *
				relief_env;
		$if (m_tr > 1.0e-6f) {
			Float tr_sp = max(hdr1.p2.x, 1.0e-4f);
			Float ring_w = sin((kTwoPi / tr_sp) * s_m);
			Float chat_f = hdr2.p0.x;
			Float chat_a = hdr2.p0.y;
			Float chatter = ite((chat_f > 0.5f) & (chat_a > 1.0e-6f),
					chat_a * sin(chat_f * theta + s_m * 160.0f), 0.0f);
			d -= tr_amp * m_tr * (0.65f * ring_w + chatter);
		};
	};

	out_res = make_float4(d, u_theta, clamp(best_s, 0.0f, 1.0f), max(best_pool, 0.0f));
	};
	return out_res;
}

// ============================================================================
// 5. PhaseTree Full 8-Phase IR Evaluator (Strict-XIR Register-Only Stack!)
// ============================================================================

inline luisa::compute::Float3 pt_rot_inv_euler(luisa::compute::Float3 v, luisa::compute::Float3 e) noexcept {
	using namespace luisa::compute;
	Float cz = cos(-e.z), sz = sin(-e.z);
	Float3 r1 = make_float3(v.x * cz - v.y * sz, v.x * sz + v.y * cz, v.z);
	Float cy = cos(-e.y), sy = sin(-e.y);
	Float3 r2 = make_float3(r1.x * cy + r1.z * sy, r1.y, -r1.x * sy + r1.z * cy);
	Float cx = cos(-e.x), sx = sin(-e.x);
	return make_float3(r2.x, r2.y * cx - r2.z * sx, r2.y * sx + r2.z * cx);
}

// Evaluates a PhaseTree HF-DSL blueprint at local_p and returns exact 1-Lipschitz HFPhase8 (lo=ph0..3, hi=ph4..7)
// plus optional parametric surface UV & concavity pool depth (u_theta, s_arc_norm, pool_depth_m, has_uv) and skip count.
inline auto make_eval_phasetree_ir_uv_ext_callable() {
	using namespace luisa;
	using namespace luisa::compute;

	return Callable([](Float3 local_p, BufferVar<HFGpuSdfOp> ops, UInt op_offset, UInt op_count, Float growth_t, Bool use_tight_env, Float4 &r_lo, Float4 &r_hi, Float4 &r_uv_pool, UInt &r_skips) noexcept {
		HFPhase8 cur = pt8_inf();
		Float4 uv_pool = def(make_float4(0.0f, 0.0f, 0.0f, 0.0f));
		UInt local_skips = def(0u);
		// 3-deep register-only Phase8 subtree stack (ZERO local memory spills!)
		HFPhase8 st0 = pt8_inf();
		HFPhase8 st1 = pt8_inf();
		Int sp = def(0);

		Bool grow_active = growth_t < 0.998f;
		Float g_clamped = clamp(growth_t, 0.0f, 1.0f);

		// Stateful domain modifiers (identical ergonomics to HF-DSL v1!)
		UInt mirror_mask = def(0u);
		Float3 mirror_pivot = def(make_float3(0.0f));
		Float polar_cnt = def(0.0f);
		Float3 polar_center = def(make_float3(0.0f));
		Float polar_rad_off = def(0.0f);
		Float polar_phase = def(0.0f);
		// Pre-transformed local point cache: computes pt_rot_inv_euler ONCE per LOCAL_XFORM instead of per-op!
		Float3 q_xf = def(local_p);
		Float xf_sc = def(1.0f);

		// 1-Lipschitz lower bound over any skipped bounding-sphere part groups (guarantees ZERO overstepping!)
		Float skip_lb = def(kPtInf);
		UInt i = def(0u);
		$while (i < op_count) {
			Var<HFGpuSdfOp> op = ops.read(op_offset + i);
			UInt code = op.meta.x;

			// 0. Per-Part Hierarchical Bounding Sphere Early-Out (skips ~70-80% of ops on complex figurines!)
			$if (code == uint(HF_OP_PT_BOUND_SKIP)) {
				Float d_bnd = length(local_p - op.p0.xyz()) - op.p0.w;
				Float skip_pad = max(op.p1.x, 0.04f);
				UInt skip_cnt = op.meta.w;
				$if (d_bnd > skip_pad & skip_cnt > 0u) {
					skip_lb = min(skip_lb, d_bnd);
					i += skip_cnt + 1u;
					$continue;
				};
			}
			// 1. Domain & Post Modifiers
			$elif (code == uint(HF_OP_SYMMETRY_MIRROR)) {
				mirror_mask = op.meta.w;
				mirror_pivot = op.p0.xyz();
			}
			$elif (code == uint(HF_OP_POLAR_REPEAT)) {
				polar_cnt = op.p1.w;
				polar_center = op.p0.xyz();
				polar_rad_off = op.p2.x;
				polar_phase = op.p2.y;
			}
			$elif (code == uint(HF_OP_LOCAL_XFORM)) {
				$if (op.meta.w != 0u) {
					Float3 xs = max(abs(op.p2.xyz()), make_float3(0.05f));
					q_xf = pt_rot_inv_euler(local_p - op.p0.xyz(), op.p1.xyz()) / xs;
					xf_sc = min(xs.x, min(xs.y, xs.z));
				}
				$else {
					q_xf = local_p;
					xf_sc = 1.0f;
				};
			}
			$elif (code == uint(HF_OP_ASYM_WARP)) {
				Float seed = op.p0.w;
				Float3 amp = op.p1.xyz();
				Float freq = max(op.p1.w, 1.0f);
				Float w1 = sin(local_p.x * freq + seed) * cos(local_p.y * (freq * 0.88f) - seed * 0.7f) * sin(local_p.z * (freq * 1.07f) + seed * 1.3f);
				Float w2 = sin((local_p.x + local_p.z) * (freq * 1.65f) + seed) * cos((local_p.y - local_p.x) * (freq * 1.45f));
				Float disp = w1 * amp.x + w2 * amp.y + (sin(local_p.y * freq * 0.7f + seed) * amp.z);
				// Shift all active phases uniformly to preserve exact single-negative invariant!
				cur.lo += disp;
				cur.hi += disp;
			}
			$elif (code == uint(HF_OP_CLAY_ROUND)) {
				cur.lo -= op.p0.w;
				cur.hi -= op.p0.w;
			}
			$elif (code == uint(HF_OP_SCULPT_REVOLVE_PROFILE)) {
				$if ((op.meta.w & (1u << 31u)) != 0u) {
					UInt rev_ph = op.meta.z & 7u;
					UInt did_sk = def(0u);
					Float4 rv = pt_eval_revolve_profile_dsl(q_xf, ops, op_offset + i, use_tight_env, did_sk);
					local_skips += did_sk;
					cur = pt8_over_single(cur, rv.x * xf_sc, rev_ph);
					uv_pool = make_float4(rv.y, rv.z, rv.w, ite(did_sk == 0u, 1.0f, 0.0f));
					i += op.meta.y + 1u;
					$continue;
				};
			}
			$elif (code == uint(HF_OP_SCULPT_PRESS)) {
				Float3 r_pr = local_p - op.p0.xyz();
				Float3 n_pr = op.p1.xyz();
				Float w_pr = dot(r_pr, n_pr);
				Float rho = length(r_pr - n_pr * w_pr);
				Float rad = max(op.p0.w, 1.0e-4f);
				Float q_pr = min(rho / rad, 1.0f);
				Float s_pr = 1.0f - q_pr * q_pr;
				Float k_rad = s_pr * s_pr * s_pr;
				Float h_flat = max(op.p2.x, 0.001f);
				Float h_fall = max(op.p2.y, 0.001f);
				Float wn_t = clamp((abs(w_pr) - h_flat) / h_fall, 0.0f, 1.0f);
				Float w_n = 1.0f - wn_t * wn_t * (3.0f - 2.0f * wn_t);
				Float press_d = max(op.p1.w, 0.0f) * k_rad * w_n;
				cur.lo += press_d;
				cur.hi += press_d;
			}
			$elif (code == uint(HF_OP_PT_LAYERED)) {
				UInt ph = op.meta.w & 7u;
				cur = pt8_layered(cur, max(op.p0.w, 0.0003f), ph);
			}
			$elif (code == uint(HF_OP_PT_SMOOTH_LAYERED)) {
				UInt ph = op.meta.w & 7u;
				cur = pt8_smooth_layered(cur, max(op.p0.w, 0.0003f), max(op.p2.w, 0.005f), ph);
			}
			$elif (code == uint(HF_OP_PT_SHRINK)) {
				cur = pt8_shrink(cur, op.p0.w);
			}
			$elif (code == uint(HF_OP_PT_REMOVE)) {
				cur = pt8_remove(cur, op.meta.w & 7u);
			}
			$elif (code == uint(HF_OP_PT_INTERFACE)) {
				UInt ph_a = op.meta.w & 7u;
				UInt ph_b = (op.meta.w >> 4u) & 7u;
				cur = pt8_interface_pair(cur, ph_a, ph_b, max(op.p0.w, 0.004f));
			}
			$elif (code == uint(HF_OP_PT_PUSH)) {
				$if (sp == 0) { st0 = cur; }
				$else { st1 = cur; };
				sp = min(sp + 1, 2);
				cur = pt8_inf();
			}
			$elif (code == uint(HF_OP_PT_POP_OVER)) {
				sp = max(sp - 1, 0);
				HFPhase8 parent = pt8_inf();
				$if (sp == 0) { parent = st0; }
				$else { parent = st1; };
				cur = pt8_over(parent, cur);
			}
			$elif (code == uint(HF_OP_PT_POP_UNDER)) {
				sp = max(sp - 1, 0);
				HFPhase8 parent = pt8_inf();
				$if (sp == 0) { parent = st0; }
				$else { parent = st1; };
				cur = pt8_under(parent, cur);
			}
			$elif (code == uint(HF_OP_PT_VORONOI_CHIP)) {
				// Procedural 3D Voronoi glaze chip (mode=0), Kintsugi veins (mode=1), or organic 3-oct domain-warped
				// ceramic glaze flaking (mode=2: PhaseDiff recessed chip, mode=3: Change phase patina)!
				// p0=(center.xyz, radius), p1=(scale, thresh_or_width, seed, mode), p2=(warp_amp, warp_freq, y_min, y_max)
				UInt ph_a = op.meta.w & 7u;
				UInt ph_b = (op.meta.w >> 4u) & 7u;
				Float3 qp = q_xf;
				Float sc_v = xf_sc;
				Float rad = op.p0.w;
				Float vmode = op.p1.w;

				// Exact 1-Lipschitz region early-out BEFORE evaluating 9-oct 3D fBm or 27-cell Voronoi (skips >95% of queries!)
				Float d_reg = ite(rad > 1e-3f, (length(qp - op.p0.xyz()) - rad) * sc_v, -10.0f);
				$if (op.p2.w > op.p2.z + 1e-3f) {
					Float d_yb = max(op.p2.z - qp.y, qp.y - op.p2.w) * sc_v;
					d_reg = max(d_reg, d_yb);
				};
				Bool is_change_mode = ((vmode >= 0.5f) & (vmode < 1.5f)) | (vmode >= 2.5f);
				Float cur_da = pt8_get(cur, ph_a);
				Bool need_noise = (d_reg < 0.0f) | (cur_da < -d_reg);
				$if (is_change_mode) {
					need_noise = need_noise | (d_reg < pt8_get(cur, ph_b));
				};

				$if (need_noise) {
					Float v_scale = max(op.p1.x, 0.5f);
					Float thresh = max(op.p1.y, 0.02f);
					Float seed = op.p1.z;
					Float warp_amp = max(op.p2.x, 0.0f);
					Float warp_freq = ite(op.p2.y > 0.05f, op.p2.y, 2.3f);

					Float3 vp = qp * v_scale + make_float3(seed * 1.37f, seed * 0.73f, -seed * 1.11f);
					$if (warp_amp > 1e-4f) {
						Float3 wp_in = vp * warp_freq;
						Float3 wv = make_float3(
								pt_fbm2(wp_in + make_float3(1.7f, 9.2f, 3.4f)) - 0.5f,
								pt_fbm2(wp_in + make_float3(8.3f, 2.8f, 6.1f)) - 0.5f,
								pt_fbm2(wp_in + make_float3(4.5f, 7.1f, 2.2f)) - 0.5f);
						vp += wv * (warp_amp * 2.0f);
					};

					$if (vmode >= 1.5f) {
						// Mode 2 / Mode 3: True 1-Lipschitz organic map-like flaked ceramic glaze patches (3-oct warped fBm)!
						Float n_fl = pt_fbm3(vp);
						Float lip_div = v_scale * (1.75f + warp_amp * warp_freq * 1.55f);
						Float d_flake = ((n_fl - thresh) / lip_div) * sc_v;
						Float d_mask = max(d_flake, d_reg);
						$if (vmode >= 2.5f) {
							cur = pt8_change(cur, d_mask, ph_a, ph_b);
						}
						$else {
							cur = pt8_phase_difference(cur, d_mask, ph_a);
						};
					}
					$elif (vmode >= 0.5f) {
						// Mode 1: Crisp 1-Lipschitz Kintsugi gold vein network inside region `d_reg`
						Float3 v = pt_voronoi3_edge(vp);
						Float d_vein = ((v.y - thresh) / (v_scale * (1.0f + warp_amp * warp_freq))) * sc_v;
						Float d_mask = max(d_vein, d_reg);
						cur = pt8_change(cur, d_mask, ph_a, ph_b);
					}
					$else {
						// Mode 0: True 1-Lipschitz Voronoi chipped cells (uses exact F2-F1 edge distance, ZERO step discontinuity!)
						Float3 v = pt_voronoi3_edge(vp);
						Float edge_d = (v.y * 0.5f) / (v_scale * (1.0f + warp_amp * warp_freq));
						Float d_cell = ite(v.z < thresh, -edge_d, edge_d) * sc_v;
						Float d_mask = max(d_cell, d_reg);
						cur = pt8_phase_difference(cur, d_mask, ph_a);
					};
				};
			}
			$elif (code == uint(HF_OP_PT_DRIP_MASK)) {
				// Gravity-warped wavy drip skirt trim on target phase ph_a (uses cached q_xf + radial axis fade!)
				// p0=(center.xyz, y_base), p1=(amp, freq, phase_seed, keep_above_sign: +1 keeps above wave, -1 keeps below)
				UInt ph_a = op.meta.w & 7u;
				Float3 qp = q_xf;
				Float sc_d = xf_sc;
				Float3 rel = qp - op.p0.xyz();
				Float rad_xz = length(rel.xz());
				Float rad_fade = smoothstep(0.015f, 0.085f, rad_xz);
				Float ang = atan2(rel.z, rel.x);
				Float freq = max(op.p1.y, 2.0f);
				Float seed = op.p1.z;
				Float w1 = sin(ang * freq + seed);
				Float w2 = sin(ang * (freq * 2.0f) - seed * 1.4f) * 0.45f;
				Float w3 = cos(ang * (freq * 3.0f) + seed * 0.7f) * 0.22f;
				Float drip_wave = op.p0.w + op.p1.x * rad_fade * (w1 + w2 + w3);
				Float d_remove = (qp.y - drip_wave) * 0.65f * sc_d;
				Float d_cut = ite(op.p1.w >= 0.0f, d_remove, -d_remove);
				cur = pt8_phase_difference(cur, d_cut, ph_a);
			}
			$else {
				// 2. Domain-transformed sample point q (reuses cached q_xf / xf_sc — ZERO per-op trig!)
				Float3 q = q_xf;
				Float scale_corr = xf_sc;
				Float polar_sector_norm = def(0.0f);
				$if (mirror_mask != 0u) {
					Float3 mp = q - mirror_pivot;
					$if ((mirror_mask & 1u) != 0u) { mp.x = abs(mp.x); };
					$if ((mirror_mask & 2u) != 0u) { mp.y = abs(mp.y); };
					$if ((mirror_mask & 4u) != 0u) { mp.z = abs(mp.z); };
					q = mp + mirror_pivot;
				};
				$if (polar_cnt >= 2.0f) {
					Float3 pp = q - polar_center;
					Float sector = 6.2831853f / polar_cnt;
					Float ang = atan2(pp.z, pp.x) - polar_phase;
					Float sec_idx = floor(ang / sector + 0.5f);
					Float snapped = sec_idx * sector + polar_phase;
					polar_sector_norm = fract(sec_idx / polar_cnt + 1.0f);
					Float ca = cos(snapped);
					Float sa = sin(snapped);
					Float rx = pp.x * ca + pp.z * sa;
					Float rz = -pp.x * sa + pp.z * ca;
					q = make_float3(rx - polar_rad_off, pp.y, rz);
					scale_corr *= 0.72f;
				};

				Float op_frac = cast<float>(i) / max(cast<float>(op_count), 1.0f);
				Float bloom_s = def(1.0f);
				$if (grow_active) {
					Float stagger = ite(polar_cnt >= 2.0f, 0.18f + polar_sector_norm * 0.58f, op_frac * 0.62f);
					bloom_s = smoothstep(stagger, min(stagger + 0.34f, 1.0f), g_clamped);
				};

				Float pd = eval_hf_primitive_dsl(code, q, op.p0, op.p1, op.p2, op.meta.w, grow_active, g_clamped, bloom_s, op_frac);
				pd *= scale_corr;

				// 3. Exact 1-Lipschitz PhaseTree Multiphase Combine
				UInt comb = def(op.meta.y);
				$if (code == uint(HF_OP_THUMB_INDENT)) {
					comb = uint(HF_CSG_SMAX);
				};
				UInt ph = op.meta.w & 7u;
				UInt ph2 = (op.meta.w >> 4u) & 7u;
				Float k_val = max(op.p2.w, 0.004f);

				$if (comb == uint(HF_CSG_UNION) | comb == uint(HF_CSG_PT_OVER)) {
					cur = pt8_over_single(cur, pd, ph);
				}
				$elif (comb == uint(HF_CSG_PT_UNDER)) {
					cur = pt8_under_single(cur, pd, ph);
				}
				$elif (comb == uint(HF_CSG_SMIN) | comb == uint(HF_CSG_PT_PHASE_SMOOTH_OVER)) {
					cur = pt8_phase_smooth_over(cur, pd, ph, k_val);
				}
				$elif (comb == uint(HF_CSG_PT_CONTACT_SMOOTH)) {
					UInt c_q = (op.meta.w >> 8u) & 0xFFu;
					Float c_ratio = ite(c_q > 0u, clamp(cast<float>(c_q) * (1.0f / 255.0f), 0.15f, 0.85f), 0.5f);
					cur = pt8_contact_smooth_into(cur, pd, ph, k_val, c_ratio);
				}
				$elif (comb == uint(HF_CSG_SUBTRACT)) {
					cur = pt8_difference(cur, pd);
				}
				$elif (comb == uint(HF_CSG_SMAX)) {
					// Smooth global difference across all phases (1-Lipschitz)
					cur.lo = make_float4(
							pt_op_sd(cur.lo.x, pd, k_val),
							pt_op_sd(cur.lo.y, pd, k_val),
							pt_op_sd(cur.lo.z, pd, k_val),
							pt_op_sd(cur.lo.w, pd, k_val));
					cur.hi = make_float4(
							pt_op_sd(cur.hi.x, pd, k_val),
							pt_op_sd(cur.hi.y, pd, k_val),
							pt_op_sd(cur.hi.z, pd, k_val),
							pt_op_sd(cur.hi.w, pd, k_val));
				}
				$elif (comb == uint(HF_CSG_INTERSECT) | comb == uint(HF_CSG_SINTERSECT)) {
					cur = pt8_intersect(cur, pd);
				}
				$elif (comb == uint(HF_CSG_PT_PHASE_DIFF)) {
					cur = pt8_phase_difference(cur, pd, ph);
				}
				$elif (comb == uint(HF_CSG_PT_PHASE_INTERSECT)) {
					cur = pt8_phase_intersect(cur, pd, ph);
				}
				$elif (comb == uint(HF_CSG_PT_CHANGE)) {
					cur = pt8_change(cur, pd, ph, ph2);
				}
				$elif (comb == uint(HF_CSG_PT_THIN_SHELL)) {
					UInt th_q = (op.meta.w >> 8u) & 0xFFu;
					Float wall_t = ite(th_q > 0u, cast<float>(th_q) * 0.002f, max(k_val, 0.012f));
					UInt inner_ph = ite(((op.meta.w >> 4u) & 0xFu) >= 8u, kPtEmptyPhase, ph2);
					cur = pt8_over(cur, pt8_thin_shell(pd, wall_t, ph, inner_ph));
				}
				$elif (comb == uint(HF_CSG_CHAMFER_UNION)) {
					cur = pt8_phase_smooth_over(cur, pd, ph, k_val * 0.65f);
				};
			};
			i += 1u;
		};

		// Enforce exact 1-Lipschitz empty-space distance lower bound over skipped bounding-sphere groups!
		Float cur_min_all = pt8_min_phase(cur);
		$if (skip_lb < cur_min_all) {
			cur.lo.x = min(cur.lo.x, skip_lb);
		};

		r_lo = cur.lo;
		r_hi = cur.hi;
		r_uv_pool = uv_pool;
		r_skips = local_skips;
	});
}

// Backward-compatible wrapper omitting tight_env/skip params.
inline auto make_eval_phasetree_ir_uv_callable() {
	using namespace luisa;
	using namespace luisa::compute;
	auto eval_ext = make_eval_phasetree_ir_uv_ext_callable();
	return Callable([eval_ext](Float3 local_p, BufferVar<HFGpuSdfOp> ops, UInt op_offset, UInt op_count, Float growth_t, Float4 &r_lo, Float4 &r_hi, Float4 &r_uv_pool) noexcept {
		UInt dummy_sk = def(0u);
		eval_ext(local_p, ops, op_offset, op_count, growth_t, def(false), r_lo, r_hi, r_uv_pool, dummy_sk);
	});
}

// Backward-compatible wrapper omitting UV/pool out parameter.
inline auto make_eval_phasetree_ir_callable() {
	using namespace luisa;
	using namespace luisa::compute;
	auto eval_uv = make_eval_phasetree_ir_uv_callable();
	return Callable([eval_uv](Float3 local_p, BufferVar<HFGpuSdfOp> ops, UInt op_offset, UInt op_count, Float growth_t, Float4 &r_lo, Float4 &r_hi) noexcept {
		Float4 dummy_uv = def(make_float4(0.0f));
		eval_uv(local_p, ops, op_offset, op_count, growth_t, r_lo, r_hi, dummy_uv);
	});
}

// ============================================================================
// 6. Sparse 64^3 Object-Local Top-2 PhaseBrick Sampler & Single-Phase Normal
// ============================================================================

inline HFSampledPhaseCell sample_pt_local_brick_dsl(
		luisa::compute::Float3 local_p,
		luisa::compute::Float3 bmin,
		luisa::compute::Float3 bmax,
		luisa::compute::UInt pt_slot,
		const luisa::compute::BufferVar<luisa::uint> &pt_top_grid,
		const luisa::compute::BufferVar<float> &pt_coarse_sdf,
		const luisa::compute::BufferVar<luisa::uint2> &pt_brick_pool) noexcept {
	using namespace luisa::compute;

	HFSampledPhaseCell res;
	res.d0 = kPtInf;
	res.d1 = kPtInf;
	res.m0 = kPtEmptyPhase;
	res.m1 = kPtEmptyPhase;
	res.prox_a = 0.0f;
	res.prox_b = 0.0f;
	res.is_uniform = true;
	res.safe_step = 0.25f;

	Float3 ext = max(bmax - bmin, make_float3(1e-3f));
	Float3 clipped = clamp(local_p, bmin, bmax);
	Float box_d = length(local_p - clipped);
	Float3 brick_sz = ext * (1.0f / float(kPtSubGridDim));
	Float half_diag = 0.5f * length(brick_sz);
	Float voxel_sz = max(brick_sz.x, max(brick_sz.y, brick_sz.z)) * (1.0f / float(kPtSubBrickDim));

	{
		Float3 rel = clamp((clipped - bmin) / ext, 0.0f, 0.9999f);
		Float3 bf = rel * float(kPtSubGridDim);
		UInt3 bid = make_uint3(
				min(cast<uint>(bf.x), kPtSubGridDim - 1u),
				min(cast<uint>(bf.y), kPtSubGridDim - 1u),
				min(cast<uint>(bf.z), kPtSubGridDim - 1u));
		UInt flat_idx = pt_slot * kPtSubBricksPerBp + bid.x + kPtSubGridDim * (bid.y + kPtSubGridDim * bid.z);
		UInt entry = pt_top_grid.read(flat_idx);

		$if (entry == 0xFFFFFFFFu) {
			// Uniform empty sub-brick -> exact 1-Lipschitz lower bound from brick center!
			Float cd = pt_coarse_sdf.read(flat_idx);
			Float d_lb = max(cd - half_diag, voxel_sz * 1.25f);
			res.d0 = max(cd, d_lb);
			res.m0 = kPtEmptyPhase;
			res.safe_step = d_lb;
		}
		$elif ((entry & 0x80000000u) != 0u) {
			// Uniform solid sub-brick (0 bytes in brick pool!)
			UInt solid_m = entry & 0x7Fu;
			Float cd = abs(pt_coarse_sdf.read(flat_idx));
			res.d0 = -max(cd, 1e-4f);
			res.d1 = max(cd, 1e-4f);
			res.m0 = solid_m;
			res.m1 = kPtEmptyPhase;
			res.safe_step = max(cd - half_diag, voxel_sz * 0.75f);
		}
		$else {
			// Allocated 10^3 Top-2 padded sub-brick!
			res.is_uniform = false;
			Float3 local_f = (bf - make_float3(bid)) * float(kPtSubBrickDim);
			Int3 c0 = clamp(make_int3(floor(local_f)), 0, int(kPtSubBrickDim) - 1);
			Float3 f = clamp(local_f - make_float3(c0), 0.0f, 1.0f);
			UInt px = cast<uint>(c0.x + 1);
			UInt py = cast<uint>(c0.y + 1);
			UInt pz = cast<uint>(c0.z + 1);
			UInt base = entry * 1000u;

			HFUnpackedPhaseVoxel v000 = unpack_pt_voxel(pt_brick_pool.read(base + (px + 0u) + 10u * ((py + 0u) + 10u * (pz + 0u))));
			HFUnpackedPhaseVoxel v100 = unpack_pt_voxel(pt_brick_pool.read(base + (px + 1u) + 10u * ((py + 0u) + 10u * (pz + 0u))));
			HFUnpackedPhaseVoxel v010 = unpack_pt_voxel(pt_brick_pool.read(base + (px + 0u) + 10u * ((py + 1u) + 10u * (pz + 0u))));
			HFUnpackedPhaseVoxel v110 = unpack_pt_voxel(pt_brick_pool.read(base + (px + 1u) + 10u * ((py + 1u) + 10u * (pz + 0u))));
			HFUnpackedPhaseVoxel v001 = unpack_pt_voxel(pt_brick_pool.read(base + (px + 0u) + 10u * ((py + 0u) + 10u * (pz + 1u))));
			HFUnpackedPhaseVoxel v101 = unpack_pt_voxel(pt_brick_pool.read(base + (px + 1u) + 10u * ((py + 0u) + 10u * (pz + 1u))));
			HFUnpackedPhaseVoxel v011 = unpack_pt_voxel(pt_brick_pool.read(base + (px + 0u) + 10u * ((py + 1u) + 10u * (pz + 1u))));
			HFUnpackedPhaseVoxel v111 = unpack_pt_voxel(pt_brick_pool.read(base + (px + 1u) + 10u * ((py + 1u) + 10u * (pz + 1u))));

			// Smooth trilinear cross-phase proximity channels
			Float wa00 = lerp(v000.prox_a, v100.prox_a, f.x);
			Float wa10 = lerp(v010.prox_a, v110.prox_a, f.x);
			Float wa01 = lerp(v001.prox_a, v101.prox_a, f.x);
			Float wa11 = lerp(v011.prox_a, v111.prox_a, f.x);
			res.prox_a = lerp(lerp(wa00, wa10, f.y), lerp(wa01, wa11, f.y), f.z);

			Float wb00 = lerp(v000.prox_b, v100.prox_b, f.x);
			Float wb10 = lerp(v010.prox_b, v110.prox_b, f.x);
			Float wb01 = lerp(v001.prox_b, v101.prox_b, f.x);
			Float wb11 = lerp(v011.prox_b, v111.prox_b, f.x);
			res.prox_b = lerp(lerp(wb00, wb10, f.y), lerp(wb01, wb11, f.y), f.z);

			// Bulk Fast-Path: all 8 corners agree on m0 and secondary phase m1 is far!
			UInt m_ref = v000.m0;
			Bool same_m0 = (v100.m0 == m_ref) & (v010.m0 == m_ref) & (v110.m0 == m_ref) &
					(v001.m0 == m_ref) & (v101.m0 == m_ref) & (v011.m0 == m_ref) & (v111.m0 == m_ref);
			$if (same_m0 & v000.d1 > voxel_sz * 2.2f & v111.d1 > voxel_sz * 2.2f) {
				Float d00 = lerp(v000.d0, v100.d0, f.x);
				Float d10 = lerp(v010.d0, v110.d0, f.x);
				Float d01 = lerp(v001.d0, v101.d0, f.x);
				Float d11 = lerp(v011.d0, v111.d0, f.x);
				Float d = lerp(lerp(d00, d10, f.y), lerp(d01, d11, f.y), f.z);
				res.d0 = d;
				res.d1 = min(v000.d1, v111.d1);
				res.m0 = m_ref;
				res.m1 = v000.m1;
				res.safe_step = min(abs(d), abs(res.d1));
			}
			$else {
				// Exact Multi-Phase Interface Path: reconstruct up to 4 candidate phases per cell
				// AND enforce trilinear solid-envelope invariant (ZERO void tears at >=3-phase junctions!)
				Float u00 = lerp(v000.d0, v100.d0, f.x);
				Float u10 = lerp(v010.d0, v110.d0, f.x);
				Float u01 = lerp(v001.d0, v101.d0, f.x);
				Float u11 = lerp(v011.d0, v111.d0, f.x);
				Float d_union = lerp(lerp(u00, u10, f.y), lerp(u01, u11, f.y), f.z);

				UInt cand0 = v000.m0;
				UInt cand1 = v000.m1;
				UInt cand2 = def(kPtEmptyPhase);
				UInt cand3 = def(kPtEmptyPhase);
				auto pick_cand = [&](UInt cm) {
					Bool not01 = (cm != kPtEmptyPhase) & (cm != cand0) & (cm != cand1);
					Bool set2 = not01 & (cand2 == kPtEmptyPhase);
					cand2 = ite(set2, cm, cand2);
					Bool set3 = not01 & (!set2) & (cand3 == kPtEmptyPhase) & (cm != cand2);
					cand3 = ite(set3, cm, cand3);
				};
				pick_cand(v100.m0);
				pick_cand(v010.m0);
				pick_cand(v110.m0);
				pick_cand(v001.m0);
				pick_cand(v101.m0);
				pick_cand(v011.m0);
				pick_cand(v111.m0);
				pick_cand(v111.m1);
				pick_cand(v100.m1);
				pick_cand(v010.m1);

				Float best0 = def(kPtInf);
				Float best1 = def(kPtInf);
				UInt bm0 = def(cand0);
				UInt bm1 = def(cand1);

				auto eval_cand = [&](UInt cm) {
					$if (cm != kPtEmptyPhase) {
						Float c000 = corner_pt_dist(v000, cm);
						Float c100 = corner_pt_dist(v100, cm);
						Float c010 = corner_pt_dist(v010, cm);
						Float c110 = corner_pt_dist(v110, cm);
						Float c001 = corner_pt_dist(v001, cm);
						Float c101 = corner_pt_dist(v101, cm);
						Float c011 = corner_pt_dist(v011, cm);
						Float c111 = corner_pt_dist(v111, cm);
						Float x00 = lerp(c000, c100, f.x);
						Float x10 = lerp(c010, c110, f.x);
						Float x01 = lerp(c001, c101, f.x);
						Float x11 = lerp(c011, c111, f.x);
						Float val = lerp(lerp(x00, x10, f.y), lerp(x01, x11, f.y), f.z);
						Bool lt0 = val < best0;
						Bool lt1 = (!lt0) & (val < best1);
						best1 = ite(lt0, best0, ite(lt1, val, best1));
						bm1 = ite(lt0, bm0, ite(lt1, cm, bm1));
						best0 = ite(lt0, val, best0);
						bm0 = ite(lt0, cm, bm0);
					};
				};
				eval_cand(cand0);
				eval_cand(cand1);
				eval_cand(cand2);
				eval_cand(cand3);

				// Solid-envelope invariant: d0(x) = min_k phi_k(x) can NEVER exceed trilinear union distance d_union!
				best0 = min(best0, d_union);
				res.d0 = best0;
				res.d1 = best1;
				res.m0 = bm0;
				res.m1 = bm1;
				res.safe_step = min(abs(best0), abs(best1));
			};
		};
	}

	$if (box_d > 1e-4f) {
		res.d0 = max(res.d0, 0.0f) + box_d;
		res.d1 = max(res.d1, 0.0f) + box_d;
		res.safe_step = max(res.safe_step, 0.0f) + box_d;
		res.is_uniform = true;
	};

	return res;
}

// Smooth C0-continuous specific-phase trilinear evaluator for spike-free interface normals inside Sparse PhaseBrick!
inline luisa::compute::Float sample_pt_brick_specific_phase_dsl(
		luisa::compute::Float3 local_p,
		luisa::compute::UInt target_m,
		luisa::compute::Float3 bmin,
		luisa::compute::Float3 bmax,
		luisa::compute::UInt pt_slot,
		const luisa::compute::BufferVar<luisa::uint> &pt_top_grid,
		const luisa::compute::BufferVar<float> &pt_coarse_sdf,
		const luisa::compute::BufferVar<luisa::uint2> &pt_brick_pool) noexcept {
	using namespace luisa::compute;
	Float3 ext = max(bmax - bmin, make_float3(1e-3f));
	Float3 clipped = clamp(local_p, bmin, bmax);
	Float box_d = length(local_p - clipped);
	Float3 rel = clamp((clipped - bmin) / ext, 0.0f, 0.9999f);
	Float3 bf = rel * float(kPtSubGridDim);
	UInt3 bid = make_uint3(
			min(cast<uint>(bf.x), kPtSubGridDim - 1u),
			min(cast<uint>(bf.y), kPtSubGridDim - 1u),
			min(cast<uint>(bf.z), kPtSubGridDim - 1u));
	UInt flat_idx = pt_slot * kPtSubBricksPerBp + bid.x + kPtSubGridDim * (bid.y + kPtSubGridDim * bid.z);
	UInt entry = pt_top_grid.read(flat_idx);

	Float val = def(0.0f);
	$if (entry == 0xFFFFFFFFu) {
		val = max(pt_coarse_sdf.read(flat_idx), 0.0f);
	}
	$elif ((entry & 0x80000000u) != 0u) {
		UInt solid_m = entry & 0x7Fu;
		Float cd = abs(pt_coarse_sdf.read(flat_idx));
		val = ite(solid_m == target_m, -cd, cd);
	}
	$else {
		Float3 local_f = (bf - make_float3(bid)) * float(kPtSubBrickDim);
		Int3 c0 = clamp(make_int3(floor(local_f)), 0, int(kPtSubBrickDim) - 1);
		Float3 f = clamp(local_f - make_float3(c0), 0.0f, 1.0f);
		UInt px = cast<uint>(c0.x + 1);
		UInt py = cast<uint>(c0.y + 1);
		UInt pz = cast<uint>(c0.z + 1);
		UInt base = entry * 1000u;

		Float c000 = corner_pt_dist(unpack_pt_voxel(pt_brick_pool.read(base + (px + 0u) + 10u * ((py + 0u) + 10u * (pz + 0u)))), target_m);
		Float c100 = corner_pt_dist(unpack_pt_voxel(pt_brick_pool.read(base + (px + 1u) + 10u * ((py + 0u) + 10u * (pz + 0u)))), target_m);
		Float c010 = corner_pt_dist(unpack_pt_voxel(pt_brick_pool.read(base + (px + 0u) + 10u * ((py + 1u) + 10u * (pz + 0u)))), target_m);
		Float c110 = corner_pt_dist(unpack_pt_voxel(pt_brick_pool.read(base + (px + 1u) + 10u * ((py + 1u) + 10u * (pz + 0u)))), target_m);
		Float c001 = corner_pt_dist(unpack_pt_voxel(pt_brick_pool.read(base + (px + 0u) + 10u * ((py + 0u) + 10u * (pz + 1u)))), target_m);
		Float c101 = corner_pt_dist(unpack_pt_voxel(pt_brick_pool.read(base + (px + 1u) + 10u * ((py + 0u) + 10u * (pz + 1u)))), target_m);
		Float c011 = corner_pt_dist(unpack_pt_voxel(pt_brick_pool.read(base + (px + 0u) + 10u * ((py + 1u) + 10u * (pz + 1u)))), target_m);
		Float c111 = corner_pt_dist(unpack_pt_voxel(pt_brick_pool.read(base + (px + 1u) + 10u * ((py + 1u) + 10u * (pz + 1u)))), target_m);

		Float x00 = lerp(c000, c100, f.x);
		Float x10 = lerp(c010, c110, f.x);
		Float x01 = lerp(c001, c101, f.x);
		Float x11 = lerp(c011, c111, f.x);
		val = lerp(lerp(x00, x10, f.y), lerp(x01, x11, f.y), f.z);
	};
	return ite(box_d > 1e-4f, max(val, 0.0f) + box_d, val);
}

// Ultra-fast O(1) Scalar Envelope Distance Sampler for Hybrid-Exact Empty-Space Skipping!
// Returns (d_union_envelope, safe_step_dist, is_uniform_float) — ZERO 4-candidate phase solve, ZERO prox unpack!
inline luisa::compute::Float3 sample_pt_brick_skip_dsl(
		luisa::compute::Float3 local_p,
		luisa::compute::Float3 bmin,
		luisa::compute::Float3 bmax,
		luisa::compute::UInt pt_slot,
		const luisa::compute::BufferVar<luisa::uint> &pt_top_grid,
		const luisa::compute::BufferVar<float> &pt_coarse_sdf,
		const luisa::compute::BufferVar<luisa::uint2> &pt_brick_pool) noexcept {
	using namespace luisa::compute;
	Float3 ext = max(bmax - bmin, make_float3(1e-3f));
	Float3 clipped = clamp(local_p, bmin, bmax);
	Float box_d = length(local_p - clipped);
	Float3 rel = clamp((clipped - bmin) / ext, 0.0f, 0.9999f);
	Float3 bf = rel * float(kPtSubGridDim);
	UInt3 bid = make_uint3(
			min(cast<uint>(bf.x), kPtSubGridDim - 1u),
			min(cast<uint>(bf.y), kPtSubGridDim - 1u),
			min(cast<uint>(bf.z), kPtSubGridDim - 1u));
	UInt flat_idx = pt_slot * kPtSubBricksPerBp + bid.x + kPtSubGridDim * (bid.y + kPtSubGridDim * bid.z);
	UInt entry = pt_top_grid.read(flat_idx);
	Float voxel_sz = max(ext.x, max(ext.y, ext.z)) * (1.0f / float(kPtSubGridDim * kPtSubBrickDim));
	Float half_diag = length(ext * (0.5f / float(kPtSubGridDim)));

	Float d_env = def(kPtInf);
	Float safe_s = def(voxel_sz);
	Float is_uni = def(1.0f);

	$if (entry == 0xFFFFFFFFu) {
		Float cd = pt_coarse_sdf.read(flat_idx);
		Float d_lb = max(cd - half_diag, voxel_sz * 1.25f);
		d_env = max(cd, d_lb);
		safe_s = d_lb;
	}
	$elif ((entry & 0x80000000u) != 0u) {
		Float cd = abs(pt_coarse_sdf.read(flat_idx));
		d_env = -max(cd, 1e-4f);
		safe_s = max(cd - half_diag, voxel_sz * 0.75f);
	}
	$else {
		is_uni = 0.0f;
		Float3 local_f = (bf - make_float3(bid)) * float(kPtSubBrickDim);
		Int3 c0 = clamp(make_int3(floor(local_f)), 0, int(kPtSubBrickDim) - 1);
		Float3 f = clamp(local_f - make_float3(c0), 0.0f, 1.0f);
		UInt px = cast<uint>(c0.x + 1);
		UInt py = cast<uint>(c0.y + 1);
		UInt pz = cast<uint>(c0.z + 1);
		UInt base = entry * 1000u;

		Float d000 = unpack_snorm16_pt(pt_brick_pool.read(base + (px + 0u) + 10u * ((py + 0u) + 10u * (pz + 0u))).x & 0xFFFFu);
		Float d100 = unpack_snorm16_pt(pt_brick_pool.read(base + (px + 1u) + 10u * ((py + 0u) + 10u * (pz + 0u))).x & 0xFFFFu);
		Float d010 = unpack_snorm16_pt(pt_brick_pool.read(base + (px + 0u) + 10u * ((py + 1u) + 10u * (pz + 0u))).x & 0xFFFFu);
		Float d110 = unpack_snorm16_pt(pt_brick_pool.read(base + (px + 1u) + 10u * ((py + 1u) + 10u * (pz + 0u))).x & 0xFFFFu);
		Float d001 = unpack_snorm16_pt(pt_brick_pool.read(base + (px + 0u) + 10u * ((py + 0u) + 10u * (pz + 1u))).x & 0xFFFFu);
		Float d101 = unpack_snorm16_pt(pt_brick_pool.read(base + (px + 1u) + 10u * ((py + 0u) + 10u * (pz + 1u))).x & 0xFFFFu);
		Float d011 = unpack_snorm16_pt(pt_brick_pool.read(base + (px + 0u) + 10u * ((py + 1u) + 10u * (pz + 1u))).x & 0xFFFFu);
		Float d111 = unpack_snorm16_pt(pt_brick_pool.read(base + (px + 1u) + 10u * ((py + 1u) + 10u * (pz + 1u))).x & 0xFFFFu);
		Float u00 = lerp(d000, d100, f.x);
		Float u10 = lerp(d010, d110, f.x);
		Float u01 = lerp(d001, d101, f.x);
		Float u11 = lerp(d011, d111, f.x);
		d_env = lerp(lerp(u00, u10, f.y), lerp(u01, u11, f.y), f.z);
		safe_s = max(d_env - voxel_sz * 0.72f, voxel_sz * 0.45f);
	};

	$if (box_d > 1e-4f) {
		d_env = max(d_env, 0.0f) + box_d;
		safe_s = max(safe_s, 0.0f) + box_d;
		is_uni = 1.0f;
	};
	return make_float3(d_env, safe_s, is_uni);
}

// Fast 1-voxel cross-phase proximity fetch (called ONCE on Hybrid-Exact surface hit!)
inline luisa::compute::Float2 sample_pt_brick_prox_dsl(
		luisa::compute::Float3 local_p,
		luisa::compute::Float3 bmin,
		luisa::compute::Float3 bmax,
		luisa::compute::UInt pt_slot,
		const luisa::compute::BufferVar<luisa::uint> &pt_top_grid,
		const luisa::compute::BufferVar<luisa::uint2> &pt_brick_pool) noexcept {
	using namespace luisa::compute;
	Float3 ext = max(bmax - bmin, make_float3(1e-3f));
	Float3 rel = clamp((local_p - bmin) / ext, 0.0f, 0.9999f);
	Float3 bf = rel * float(kPtSubGridDim);
	UInt3 bid = make_uint3(
			min(cast<uint>(bf.x), kPtSubGridDim - 1u),
			min(cast<uint>(bf.y), kPtSubGridDim - 1u),
			min(cast<uint>(bf.z), kPtSubGridDim - 1u));
	UInt flat_idx = pt_slot * kPtSubBricksPerBp + bid.x + kPtSubGridDim * (bid.y + kPtSubGridDim * bid.z);
	UInt entry = pt_top_grid.read(flat_idx);
	Float2 pr = def(make_float2(0.0f));
	$if ((entry != 0xFFFFFFFFu) & ((entry & 0x80000000u) == 0u)) {
		Float3 local_f = (bf - make_float3(bid)) * float(kPtSubBrickDim);
		Int3 c0 = clamp(make_int3(floor(local_f + 0.5f)), 0, int(kPtSubBrickDim));
		UInt base = entry * 1000u;
		UInt w1 = pt_brick_pool.read(base + cast<uint>(c0.x + 1) + 10u * (cast<uint>(c0.y + 1) + 10u * cast<uint>(c0.z + 1))).y;
		pr = make_float2(
				cast<float>((w1 >> 16u) & 0xFFu) * (1.0f / 255.0f),
				cast<float>((w1 >> 24u) & 0xFFu) * (1.0f / 255.0f));
	};
	return pr;
}

} // namespace pt_dsl
} // namespace hf

#endif // HF_LUISA_RENDERER_ENABLED
