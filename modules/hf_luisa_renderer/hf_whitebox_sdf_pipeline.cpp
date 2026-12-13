#include "hf_whitebox_sdf_pipeline.h"

#ifdef HF_LUISA_RENDERER_ENABLED

#include <luisa/dsl/sugar.h>
#include <luisa/dsl/syntax.h>
#include <luisa/runtime/device.h>
#include <luisa/runtime/image.h>
#include <luisa/runtime/shader.h>
#include <luisa/runtime/stream.h>

#include <chrono>
#include <cmath>
#include <optional>

using namespace luisa;
using namespace luisa::compute;

struct HFWhiteboxSDFPipeline::Impl {
	std::optional<Shader2D<Image<float>, float, float, float, float, float, float, float, float>> shader;
};

HFWhiteboxSDFPipeline::HFWhiteboxSDFPipeline() :
		impl(std::make_unique<Impl>()) {}

HFWhiteboxSDFPipeline::~HFWhiteboxSDFPipeline() {
	release();
}

bool HFWhiteboxSDFPipeline::compile(Device &p_device, double *r_compile_ms) {
	using Clock = std::chrono::steady_clock;
	auto t0 = Clock::now();

	// Polynomial smooth minimum for soft clay blending (smin).
	Callable smin = [](Float a, Float b, Float k) noexcept {
		Float h = clamp(0.5f + 0.5f * (b - a) / max(k, 1e-4f), 0.0f, 1.0f);
		return lerp(b, a, h) - k * h * (1.0f - h);
	};

	Callable sd_sphere = [](Float3 p, Float r) noexcept {
		return length(p) - r;
	};

	Callable sd_capsule = [](Float3 p, Float3 a, Float3 b, Float r) noexcept {
		Float3 pa = p - a;
		Float3 ba = b - a;
		Float h = clamp(dot(pa, ba) / max(dot(ba, ba), 1e-6f), 0.0f, 1.0f);
		return length(pa - ba * h) - r;
	};

	// Vertical capped cone with base at y=0 (radius r1) and top at y=h (radius r2).
	Callable sd_capped_cone = [](Float3 p, Float h, Float r1, Float r2) noexcept {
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

	Callable sd_round_box = [](Float3 p, Float3 b, Float r) noexcept {
		Float3 q = abs(p) - b;
		return length(max(q, make_float3(0.0f))) + min(max(q.x, max(q.y, q.z)), 0.0f) - r;
	};

	// Evaluate minimal HatFactory whitebox SDF scene.
	// Returns float2(signed_distance, material_id):
	//   mat_id = 0 : kiln studio ground plane
	//   mat_id = 1 : whitebox clay effigy body (melts/blends with wetness)
	//   mat_id = 2 : whitebox clay hat (tilts with hat_tilt_rad)
	//   mat_id = 3 : whitebox kiln pedestal / plinth
	Callable map_scene = [&](Float3 p, Float anim_t, Float wetness, Float hat_tilt_rad) noexcept {
		// Gentle breathing squash & slump under wetness.
		Float breath = sin(anim_t * 2.2f) * 0.035f;
		Float slump = wetness * 0.14f;

		// 1. Studio floor plane (y = 0) + low circular clay turntable plinth.
		Float d_floor = p.y;
		Float d_plinth = sd_capped_cone(p - make_float3(0.0f, 0.045f, 0.0f), 0.045f, 1.38f, 1.30f) - 0.015f;

		// 2. Whitebox live-clay figure (pear torso + head + subtle arm nubs).
		Float3 bp = p - make_float3(0.0f, 0.08f, 0.0f);
		Float body_scale_y = 1.0f - slump + breath;
		Float body_scale_xz = 1.0f + slump * 0.65f - breath * 0.45f;
		Float3 q_body = make_float3(bp.x / body_scale_xz, bp.y / body_scale_y, bp.z / body_scale_xz);

		Float d_torso = sd_capsule(q_body, make_float3(0.0f, 0.30f, 0.0f), make_float3(0.0f, 0.86f, 0.0f), 0.34f);
		// Slight pear flare toward the base for clay mass feel.
		Float d_base_blob = sd_sphere(q_body - make_float3(0.0f, 0.28f, 0.0f), 0.40f + wetness * 0.06f);
		Float d_body = smin(d_torso, d_base_blob, 0.22f);

		Float3 head_center = make_float3(0.0f, 1.24f - slump * 0.32f + breath * 0.6f, 0.0f);
		Float d_head = sd_sphere(bp - head_center, 0.30f);
		d_body = smin(d_body, d_head, 0.14f);

		// Small whitebox hand/arm nubs for readable silhouette at 55-deg overhead view.
		Float sway = sin(anim_t * 2.2f + 0.6f) * 0.04f;
		Float d_arm_l = sd_capsule(bp, make_float3(-0.32f, 0.82f, 0.02f), make_float3(-0.46f, 0.56f + sway, 0.14f), 0.10f);
		Float d_arm_r = sd_capsule(bp, make_float3(0.32f, 0.82f, 0.02f), make_float3(0.46f, 0.56f - sway, 0.14f), 0.10f);
		d_body = smin(d_body, min(d_arm_l, d_arm_r), 0.12f);

		// Wetness softens the clay-to-plinth junction (ADR D-S1/Gate 1C preview).
		Float ground_blend = 0.05f + wetness * 0.26f;
		Float d_clay_grounded = smin(d_body, d_plinth, ground_blend);

		// 3. Whitebox hat (wide conical brim + crown) positioned on top of head and tilted.
		Float3 hat_pivot = head_center + make_float3(0.0f, 0.20f, 0.0f);
		Float3 hp = bp - hat_pivot;
		Float ct = cos(hat_tilt_rad);
		Float st = sin(hat_tilt_rad);
		// Rotate around Z (primary tilt) and slight X pitch for jaunty hat read.
		Float3 hp_rot = make_float3(hp.x * ct - hp.y * st, hp.x * st + hp.y * ct, hp.z);
		Float d_brim = sd_capped_cone(hp_rot - make_float3(0.0f, 0.06f, 0.0f), 0.065f, 0.68f, 0.36f) - 0.025f;
		Float d_crown = sd_capped_cone(hp_rot - make_float3(0.0f, 0.26f, 0.0f), 0.20f, 0.33f, 0.11f) - 0.03f;
		Float d_hat = smin(d_brim, d_crown, 0.08f);

		// 4. Two small whitebox kiln blocks in the background for spatial scale.
		Float d_block_a = sd_round_box(p - make_float3(-1.85f, 0.28f, -1.10f), make_float3(0.32f, 0.26f, 0.32f), 0.04f);
		Float d_block_b = sd_round_box(p - make_float3(1.75f, 0.20f, -1.35f), make_float3(0.24f, 0.18f, 0.36f), 0.04f);
		Float d_props = min(d_block_a, d_block_b);

		// Combine with material IDs.
		Float d = d_floor;
		Float mat = def(0.0f);

		$if (d_plinth < d) {
			d = d_plinth;
			mat = 3.0f;
		};
		$if (d_clay_grounded < d) {
			d = d_clay_grounded;
			// Distinguish clay body vs plinth blend region.
			mat = ite(d_body < d_plinth + 0.04f, 1.0f, 3.0f);
		};
		$if (d_hat < d) {
			d = d_hat;
			mat = 2.0f;
		};
		$if (d_props < d) {
			d = d_props;
			mat = 3.0f;
		};

		return make_float2(d, mat);
	};

	Callable calc_normal = [&](Float3 p, Float anim_t, Float wetness, Float hat_tilt_rad) noexcept {
		Float e = 0.0015f;
		Float3 k0 = make_float3(1.0f, -1.0f, -1.0f);
		Float3 k1 = make_float3(-1.0f, -1.0f, 1.0f);
		Float3 k2 = make_float3(-1.0f, 1.0f, -1.0f);
		Float3 k3 = make_float3(1.0f, 1.0f, 1.0f);
		Float3 n = k0 * map_scene(p + k0 * e, anim_t, wetness, hat_tilt_rad).x +
				k1 * map_scene(p + k1 * e, anim_t, wetness, hat_tilt_rad).x +
				k2 * map_scene(p + k2 * e, anim_t, wetness, hat_tilt_rad).x +
				k3 * map_scene(p + k3 * e, anim_t, wetness, hat_tilt_rad).x;
		return normalize(n);
	};

	Callable soft_shadow = [&](Float3 ro, Float3 rd, Float anim_t, Float wetness, Float hat_tilt_rad) noexcept {
		Float res = def(1.0f);
		Float t = def(0.04f);
		$for (i, 36u) {
			Float h = map_scene(ro + rd * t, anim_t, wetness, hat_tilt_rad).x;
			res = min(res, 10.0f * h / max(t, 1e-4f));
			t += clamp(h, 0.02f, 0.25f);
			$if (res < 0.005f | t > 8.0f) {
				$break;
			};
		};
		return clamp(res, 0.0f, 1.0f);
	};

	Callable calc_ao = [&](Float3 pos, Float3 nor, Float anim_t, Float wetness, Float hat_tilt_rad) noexcept {
		Float occ = def(0.0f);
		Float sca = def(1.0f);
		$for (i, 5u) {
			Float h = 0.03f + 0.11f * cast<float>(i);
			Float d = map_scene(pos + nor * h, anim_t, wetness, hat_tilt_rad).x;
			occ += (h - d) * sca;
			sca *= 0.72f;
		};
		return clamp(1.0f - 2.2f * occ, 0.15f, 1.0f);
	};

	Kernel2D whitebox_kernel = [&](ImageFloat output_img,
									   Float time_sec,
									   Float cam_yaw,
									   Float cam_pitch_deg,
									   Float cam_dist,
									   Float wetness,
									   Float hat_tilt_deg,
									   Float stop_motion_12fps,
									   Float show_normals) noexcept {
		set_block_size(16u, 16u, 1u);

		UInt2 pixel = dispatch_id().xy();
		UInt2 res = dispatch_size().xy();
		Float2 f_res = make_float2(res);

		// NDC in [-1, 1] with Y up (image y=0 is top of TextureRect).
		Float2 uv = (make_float2(pixel) + 0.5f) / f_res;
		Float2 p_ndc = make_float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
		p_ndc.x *= f_res.x / max(f_res.y, 1.0f);

		// Optional 12fps stop-motion quantization.
		Float anim_t = ite(stop_motion_12fps > 0.5f, floor(time_sec * 12.0f) / 12.0f, time_sec);
		Float hat_tilt_rad = hat_tilt_deg * (3.14159265f / 180.0f);

		// 55-deg overhead diorama camera orbiting the whitebox clay effigy.
		Float pitch_rad = clamp(cam_pitch_deg, 10.0f, 82.0f) * (3.14159265f / 180.0f);
		Float3 target = make_float3(0.0f, 0.72f, 0.0f);
		Float cp = cos(pitch_rad);
		Float sp = sin(pitch_rad);
		Float3 ro = target + make_float3(sin(cam_yaw) * cp, sp, cos(cam_yaw) * cp) * max(cam_dist, 1.5f);

		Float3 ww = normalize(target - ro);
		Float3 uu = normalize(cross(ww, make_float3(0.0f, 1.0f, 0.0f)));
		Float3 vv = cross(uu, ww);

		// Slightly telephoto focal length (2.1) for clean isometric-like HatFactory readability.
		Float3 rd = normalize(p_ndc.x * uu + p_ndc.y * vv + 2.1f * ww);

		// Soft warm-gray studio backdrop gradient.
		Float sky_t = clamp(uv.y, 0.0f, 1.0f);
		Float3 col = lerp(make_float3(0.20f, 0.22f, 0.25f), make_float3(0.11f, 0.12f, 0.14f), sky_t);

		// Sphere tracing.
		Float t = def(0.0f);
		Float hit_mat = def(-1.0f);
		Float t_max = 24.0f;
		$for (step, 96u) {
			Float3 pos = ro + rd * t;
			Float2 res_map = map_scene(pos, anim_t, wetness, hat_tilt_rad);
			$if (res_map.x < 0.0012f * (1.0f + 0.15f * t)) {
				hit_mat = res_map.y;
				$break;
			};
			t += res_map.x;
			$if (t > t_max) {
				$break;
			};
		};

		$if (hit_mat >= 0.0f) {
			Float3 pos = ro + rd * t;
			Float3 nor = calc_normal(pos, anim_t, wetness, hat_tilt_rad);

			$if (show_normals > 0.5f) {
				col = nor * 0.5f + 0.5f;
			}
			$else {
				// Clean whitebox studio albedos (neutral plaster / raw whitebox clay / subtle grid floor).
				Float3 albedo = make_float3(0.76f, 0.75f, 0.73f);
				Float roughness = def(0.78f);

				$if (hit_mat < 0.5f) {
					// Studio floor with clean 0.5m whitebox reference grid.
					Float2 g = abs(fract(pos.xz() * 2.0f - 0.5f) - 0.5f);
					Float line = min(g.x, g.y);
					Float grid_mask = clamp(1.0f - line / 0.022f, 0.0f, 1.0f) * exp(-0.045f * dot(pos.xz(), pos.xz()));
					albedo = lerp(make_float3(0.28f, 0.29f, 0.31f), make_float3(0.42f, 0.44f, 0.47f), grid_mask);
					roughness = 0.88f;
				}
				$elif (hit_mat < 1.5f) {
					// Whitebox live clay body: darkens slightly and gets glossier with wetness.
					albedo = lerp(make_float3(0.84f, 0.81f, 0.77f), make_float3(0.56f, 0.53f, 0.49f), wetness);
					roughness = lerp(0.82f, 0.24f, wetness);
				}
				$elif (hit_mat < 2.5f) {
					// Whitebox hat: brighter ceramic-white silhouette so hat reads cleanly from 55 deg.
					albedo = make_float3(0.92f, 0.90f, 0.86f);
					roughness = 0.62f;
				}
				$else {
					// Plinth & studio scale props.
					albedo = make_float3(0.60f, 0.61f, 0.63f);
					roughness = 0.80f;
				};

				// Studio three-point lighting (warm key + cool sky fill + rim).
				Float3 lig_dir = normalize(make_float3(0.58f, 0.76f, 0.30f));
				Float3 half_vec = normalize(lig_dir - rd);

				Float dif = clamp(dot(nor, lig_dir), 0.0f, 1.0f);
				Float sha = soft_shadow(pos + nor * 0.008f, lig_dir, anim_t, wetness, hat_tilt_rad);
				Float ao = calc_ao(pos, nor, anim_t, wetness, hat_tilt_rad);

				Float spec_pow = lerp(12.0f, 96.0f, 1.0f - roughness);
				Float spec = pow(clamp(dot(nor, half_vec), 0.0f, 1.0f), spec_pow) * (0.06f + 0.35f * (1.0f - roughness));

				Float sky_dif = clamp(0.5f + 0.5f * nor.y, 0.0f, 1.0f);
				Float bou_dif = clamp(0.5f - 0.5f * nor.y, 0.0f, 1.0f);
				Float fresnel = pow(clamp(1.0f + dot(nor, rd), 0.0f, 1.0f), 3.0f);

				Float3 lin = make_float3(0.0f);
				lin += dif * sha * make_float3(1.08f, 1.01f, 0.92f);
				lin += sky_dif * ao * make_float3(0.24f, 0.29f, 0.37f);
				lin += bou_dif * ao * make_float3(0.14f, 0.12f, 0.10f);
				lin += fresnel * ao * make_float3(0.18f, 0.20f, 0.24f);

				col = albedo * lin + make_float3(spec * sha);

				// Subtle distance fog blending into the studio backdrop.
				Float fog = 1.0f - exp(-0.0035f * t * t);
				col = lerp(col, make_float3(0.15f, 0.16f, 0.19f), clamp(fog, 0.0f, 1.0f));
			};
		};

		// Filmic tone mapping (ACES approximation) + linear -> sRGB gamma for R8G8B8A8_UNORM.
		// Bypass tone mapping / gamma in SDF normal debug mode so XYZ normals stay visually accurate.
		Float3 mapped = (col * (2.51f * col + 0.03f)) / (col * (2.43f * col + 0.59f) + 0.14f);
		Float3 srgb = pow(clamp(mapped, 0.0f, 1.0f), make_float3(1.0f / 2.2f));
		Float3 out_rgb = ite(show_normals > 0.5f, clamp(col, 0.0f, 1.0f), srgb);
		output_img.write(pixel, make_float4(out_rgb, 1.0f));
	};

	impl->shader.emplace(p_device.compile(whitebox_kernel));

	auto t1 = Clock::now();
	if (r_compile_ms) {
		*r_compile_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
	}
	return static_cast<bool>(impl->shader);
}

void HFWhiteboxSDFPipeline::dispatch(
		Stream &p_stream,
		Image<float> &p_output,
		uint32_t p_width,
		uint32_t p_height,
		const HFWhiteboxParams &p_params,
		bool p_synchronize) {
	if (!impl->shader || p_width == 0u || p_height == 0u) {
		return;
	}
	auto cmd = (*impl->shader)(
					   p_output,
					   p_params.time_sec,
					   p_params.camera_yaw,
					   p_params.camera_pitch_deg,
					   p_params.camera_dist,
					   p_params.wetness,
					   p_params.hat_tilt_deg,
					   p_params.stop_motion_12fps,
					   p_params.show_normals)
					   .dispatch(p_width, p_height);
	if (p_synchronize) {
		p_stream << std::move(cmd) << synchronize();
	} else {
		p_stream << std::move(cmd) << commit();
	}
}

bool HFWhiteboxSDFPipeline::is_compiled() const noexcept {
	return impl && impl->shader.has_value();
}

void HFWhiteboxSDFPipeline::release() noexcept {
	if (impl) {
		impl->shader.reset();
	}
}

#else

struct HFWhiteboxSDFPipeline::Impl {};
HFWhiteboxSDFPipeline::HFWhiteboxSDFPipeline() = default;
HFWhiteboxSDFPipeline::~HFWhiteboxSDFPipeline() = default;
bool HFWhiteboxSDFPipeline::compile(luisa::compute::Device &, double *) { return false; }
void HFWhiteboxSDFPipeline::dispatch(luisa::compute::Stream &, luisa::compute::Image<float> &, uint32_t, uint32_t, const HFWhiteboxParams &, bool) {}
bool HFWhiteboxSDFPipeline::is_compiled() const noexcept { return false; }
void HFWhiteboxSDFPipeline::release() noexcept {}

#endif // HF_LUISA_RENDERER_ENABLED
