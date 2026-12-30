#include "hf_post_process.h"
#include "hf_voxel_gpu_resources.h"

#ifdef HF_LUISA_RENDERER_ENABLED

#include <luisa/dsl/struct.h>
#include <luisa/dsl/sugar.h>
#include <luisa/dsl/syntax.h>
#include <luisa/runtime/buffer.h>
#include <luisa/runtime/command_list.h>
#include <luisa/runtime/device.h>
#include <luisa/runtime/image.h>
#include <luisa/runtime/shader.h>
#include <luisa/runtime/stream.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <mutex>
#include <optional>

using namespace luisa;
using namespace luisa::compute;
using namespace hf;

struct HFGpuPostUniforms {
	luisa::float4 exp_bloom_th_kn;   // x = exposure * night_mul, y = bloom_strength, z = threshold, w = knee
	luisa::float4 dof_str_fy_bw_mr;  // x = dof_strength, y = focus_y, z = band_width, w = max_radius
	luisa::float4 sat_con_vig_sh;    // x = saturation, y = contrast, z = vignette, w = agx_shoulder
	luisa::float4 grade_lift_pad;    // xyz = lift, w = 0
	luisa::float4 grade_gamma_pad;   // xyz = gamma, w = 0
	luisa::float4 grade_gain_pad;    // xyz = gain, w = 0
};

LUISA_STRUCT(HFGpuPostUniforms,
		exp_bloom_th_kn,
		dof_str_fy_bw_mr,
		sat_con_vig_sh,
		grade_lift_pad,
		grade_gamma_pad,
		grade_gain_pad) {};

struct HFPostProcess::Impl {
	static constexpr uint32_t kBloomLevels = 5u;
	std::array<Image<float>, kBloomLevels> bloom_down; // 1/2, 1/4, 1/8, 1/16, 1/32
	std::array<Image<float>, kBloomLevels - 1u> bloom_up; // 1/2, 1/4, 1/8, 1/16
	std::array<uint32_t, kBloomLevels> mip_w = {};
	std::array<uint32_t, kBloomLevels> mip_h = {};

	Buffer<uint> hist_buf; // [0..255]=luma bins, [256]=px_cnt, [257]=white_cnt, [258]=black_cnt, [259..262]=sum_rgba_q, [263]=max_luma_q, [264]=fg_cnt, [265]=fg_sum, [266]=bg_cnt, [267]=bg_sum
	// Lazy-allocated previous-frame RGB snapshot & stats buffer for Spike 5 60fps ROI frame-diff verification (0 VRAM during normal play!)
	Image<float> prev_output_snap;
	uint32_t prev_snap_w = 0u;
	uint32_t prev_snap_h = 0u;
	Buffer<uint> roi_diff_stats; // kMaxRoiDiffBoxes * 4 uints: [0]=total_px, [1]=changed_px, [2]=sum_diff_q, [3]=max_diff_q
	Buffer<uint4> roi_box_buf;   // kMaxRoiDiffBoxes uint4(x0, y0, x1, y1)
	Buffer<uint> roi_ent_buf;    // kMaxRoiDiffBoxes optional entity_id filter (0 = all pixels in box)

	uint32_t screen_w = 0u;
	uint32_t screen_h = 0u;
	double compile_ms = 0.0;
	bool ready = false;

	mutable std::mutex state_mtx;
	HFPostParamsPod custom_post;
	bool custom_override = false;

	std::optional<Shader2D<Image<float>, Image<float>, float, float>> sh_bloom_prefilter;
	std::optional<Shader2D<Image<float>, Image<float>>> sh_bloom_downsample;
	std::optional<Shader2D<Image<float>, Image<float>, Image<float>, float>> sh_bloom_upsample;
	std::optional<Shader2D<
			Image<float>, Image<float>,
			Image<float>, Image<uint>, Image<float>, Image<float>, Image<uint>, Image<float>, Image<float>,
			Image<float>, HFSpike2Uniforms, HFGpuPostUniforms>>
			sh_post_composite;
	std::optional<Shader2D<
			Image<float>, Image<uint>, Buffer<uint>,
			uint, uint, uint, uint, uint>>
			sh_analyze_histogram;
	std::optional<Shader2D<
			Image<float>, Image<float>, Image<uint>,
			Buffer<uint4>, Buffer<uint>, Buffer<uint>,
			uint, uint>>
			sh_roi_diff_and_copy;

	uint32_t vram_mb() const noexcept {
		uint64_t bytes = 0ull;
		for (uint32_t i = 0u; i < kBloomLevels; ++i) {
			bytes += uint64_t(mip_w[i]) * uint64_t(mip_h[i]) * 8ull;
			if (i + 1u < kBloomLevels) {
				bytes += uint64_t(mip_w[i]) * uint64_t(mip_h[i]) * 8ull;
			}
		}
		bytes += 4096ull;
		return static_cast<uint32_t>((bytes + (1024ull * 1024ull - 1ull)) / (1024ull * 1024ull));
	}
};

HFPostProcess::HFPostProcess() :
		impl(std::make_unique<Impl>()) {}

HFPostProcess::~HFPostProcess() {
	release();
}

