#pragma once

#include "hf_sdf_ir.h"

#ifdef HF_LUISA_RENDERER_ENABLED

#include <luisa/dsl/struct.h>
#include <luisa/dsl/sugar.h>
#include <luisa/dsl/syntax.h>
#include <luisa/runtime/buffer.h>
#include <luisa/runtime/volume.h>

// GPU-aligned structs & shared Strict-XIR HF-DSL v1 evaluator included ONLY by:
// - hf_scene_manager.cpp
// - hf_sparse_voxel_field.cpp
// - hf_gbuffer_pipeline.cpp
// (Zero Godot headers!)

struct HFGpuSdfOp {
	luisa::float4 p0;   // pos/a (xyz), param0 (w)
	luisa::float4 p1;   // size/b/amp/rot (xyz), param1 (w)
	luisa::float4 p2;   // extra/c/scale (xyz), param2 (w)
	luisa::uint4 meta;  // x=op_code, y=combine_op, z=mat_id, w=aux
};

struct HFGpuBlueprintDesc {
	luisa::float4 bmin_op_off; // xyz=local_aabb_min, w=as_float(op_offset)
	luisa::float4 bmax_op_cnt; // xyz=local_aabb_max, w=as_float(op_count)
	luisa::uint4 brick_meta;   // x=local_brick_slot (0xFFFFFFFF if analytic), y=default_mat_id, z=flags, w=reserved
};

struct HFGpuDynamicInstance {
	// World-to-Local 3x4 affine inverse transform (rows 0..2)
	luisa::float4 inv_row0;
	luisa::float4 inv_row1;
	luisa::float4 inv_row2;
	// Local-to-World 3x3 rotation/basis rows (for fast normal transform) + world AABB
	luisa::float4 fwd_row0; // xyz=world_basis_row0, w=uniform_scale
	luisa::float4 fwd_row1; // xyz=world_basis_row1, w=smin_world_k
	luisa::float4 fwd_row2; // xyz=world_basis_row2, w=inv_scale
	luisa::float4 world_aabb_min; // xyz=world_min, w=0
	luisa::float4 world_aabb_max; // xyz=world_max, w=0
	luisa::uint4 ids_meta; // x=instance_id, y=bp_index, z=part_id | (mat_override_enc<<12), w=flags
};

struct HFGpuProjectedInst {
	luisa::uint4 tile_rect; // x=tx0, y=ty0, z=tx1, w=ty1
	luisa::uint4 inst_idx;  // x=index into instances buffer, y=as_uint(z_min), z=0, w=0
};

struct HFGpuStampDesc {
	luisa::float4 inv_row0;
	luisa::float4 inv_row1;
	luisa::float4 inv_row2;
	luisa::float4 aabb_min_scale; // xyz=world_aabb_min, w=uniform_scale
	luisa::float4 aabb_max_k;     // xyz=world_aabb_max, w=smooth_k
	luisa::uint4 op_meta;         // x=op_offset, y=op_count, z=combine_op, w=mat_override_enc | (revert_only<<16)
};

// Spike 6 · 64-byte per-entity rigid frame-to-frame motion delta (indexed by entity_id 0..4095)
// Encodes M_delta = M_curr * inv(M_prev) so moving/rotating SDF platforms carry capsules with zero slip!
struct HFGpuInstanceMotion {
	luisa::float4 delta_row0;  // xyz=linear row 0, w=tx
	luisa::float4 delta_row1;  // xyz=linear row 1, w=ty
	luisa::float4 delta_row2;  // xyz=linear row 2, w=tz
	luisa::float4 motion_meta; // x=delta_yaw_rad, y=has_motion(0/1), z=0, w=0
};

LUISA_STRUCT(HFGpuSdfOp, p0, p1, p2, meta) {};
LUISA_STRUCT(HFGpuBlueprintDesc, bmin_op_off, bmax_op_cnt, brick_meta) {};
LUISA_STRUCT(HFGpuDynamicInstance,
		inv_row0, inv_row1, inv_row2,
		fwd_row0, fwd_row1, fwd_row2,
		world_aabb_min, world_aabb_max, ids_meta) {};
LUISA_STRUCT(HFGpuProjectedInst, tile_rect, inst_idx) {};
LUISA_STRUCT(HFGpuStampDesc, inv_row0, inv_row1, inv_row2, aabb_min_scale, aabb_max_k, op_meta) {};
LUISA_STRUCT(HFGpuInstanceMotion, delta_row0, delta_row1, delta_row2, motion_meta) {};

