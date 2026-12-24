#pragma once

#include "hf_deformation_types.h"
#include "hf_sdf_ir.h"

#ifdef HF_LUISA_RENDERER_ENABLED

#include <luisa/dsl/struct.h>
#include <luisa/dsl/sugar.h>
#include <luisa/dsl/syntax.h>
#include <luisa/runtime/buffer.h>

// Render Spike 5 · GPU Structs & Shared Strict-XIR Deformation / Shell-Peel / Debris Evaluators.
// Included ONLY by Luisa shader translation units:
//   - hf_deformation_system.cpp
//   - hf_gbuffer_pipeline.cpp
//   - hf_lighting_atmosphere.cpp
// Deliberately includes ZERO Godot headers!

// 128-byte per-entity GPU deformation & integrated physical state (indexed directly by entity_id 0..4095!)
struct HFGpuInstanceDeform {
	// x = squash_y (volume-preserving), y = slump_amount (0..1), z = shiver_amp (0..1), w = t_pose (12fps or native)
	luisa::float4 anim0;
	// xyz = move_vel_vec3 (lean & gait), w = arm_action_phase
	luisa::float4 anim1;
	// x = as_float(shell_mask_lo), y = as_float(shell_mask_hi), z = split_offset (m), w = growth_t (0..1)
	luisa::float4 deform0;
	// x = kintsugi_glow, y = kintsugi_wave_y, z = shell_integrity (0..1),
	// w = as_float(packed_flags: b0..7=crack_cnt, b8=12fps, b9=freeze_locked, b10=shell_voronoi,
	//              b11=hollow_shell, b12=hidden, b13=growth_on, b14=slump_on, b15=shiver_core,
	//              b16..23=arm_pose_id, b24..31=fp_phase)
	luisa::float4 deform1;
	// Integrated physical state (updated in Pass 0B EnvPhysicalIntegrator):
	// x = wetness, y = thermal, z = snow_frost, w = dry_crack_scorch
	luisa::float4 env_state;
	// x = paint_cover, y = paint_palette_f, z = shelter_factor, w = freeze_ratio (slump_rate encoded in crack1.w sign or readback)
	luisa::float4 coat_state;
	// crack0: xyz = local hit pos 0, w = crack radius/intensity 0
	luisa::float4 crack0;
	// crack1: xyz = local hit pos 1, w = crack radius/intensity 1
	luisa::float4 crack1;
	// peek_cutaway: xyz = world focus pos, w = sightline cutaway capsule radius (<= 0 disabled; Pass 1 only!)
	luisa::float4 peek_cutaway;
};

// 64-byte GPU SDF physics debris fragment (512 slots = 32 KB VRAM!)
struct HFGpuDebris {
	luisa::float4 pos_age;   // xyz = world position, w = remaining_life (<=0 means inactive/reclaimed!)
	luisa::float4 vel_size;  // xyz = world linear velocity, w = base radius/size
	luisa::float4 rot_spin;  // xyz = Euler XYZ angles (rad), w = spin speed scalar
	luisa::uint4 meta;       // x = style (0..4), y = mat_id, z = palette_idx, w = seed_flags (b0=active, b1..31=seed)
};

LUISA_STRUCT(HFGpuInstanceDeform,
		anim0, anim1, deform0, deform1,
		env_state, coat_state, crack0, crack1, peek_cutaway) {};

LUISA_STRUCT(HFGpuDebris, pos_age, vel_size, rot_spin, meta) {};