bool HFPostProcess::initialize(Device &p_device, double *r_compile_ms) {
	using Clock = std::chrono::steady_clock;
	auto t0 = Clock::now();

	impl->hist_buf = p_device.create_buffer<uint>(288u);
	impl->roi_diff_stats = p_device.create_buffer<uint>(kMaxRoiDiffBoxes * 4u);
	impl->roi_box_buf = p_device.create_buffer<uint4>(kMaxRoiDiffBoxes);
	impl->roi_ent_buf = p_device.create_buffer<uint>(kMaxRoiDiffBoxes);

	Callable luma_rgb = [](Float3 c) noexcept {
		return dot(c, make_float3(0.2126f, 0.7152f, 0.0722f));
	};

	Callable hash33_p = [](Float3 p) noexcept {
		Float3 q = fract(p * make_float3(0.1031f, 0.1030f, 0.0973f));
		q += dot(q, q.yxz() + 33.33f);
		return fract((q.xxy() + q.yxx()) * q.zyx());
	};

	// 1. Karis-Weighted Bloom Prefilter (Full -> 1/2) — suppresses specular fireflies cleanly!
	Kernel2D k_bloom_prefilter = [&](ImageFloat in_hdr, ImageFloat out_mip0, Float threshold, Float knee) noexcept {
		set_block_size(16u, 16u, 1u);
		UInt2 px = dispatch_id().xy();
		UInt2 src_sz = in_hdr.size();
		UInt2 base = min(px * 2u, src_sz - 1u);
		UInt2 b10 = min(base + make_uint2(1u, 0u), src_sz - 1u);
		UInt2 b01 = min(base + make_uint2(0u, 1u), src_sz - 1u);
		UInt2 b11 = min(base + make_uint2(1u, 1u), src_sz - 1u);

		Float3 c0 = min(in_hdr.read(base).xyz(), make_float3(12.0f));
		Float3 c1 = min(in_hdr.read(b10).xyz(), make_float3(12.0f));
		Float3 c2 = min(in_hdr.read(b01).xyz(), make_float3(12.0f));
		Float3 c3 = min(in_hdr.read(b11).xyz(), make_float3(12.0f));

		Float w0 = 1.0f / (1.0f + luma_rgb(c0));
		Float w1 = 1.0f / (1.0f + luma_rgb(c1));
		Float w2 = 1.0f / (1.0f + luma_rgb(c2));
		Float w3 = 1.0f / (1.0f + luma_rgb(c3));
		Float3 avg = (c0 * w0 + c1 * w1 + c2 * w2 + c3 * w3) / max(w0 + w1 + w2 + w3, 1e-4f);

		Float br = max(avg.x, max(avg.y, avg.z));
		Float soft = clamp(br - threshold + knee, 0.0f, 2.0f * knee);
		soft = (soft * soft) / max(4.0f * knee, 1e-4f);
		Float contrib = max(soft, br - threshold) / max(br, 1e-4f);
		out_mip0.write(px, make_float4(avg * clamp(contrib, 0.0f, 1.0f), 1.0f));
	};

	// 2. 9-Tap Energy-Conserving Bloom Downsample
	Kernel2D k_bloom_downsample = [&](ImageFloat in_mip, ImageFloat out_mip) noexcept {
		set_block_size(16u, 16u, 1u);
		UInt2 px = dispatch_id().xy();
		Int2 src_sz = make_int2(in_mip.size());
		Int2 c = make_int2(px * 2u);
		auto r = [&](Int2 off) {
			Int2 q = clamp(c + off, make_int2(0), src_sz - 1);
			return in_mip.read(make_uint2(q)).xyz();
		};
		Float3 s = r(make_int2(0, 0)) * 0.25f;
		s += (r(make_int2(-1, 0)) + r(make_int2(1, 0)) + r(make_int2(0, -1)) + r(make_int2(0, 1))) * 0.125f;
		s += (r(make_int2(-1, -1)) + r(make_int2(1, -1)) + r(make_int2(-1, 1)) + r(make_int2(1, 1))) * 0.0625f;
		out_mip.write(px, make_float4(s, 1.0f));
	};

	// 3. 9-Tap Tent Upsample & Blend
	Kernel2D k_bloom_upsample = [&](ImageFloat in_low, ImageFloat in_base, ImageFloat out_up, Float blend_w) noexcept {
		set_block_size(16u, 16u, 1u);
		UInt2 px = dispatch_id().xy();
		Int2 low_sz = make_int2(in_low.size());
		Float2 dst_sz = make_float2(out_up.size());
		Float2 uv = (make_float2(px) + 0.5f) / max(dst_sz, make_float2(1.0f));
		Float2 lf = uv * make_float2(low_sz) - 0.5f;
		Int2 li = make_int2(floor(lf));

		auto r = [&](Int2 off) {
			Int2 q = clamp(li + off, make_int2(0), low_sz - 1);
			return in_low.read(make_uint2(q)).xyz();
		};
		Float3 up = r(make_int2(0, 0)) * 0.25f;
		up += (r(make_int2(-1, 0)) + r(make_int2(1, 0)) + r(make_int2(0, -1)) + r(make_int2(0, 1))) * 0.125f;
		up += (r(make_int2(-1, -1)) + r(make_int2(1, -1)) + r(make_int2(-1, 1)) + r(make_int2(1, 1))) * 0.0625f;
		Float3 base = in_base.read(px).xyz();
		out_up.write(px, make_float4(base + up * blend_w, 1.0f));
	};

	// 4. AgX Tone Mapping with Soft Shoulder (prevents Cleanroom & Noon RGB==255 highlight clipping!)
	Callable agx_tonemap_soft = [](Float3 col, Float shoulder) noexcept {
		Float3 c = max(col, make_float3(0.0f));
		// Gentle soft-shoulder pre-compression for extreme clinical white / specular peaks
		Float sh = max(shoulder, 0.5f);
		$if (sh > 1.01f) {
			Float lum = dot(c, make_float3(0.2126f, 0.7152f, 0.0722f));
			Float knee = 1.65f / sh;
			$if (lum > knee) {
				Float comp = knee + (lum - knee) / (1.0f + (lum - knee) * (0.42f * sh));
				c *= (comp / max(lum, 1e-5f));
			};
		};

		// AgX inset matrix
		Float3 v = make_float3(
				0.84247906f * c.x + 0.07843360f * c.y + 0.07922375f * c.z,
				0.04232824f * c.x + 0.87846864f * c.y + 0.07916613f * c.z,
				0.04237565f * c.x + 0.07843360f * c.y + 0.87914297f * c.z);
		v = clamp(log2(max(v, make_float3(1e-6f))), -12.47393f, 4.026069f);
		v = (v + 12.47393f) / (4.026069f + 12.47393f);
		Float3 x2 = v * v;
		Float3 x4 = x2 * x2;
		v = 15.5f * x4 * x2 - 40.14f * x4 * v + 31.96f * x4 - 6.868f * x2 * v + 0.4298f * x2 + 0.1191f * v - 0.00232f;
		// AgX outset matrix
		Float3 out = make_float3(
				1.19687900f * v.x - 0.09802088f * v.y - 0.09902975f * v.z,
				-0.05289685f * v.x + 1.15190313f * v.y - 0.09896118f * v.z,
				-0.05297163f * v.x - 0.09804345f * v.y + 1.15107367f * v.z);
		out = clamp(out, 0.0f, 1.0f);
		// Gentle soft top-end rolloff for gameplay presets (sh > 0.55); exact Psycles neutral AgX when sh <= 0.55!
		$if (sh > 0.55f) {
			out = out / (1.0f + max(out - 0.92f, make_float3(0.0f)) * (0.45f * sh));
			out = clamp(out, 0.0f, 0.996f);
		};
		return out;
	};

	Callable cascade_origin_vs_p = [](UInt c, Var<HFSpike2Uniforms> u) noexcept {
		return ite(c == 0u, u.c0_origin_vs, ite(c == 1u, u.c1_origin_vs, u.c2_origin_vs));
	};

	// 5. Final Composite: Depth-Aware Tilt-Shift DoF + Bloom + AgX + Act Grading + Debug Overlays (0..12)
	Kernel2D k_post_composite = [&](ImageFloat in_lit_atmo,
										ImageFloat in_bloom_up0,
										ImageFloat in_depth,
										ImageUInt in_entity,
										ImageFloat in_normal_curv,
										ImageFloat in_local_pos,
										ImageUInt in_mat_id,
										ImageFloat in_gbuf3a,
										ImageFloat in_gbuf3b,
										ImageFloat out_img,
										Var<HFSpike2Uniforms> u,
										Var<HFGpuPostUniforms> pu) noexcept {
		set_block_size(16u, 16u, 1u);
		UInt2 px = dispatch_id().xy();
		UInt2 res = dispatch_size().xy();
		Float2 f_res = make_float2(res);
		Float2 uv = (make_float2(px) + 0.5f) / f_res;
		UInt debug_view = u.view_screen.x;

		Float4 lit_ao = in_lit_atmo.read(px);
		Float t_hit = in_depth.read(px).x;
		UInt ent_raw = in_entity.read(px).x;
		UInt ent_id = ent_raw & 0xFFFFFu;
		UInt part_id = (ent_raw >> 20u) & 0xFFFu;
		Float4 lp_steps = in_local_pos.read(px);

		$if (debug_view == uint(HF_S2_DEBUG_LIT)) {
			// A. Depth-Aware Tilt-Shift Diorama DoF (handcrafted tabletop miniature optics!)
			Float dof_str = pu.dof_str_fy_bw_mr.x;
			Float focus_y = pu.dof_str_fy_bw_mr.y;
			Float band_w = pu.dof_str_fy_bw_mr.z;
			Float max_r = pu.dof_str_fy_bw_mr.w * (f_res.y / 1440.0f);
			Float band_d = abs(uv.y - focus_y);
			Float coc = smoothstep(band_w, band_w + 0.34f, band_d) * dof_str * max_r;

			Float3 hdr_col = def(lit_ao.xyz());
			$if (coc > 0.35f) {
				Float3 acc = hdr_col;
				Float w_sum = def(1.0f);
				// 8-tap golden-angle bokeh disk with depth-continuity bleed guard
				$for (ti, 8u) {
					Float ang = cast<float>(ti) * 2.3999632f + 0.4f;
					Float r_fac = sqrt((cast<float>(ti) + 0.5f) / 8.0f) * coc;
					Int2 sp = clamp(make_int2(px) + make_int2(cast<int>(floor(cos(ang) * r_fac + 0.5f)), cast<int>(floor(sin(ang) * r_fac + 0.5f))),
							make_int2(0), make_int2(res) - 1);
					UInt2 usp = make_uint2(sp);
					Float st = in_depth.read(usp).x;
					Float s_coc = smoothstep(band_w, band_w + 0.34f, abs((cast<float>(sp.y) + 0.5f) / f_res.y - focus_y)) * dof_str;
					// Prevent out-of-focus background from bleeding into crisp foreground objects!
					Float depth_ok = ite(t_hit > 0.0f & st > 0.0f,
							smoothstep(0.0f, 1.0f, 1.0f - max(t_hit - st, 0.0f) * 0.25f),
							1.0f);
					Float w = clamp(depth_ok * (0.25f + 0.75f * s_coc), 0.05f, 1.0f);
					acc += in_lit_atmo.read(usp).xyz() * w;
					w_sum += w;
				};
				hdr_col = acc / max(w_sum, 1e-4f);
			};

			// B. Smooth Bilinear Merge of 5-Level Energy-Conserving Bloom Pyramid
			Float bloom_str = pu.exp_bloom_th_kn.y;
			$if (bloom_str > 0.002f) {
				UInt2 bsz = in_bloom_up0.size();
				Float2 bf = clamp(uv * make_float2(bsz) - 0.5f, make_float2(0.0f), make_float2(bsz) - 1.001f);
				Int2 bi0 = make_int2(floor(bf));
				Int2 bi1 = min(bi0 + 1, make_int2(bsz) - 1);
				UInt2 bu0 = make_uint2(bi0);
				UInt2 bu1 = make_uint2(bi1);
				Float2 bfr = fract(bf);
				Float3 b00 = in_bloom_up0.read(make_uint2(bu0.x, bu0.y)).xyz();
				Float3 b10 = in_bloom_up0.read(make_uint2(bu1.x, bu0.y)).xyz();
				Float3 b01 = in_bloom_up0.read(make_uint2(bu0.x, bu1.y)).xyz();
				Float3 b11 = in_bloom_up0.read(make_uint2(bu1.x, bu1.y)).xyz();
				Float3 bloom_c = lerp(lerp(b00, b10, bfr.x), lerp(b01, b11, bfr.x), bfr.y);
				hdr_col += bloom_c * bloom_str;
			};

			// C. Exposure + AgX Warm-Kiln Tone Mapping
			hdr_col *= pu.exp_bloom_th_kn.x;
			Float3 rgb = agx_tonemap_soft(hdr_col, pu.sat_con_vig_sh.w);

			// D. Act Color Grading (Lift-Gamma-Gain + Contrast + Saturation)
			rgb = max(rgb + pu.grade_lift_pad.xyz(), make_float3(0.0f));
			rgb = pow(max(rgb, make_float3(1e-5f)), 1.0f / max(pu.grade_gamma_pad.xyz(), make_float3(0.25f)));
			rgb *= pu.grade_gain_pad.xyz();

			Float con = pu.sat_con_vig_sh.y;
			rgb = (rgb - 0.5f) * con + 0.5f;
			Float lum = luma_rgb(clamp(rgb, 0.0f, 1.0f));
			rgb = lerp(make_float3(lum), rgb, pu.sat_con_vig_sh.x);

			// E. Subtle Micro-Diorama Vignette
			Float2 v_d = (uv - 0.5f) * make_float2(1.18f, 1.0f);
			Float vig = 1.0f - clamp(dot(v_d, v_d) * pu.sat_con_vig_sh.z * 1.4f, 0.0f, 0.55f);
			rgb *= vig;

			out_img.write(px, make_float4(clamp(rgb, 0.0f, 1.0f), 1.0f));
			$return();
		};

		// ---- Spike 4 New Look-Dev Diagnostic Views (10, 11, 12) + PhaseTree Diagnostic Views (13, 14) ----
		$if (debug_view == uint(HF_S2_DEBUG_SHADOW_AO) | debug_view == uint(HF_S2_DEBUG_ALBEDO_ROUGH) | debug_view == uint(HF_S2_DEBUG_ENV_MODIFIER) |
				debug_view == uint(HF_S2_DEBUG_PHASE_ID) | debug_view == uint(HF_S2_DEBUG_PHASE_PROX)) {
			Float3 v_dbg = clamp(lit_ao.xyz(), 0.0f, 1.0f);
			$if (debug_view == uint(HF_S2_DEBUG_ALBEDO_ROUGH)) {
				v_dbg = pow(v_dbg, make_float3(1.0f / 2.2f));
			};
			out_img.write(px, make_float4(v_dbg, 1.0f));
			$return();
		};

		// ---- Full Backward Compatibility with Spike 2 & Spike 3 Debug Views (1..9) ----
		$if (debug_view == uint(HF_S2_DEBUG_SILHOUETTE)) {
			Float3 sil_col = ite(ent_id > 0u, make_float3(0.015f, 0.015f, 0.015f), make_float3(0.925f, 0.925f, 0.910f));
			out_img.write(px, make_float4(sil_col, 1.0f));
			$return();
		};
		$if (debug_view == uint(HF_S2_DEBUG_SILHOUETTE_64)) {
			UInt cell = max(res.y / 64u, 1u);
			UInt2 spx = min((px / cell) * cell + (cell >> 1u), res - 1u);
			UInt sent = in_entity.read(spx).x & 0xFFFFFu;
			Bool on_grid = ((px.x % cell) == 0u) | ((px.y % cell) == 0u);
			Float3 bg64 = ite(on_grid, make_float3(0.84f, 0.84f, 0.82f), make_float3(0.93f, 0.93f, 0.91f));
			Float3 col64 = ite(sent > 0u, make_float3(0.02f, 0.02f, 0.02f), bg64);
			out_img.write(px, make_float4(col64, 1.0f));
			$return();
		};
		$if (debug_view == uint(HF_S2_DEBUG_RAY_STEPS)) {
			Float h = clamp(lp_steps.w, 0.0f, 1.0f);
			Float3 c0 = make_float3(0.08f, 0.14f, 0.42f);
			Float3 c1 = make_float3(0.10f, 0.76f, 0.56f);
			Float3 c2 = make_float3(0.98f, 0.78f, 0.14f);
			Float3 c3 = make_float3(0.94f, 0.14f, 0.12f);
			Float3 col = ite(h < 0.33f, lerp(c0, c1, h * 3.0f),
					ite(h < 0.66f, lerp(c1, c2, (h - 0.33f) * 3.0f), lerp(c2, c3, (h - 0.66f) * 3.0f)));
			out_img.write(px, make_float4(col, 1.0f));
			$return();
		};
		$if (t_hit <= 0.0f) {
			out_img.write(px, make_float4(make_float3(0.14f, 0.16f, 0.20f), 1.0f));
			$return();
		};

		Float4 nc = in_normal_curv.read(px);
		Float3 nor = normalize(nc.xyz());
		Float curv = nc.w;
		Float3 pos = lp_steps.xyz();
		UInt packed_mat = in_mat_id.read(px).x;
		UInt hit_c = (packed_mat >> 16u) & 3u;
		Float lambert = 0.35f + 0.65f * clamp(dot(nor, normalize(make_float3(0.55f, 0.62f, 0.56f))), 0.0f, 1.0f);

		$if (debug_view == uint(HF_S2_DEBUG_ENTITY_ID)) {
			$if (ent_id == 0u) {
				out_img.write(px, make_float4(make_float3(0.24f, 0.25f, 0.27f) * lambert, 1.0f));
			}
			$else {
				Float3 ec = hash33_p(make_float3(cast<float>(ent_id) * 1.37f, cast<float>(part_id) * 7.13f, cast<float>(ent_id ^ (part_id * 31u)) * 0.71f));
				Float3 vivid = clamp(ec * 0.78f + 0.18f, 0.0f, 1.0f);
				$if (part_id == 2u) {
					vivid = lerp(vivid, make_float3(1.0f, 0.82f, 0.18f), 0.32f);
				};
				out_img.write(px, make_float4(vivid * (0.55f + 0.45f * lambert), 1.0f));
			};
			$return();
		};

		$if (debug_view == uint(HF_S2_DEBUG_NORMALS)) {
			out_img.write(px, make_float4(clamp(nor * 0.5f + 0.5f, 0.0f, 1.0f), 1.0f));
		}
		$elif (debug_view == uint(HF_S2_DEBUG_BRICK_HEATMAP)) {
			Float4 ovs = cascade_origin_vs_p(hit_c, u);
			Float bw = ovs.w * float(kBrickDim);
			Float3 bcoord = (pos - ovs.xyz()) / bw;
			Float3 bf = abs(fract(bcoord) - 0.5f);
			Float edge = max(bf.x, max(bf.y, bf.z));
			Float grid = smoothstep(0.455f, 0.495f, edge);
			Float3 bcol = hash33_p(floor(bcoord) + make_float3(cast<float>(hit_c) * 19.0f)) * 0.65f + 0.25f;
			Float3 vis = lerp(bcol * lambert, make_float3(1.0f, 0.96f, 0.62f), grid);
			out_img.write(px, make_float4(clamp(vis, 0.0f, 1.0f), 1.0f));
		}
		$elif (debug_view == uint(HF_S2_DEBUG_CASCADE_LOD)) {
			Float3 c_col = ite(hit_c == 0u, make_float3(0.20f, 0.86f, 0.48f),
					ite(hit_c == 1u, make_float3(0.95f, 0.68f, 0.18f), make_float3(0.24f, 0.52f, 0.96f)));
			Float3 c0_rel = abs(pos - (u.c0_origin_vs.xyz() + make_float3(12.0f, 6.0f, 12.0f)));
			Float d_c0_edge = abs(max(c0_rel.x, c0_rel.z) - 12.0f);
			Float3 c1_rel = abs(pos - (u.c1_origin_vs.xyz() + make_float3(32.0f, 16.0f, 32.0f)));
			Float d_c1_edge = abs(max(c1_rel.x, c1_rel.z) - 32.0f);
			Float ring = max(1.0f - smoothstep(0.0f, 0.14f, d_c0_edge), 1.0f - smoothstep(0.0f, 0.35f, d_c1_edge));
			Float3 vis = lerp(c_col * lambert * lit_ao.w, make_float3(1.0f, 1.0f, 1.0f), ring * 0.85f);
			out_img.write(px, make_float4(clamp(vis, 0.0f, 1.0f), 1.0f));
		}
		$elif (debug_view == uint(HF_S2_DEBUG_ENV_CHANNELS)) {
			Float4 env_a = in_gbuf3a.read(px);
			Float4 env_b = in_gbuf3b.read(px);
			Float3 vis = make_float3(0.24f, 0.25f, 0.27f) * lambert;
			vis = lerp(vis, make_float3(0.06f, 0.62f, 0.98f) * (0.45f + 0.55f * lambert), env_a.x);
			Float hot = smoothstep(0.55f, 0.98f, env_a.y);
			vis = lerp(vis, make_float3(1.00f, 0.26f, 0.04f) * (0.65f + 0.35f * lambert), hot);
			Float cold_snow = clamp(env_a.z + smoothstep(0.42f, 0.05f, env_a.y) * 0.65f, 0.0f, 1.0f);
			vis = lerp(vis, make_float3(0.82f, 0.96f, 1.00f) * (0.55f + 0.45f * lambert), cold_snow);
			vis = lerp(vis, make_float3(0.98f, 0.90f, 0.98f) * (0.55f + 0.45f * lambert), env_b.x);
			out_img.write(px, make_float4(clamp(vis, 0.0f, 1.0f), 1.0f));
		}
		$else {
			out_img.write(px, make_float4(clamp(make_float3(lit_ao.w, curv, lambert), 0.0f, 1.0f), 1.0f));
		};
	};

	// 6. GPU Image Histogram, Clipping, ROI Peak Luma & Entity Contrast Diagnostic Kernel
	Kernel2D k_analyze_histogram = [&](ImageFloat in_rgb,
										   ImageUInt in_entity,
										   BufferUInt stats,
										   UInt x0, UInt y0, UInt x1, UInt y1,
										   UInt target_eid) noexcept {
		set_block_size(16u, 16u, 1u);
		UInt2 px = dispatch_id().xy();
		$if (px.x < x0 | px.y < y0 | px.x >= x1 | px.y >= y1) {
			$return();
		};
		Float3 c = clamp(in_rgb.read(px).xyz(), 0.0f, 1.0f);
		Float luma = luma_rgb(c);
		UInt bin = min(cast<uint>(floor(luma * 255.0f + 0.5f)), 255u);
		stats.atomic(bin).fetch_add(1u);
		stats.atomic(256u).fetch_add(1u);

		// Pure white clipped (RGB == 255/255)
		Bool is_white = (c.x >= 0.9961f) & (c.y >= 0.9961f) & (c.z >= 0.9961f);
		$if (is_white) {
			stats.atomic(257u).fetch_add(1u);
		};
		// Crushed black (luma < 8/255)
		$if (luma < (8.0f / 255.0f)) {
			stats.atomic(258u).fetch_add(1u);
		};
		UInt rq = cast<uint>(c.x * 255.0f + 0.5f);
		UInt gq = cast<uint>(c.y * 255.0f + 0.5f);
		UInt bq = cast<uint>(c.z * 255.0f + 0.5f);
		UInt lq = cast<uint>(luma * 1000.0f + 0.5f);
		stats.atomic(259u).fetch_add(rq);
		stats.atomic(260u).fetch_add(gq);
		stats.atomic(261u).fetch_add(bq);
		stats.atomic(262u).fetch_add(bin);
		stats.atomic(263u).fetch_max(lq);

		UInt eid = in_entity.read(px).x & 0xFFFFFu;
		Bool is_fg = ite(target_eid > 0u, eid == target_eid, eid > 0u);
		$if (is_fg) {
			stats.atomic(264u).fetch_add(1u);
			stats.atomic(265u).fetch_add(bin);
		}
		$else {
			stats.atomic(266u).fetch_add(1u);
			stats.atomic(267u).fetch_add(bin);
		};
	};

	// 7. Spike 5 Frame-to-Frame ROI Pixel Difference & Snapshot Update Kernel
	Kernel2D k_roi_diff_and_copy = [&](ImageFloat cur_rgb,
										   ImageFloat prev_rgb,
										   ImageUInt cur_entity,
										   BufferVar<uint4> boxes,
										   BufferUInt ent_filters,
										   BufferUInt stats,
										   UInt box_count,
										   UInt reset_only) noexcept {
		set_block_size(16u, 16u, 1u);
		UInt2 px = dispatch_id().xy();
		Float3 c_now = clamp(cur_rgb.read(px).xyz(), 0.0f, 1.0f);
		$if (reset_only == 0u) {
			Float3 c_prev = clamp(prev_rgb.read(px).xyz(), 0.0f, 1.0f);
			Float3 ad = abs(c_now - c_prev);
			Float max_ch = max(ad.x, max(ad.y, ad.z));
			UInt eid = cur_entity.read(px).x & 0xFFFFFu;
			$for (bi, box_count) {
				UInt4 bx = boxes.read(bi);
				$if (px.x >= bx.x & px.y >= bx.y & px.x < bx.z & px.y < bx.w) {
					UInt ef = ent_filters.read(bi);
					$if (ef == 0u | eid == ef) {
						UInt base = bi * 4u;
						stats.atomic(base + 0u).fetch_add(1u);
						// Count pixel as visibly changed if any channel differs by >= 3/255 (~0.0117)
						$if (max_ch >= 0.0117f) {
							stats.atomic(base + 1u).fetch_add(1u);
						};
						UInt qd = cast<uint>(max_ch * 1000.0f + 0.5f);
						stats.atomic(base + 2u).fetch_add(qd);
						stats.atomic(base + 3u).fetch_max(qd);
					};
				};
			};
		};
		prev_rgb.write(px, make_float4(c_now, 1.0f));
	};

	impl->sh_bloom_prefilter.emplace(p_device.compile(k_bloom_prefilter));
	impl->sh_bloom_downsample.emplace(p_device.compile(k_bloom_downsample));
	impl->sh_bloom_upsample.emplace(p_device.compile(k_bloom_upsample));
	impl->sh_post_composite.emplace(p_device.compile(k_post_composite));
	impl->sh_analyze_histogram.emplace(p_device.compile(k_analyze_histogram));
	impl->sh_roi_diff_and_copy.emplace(p_device.compile(k_roi_diff_and_copy));

	auto t1 = Clock::now();
	impl->compile_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
	if (r_compile_ms) {
		*r_compile_ms = impl->compile_ms;
	}
	impl->ready = true;
	return true;
}