namespace hf {

struct HFSceneGpuView {
	luisa::compute::Buffer<HFGpuSdfOp> *ops_buf = nullptr;
	luisa::compute::Buffer<HFGpuBlueprintDesc> *blueprints_buf = nullptr;
	luisa::compute::Buffer<HFGpuDynamicInstance> *instances_buf = nullptr;
	luisa::compute::Buffer<uint> *inst_id_to_idx_buf = nullptr;
	luisa::compute::Buffer<HFGpuInstanceMotion> *instance_motion_buf = nullptr;
	luisa::compute::Buffer<uint> *tile_counts_buf = nullptr;
	luisa::compute::Buffer<uint> *tile_lists_buf = nullptr;
	luisa::compute::Volume<float> *local_brick_sdf = nullptr;
	luisa::compute::Volume<float> *local_brick_mat = nullptr;
	uint32_t instance_count = 0u;
	uint32_t tile_x = 0u;
	uint32_t tile_y = 0u;
};

namespace dsl_ir {

// Build the canonical Strict-XIR HF-DSL v1 SDF IR interpreter Callable with optional
// procedural growth parameter `growth_t` in [0, 1] (SEM-08 SplineTube vine & wreath bloom).
// Returns float2(signed_distance, mat_id_float).
inline auto make_eval_sdf_ir_grow_callable() {
	using namespace luisa;
	using namespace luisa::compute;

	return Callable([](Float3 local_p, BufferVar<HFGpuSdfOp> ops, UInt op_offset, UInt op_count, Float growth_t) noexcept {
		auto smin_fn = [](Float a, Float b, Float k) {
			Float h = clamp(0.5f + 0.5f * (b - a) / max(k, 1e-4f), 0.0f, 1.0f);
			return lerp(b, a, h) - k * h * (1.0f - h);
		};
		auto smax_fn = [](Float a, Float b, Float k) {
			Float h = clamp(0.5f - 0.5f * (b - a) / max(k, 1e-4f), 0.0f, 1.0f);
			return lerp(b, a, h) + k * h * (1.0f - h);
		};
		auto sd_capsule_fn = [](Float3 p, Float3 a, Float3 b, Float r) {
			Float3 pa = p - a;
			Float3 ba = b - a;
			Float h = clamp(dot(pa, ba) / max(dot(ba, ba), 1e-6f), 0.0f, 1.0f);
			return length(pa - ba * h) - r;
		};
		auto sd_capped_cone_fn = [](Float3 p, Float h, Float r1, Float r2) {
			Float2 q = make_float2(length(p.xz()), p.y);
			Float2 k1 = make_float2(r2, h);
			Float2 k2 = make_float2(r2 - r1, 2.0f * h);
			Float ca_x = q.x - min(q.x, ite(q.y < 0.0f, r1, r2));
			Float ca_y = abs(q.y) - h;
			Float2 ca = make_float2(ca_x, ca_y);
			Float2 cb = q - k1 + k2 * clamp(dot(k1 - q, k2) / max(dot(k2, k2), 1e-6f), 0.0f, 1.0f);
			Float s = ite(cb.x < 0.0f & ca.y < 0.0f, -1.0f, 1.0f);
			return s * sqrt(min(dot(ca, ca), dot(cb, cb)));
		};
		auto rot_inv_euler = [](Float3 v, Float3 e) {
			// Inverse XYZ rotation (Rz(-ez) * Ry(-ey) * Rx(-ex))
			Float cz = cos(-e.z), sz = sin(-e.z);
			Float3 r1 = make_float3(v.x * cz - v.y * sz, v.x * sz + v.y * cz, v.z);
			Float cy = cos(-e.y), sy = sin(-e.y);
			Float3 r2 = make_float3(r1.x * cy + r1.z * sy, r1.y, -r1.x * sy + r1.z * cy);
			Float cx = cos(-e.x), sx = sin(-e.x);
			return make_float3(r2.x, r2.y * cx - r2.z * sx, r2.y * sx + r2.z * cx);
		};

		Float d = def(1e5f);
		Float out_mat = def(float(HF_AMAT_LIVE_CLAY));
		Bool has_d = def(false);
		Bool grow_active = growth_t < 0.998f;
		Float g_clamped = clamp(growth_t, 0.0f, 1.0f);

		// Stateful domain modifiers (mirror, polar repeat, local transform)
		UInt mirror_mask = def(0u);
		Float3 mirror_pivot = def(make_float3(0.0f));
		Float polar_cnt = def(0.0f);
		Float3 polar_center = def(make_float3(0.0f));
		Float polar_rad_off = def(0.0f);
		Float polar_phase = def(0.0f);
		Bool xform_active = def(false);
		Float3 xf_pos = def(make_float3(0.0f));
		Float3 xf_rot = def(make_float3(0.0f));
		Float3 xf_scale = def(make_float3(1.0f));

		$for (i, op_count) {
			Var<HFGpuSdfOp> op = ops.read(op_offset + i);
			UInt code = op.meta.x;

			// 1. Domain / post-SDF modifiers
			$if (code == uint(HF_OP_SYMMETRY_MIRROR)) {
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
				xform_active = (op.meta.w != 0u);
				xf_pos = op.p0.xyz();
				xf_rot = op.p1.xyz();
				xf_scale = max(abs(op.p2.xyz()), make_float3(0.05f));
			}
			$elif (code == uint(HF_OP_ASYM_WARP)) {
				// Hand-pinched low-frequency organic clay displacement (anti-plasticity!)
				Float seed = op.p0.w;
				Float3 amp = op.p1.xyz();
				Float freq = max(op.p1.w, 1.0f);
				Float w1 = sin(local_p.x * freq + seed) * cos(local_p.y * (freq * 0.88f) - seed * 0.7f) * sin(local_p.z * (freq * 1.07f) + seed * 1.3f);
				Float w2 = sin((local_p.x + local_p.z) * (freq * 1.65f) + seed) * cos((local_p.y - local_p.x) * (freq * 1.45f));
				d += w1 * amp.x + w2 * amp.y + (sin(local_p.y * freq * 0.7f + seed) * amp.z);
			}
			$elif (code == uint(HF_OP_CLAY_ROUND)) {
				d -= op.p0.w;
			}
			$elif (code == uint(HF_OP_SHELL_OFFSET)) {
				Float off = op.p0.w;
				Float wall = max(op.p1.w, 0.005f);
				d = abs(d - off) - wall;
			}
			$else {
				// 2. Compute domain-transformed evaluation point q
				Float3 q = def(local_p);
				Float scale_corr = def(1.0f);
				Float polar_sector_norm = def(0.0f);
				$if (xform_active) {
					q = rot_inv_euler(q - xf_pos, xf_rot) / xf_scale;
					scale_corr = min(xf_scale.x, min(xf_scale.y, xf_scale.z));
				};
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
					// Normalized petal index [0..1] around wreath for progressive petal-by-petal bloom!
					polar_sector_norm = fract(sec_idx / polar_cnt + 1.0f);
					Float ca = cos(snapped);
					Float sa = sin(snapped);
					Float rx = pp.x * ca + pp.z * sa;
					Float rz = -pp.x * sa + pp.z * ca;
					q = make_float3(rx - polar_rad_off, pp.y, rz);
					scale_corr *= 0.72f;
				};

				// 3. Evaluate geometric primitive (with SEM-08 growth_t scaling when active!)
				Float pd = def(1e5f);
				UInt comb = def(op.meta.y);
				Float k_val = max(op.p2.w, 0.005f);
				Float op_frac = cast<float>(i) / max(cast<float>(op_count), 1.0f);
				Float bloom_s = def(1.0f);
				$if (grow_active) {
					// Staggered progressive petal/leaf bloom curve along op order & polar wreath angle!
					Float stagger = ite(polar_cnt >= 2.0f, 0.18f + polar_sector_norm * 0.58f, op_frac * 0.62f);
					bloom_s = smoothstep(stagger, min(stagger + 0.34f, 1.0f), g_clamped);
				};

				$if (code == uint(HF_OP_SPHERE)) {
					$if (grow_active & bloom_s < 0.02f) {
						pd = 1e4f;
					}
					$else {
						pd = length(q - op.p0.xyz()) - op.p0.w * bloom_s;
					};
				}
				$elif (code == uint(HF_OP_ELLIPSOID)) {
					$if (grow_active & bloom_s < 0.02f) {
						pd = 1e4f;
					}
					$else {
						Float3 rad = max(op.p1.xyz() * bloom_s, make_float3(0.004f));
						Float3 ep = q - op.p0.xyz();
						Float k0 = length(ep / rad);
						Float k1 = length(ep / (rad * rad));
						pd = ite(k0 > 1e-5f, k0 * (k0 - 1.0f) / max(k1, 1e-5f), -min(rad.x, min(rad.y, rad.z)));
					};
				}
				$elif (code == uint(HF_OP_CAPSULE)) {
					pd = sd_capsule_fn(q, op.p0.xyz(), op.p1.xyz(), op.p0.w * bloom_s);
				}
				$elif (code == uint(HF_OP_ROUNDED_CONE)) {
					pd = sd_capped_cone_fn(q - op.p0.xyz(), op.p0.w, op.p1.x, op.p1.y) - op.p1.w;
				}
				$elif (code == uint(HF_OP_ROUNDED_BOX)) {
					Float3 bv = abs(q - op.p0.xyz()) - op.p1.xyz();
					pd = length(max(bv, make_float3(0.0f))) + min(max(bv.x, max(bv.y, bv.z)), 0.0f) - op.p1.w;
				}
				$elif (code == uint(HF_OP_TORUS)) {
					Float3 tp = q - op.p0.xyz();
					Float t_scale = ite(grow_active, max(smoothstep(0.0f, 0.38f, g_clamped), 0.01f), 1.0f);
					Float2 tq = make_float2(length(tp.xz()) - op.p0.w * t_scale, tp.y);
					pd = ite(grow_active & g_clamped < 0.01f, 1e4f, length(tq) - op.p1.x * t_scale);
				}
				$elif (code == uint(HF_OP_HEX_PRISM)) {
					Float3 hp = abs(q - op.p0.xyz());
					Float2 k_hex = make_float2(-0.8660254f, 0.5f);
					Float2 pxz = make_float2(hp.x, hp.z);
					pxz -= 2.0f * min(dot(k_hex, pxz), 0.0f) * k_hex;
					Float h_r = op.p0.w;
					Float2 d2 = make_float2(
							length(pxz - make_float2(clamp(pxz.x, -0.57735027f * h_r, 0.57735027f * h_r), h_r)) * ite(pxz.y < h_r, -1.0f, 1.0f),
							hp.y - op.p1.x);
					pd = min(max(d2.x, d2.y), 0.0f) + length(max(d2, make_float2(0.0f))) - op.p1.w;
				}
				$elif (code == uint(HF_OP_GEAR_WHEEL)) {
					Float3 gp = q - op.p0.xyz();
					Float pitch_r = op.p0.w;
					Float half_th = max(op.p1.x, 0.01f);
					Float tooth_d = op.p1.y;
					Float bore_r = op.p1.z;
					Float n_teeth = max(op.p1.w, 4.0f);
					Float bevel = max(op.p2.w, 0.005f);
					Float rad = length(gp.xz());
					Float ang = atan2(gp.z, gp.x);
					Float tooth_w = clamp(cos(ang * n_teeth) * 2.2f, -1.0f, 1.0f) * 0.5f + 0.5f;
					Float outer_r = pitch_r + tooth_w * tooth_d;
					Float d_rad = max((rad - outer_r) * 0.72f, bore_r - rad);
					Float d_ax = abs(gp.y) - half_th;
					Float2 gw = make_float2(d_rad, d_ax);
					pd = min(max(gw.x, gw.y), 0.0f) + length(max(gw, make_float2(0.0f))) - bevel;
				}
				$elif (code == uint(HF_OP_SPLINE_TUBE)) {
					// 4-segment piecewise capsule quadratic Bezier tube supporting SEM-08 growth_t in [0, 1]!
					Float3 pA = op.p0.xyz();
					Float3 pB = op.p1.xyz();
					Float3 pC = op.p2.xyz();
					Float r0 = op.p0.w;
					Float r1 = ite(op.p1.w > 1e-4f, op.p1.w, r0);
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
							// Taper tip into a tender sprout bud when growing!
							Float tip_taper = ite(grow_active, lerp(1.0f, 0.45f, smoothstep(0.65f, 1.0f, seg_mid)), 1.0f);
							Float r_seg = lerp(r0, r1, seg_mid * t_max_seg) * tip_taper;
							best_t = min(best_t, sd_capsule_fn(q, prev_pt, next_pt, max(r_seg, 0.004f)));
							prev_pt = next_pt;
						};
						pd = best_t;
					};
				}
				$elif (code == uint(HF_OP_THUMB_INDENT)) {
					pd = length(q - op.p0.xyz()) - op.p0.w;
					comb = uint(HF_CSG_SMAX);
				};

				pd *= scale_corr;

				// 4. CSG Combination & Material + Per-Op Craft Tint Tracking (low 8b = mat_id, bits 8..14 = tint_id)
				Float prev_d = d;
				Float op_mat = cast<float>(op.meta.z & 0x7FFFu);
				$if (!has_d) {
					d = pd;
					out_mat = op_mat;
					has_d = true;
				}
				$elif (comb == uint(HF_CSG_UNION)) {
					$if (pd < d) {
						d = pd;
						out_mat = op_mat;
					};
				}
				$elif (comb == uint(HF_CSG_SUBTRACT)) {
					d = max(d, -pd);
				}
				$elif (comb == uint(HF_CSG_INTERSECT)) {
					$if (pd > d) {
						d = pd;
						out_mat = op_mat;
					};
				}
				$elif (comb == uint(HF_CSG_SMIN)) {
					d = smin_fn(d, pd, k_val);
					$if (pd < prev_d + k_val * 0.35f) {
						out_mat = op_mat;
					};
				}
				$elif (comb == uint(HF_CSG_SMAX)) {
					d = smax_fn(d, -pd, k_val);
				}
				$elif (comb == uint(HF_CSG_CHAMFER_UNION)) {
					Float ch = min(min(d, pd), (d + pd - k_val) * 0.70710678f);
					$if (pd < prev_d) {
						out_mat = op_mat;
					};
					d = ch;
				}
				$elif (comb == uint(HF_CSG_SINTERSECT)) {
					d = smax_fn(d, pd, k_val);
					$if (pd > prev_d) {
						out_mat = op_mat;
					};
				};
			};
		};
		return make_float2(d, out_mat);
	});
}