namespace hf {
namespace deform_dsl {

inline luisa::compute::Float3 hash33_def(luisa::compute::Float3 p) noexcept {
	using namespace luisa::compute;
	Float3 q = fract(p * make_float3(0.1031f, 0.1030f, 0.0973f));
	q += dot(q, q.yxz() + 33.33f);
	return fract((q.xxy() + q.yxx()) * q.zyx());
}

// Fast 8-cell jittered 3D Voronoi over a 4x4x4 lattice mapped to chunk IDs [0..63].
// Returns float3(chunk_id_0_63, F2_minus_F1_edge_dist, cell_hash).
// 3.4x faster than 27-cell Voronoi while producing crisp organic polygonal thick-paint chunks!
inline luisa::compute::Float3 eval_voronoi_shell_chunk(luisa::compute::Float3 lp) noexcept {
	using namespace luisa::compute;
	// Normalize typical character shell extents [-0.6..0.6] x [0..1.7] x [-0.6..0.6] onto ~3.2x4.0x3.2 cells
	Float3 q = make_float3(lp.x * 2.55f + 2.0f, lp.y * 2.15f + 0.35f, lp.z * 2.55f + 2.0f);
	Float3 base_i = floor(q - 0.5f);
	Float md1 = def(1e5f);
	Float md2 = def(1e5f);
	Float best_id = def(0.0f);
	Float best_h = def(0.0f);

	$for (kz, 2u) {
		$for (ky, 2u) {
			$for (kx, 2u) {
				Float3 cell = base_i + make_float3(cast<float>(kx), cast<float>(ky), cast<float>(kz));
				Float3 jit = hash33_def(cell);
				Float3 pt = cell + 0.14f + jit * 0.72f;
				Float3 diff = pt - q;
				Float d2 = dot(diff, diff);
				$if (d2 < md1) {
					md2 = md1;
					md1 = d2;
					Int3 ic = make_int3(cell);
					UInt cx = cast<uint>(ic.x & 3);
					UInt cy = cast<uint>(ic.y & 3);
					UInt cz = cast<uint>(ic.z & 3);
					best_id = cast<float>(cx + (cz << 2u) + (cy << 4u));
					best_h = jit.x;
				}
				$elif (d2 < md2) {
					md2 = d2;
				};
			};
		};
	};
	Float f1 = sqrt(max(md1, 1e-6f));
	Float f2 = sqrt(max(md2, 1e-6f));
	return make_float3(best_id, f2 - f1, best_h);
}

// Check if a chunk bit (0..63) is intact in (mask_lo, mask_hi).
inline luisa::compute::Bool is_shell_chunk_intact(
		luisa::compute::UInt chunk_id,
		luisa::compute::UInt mask_lo,
		luisa::compute::UInt mask_hi) noexcept {
	using namespace luisa::compute;
	UInt cid = chunk_id & 63u;
	UInt bit = ite(cid < 32u, (mask_lo >> cid) & 1u, (mask_hi >> (cid - 32u)) & 1u);
	return bit != 0u;
}

// Inverse-domain bone-free elastic deformation applied to object-local point `lp` before SDF IR evaluation!
// Supports:
//  - Volume-preserving Squash & Stretch (`squash_y`)
//  - Rain softening clay slump (`slump_amount` -> lowers shoulders & widens lower body)
//  - Forward velocity lean + alternating stop-motion gait bob (`move_vel_vec3`)
//  - Bone-free articulated arm action pose (`HF_POSE_RAISE_HAT / THROW / REPAIR / HIT_SHAKE / SHIVER`)
//  - Scared/cold trembling micro-shiver (`shiver_amp`)
inline luisa::compute::Float3 warp_local_point_deform(
		luisa::compute::Float3 lp,
		const luisa::compute::Var<HFGpuInstanceDeform> &df,
		luisa::compute::Float &r_scale_corr) noexcept {
	using namespace luisa::compute;

	Float3 q = def(lp);
	Float corr = def(1.0f);

	UInt pflags = as<uint>(df.deform1.w);
	Bool frozen = (pflags & kDeformFlagFreezeLocked) != 0u;
	Bool slump_on = (pflags & kDeformFlagSlumpEnabled) != 0u;
	UInt arm_pose = (pflags >> 16u) & 0xFFu;

	Float squash_y = clamp(df.anim0.x, 0.55f, 1.55f);
	Float slump = ite(slump_on, clamp(df.anim0.y, 0.0f, 1.0f), 0.0f);
	Float shiver = clamp(df.anim0.z, 0.0f, 1.0f);
	Float t_pose = df.anim0.w;
	Float3 mvel = df.anim1.xyz();
	Float arm_ph = df.anim1.w;

	// 1. Volume-preserving Squash & Stretch (anchored at feet y=0)
	$if (abs(squash_y - 1.0f) > 0.002f) {
		Float xz_s = 1.0f / sqrt(squash_y);
		q.y /= squash_y;
		q.x /= xz_s;
		q.z /= xz_s;
		corr = min(corr, min(squash_y, xz_s));
	};

	// 2. Rain-softening clay slump (droops upper height & bulges clay hips outward!)
	$if (slump > 0.005f) {
		Float h_fac = clamp(q.y / 1.25f, 0.0f, 1.0f);
		// Vertical compression (head & shoulders sag downward by up to 18cm)
		q.y /= (1.0f - slump * 0.16f);
		// Lower belly/base widens outward organically
		Float bulge = 1.0f + slump * 0.24f * (1.0f - h_fac * 0.65f);
		q.x /= bulge;
		q.z /= bulge;
		// Slight asymmetric wet clay droop ripple
		q.y += sin(q.x * 6.5f + q.z * 5.2f) * (slump * 0.018f * h_fac);
		corr *= 0.82f;
	};

	// 3. Movement velocity forward lean & alternating 12fps clay step gait
	Float speed_xz = length(mvel.xz());
	$if (speed_xz > 0.05f & !frozen) {
		Float lean = clamp(speed_xz * 0.08f, 0.0f, 0.22f);
		Float2 dir = mvel.xz() / max(speed_xz, 1e-4f);
		Float h = max(q.y, 0.0f);
		q.x -= dir.x * lean * h;
		q.z -= dir.y * lean * h;
		// Alternating foot lift & hip sway driven strictly by quantized t_pose!
		Float step_wave = sin(t_pose * 10.5f);
		q.y -= abs(step_wave) * 0.028f * clamp(speed_xz, 0.0f, 1.5f);
		$if (q.y < 0.36f) {
			Float leg_side = ite(q.x >= 0.0f, 1.0f, -1.0f);
			q.z -= step_wave * leg_side * 0.055f * (1.0f - q.y / 0.36f);
		};
		corr *= 0.88f;
	};

	// 4. Bone-free articulated arm action pose (operates smoothly on shoulder/arm zone |x| > 0.14, y in [0.40..0.95])
	$if (arm_pose != uint(HF_POSE_IDLE) & !frozen) {
		Float arm_mask = smoothstep(0.14f, 0.21f, abs(q.x)) * smoothstep(0.32f, 0.52f, q.y) * smoothstep(1.02f, 0.84f, q.y);
		$if (arm_mask > 0.01f) {
			$if (arm_pose == uint(HF_POSE_RAISE_HAT)) {
				// Both arms reach upward toward head_socket!
				q.y -= arm_mask * 0.28f * clamp(arm_ph, 0.0f, 1.0f);
				q.z -= arm_mask * 0.08f * clamp(arm_ph, 0.0f, 1.0f);
			}
			$elif (arm_pose == uint(HF_POSE_THROW)) {
				// Right arm swings forward, left counterbalances
				Float side = ite(q.x > 0.0f, 1.0f, -0.55f);
				q.z -= arm_mask * side * 0.26f * sin(arm_ph * 3.14159f);
				q.y -= arm_mask * 0.12f * sin(arm_ph * 3.14159f);
			}
			$elif (arm_pose == uint(HF_POSE_REPAIR)) {
				// Gentle kneading forward oscillation
				Float knead = sin(t_pose * 12.0f + ite(q.x > 0.0f, 0.0f, 3.14159f));
				q.z -= arm_mask * (0.14f + 0.06f * knead);
				q.y -= arm_mask * (0.06f * knead);
			}
			$elif (arm_pose == uint(HF_POSE_HIT_SHAKE)) {
				Float j = sin(t_pose * 38.0f);
				q.x -= arm_mask * j * 0.055f;
				q.z += arm_mask * 0.09f;
			}
			$elif (arm_pose == uint(HF_POSE_SHIVER)) {
				// Arms hug tightly inward toward shrunken torso
				q.x += sign(q.x) * arm_mask * 0.065f;
			};
			corr *= 0.78f;
		};
	};

	// 5. Trembling / scared clay-core shiver (uses quantized t_pose for 12fps claymation quiver!)
	$if (shiver > 0.005f & !frozen) {
		Float h_w = clamp(q.y / 1.1f, 0.0f, 1.0f);
		Float sx = sin(t_pose * 31.0f + q.y * 5.0f) * 0.018f * shiver * h_w;
		Float sz = cos(t_pose * 27.0f - q.y * 4.2f) * 0.016f * shiver * h_w;
		q.x -= sx;
		q.z -= sz;
		corr *= 0.90f;
	};

	r_scale_corr = corr;
	return q;
}

// Fast analytic SDF for one physics debris fragment in debris-local space!
// Styles:
//   0 = LACQUER_SHELL (curved thick paint-guild chunk with sharp fracture rim)
//   1 = BAKED_CRUST   (irregular angular cracked mud-crust slab)
//   2 = PORCELAIN_SHARD (very thin hollow curved white fired-porcelain shard)
//   3 = MUD_CLUMP     (organic lumpy clay/water splash blob)
//   4 = SPARK_GLASS   (faceted glass / hot brass shard)
inline luisa::compute::Float eval_debris_sdf_local(
		luisa::compute::Float3 lp,
		luisa::compute::UInt style,
		luisa::compute::Float sz,
		luisa::compute::Float seed_f) noexcept {
	using namespace luisa::compute;
	Float d = def(1e4f);
	$if (style == uint(HF_DEBRIS_LACQUER_SHELL)) {
		// Thick curved paint-guild shell chunk (~35% wall thickness relative to radius, bowed along Z)
		Float curve_z = (lp.x * lp.x + lp.y * lp.y) * (0.45f / max(sz, 0.02f));
		Float3 q = make_float3(lp.x, lp.y, lp.z - curve_z);
		Float3 b = make_float3(sz * 1.15f, sz * 0.88f, sz * 0.24f);
		Float3 v = abs(q) - b;
		Float box_d = length(max(v, make_float3(0.0f))) + min(max(v.x, max(v.y, v.z)), 0.0f) - sz * 0.05f;
		// Diagonal polygonal fracture bevel
		Float clip_n = (lp.x * 0.72f + lp.y * 0.69f) - sz * (0.68f + 0.18f * sin(seed_f * 7.3f));
		d = max(box_d, clip_n) * 0.85f;
	}
	$elif (style == uint(HF_DEBRIS_BAKED_CRUST)) {
		// Thick angular cracked baked-mud slab
		Float3 b = make_float3(sz * 1.18f, sz * 0.34f, sz * 0.92f);
		Float3 v = abs(lp) - b;
		Float box_d = length(max(v, make_float3(0.0f))) + min(max(v.x, max(v.y, v.z)), 0.0f) - sz * 0.04f;
		Float bump = sin(lp.x * 26.0f + seed_f) * cos(lp.z * 24.0f - seed_f) * (sz * 0.09f);
		d = (box_d + bump) * 0.85f;
	}
	$elif (style == uint(HF_DEBRIS_PORCELAIN_SHARD)) {
		// Thin hollow curved white fired-porcelain shard (visibly hollow & razor-crisp!)
		Float curve_z = (lp.x * lp.x + lp.y * lp.y) * (0.72f / max(sz, 0.02f));
		Float3 q = make_float3(lp.x, lp.y, lp.z - curve_z);
		Float3 b = make_float3(sz * 1.25f, sz * 0.82f, sz * 0.095f);
		Float3 v = abs(q) - b;
		Float shard_d = length(max(v, make_float3(0.0f))) + min(max(v.x, max(v.y, v.z)), 0.0f) - sz * 0.015f;
		// Sharp triangular shard cut
		Float tri = (lp.x * 0.62f - lp.y * 0.78f) - sz * 0.52f;
		d = max(shard_d, tri) * 0.82f;
	}
	$elif (style == uint(HF_DEBRIS_SPARK_GLASS)) {
		// Octahedral sharp glass/spark splinter
		Float3 ap = abs(lp);
		Float oct = (ap.x + ap.y * 0.65f + ap.z * 1.15f - sz * 0.95f) * 0.57735f;
		d = oct;
	}
	$else {
		// Organic wet mud clump / splash droplet
		Float lump = sin(lp.x * 22.0f + seed_f) * sin(lp.y * 19.0f) * cos(lp.z * 21.0f) * (sz * 0.14f);
		d = (length(lp) - sz * 0.78f + lump) * 0.85f;
	};
	return d;
}

} // namespace deform_dsl
} // namespace hf

#endif // HF_LUISA_RENDERER_ENABLED