bool HFPostProcess::ensure_screen_targets(Device &p_device, uint32_t p_width, uint32_t p_height) {
	if (!impl || !impl->ready) {
		return false;
	}
	p_width = std::max(p_width, 64u);
	p_height = std::max(p_height, 64u);
	if (impl->screen_w == p_width && impl->screen_h == p_height && impl->bloom_down[0]) {
		return true;
	}
	uint32_t mw = p_width;
	uint32_t mh = p_height;
	for (uint32_t i = 0u; i < Impl::kBloomLevels; ++i) {
		mw = std::max((mw + 1u) >> 1u, 4u);
		mh = std::max((mh + 1u) >> 1u, 4u);
		impl->mip_w[i] = mw;
		impl->mip_h[i] = mh;
		impl->bloom_down[i] = p_device.create_image<float>(PixelStorage::HALF4, mw, mh);
		if (i + 1u < Impl::kBloomLevels) {
			impl->bloom_up[i] = p_device.create_image<float>(PixelStorage::HALF4, mw, mh);
		}
	}
	impl->screen_w = p_width;
	impl->screen_h = p_height;
	return true;
}

void HFPostProcess::set_post_params(const HFPostParamsPod &p_params, bool p_override_preset) {
	if (!impl) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->state_mtx);
	impl->custom_post = p_params;
	impl->custom_override = p_override_preset;
}