// Backward-compatible 4-arg evaluator (growth_t = 1.0) for static stamping & local brick baking.
inline auto make_eval_sdf_ir_callable() {
	using namespace luisa;
	using namespace luisa::compute;
	auto grow_fn = make_eval_sdf_ir_grow_callable();
	return Callable([grow_fn](Float3 local_p, BufferVar<HFGpuSdfOp> ops, UInt op_offset, UInt op_count) noexcept {
		return grow_fn(local_p, ops, op_offset, op_count, 1.0f);
	});
}

// Helper: sample Object-Local Brick 3D Atlas (34^3 padded slots inside 136x136x136 atlas).
inline auto make_sample_local_brick_callable() {
	using namespace luisa;
	using namespace luisa::compute;

	return Callable([](Float3 local_p, Float3 bmin, Float3 bmax, UInt slot, VolumeFloat sdf_tex, VolumeFloat mat_tex) noexcept {
		UInt gz = slot / (kLocalBrickAtlasGrid * kLocalBrickAtlasGrid);
		UInt rem = slot - gz * (kLocalBrickAtlasGrid * kLocalBrickAtlasGrid);
		UInt gy = rem / kLocalBrickAtlasGrid;
		UInt gx = rem - gy * kLocalBrickAtlasGrid;
		Float3 origin = make_float3(cast<float>(gx * kLocalBrickPad), cast<float>(gy * kLocalBrickPad), cast<float>(gz * kLocalBrickPad));
		Float3 ext = max(bmax - bmin, make_float3(1e-4f));
		Float3 norm_p = clamp((local_p - bmin) / ext, 0.0f, 1.0f);
		// Map [0..1] onto core texels [1.5 .. 32.5] inside 34^3 padded slot -> zero cross-slot bleed!
		Float3 uvw = (origin + 1.5f + norm_p * float(kLocalBrickDim - 1u)) * (1.0f / float(kLocalBrickAtlasDim));
		Float d = sdf_tex.sample(uvw, 0.0f, SamplerFilter::LINEAR_POINT, SamplerAddress::EDGE).x;
		Float m = floor(mat_tex.sample(uvw, 0.0f, SamplerFilter::POINT, SamplerAddress::EDGE).x * 255.0f + 0.5f);
		return make_float2(d, m);
	});
}

} // namespace dsl_ir
} // namespace hf

#endif // HF_LUISA_RENDERER_ENABLED