void HFPostProcess::clear_post_override() {
	if (!impl) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->state_mtx);
	impl->custom_override = false;
}

HFPostParamsPod HFPostProcess::get_post_params() const {
	if (!impl) {
		return {};
	}
	std::lock_guard<std::mutex> lock(impl->state_mtx);
	return impl->custom_post;
}

void HFPostProcess::record_pass3_post_and_present(
		CommandList &p_cmd_list,
		Image<float> &p_in_lit_atmo,
		Image<float> &p_gbuf0_depth,
		Image<uint32_t> &p_gbuf0_entity,
		Image<float> &p_gbuf1_normal_curv,
		Image<float> &p_gbuf2_local_pos,
		Image<uint32_t> &p_gbuf2_mat_id,
		Image<float> &p_gbuf3a,
		Image<float> &p_gbuf3b,
		Image<float> &p_output,
		const HFSpike2Uniforms &p_u,
		const HFPostParamsPod &p_preset_post,
		float p_night_exposure_mul,
		uint32_t p_width,
		uint32_t p_height) {
	if (!impl || !impl->ready || !impl->bloom_down[0]) {
		return;
	}

	HFPostParamsPod pp = p_preset_post;
	{
		std::lock_guard<std::mutex> lock(impl->state_mtx);
		if (impl->custom_override) {
			pp = impl->custom_post;
		}
	}

	const bool run_bloom = (p_u.view_screen.x == HF_S2_DEBUG_LIT) && (pp.bloom_strength > 0.002f);
	if (run_bloom) {
		p_cmd_list << (*impl->sh_bloom_prefilter)(p_in_lit_atmo, impl->bloom_down[0], pp.bloom_threshold, pp.bloom_knee)
							  .dispatch(impl->mip_w[0], impl->mip_h[0]);
		for (uint32_t i = 0u; i + 1u < Impl::kBloomLevels; ++i) {
			p_cmd_list << (*impl->sh_bloom_downsample)(impl->bloom_down[i], impl->bloom_down[i + 1u])
								  .dispatch(impl->mip_w[i + 1u], impl->mip_h[i + 1u]);
		}
		// Upsample pyramid: mip4 -> up3, up3 -> up2, up2 -> up1, up1 -> up0
		p_cmd_list << (*impl->sh_bloom_upsample)(impl->bloom_down[4], impl->bloom_down[3], impl->bloom_up[3], 0.85f)
							  .dispatch(impl->mip_w[3], impl->mip_h[3]);
		for (int i = 2; i >= 0; --i) {
			p_cmd_list << (*impl->sh_bloom_upsample)(impl->bloom_up[i + 1], impl->bloom_down[i], impl->bloom_up[i], 0.80f)
								  .dispatch(impl->mip_w[i], impl->mip_h[i]);
		}
	}

	HFGpuPostUniforms pu = {};
	pu.exp_bloom_th_kn = make_float4(std::clamp(pp.exposure * p_night_exposure_mul, 0.1f, 4.0f), run_bloom ? pp.bloom_strength : 0.0f, pp.bloom_threshold, pp.bloom_knee);
	pu.dof_str_fy_bw_mr = make_float4(std::clamp(pp.dof_strength, 0.0f, 1.0f), std::clamp(pp.dof_focus_y, 0.1f, 0.9f), std::clamp(pp.dof_band_width, 0.05f, 0.5f), std::clamp(pp.dof_max_radius, 0.0f, 12.0f));
	pu.sat_con_vig_sh = make_float4(std::clamp(pp.saturation, 0.0f, 2.0f), std::clamp(pp.contrast, 0.5f, 1.8f), std::clamp(pp.vignette, 0.0f, 1.0f), std::clamp(pp.agx_shoulder, 0.5f, 2.5f));
	pu.grade_lift_pad = make_float4(pp.grade_lift[0], pp.grade_lift[1], pp.grade_lift[2], 0.0f);
	pu.grade_gamma_pad = make_float4(pp.grade_gamma[0], pp.grade_gamma[1], pp.grade_gamma[2], 0.0f);
	pu.grade_gain_pad = make_float4(pp.grade_gain[0], pp.grade_gain[1], pp.grade_gain[2], 0.0f);

	p_cmd_list << (*impl->sh_post_composite)(
			p_in_lit_atmo,
			impl->bloom_up[0],
			p_gbuf0_depth,
			p_gbuf0_entity,
			p_gbuf1_normal_curv,
			p_gbuf2_local_pos,
			p_gbuf2_mat_id,
			p_gbuf3a,
			p_gbuf3b,
			p_output,
			p_u,
			pu)
			.dispatch(p_width, p_height);
}

HFHistogramReportPod HFPostProcess::analyze_histogram(
		Stream &p_stream,
		Image<float> &p_output,
		Image<uint32_t> &p_gbuf0_entity,
		float p_u0,
		float p_v0,
		float p_u1,
		float p_v1,
		uint32_t p_target_entity_id) {
	HFHistogramReportPod rep;
	if (!impl || !impl->ready || impl->screen_w == 0u || impl->screen_h == 0u) {
		return rep;
	}
	uint32_t x0 = static_cast<uint32_t>(std::clamp(int(std::floor(p_u0 * float(impl->screen_w))), 0, int(impl->screen_w) - 1));
	uint32_t y0 = static_cast<uint32_t>(std::clamp(int(std::floor(p_v0 * float(impl->screen_h))), 0, int(impl->screen_h) - 1));
	uint32_t x1 = static_cast<uint32_t>(std::clamp(int(std::ceil(p_u1 * float(impl->screen_w))), int(x0) + 1, int(impl->screen_w)));
	uint32_t y1 = static_cast<uint32_t>(std::clamp(int(std::ceil(p_v1 * float(impl->screen_h))), int(y0) + 1, int(impl->screen_h)));

	std::array<uint32_t, 288u> zeros = {};
	std::array<uint32_t, 288u> raw = {};
	p_stream
			<< impl->hist_buf.copy_from(zeros.data())
			<< (*impl->sh_analyze_histogram)(p_output, p_gbuf0_entity, impl->hist_buf, x0, y0, x1, y1, p_target_entity_id)
					   .dispatch(impl->screen_w, impl->screen_h)
			<< impl->hist_buf.copy_to(raw.data())
			<< synchronize();

	rep.pixel_count = raw[256];
	if (rep.pixel_count > 0u) {
		const float inv_n = 1.0f / float(rep.pixel_count);
		rep.pure_white_pct = float(raw[257]) * inv_n * 100.0f;
		rep.crushed_black_pct = float(raw[258]) * inv_n * 100.0f;
		rep.mean_r = (float(raw[259]) * inv_n) / 255.0f;
		rep.mean_g = (float(raw[260]) * inv_n) / 255.0f;
		rep.mean_b = (float(raw[261]) * inv_n) / 255.0f;
		rep.mean_luma = (float(raw[262]) * inv_n) / 255.0f;
		rep.max_luma = float(raw[263]) * 0.001f;

		uint64_t t95 = (uint64_t(rep.pixel_count) * 95ull + 99ull) / 100ull;
		uint64_t t99 = (uint64_t(rep.pixel_count) * 99ull + 99ull) / 100ull;
		uint64_t acc = 0u;
		bool got95 = false;
		for (uint32_t b = 0u; b < 256u; ++b) {
			acc += raw[b];
			if (!got95 && acc >= t95) {
				rep.p95_luma = float(b) / 255.0f;
				got95 = true;
			}
			if (acc >= t99) {
				rep.p99_luma = float(b) / 255.0f;
				break;
			}
		}
		if (raw[264] > 0u) {
			rep.entity_fg_luma = (float(raw[265]) / float(raw[264])) / 255.0f;
		}
		if (raw[266] > 0u) {
			rep.entity_bg_luma = (float(raw[267]) / float(raw[266])) / 255.0f;
		}
		float denom = std::max(std::max(rep.entity_fg_luma, rep.entity_bg_luma), 0.01f);
		rep.entity_contrast = std::fabs(rep.entity_fg_luma - rep.entity_bg_luma) / denom;
	}
	return rep;
}

std::vector<HFRoiDiffResultPod> HFPostProcess::measure_roi_frame_diff(
		Device &p_device,
		Stream &p_stream,
		Image<float> &p_output,
		Image<uint32_t> &p_gbuf0_entity,
		const std::vector<HFRoiDiffBoxPod> &p_boxes,
		const std::vector<uint32_t> &p_entity_filters,
		bool p_reset_reference) {
	std::vector<HFRoiDiffResultPod> out;
	if (!impl || !impl->ready || impl->screen_w == 0u || impl->screen_h == 0u) {
		return out;
	}
	uint32_t n = static_cast<uint32_t>(std::min<size_t>(p_boxes.size(), kMaxRoiDiffBoxes));
	out.resize(n);

	bool need_alloc = (!impl->prev_output_snap || impl->prev_snap_w != impl->screen_w || impl->prev_snap_h != impl->screen_h);
	if (need_alloc) {
		impl->prev_output_snap = p_device.create_image<float>(PixelStorage::BYTE4, impl->screen_w, impl->screen_h);
		impl->prev_snap_w = impl->screen_w;
		impl->prev_snap_h = impl->screen_h;
		p_reset_reference = true;
	}

	std::array<uint4, kMaxRoiDiffBoxes> host_boxes = {};
	std::array<uint32_t, kMaxRoiDiffBoxes> host_ents = {};
	for (uint32_t i = 0u; i < n; ++i) {
		uint32_t x0 = static_cast<uint32_t>(std::clamp(int(std::floor(p_boxes[i].u0 * float(impl->screen_w))), 0, int(impl->screen_w) - 1));
		uint32_t y0 = static_cast<uint32_t>(std::clamp(int(std::floor(p_boxes[i].v0 * float(impl->screen_h))), 0, int(impl->screen_h) - 1));
		uint32_t x1 = static_cast<uint32_t>(std::clamp(int(std::ceil(p_boxes[i].u1 * float(impl->screen_w))), int(x0) + 1, int(impl->screen_w)));
		uint32_t y1 = static_cast<uint32_t>(std::clamp(int(std::ceil(p_boxes[i].v1 * float(impl->screen_h))), int(y0) + 1, int(impl->screen_h)));
		host_boxes[i] = make_uint4(x0, y0, x1, y1);
		host_ents[i] = (i < p_entity_filters.size()) ? p_entity_filters[i] : 0u;
	}

	std::array<uint32_t, kMaxRoiDiffBoxes * 4u> zeros = {};
	std::array<uint32_t, kMaxRoiDiffBoxes * 4u> raw = {};
	p_stream
			<< impl->roi_diff_stats.copy_from(zeros.data())
			<< impl->roi_box_buf.copy_from(host_boxes.data())
			<< impl->roi_ent_buf.copy_from(host_ents.data())
			<< (*impl->sh_roi_diff_and_copy)(
					   p_output,
					   impl->prev_output_snap,
					   p_gbuf0_entity,
					   impl->roi_box_buf,
					   impl->roi_ent_buf,
					   impl->roi_diff_stats,
					   n,
					   p_reset_reference ? 1u : 0u)
					   .dispatch(impl->screen_w, impl->screen_h)
			<< impl->roi_diff_stats.copy_to(raw.data())
			<< synchronize();

	if (!p_reset_reference) {
		for (uint32_t i = 0u; i < n; ++i) {
			uint32_t base = i * 4u;
			out[i].total_pixels = raw[base + 0u];
			out[i].changed_pixels = raw[base + 1u];
			if (out[i].total_pixels > 0u) {
				out[i].changed_ratio = float(out[i].changed_pixels) / float(out[i].total_pixels);
				out[i].mean_abs_diff = (float(raw[base + 2u]) / float(out[i].total_pixels)) * 0.001f;
			}
			out[i].max_abs_diff = float(raw[base + 3u]) * 0.001f;
		}
	}
	return out;
}

uint32_t HFPostProcess::get_vram_mb() const noexcept {
	return impl ? impl->vram_mb() : 0u;
}

double HFPostProcess::get_compile_ms() const noexcept {
	return impl ? impl->compile_ms : 0.0;
}

bool HFPostProcess::is_ready() const noexcept {
	return impl && impl->ready;
}

void HFPostProcess::release() noexcept {
	if (!impl) {
		return;
	}
	impl->sh_bloom_prefilter.reset();
	impl->sh_bloom_downsample.reset();
	impl->sh_bloom_upsample.reset();
	impl->sh_post_composite.reset();
	impl->sh_analyze_histogram.reset();
	impl->sh_roi_diff_and_copy.reset();
	for (uint32_t i = 0u; i < Impl::kBloomLevels; ++i) {
		impl->bloom_down[i] = {};
		if (i + 1u < Impl::kBloomLevels) {
			impl->bloom_up[i] = {};
		}
	}
	impl->hist_buf = {};
	impl->prev_output_snap = {};
	impl->roi_diff_stats = {};
	impl->roi_box_buf = {};
	impl->roi_ent_buf = {};
	impl->prev_snap_w = 0u;
	impl->prev_snap_h = 0u;
	impl->screen_w = 0u;
	impl->screen_h = 0u;
	impl->ready = false;
}

#else

struct HFPostProcess::Impl {};
HFPostProcess::HFPostProcess() = default;
HFPostProcess::~HFPostProcess() = default;
bool HFPostProcess::initialize(luisa::compute::Device &, double *) { return false; }
bool HFPostProcess::ensure_screen_targets(luisa::compute::Device &, uint32_t, uint32_t) { return false; }
void HFPostProcess::release() noexcept {}
bool HFPostProcess::is_ready() const noexcept { return false; }
void HFPostProcess::set_post_params(const hf::HFPostParamsPod &, bool) {}
void HFPostProcess::clear_post_override() {}
hf::HFPostParamsPod HFPostProcess::get_post_params() const { return {}; }
void HFPostProcess::record_pass3_post_and_present(luisa::compute::CommandList &, luisa::compute::Image<float> &, luisa::compute::Image<float> &, luisa::compute::Image<uint32_t> &, luisa::compute::Image<float> &, luisa::compute::Image<float> &, luisa::compute::Image<uint32_t> &, luisa::compute::Image<float> &, luisa::compute::Image<float> &, luisa::compute::Image<float> &, const HFSpike2Uniforms &, const hf::HFPostParamsPod &, float, uint32_t, uint32_t) {}
hf::HFHistogramReportPod HFPostProcess::analyze_histogram(luisa::compute::Stream &, luisa::compute::Image<float> &, luisa::compute::Image<uint32_t> &, float, float, float, float, uint32_t) { return {}; }
std::vector<hf::HFRoiDiffResultPod> HFPostProcess::measure_roi_frame_diff(luisa::compute::Device &, luisa::compute::Stream &, luisa::compute::Image<float> &, luisa::compute::Image<uint32_t> &, const std::vector<hf::HFRoiDiffBoxPod> &, const std::vector<uint32_t> &, bool) { return {}; }
uint32_t HFPostProcess::get_vram_mb() const noexcept { return 0u; }
double HFPostProcess::get_compile_ms() const noexcept { return 0.0; }

#endif // HF_LUISA_RENDERER_ENABLED
