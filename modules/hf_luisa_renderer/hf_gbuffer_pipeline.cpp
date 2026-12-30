#include "hf_gbuffer_pipeline.h"
#include "hf_deformation_gpu.h"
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
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <optional>

using namespace luisa;
using namespace luisa::compute;
using namespace hf;

namespace {

static constexpr float kPi = 3.14159265359f;

static inline float3 compute_cascade_origin_gb(uint32_t p_c, const HFSpike2Params &p_params) {
	auto snap = [](float v, float step) {
		return std::floor(v / step + 0.5f) * step;
	};
	if (p_c == 0u) {
		return make_float3(snap(p_params.clip_center_x, 0.25f) - 12.0f, snap(p_params.clip_center_y, 0.25f) - 2.0f, snap(p_params.clip_center_z, 0.25f) - 12.0f);
	}
	if (p_c == 1u) {
		return make_float3(snap(p_params.clip_center_x, 1.0f) - 32.0f, snap(p_params.clip_center_y, 1.0f) - 6.0f, snap(p_params.clip_center_z, 1.0f) - 32.0f);
	}
	return make_float3(snap(p_params.clip_center_x, 4.0f) - 96.0f, snap(p_params.clip_center_y, 4.0f) - 16.0f, snap(p_params.clip_center_z, 4.0f) - 96.0f);
}

static inline HFSpike2Uniforms build_render_uniforms(
		const HFSpike2Params &p_params,
		uint32_t p_width,
		uint32_t p_height) {
	HFSpike2Uniforms u = {};
	float3 o0 = compute_cascade_origin_gb(0u, p_params);
	float3 o1 = compute_cascade_origin_gb(1u, p_params);
	float3 o2 = compute_cascade_origin_gb(2u, p_params);
	u.c0_origin_vs = make_float4(o0.x, o0.y, o0.z, 0.03125f);
	u.c1_origin_vs = make_float4(o1.x, o1.y, o1.z, 0.125f);
	u.c2_origin_vs = make_float4(o2.x, o2.y, o2.z, 0.50f);

	const float pitch_deg = std::clamp(p_params.camera_pitch_deg, 6.0f, 84.0f);
	const float pitch_rad = pitch_deg * (kPi / 180.0f);
	const float dist = std::clamp(p_params.camera_dist, 0.25f, 135.0f);
	const float cp = std::cos(pitch_rad);
	const float sp = std::sin(pitch_rad);
	const float sy = std::sin(p_params.camera_yaw);
	const float cy = std::cos(p_params.camera_yaw);

	const float tx = p_params.camera_target_x;
	const float ty = p_params.camera_target_y;
	const float tz = p_params.camera_target_z;
	const float rox = tx + sy * cp * dist;
	const float roy = ty + sp * dist;
	const float roz = tz + cy * cp * dist;

	float wwx = tx - rox;
	float wwy = ty - roy;
	float wwz = tz - roz;
	float ww_len = std::sqrt(wwx * wwx + wwy * wwy + wwz * wwz);
	if (ww_len < 1e-6f) {
		ww_len = 1.0f;
	}
	wwx /= ww_len;
	wwy /= ww_len;
	wwz /= ww_len;

	float uux = -wwz;
	float uuy = 0.0f;
	float uuz = wwx;
	float uu_len = std::sqrt(uux * uux + uuz * uuz);
	if (uu_len < 1e-6f) {
		uux = 1.0f;
		uuz = 0.0f;
	} else {
		uux /= uu_len;
		uuz /= uu_len;
	}
	const float vvx = uuy * wwz - uuz * wwy;
	const float vvy = uuz * wwx - uux * wwz;
	const float vvz = uux * wwy - uuy * wwx;

	const float aspect = float(std::max(p_width, 1u)) / float(std::max(p_height, 1u));
	float focal = 1.85f;
	if (p_params.camera_fov_deg > 1.0f) {
		const float half_fov_rad = std::clamp(p_params.camera_fov_deg, 12.0f, 68.0f) * 0.5f * (kPi / 180.0f);
		focal = 1.0f / std::max(std::tan(half_fov_rad), 0.1f);
	}
	u.cam_ro_focal = make_float4(rox, roy, roz, focal);
	u.cam_right_aspect = make_float4(uux, uuy, uuz, aspect);
	u.cam_up_tmax = make_float4(vvx, vvy, vvz, 260.0f);
	u.cam_fwd_time = make_float4(wwx, wwy, wwz, p_params.time_sec);
	u.view_screen = make_uint4(p_params.debug_view, p_width, p_height, p_params.scene_variant);
	return u;
}

static inline float bits_to_float(uint32_t u) {
	float f = 0.0f;
	std::memcpy(&f, &u, sizeof(float));
	return f;
}

} // namespace

struct HFGBufferPipeline::Impl {
	// Unified Cross-Spike G-Buffer (Spike 2..7 Contract)
	Image<float> gbuf0_depth;           // FLOAT1 (R32F)       : linear ray distance t
	Image<uint> gbuf0_entity;           // INT1   (R32U)       : low 20b entity_id | high 12b part_or_socket_id
	Image<float> gbuf1_normal_curv;     // HALF4  (RGBA16F)    : world normal.xyz + curvature
	Image<float> gbuf2_local_pos;       // HALF4  (RGBA16F)    : local_pos.xyz + ray_steps_norm
	Image<uint> gbuf2_mat_id;           // INT1   (R32U)       : mat_id | porosity | cascade | palette | flags
	Image<float> gbuf3a_env_moist;      // BYTE4  (RGBA8_UNORM): wetness, thermal, snow_frost, dry_crack_scorch
	Image<float> gbuf3b_coat_shelter;   // BYTE4  (RGBA8_UNORM): paint_cover, shell_integrity, shelter_factor, emissive_accent
	Image<float> gbuf_pt_overlay;       // HALF4  (RGBA16F)    : PhaseTree transparent Fresnel/specular overlay (rgb) + transmittance (a)
	Image<float> gbuf_surf_uv;          // HALF4  (RGBA16F)    : Sculpt IR parametric UV (u_theta, s_arc_norm, pool_depth_m, has_uv)
	Image<float> lit_hdr;               // HALF4  (RGBA16F)    : Pass 2B opaque PBR HDR lighting + AO in alpha
	Image<float> lit_hdr_atmo;          // HALF4  (RGBA16F)    : Pass 2C transparent glass/water + atmosphere HDR

	// Spike 4, 5 & 6 Modular Sub-Pipelines
	HFLightingAtmosphere lighting_atmo;
	HFPostProcess post_process;
	HFDeformationSystem deformation_system;
	HFSemanticBus semantic_bus;
	HFSpatialQuery spatial_query;

	std::atomic<float> sim_time_scale{ 1.0f };
	double sim_time_accum = 0.0;
	float last_frame_time_sec = 0.0f;
	bool has_last_frame_time = false;
	std::vector<HFLocalEnvVolumePod> scratch_auto_vols;
	std::vector<HFLocalEnvVolumePod> scratch_bus_vols;

	Buffer<uint> pick_out_buf;          // 16 uints for 1-pixel screen pick
	Buffer<uint> seam_stats_buf;        // 64 uints for G-Buffer continuity probe
	Buffer<uint> sil_stats_buf;         // 16 uints for ART-BENCH-02 silhouette area & tight bbox
	Buffer<uint> sil_mask64_buf;        // 4096 uints for 64x64 normalized silhouette mask
	Buffer<uint> vis_counters_buf;      // 16 uints for Spike 5A per-pixel primary visibility anatomy counters
	std::array<uint32_t, 16u> host_vis_zero_counters = {};

	uint32_t screen_w = 0u;
	uint32_t screen_h = 0u;
	double compile_ms = 0.0;
	bool ready = false;

	// Pass 1 · SparseVoxelVisibility: 4 Specialized Variants (Legacy, Sparse 64^3 PhaseBrick, Hybrid-Exact Brick+Analytic, Full Analytic Phase8)
	using VisShaderT = Shader2D<
			Volume<float>, Volume<float>, Volume<float>,
			Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>,
			Buffer<HFGpuSdfOp>, Buffer<HFGpuBlueprintDesc>, Buffer<HFGpuDynamicInstance>,
			Buffer<uint>, Buffer<uint>, Volume<float>, Volume<float>,
			Buffer<uint>, Buffer<uint>, Buffer<float>, Buffer<luisa::uint2>,
			Buffer<HFGpuInstanceDeform>, Buffer<HFGpuDebris>, Buffer<uint>, Buffer<uint>,
			Image<float>, Image<uint>, Image<float>, Image<float>, Image<uint>, Image<float>, Image<float>, Image<float>, Image<float>,
			Buffer<uint>, HFSpike2Uniforms, HFGpuPhaseTreeUniforms>;
	std::optional<VisShaderT> sh_visibility;             // p_pt_mode=0: Legacy & non-PT scenes (0.00ms regression!)
	std::optional<VisShaderT> sh_visibility_pt_brick;    // p_pt_mode=2: O(1) Sparse 64^3 PhaseBrick + Refraction + Split (ZERO Phase8 VGPRs!)
	std::optional<VisShaderT> sh_visibility_pt_analytic; // p_pt_mode=1: Full Exact Analytic Phase8 + Refraction + Split
	std::optional<VisShaderT> sh_visibility_pt_hybrid;   // p_pt_mode=3: O(1) 64^3 PhaseBrick Empty-Skip + Exact Narrow-Band Phase8 Surface & Normal!

	// Diagnostic helpers: 1-pixel pick, G-Buffer seam continuity probe, and ART-BENCH-02 GPU silhouette analyzer
	std::optional<Shader1D<
			Image<float>, Image<uint>, Image<float>, Image<uint>, Buffer<uint>,
			uint, uint, HFSpike2Uniforms>>
			sh_pick_pixel;
	std::optional<Shader2D<
			Image<float>, Image<float>, Image<float>, Image<uint>, Buffer<uint>,
			HFSpike2Uniforms>>
			sh_probe_seams;
	std::optional<Shader2D<
			Image<uint>, Buffer<uint>, uint, uint>>
			sh_sil_bounds;
	std::optional<Shader2D<
			Image<uint>, Buffer<uint>, Buffer<uint>, uint, uint, uint, uint>>
			sh_sil_raster64;

	uint32_t vram_gbuffer_mb() const noexcept {
		const uint64_t px = uint64_t(screen_w) * uint64_t(screen_h);
		// gbuf0(4+4) + gbuf1(8) + gbuf2(8+4) + gbuf3a(4) + gbuf3b(4) + gbuf_pt_overlay(8) + gbuf_surf_uv(8) + lit_hdr(8) + lit_hdr_atmo(8) = 68 B/px
		const uint64_t bytes = px * 68ull;
		const uint32_t gb_mb = static_cast<uint32_t>((bytes + (1024ull * 1024ull - 1ull)) / (1024ull * 1024ull));
		return gb_mb + lighting_atmo.get_vram_mb() + post_process.get_vram_mb() + deformation_system.get_stats().vram_deform_mb + spatial_query.get_stats().vram_query_mb;
	}
};

HFGBufferPipeline::HFGBufferPipeline() :
		impl(std::make_unique<Impl>()) {}

HFGBufferPipeline::~HFGBufferPipeline() {
	release();
}

bool HFGBufferPipeline::initialize(Device &p_device, double *r_compile_ms) {
	using Clock = std::chrono::steady_clock;
	auto t0 = Clock::now();

	impl->pick_out_buf = p_device.create_buffer<uint>(16u);
	impl->seam_stats_buf = p_device.create_buffer<uint>(64u);
	impl->sil_stats_buf = p_device.create_buffer<uint>(16u);
	impl->sil_mask64_buf = p_device.create_buffer<uint>(4096u);
	impl->vis_counters_buf = p_device.create_buffer<uint>(16u);
	impl->host_vis_zero_counters.fill(0u);

	// ========================================================================
	// Shared 3-Cascade Sampling & Utility Callables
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

	// Exact trilinear SDF sample inside a known allocated brick slot (uses 1-voxel halo border!).
	Callable sample_slot_sdf = [&](Float3 p, UInt c, UInt3 ub, UInt slot, VolumeFloat sdf_tex, Var<HFSpike2Uniforms> u) noexcept {
		Float4 ovs = cascade_origin_vs(c, u);
		Float inv_vs = 1.0f / ovs.w;
		Float3 local_v = (p - ovs.xyz()) * inv_vs - make_float3(ub * kBrickDim);
		UInt3 atlas_orig = slot_to_atlas_origin(slot);
		Float3 inv_atlas = make_float3(1.0f / float(kAtlasW), 1.0f / float(kAtlasH), 1.0f / float(kAtlasD));
		Float3 uvw = (make_float3(atlas_orig) + 1.0f + clamp(local_v, -0.5f, float(kBrickDim) + 0.5f)) * inv_atlas;
		return sdf_tex.sample(uvw, 0.0f, SamplerFilter::LINEAR_POINT, SamplerAddress::EDGE).x;
	};

	// Seamless trilinear gradient normal + curvature inside allocated brick (e = 0.48 * vs stays strictly inside halo!).
	Callable calc_brick_normal_curv = [&](Float3 p, UInt c, UInt3 ub, UInt slot, VolumeFloat sdf_tex, Var<HFSpike2Uniforms> u) noexcept {
		Float vs = cascade_origin_vs(c, u).w;
		Float e = vs * 0.48f;
		Float3 k0 = make_float3(1.0f, -1.0f, -1.0f);
		Float3 k1 = make_float3(-1.0f, -1.0f, 1.0f);
		Float3 k2 = make_float3(-1.0f, 1.0f, -1.0f);
		Float3 k3 = make_float3(1.0f, 1.0f, 1.0f);
		Float d0 = sample_slot_sdf(p + k0 * e, c, ub, slot, sdf_tex, u);
		Float d1 = sample_slot_sdf(p + k1 * e, c, ub, slot, sdf_tex, u);
		Float d2 = sample_slot_sdf(p + k2 * e, c, ub, slot, sdf_tex, u);
		Float d3 = sample_slot_sdf(p + k3 * e, c, ub, slot, sdf_tex, u);
		Float dc = sample_slot_sdf(p, c, ub, slot, sdf_tex, u);
		Float3 g = k0 * d0 + k1 * d1 + k2 * d2 + k3 * d3;
		Float g_len = length(g);
		Float3 nor = ite(g_len > 1e-6f, g / g_len, make_float3(0.0f, 1.0f, 0.0f));
		Float lap = ((d0 + d1 + d2 + d3) * 0.25f - dc) / max(e, 1e-4f);
		Float curv = clamp(0.5f - lap * 1.8f, 0.0f, 1.0f);
		return make_float4(nor, curv);
	};

	// Sample finest available cascade SDF at world point p (used by Cone AO).
	Callable sample_world_sdf_3c = [&](Float3 p, UInt min_cascade, VolumeFloat sdf_tex, BufferUInt ind_grid, Var<HFSpike2Uniforms> u) noexcept {
		Float out_d = def(4.0f);
		Float out_flag = def(0.0f); // 1=allocated, 0=outside, -1=inside
		Bool resolved = def(false);

		$for (ci, 3u) {
			$if (!resolved & ci >= min_cascade) {
				Float4 ovs = cascade_origin_vs(ci, u);
				UInt3 gdims = cascade_grid_dims(ci);
				Float vs = ovs.w;
				Float inv_vs = 1.0f / vs;
				Float3 v_pos = (p - ovs.xyz()) * inv_vs;
				Int3 b = make_int3(floor(v_pos * (1.0f / float(kBrickDim))));
				Bool in_b = (b.x >= 0) & (b.y >= 0) & (b.z >= 0) &
						(b.x < cast<int>(gdims.x)) & (b.y < cast<int>(gdims.y)) & (b.z < cast<int>(gdims.z));
				$if (in_b) {
					UInt3 ub = make_uint3(b);
					UInt b_idx = cascade_brick_offset(ci) + ub.x + ub.z * gdims.x + ub.y * (gdims.x * gdims.z);
					UInt ind = ind_grid.read(b_idx);
					$if ((ind & kIndAllocatedBit) != 0u) {
						UInt slot = ind & kIndSlotMask;
						out_d = sample_slot_sdf(p, ci, ub, slot, sdf_tex, u);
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

	// Ray-AABB helper returning float2(t_enter, t_exit).
	Callable ray_aabb = [](Float3 ro, Float3 inv_rd, Float3 bmin, Float3 bmax) noexcept {
		Float3 t0 = (bmin - ro) * inv_rd;
		Float3 t1 = (bmax - ro) * inv_rd;
		Float3 tsmall = min(t0, t1);
		Float3 tlarge = max(t0, t1);
		Float te = max(tsmall.x, max(tsmall.y, tsmall.z));
		Float tx = min(tlarge.x, min(tlarge.y, tlarge.z));
		return make_float2(te, tx);
	};

	// Reusable single-cascade 3-level DDA + CoarseDist skip + hardware trilinear marcher!
	// Writes hit results via out references so all 5 nested cascade segments share identical code.
	Callable march_cascade_segment = [&](UInt c,
											 Float3 ro, Float3 rd, Float3 safe_rd, Float3 inv_rd, Float3 step_sign,
											 Float t_start, Float t_end, Float pixel_cone,
											 VolumeFloat sdf_tex, BufferUInt ind_grid,
											 BufferUInt top_lo, BufferUInt top_hi, BufferUInt top_dist,
											 Var<HFSpike2Uniforms> u,
											 Bool &io_hit, Float &io_t_hit, UInt &io_hit_c, UInt3 &io_hit_ub, UInt &io_hit_slot,
											 UInt &io_steps) noexcept {
		$if (io_hit | t_start >= t_end) {
			$return();
		};
		Float4 ovs = cascade_origin_vs(c, u);
		Float3 wmin = ovs.xyz();
		Float vs = ovs.w;
		Float inv_vs = 1.0f / vs;
		Float bw = vs * float(kBrickDim);
		Float inv_bw = 1.0f / bw;
		Float mw = bw * 4.0f;
		UInt3 gdims = cascade_grid_dims(c);
		UInt3 tdims = cascade_top_dims(c);
		UInt b_off = cascade_brick_offset(c);
		UInt t_off = cascade_top_offset(c);
		UInt g_slice = gdims.x * gdims.z;
		UInt t_slice = tdims.x * tdims.z;
		Float3 inv_atlas = make_float3(1.0f / float(kAtlasW), 1.0f / float(kAtlasH), 1.0f / float(kAtlasD));

		Float t = def(t_start + 1e-4f);
		$for (dda_iter, 128u) {
			$if (t >= t_end) {
				$break;
			};
			Float3 pos = ro + rd * t;
			Int3 b = make_int3(floor((pos - wmin) * inv_bw));
			$if (b.x < 0 | b.y < 0 | b.z < 0 | b.x >= cast<int>(gdims.x) | b.y >= cast<int>(gdims.y) | b.z >= cast<int>(gdims.z)) {
				$break;
			};

			UInt3 ub = make_uint3(b);
			UInt3 m = ub >> 2u;
			UInt m_idx = t_off + m.x + m.z * tdims.x + m.y * t_slice;
			UInt lo = top_lo.read(m_idx);
			UInt hi = top_hi.read(m_idx);
			io_steps += 1u;

			$if ((lo | hi) == 0u) {
				// Empty 4x4x4 macro cell -> exact conservative multi-macro-cell skip using top_coarse_dist!
				UInt cdist = max(top_dist.read(m_idx), 1u);
				Float cf = cast<float>(cdist);
				Float3 off_sign = make_float3(
						ite(safe_rd.x >= 0.0f, cf, 1.0f - cf),
						ite(safe_rd.y >= 0.0f, cf, 1.0f - cf),
						ite(safe_rd.z >= 0.0f, cf, 1.0f - cf));
				Float3 m_bound = wmin + (make_float3(m) + off_sign) * mw;
				Float3 tm = (m_bound - ro) * inv_rd;
				Float t_next = min(tm.x, min(tm.y, tm.z));
				t = max(t + vs * 0.5f, t_next + 1e-4f);
			}
			$else {
				UInt3 sub = ub & 3u;
				UInt bit = sub.x + (sub.y << 2u) + (sub.z << 4u);
				UInt occ = ite(bit < 32u, (lo >> bit) & 1u, (hi >> (bit - 32u)) & 1u);

				Float3 b_bound = wmin + (make_float3(ub) + step_sign) * bw;
				Float3 tb = (b_bound - ro) * inv_rd;
				Float t_b_exit = min(min(tb.x, min(tb.y, tb.z)), t_end);

				$if (occ != 0u) {
					UInt ind = ind_grid.read(b_off + ub.x + ub.z * gdims.x + ub.y * g_slice);
					$if ((ind & kIndAllocatedBit) != 0u) {
						UInt slot = ind & kIndSlotMask;
						UInt3 atlas_orig = slot_to_atlas_origin(slot);
						Float3 b_origin_w = wmin + make_float3(ub) * bw;
						Float t_cur = def(t);
						$for (m_step, 18u) {
							Float3 mp = ro + rd * t_cur;
							Float3 local_v = (mp - b_origin_w) * inv_vs;
							Float3 uvw = (make_float3(atlas_orig) + 1.0f + clamp(local_v, -0.5f, float(kBrickDim) + 0.5f)) * inv_atlas;
							Float d = sdf_tex.sample(uvw, 0.0f, SamplerFilter::LINEAR_POINT, SamplerAddress::EDGE).x;
							io_steps += 1u;
							Float eps = max(vs * 0.025f, t_cur * pixel_cone);
							$if (d < eps) {
								// 1-step sub-voxel Newton snap onto exact d == 0 isosurface for rock-solid normals!
								Float t_snap = clamp(t_cur + clamp(d, -vs * 0.5f, vs * 0.25f), t_start, t_end);
								io_hit = true;
								io_t_hit = t_snap;
								io_hit_c = c;
								io_hit_ub = ub;
								io_hit_slot = slot;
								$break;
							};
							t_cur += max(d * 0.98f, eps * 0.85f);
							$if (t_cur > t_b_exit + 1e-4f) {
								$break;
							};
						};
						$if (io_hit) {
							$break;
						};
						t = max(t_cur, t_b_exit + 1e-4f);
					}
					$else {
						t = max(t + vs * 0.25f, t_b_exit + 1e-4f);
					};
				}
				$else {
					t = max(t + vs * 0.25f, t_b_exit + 1e-4f);
				};
			};
		};
	};

	// ========================================================================
	// Pass 1 · SparseVoxelVisibility (WorldBrickField + 16x16 Tiled Dynamic SDF / PhaseTree + 512 Debris)
	// ========================================================================
	Callable eval_ir_vis = dsl_ir::make_eval_sdf_ir_grow_callable();
	Callable eval_pt_uv_vis = pt_dsl::make_eval_phasetree_ir_uv_ext_callable();
	Callable sample_lbrick_vis = dsl_ir::make_sample_local_brick_callable();

	Callable rot_inv_euler_deb = [](Float3 v, Float3 e) noexcept {
		Float cz = cos(-e.z), sz = sin(-e.z);
		Float3 r1 = make_float3(v.x * cz - v.y * sz, v.x * sz + v.y * cz, v.z);
		Float cy = cos(-e.y), sy = sin(-e.y);
		Float3 r2 = make_float3(r1.x * cy + r1.z * sy, r1.y, -r1.x * sy + r1.z * cy);
		Float cx = cos(-e.x), sx = sin(-e.x);
		return make_float3(r2.x, r2.y * cx - r2.z * sx, r2.y * sx + r2.z * cx);
	};
	Callable rot_fwd_euler_deb = [](Float3 v, Float3 e) noexcept {
		Float cx = cos(e.x), sx = sin(e.x);
		Float3 r1 = make_float3(v.x, v.y * cx - v.z * sx, v.y * sx + v.z * cx);
		Float cy = cos(e.y), sy = sin(e.y);
		Float3 r2 = make_float3(r1.x * cy + r1.z * sy, r1.y, -r1.x * sy + r1.z * cy);
		Float cz = cos(e.z), sz = sin(e.z);
		return make_float3(r2.x * cz - r2.y * sz, r2.x * sz + r2.y * cz, r2.z);
	};

	auto make_visibility_kernel = [&](int p_pt_mode) {
		return Kernel2D([&, p_pt_mode](VolumeFloat sdf_tex,
											 VolumeFloat attr_a_tex,
											 VolumeFloat attr_b_tex,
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
											 BufferVar<HFGpuInstanceDeform> deform_buf,
											 BufferVar<HFGpuDebris> debris_buf,
											 BufferUInt tile_debris_counts,
											 BufferUInt tile_debris_lists,
											 ImageFloat out_depth,
											 ImageUInt out_entity,
											 ImageFloat out_normal_curv,
											 ImageFloat out_local_pos,
											 ImageUInt out_mat_id,
											 ImageFloat out_gbuf3a,
											 ImageFloat out_gbuf3b,
											 ImageFloat out_pt_overlay,
											 ImageFloat out_surf_uv,
											 BufferUInt out_vis_counters,
											 Var<HFSpike2Uniforms> u,
											 Var<HFGpuPhaseTreeUniforms> ptu) noexcept {
		set_block_size(16u, 16u, 1u);
		UInt2 px = dispatch_id().xy();
		UInt2 res = dispatch_size().xy();
		Float2 f_res = make_float2(res);
		Float2 uv = (make_float2(px) + 0.5f) / f_res;
		Float2 ndc = make_float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
		ndc.x *= u.cam_right_aspect.w;

		Float3 ro = u.cam_ro_focal.xyz();
		Float focal = u.cam_ro_focal.w;
		Float3 rd = normalize(ndc.x * u.cam_right_aspect.xyz() + ndc.y * u.cam_up_tmax.xyz() + focal * u.cam_fwd_time.xyz());
		Float t_max = u.cam_up_tmax.w;

		Float3 safe_rd = make_float3(
				ite(abs(rd.x) < 1e-6f, ite(rd.x >= 0.0f, 1e-6f, -1e-6f), rd.x),
				ite(abs(rd.y) < 1e-6f, ite(rd.y >= 0.0f, 1e-6f, -1e-6f), rd.y),
				ite(abs(rd.z) < 1e-6f, ite(rd.z >= 0.0f, 1e-6f, -1e-6f), rd.z));
		Float3 inv_rd = 1.0f / safe_rd;
		Float3 step_sign = make_float3(
				ite(safe_rd.x >= 0.0f, 1.0f, 0.0f),
				ite(safe_rd.y >= 0.0f, 1.0f, 0.0f),
				ite(safe_rd.z >= 0.0f, 1.0f, 0.0f));

		// Compute ray intervals against the 3 strictly nested cascade AABBs (C0 < C1 < C2).
		Float3 c0_min = u.c0_origin_vs.xyz();
		Float3 c0_max = c0_min + make_float3(24.0f, 12.0f, 24.0f);
		Float3 c1_min = u.c1_origin_vs.xyz();
		Float3 c1_max = c1_min + make_float3(64.0f, 32.0f, 64.0f);
		Float3 c2_min = u.c2_origin_vs.xyz();
		Float3 c2_max = c2_min + make_float3(192.0f, 96.0f, 192.0f);

		Float2 iv2 = ray_aabb(ro, inv_rd, c2_min, c2_max);
		Float t2_in = max(iv2.x, 0.02f);
		Float t2_out = min(iv2.y, t_max);

		Float2 iv1 = ray_aabb(ro, inv_rd, c1_min, c1_max);
		Float t1_in = max(iv1.x, t2_in);
		Float t1_out = min(iv1.y, t2_out);

		Float2 iv0 = ray_aabb(ro, inv_rd, c0_min, c0_max);
		Float t0_in = max(iv0.x, t1_in);
		Float t0_out = min(iv0.y, t1_out);

		Bool hit = def(false);
		Float t_hit = def(-1.0f);
		UInt hit_c = def(0u);
		UInt3 hit_ub = make_uint3(0u);
		UInt hit_slot = def(0u);
		UInt total_steps = def(0u);
		Float pixel_cone = 1.15f / (focal * max(f_res.y, 1.0f));

		$if (t2_in < t2_out) {
			$if (t1_in >= t1_out) {
				march_cascade_segment(2u, ro, rd, safe_rd, inv_rd, step_sign, t2_in, t2_out, pixel_cone,
						sdf_tex, ind_grid, top_lo, top_hi, top_dist, u, hit, t_hit, hit_c, hit_ub, hit_slot, total_steps);
			}
			$else {
				$if (t2_in < t1_in) {
					march_cascade_segment(2u, ro, rd, safe_rd, inv_rd, step_sign, t2_in, min(t1_in + 0.08f, t2_out), pixel_cone,
							sdf_tex, ind_grid, top_lo, top_hi, top_dist, u, hit, t_hit, hit_c, hit_ub, hit_slot, total_steps);
				};
				$if (!hit) {
					$if (t0_in >= t0_out) {
						march_cascade_segment(1u, ro, rd, safe_rd, inv_rd, step_sign, t1_in, min(t1_out + 0.04f, t2_out), pixel_cone,
								sdf_tex, ind_grid, top_lo, top_hi, top_dist, u, hit, t_hit, hit_c, hit_ub, hit_slot, total_steps);
					}
					$else {
						$if (t1_in < t0_in) {
							march_cascade_segment(1u, ro, rd, safe_rd, inv_rd, step_sign, t1_in, min(t0_in + 0.04f, t1_out), pixel_cone,
									sdf_tex, ind_grid, top_lo, top_hi, top_dist, u, hit, t_hit, hit_c, hit_ub, hit_slot, total_steps);
						};
						$if (!hit) {
							march_cascade_segment(0u, ro, rd, safe_rd, inv_rd, step_sign, t0_in, min(t0_out + 0.01f, t1_out), pixel_cone,
									sdf_tex, ind_grid, top_lo, top_hi, top_dist, u, hit, t_hit, hit_c, hit_ub, hit_slot, total_steps);
						};
						$if (!hit & t0_out < t1_out) {
							march_cascade_segment(1u, ro, rd, safe_rd, inv_rd, step_sign, max(t0_out - 0.02f, t1_in), min(t1_out + 0.04f, t2_out), pixel_cone,
									sdf_tex, ind_grid, top_lo, top_hi, top_dist, u, hit, t_hit, hit_c, hit_ub, hit_slot, total_steps);
						};
					};
				};
				$if (!hit & t1_out < t2_out) {
					march_cascade_segment(2u, ro, rd, safe_rd, inv_rd, step_sign, max(t1_out - 0.08f, t2_in), t2_out, pixel_cone,
							sdf_tex, ind_grid, top_lo, top_hi, top_dist, u, hit, t_hit, hit_c, hit_ub, hit_slot, total_steps);
				};
			};
		};

		// ---- Spike 3 + 5 + PhaseTree: 16x16 Tiled Dynamic SDF / Multiphase PhaseTree + 512 GPU Debris ----
		Bool dyn_hit = def(false);
		Bool debris_hit = def(false);
		Float t_best = def(ite(hit, t_hit, t_max));
		UInt best_inst_idx = def(0u);
		UInt best_debris_idx = def(0u);
		Float3 best_local_p = def(make_float3(0.0f));
		Float best_dyn_mat = def(float(HF_AMAT_LIVE_CLAY));

		// PhaseTree hit & transparent interior refraction state
		Bool best_is_pt = def(false);
		UInt best_pt_phase = def(pt_dsl::kPtEmptyPhase);
		Float best_pt_d1 = def(10.0f);
		Float best_pt_prox_w = def(0.0f);
		Float best_pt_prox_e = def(0.0f);
		Float4 best_pt_uv = def(make_float4(0.0f));
		Float3 pt_ov_rgb = def(make_float3(0.0f));
		Float pt_ov_trans = def(1.0f);

		// Resolve active SDF backend (supports live split-screen A/B wipe: left=Legacy, right=PhaseTree!)
		Float split_x = ptu.split_params.x;
		UInt eff_backend = ite((split_x > 0.01f) & (uv.x < split_x), 0u, ptu.mode_flags.x);
		Bool pt_refract_on = (ptu.mode_flags.y & kPtOptRefract) != 0u;
		Bool pt_cross_shade_on = (ptu.mode_flags.y & kPtOptCrossPhaseShade) != 0u;
		Bool pt_skip_normal = (ptu.mode_flags.y & kPtOptSkipNormal) != 0u;
		Bool pt_tight_env = (ptu.mode_flags.y & kPtOptTightEnv) != 0u;
		Bool pt_vis_cnt_on = (ptu.mode_flags.y & kPtOptVisCounters) != 0u;
		UInt px_pt_steps = def(0u);
		UInt px_pt_aevals = def(0u);
		UInt px_pt_bevals = def(0u);
		UInt px_pt_nevals = def(0u);
		UInt px_pt_skips = def(0u);
		Bool px_pt_entered = def(false);

		UInt tile_x = max(u.mark_offsets_cnt.x, 1u);
		UInt tile_y = max(u.mark_offsets_cnt.y, 1u);
		UInt tx = min(px.x >> 4u, tile_x - 1u);
		UInt ty = min(px.y >> 4u, tile_y - 1u);
		UInt t_idx = ty * tile_x + tx;

		// Helper: evaluate one dynamic instance SDF in local space WITH Spike 5 bone-free deformation,
		// Kintsugi split separation, SplineTube growth_t, and 64-chunk Voronoi shell peeling!
		auto eval_inst_local_deformed = [&](Float3 lp_in,
												const Var<HFGpuInstanceDeform> &df,
												UInt brick_slot,
												Float3 bp_min, Float3 bp_max,
												UInt op_off, UInt op_cnt,
												Float &r_s_corr) {
			Float s_corr = def(1.0f);
			Float3 q = deform_dsl::warp_local_point_deform(lp_in, df, s_corr);
			UInt dflags = as<uint>(df.deform1.w);
			Bool use_growth = ((dflags & kDeformFlagGrowthEnabled) != 0u) & (df.deform0.w < 0.998f);
			Float growth_val = ite(use_growth, df.deform0.w, 1.0f);
			Float split_off = df.deform0.z;

			auto eval_raw = [&](Float3 pt) {
				Float2 res_dm = def(make_float2(1e4f, float(HF_AMAT_LIVE_CLAY)));
				$if (brick_slot != 0xFFFFFFFFu & !use_growth) {
					res_dm = sample_lbrick_vis(pt, bp_min, bp_max, brick_slot, local_brick_sdf, local_brick_mat);
				}
				$else {
					res_dm = eval_ir_vis(pt, scene_ops, op_off, op_cnt, growth_val);
				};
				return res_dm;
			};

			Float2 ir = def(make_float2(1e4f, float(HF_AMAT_LIVE_CLAY)));
			$if (split_off > 0.002f) {
				// SEM-05: Kintsugi severed halves separated along undulating fracture plane y_cut!
				Float y_cut = 0.88f + 0.065f * sin(q.x * 5.2f + q.z * 4.4f);
				Float2 dm_b = eval_raw(q);
				Float d_bot = max(dm_b.x, q.y - y_cut);

				Float3 qt_raw = q - make_float3(split_off * 0.22f, split_off, 0.0f);
				Float tilt = split_off * 0.22f;
				Float ct = cos(-tilt), st = sin(-tilt);
				Float3 qt = make_float3(qt_raw.x * ct - (qt_raw.y - 0.9f) * st, qt_raw.x * st + (qt_raw.y - 0.9f) * ct + 0.9f, qt_raw.z);
				Float y_cut_t = 0.88f + 0.065f * sin(qt.x * 5.2f + qt.z * 4.4f);
				Float2 dm_t = eval_raw(qt);
				Float d_top = max(dm_t.x, y_cut_t - qt.y);

				$if (d_top < d_bot) {
					ir = make_float2(d_top, dm_t.y);
				}
				$else {
					ir = make_float2(d_bot, dm_b.y);
				};
				s_corr *= 0.86f;
			}
			$else {
				ir = eval_raw(q);
			};

			// SEM-04: 64-chunk 3D Voronoi thick lacquer shell peeling!
			UInt mask_lo = as<uint>(df.deform0.x);
			UInt mask_hi = as<uint>(df.deform0.y);
			Bool shell_cut = ((dflags & kDeformFlagShellVoronoi) != 0u) & ((mask_lo != 0xFFFFFFFFu) | (mask_hi != 0xFFFFFFFFu));
			$if (shell_cut & ir.x < 0.14f) {
				Float3 vor = deform_dsl::eval_voronoi_shell_chunk(q);
				UInt cid = cast<uint>(floor(vor.x + 0.5f));
				Bool intact = deform_dsl::is_shell_chunk_intact(cid, mask_lo, mask_hi);
				$if (!intact) {
					// Chunk peeled away -> push ray cleanly across gap to reveal scared clay core inside!
					Float gap = max(0.032f, vor.y * 0.28f);
					ir.x = max(ir.x, gap);
					s_corr *= 0.85f;
				};
			};

			ir.x *= s_corr;
			r_s_corr = s_corr;
			return ir;
		};

		UInt dyn_total_cnt = u.mark_offsets_cnt.z;
		$if (dyn_total_cnt > 0u) {
			UInt t_cnt = min(tile_counts.read(t_idx), kMaxInstancesPerTile);

			$for (li, t_cnt) {
				UInt idx = tile_lists.read(t_idx * kMaxInstancesPerTile + li);
				Var<HFGpuDynamicInstance> inst = scene_insts.read(idx);
				UInt eid_c = inst.ids_meta.x & 0xFFFu;
				Var<HFGpuInstanceDeform> df = deform_buf.read(eid_c);
				UInt dflags = as<uint>(df.deform1.w);
				$if ((dflags & kDeformFlagHidden) == 0u) {
					Float2 w_iv = ray_aabb(ro, inv_rd, inst.world_aabb_min.xyz(), inst.world_aabb_max.xyz());
					Float wt0 = max(w_iv.x, 0.02f);
					Float wt1 = min(w_iv.y, t_best);
					$if (wt0 < wt1) {
						Var<HFGpuBlueprintDesc> bp = scene_bps.read(inst.ids_meta.y);
						Float3 l_ro = make_float3(
								dot(inst.inv_row0.xyz(), ro) + inst.inv_row0.w,
								dot(inst.inv_row1.xyz(), ro) + inst.inv_row1.w,
								dot(inst.inv_row2.xyz(), ro) + inst.inv_row2.w);
						Float3 l_rd_raw = make_float3(
								dot(inst.inv_row0.xyz(), rd),
								dot(inst.inv_row1.xyz(), rd),
								dot(inst.inv_row2.xyz(), rd));
						Float3 safe_lrd = make_float3(
								ite(abs(l_rd_raw.x) < 1e-6f, ite(l_rd_raw.x >= 0.0f, 1e-6f, -1e-6f), l_rd_raw.x),
								ite(abs(l_rd_raw.y) < 1e-6f, ite(l_rd_raw.y >= 0.0f, 1e-6f, -1e-6f), l_rd_raw.y),
								ite(abs(l_rd_raw.z) < 1e-6f, ite(l_rd_raw.z >= 0.0f, 1e-6f, -1e-6f), l_rd_raw.z));

						Float3 bp_min = bp.bmin_op_off.xyz();
						Float3 bp_max = bp.bmax_op_cnt.xyz();
						Float scale_u = inst.fwd_row0.w;
						// Rain softening clay slump dynamically increases ground smin_world_k (paused when freeze_locked!)
						Float slump_smin = ite((dflags & kDeformFlagSlumpEnabled) != 0u, df.anim0.y * 0.24f, 0.0f);
						Float smin_k = inst.fwd_row1.w + slump_smin;
						Float deform_pad = max(df.deform0.z * 1.1f, abs(df.anim0.x - 1.0f) * 0.35f) + slump_smin;
						Float pad_loc = (smin_k + deform_pad) * inst.fwd_row2.w + 0.025f;
						Float2 l_iv = ray_aabb(l_ro, 1.0f / safe_lrd, bp_min - pad_loc, bp_max + pad_loc);
						Float ta = max(wt0, l_iv.x);
						Float tb = min(wt1, l_iv.y);

						$if (ta < tb) {
							UInt brick_slot = bp.brick_meta.x;
							UInt bp_flags = bp.brick_meta.z;
							UInt pt_slot = bp.brick_meta.w;
							UInt op_off = as<uint>(bp.bmin_op_off.w);
							UInt op_cnt = as<uint>(bp.bmax_op_cnt.w);
							Float peek_r = df.peek_cutaway.w;
							Float3 peek_focus = df.peek_cutaway.xyz();

							auto march_legacy_inst = [&]() {
								Float t_cur = def(ta);
								$for (m_step, 48u) {
									Float3 lp = l_ro + l_rd_raw * t_cur;
									Float dummy_sc = def(1.0f);
									Float2 ir = eval_inst_local_deformed(lp, df, brick_slot, bp_min, bp_max, op_off, op_cnt, dummy_sc);
									Float d_inst = ir.x * scale_u;
									Float d_w = def(d_inst);
									Float h_smin = def(1.0f);
									Float wd_hit = def(10.0f);
									Bool smin_used = def(false);

									// Pass 1-only Architectural Canopy Peek Cutaway (Pass 2A shadow stays 100% solid!)
									$if (peek_r > 0.01f) {
										Float3 wp_c = ro + rd * t_cur;
										Float3 pa_c = wp_c - peek_focus;
										Float3 ba_c = ro - peek_focus;
										Float h_cap = clamp(dot(pa_c, ba_c) / max(dot(ba_c, ba_c), 1e-4f), 0.0f, 1.0f);
										Float d_cut_cap = length(pa_c - ba_c * h_cap) - peek_r;
										Float k_cut = 0.08f;
										Float h_cm = clamp(0.5f - 0.5f * (-d_cut_cap - d_w) / k_cut, 0.0f, 1.0f);
										d_w = lerp(-d_cut_cap, d_w, h_cm) + k_cut * h_cm * (1.0f - h_cm);
										d_inst = d_w;
									};

									$if (smin_k > 1e-4f & abs(d_inst) < smin_k * 1.55f) {
										Float3 wp = ro + rd * t_cur;
										Float2 wd = sample_world_sdf_3c(wp, 0u, sdf_tex, ind_grid, u);
										$if (wd.y > 0.5f) {
											Float h_s = clamp(0.5f + 0.5f * (wd.x - d_inst) / smin_k, 0.0f, 1.0f);
											d_w = lerp(wd.x, d_inst, h_s) - smin_k * h_s * (1.0f - h_s);
											h_smin = h_s;
											wd_hit = wd.x;
											smin_used = true;
										};
									};
									total_steps += 1u;
									Float eps = max(0.0016f, t_cur * pixel_cone * 0.75f);
									$if (d_w < eps) {
										// Guard against smin hijacking the flat static floor outside the genuine contact fillet!
										Bool floor_hijack = smin_used & (d_inst >= eps) & ((h_smin <= 0.04f) | (wd_hit <= 0.0015f));
										$if (floor_hijack) {
											$break;
										};
										Float t_snap = clamp(t_cur + clamp(d_w, -0.02f, 0.01f), ta, tb);
										dyn_hit = true;
										debris_hit = false;
										best_is_pt = false;
										t_best = t_snap;
										best_inst_idx = idx;
										best_local_p = l_ro + l_rd_raw * t_snap;
										best_dyn_mat = ir.y;
										$break;
									};
									Float step_fac = ite(smin_k > 1e-4f, 0.78f, 0.88f);
									t_cur += max(d_w * step_fac, eps * 0.85f);
									$if (t_cur > tb) {
										$break;
									};
								};
							};

							if (p_pt_mode > 0) {
							Bool is_pt_bp = ((bp_flags & kBpFlagPhaseTree) != 0u) & (eff_backend > 0u);
							if (p_pt_mode == 2) {
								is_pt_bp = is_pt_bp & (pt_slot != 0xFFFFFFFFu);
							}

							$if (is_pt_bp) {
								// ---- PhaseTree 1-Lipschitz Multiphase Path (Analytic Phase8, Sparse 64^3 PhaseBrick, or Hybrid-Exact Brick+NarrowBand) ----
								Bool has_topo_def_pt = (((dflags & kDeformFlagShellVoronoi) != 0u) &
										((as<uint>(df.deform0.x) != 0xFFFFFFFFu) | (as<uint>(df.deform0.y) != 0xFFFFFFFFu))) |
										(df.deform0.z > 0.002f) |
										(((dflags & kDeformFlagGrowthEnabled) != 0u) & (df.deform0.w < 0.998f));
								Bool use_pt_brick = (p_pt_mode == 2) ? def(true) : ((p_pt_mode == 3) ? def(false) : ((eff_backend == uint(HF_SDF_BACKEND_PHASETREE_BRICK)) & (pt_slot != 0xFFFFFFFFu) & !has_topo_def_pt));
								Bool use_hybrid_skip = (p_pt_mode == 3) ? ((pt_slot != 0xFFFFFFFFu) & !has_topo_def_pt) : def(false);
								Float3 bp_ext_pt = max(bp_max - bp_min, make_float3(0.05f));
								Float pt_voxel_sz = max(bp_ext_pt.x, max(bp_ext_pt.y, bp_ext_pt.z)) * (1.0f / float(kPtSubGridDim * kPtSubBrickDim));
								UInt bp_idx = inst.ids_meta.y;
								Float3 l_rd_unit = normalize(l_rd_raw);
								Float inv_scale_u = inst.fwd_row2.w;
								UInt lip_q_raw = (bp_flags >> 16u) & 0xFFu;
								Float lip_b = max(ite(lip_q_raw >= 32u, cast<float>(lip_q_raw) * (1.0f / 32.0f), 1.0f), 1.0f);
								Float inv_lip_b = 1.0f / lip_b;
								Float hybrid_band = ite(pt_tight_env,
										max(pt_voxel_sz * 1.45f, smin_k * 1.35f * inv_scale_u),
										max(pt_voxel_sz * 1.15f * lip_b, smin_k * 1.35f * inv_scale_u));
								px_pt_entered = true;

								auto eval_pt_analytic_cell = [&](Float3 q_def, Float s_corr, Bool reuse_prox, Float in_pa, Float in_pb) {
									pt_dsl::HFSampledPhaseCell ac;
									Float grow_v = ite(((dflags & kDeformFlagGrowthEnabled) != 0u) & (df.deform0.w < 0.998f), df.deform0.w, 1.0f);
									Float4 lo = def(make_float4(pt_dsl::kPtInf));
									Float4 hi = def(make_float4(pt_dsl::kPtInf));
									Float4 uv_tmp = def(make_float4(0.0f));
									UInt sk_tmp = def(0u);
									eval_pt_uv_vis(q_def, scene_ops, op_off, op_cnt, grow_v, pt_tight_env, lo, hi, uv_tmp, sk_tmp);
									px_pt_aevals += 1u;
									px_pt_skips += sk_tmp;
									pt_dsl::HFPhase8 ph;
									ph.lo = lo;
									ph.hi = hi;
									Float4 t2 = pt_dsl::pt8_top2(ph);
									ac.d0 = t2.x * s_corr;
									ac.d1 = t2.y * s_corr;
									ac.m0 = cast<uint>(t2.z + 0.5f);
									ac.m1 = cast<uint>(t2.w + 0.5f);
									ac.is_uniform = false;
									ac.safe_step = min(abs(ac.d0), abs(ac.d1));
									ac.prox_a = in_pa;
									ac.prox_b = in_pb;
									$if (pt_cross_shade_on & !reuse_prox) {
										Float min_dw = def(pt_dsl::kPtInf);
										Float min_de = def(pt_dsl::kPtInf);
										Bool has_w = def(false);
										Bool has_e = def(false);
										$for (pk, kMaxPhaseSlots) {
											UInt pf = (phase_palettes.read(bp_idx * kMaxPhaseSlots + pk) >> 16u) & 0xFFu;
											$if ((pf & kPtPhaseFlagWater) != 0u) {
												min_dw = min(min_dw, max(pt_dsl::pt8_get(ph, pk), 0.0f));
												has_w = true;
											};
											$if ((pf & kPtPhaseFlagEmber) != 0u) {
												min_de = min(min_de, max(pt_dsl::pt8_get(ph, pk), 0.0f));
												has_e = true;
											};
										};
										ac.prox_a = ite(has_w, exp(-min_dw / 0.28f), 0.0f);
										ac.prox_b = ite(has_e, exp(-min_de / 0.55f), 0.0f);
									};
									return ac;
								};

								auto eval_pt_cell = [&](Float3 lp_q) {
									Float s_corr = def(1.0f);
									Float3 q_def = deform_dsl::warp_local_point_deform(lp_q, df, s_corr);
									pt_dsl::HFSampledPhaseCell cell;
									cell.d0 = pt_dsl::kPtInf;
									cell.d1 = pt_dsl::kPtInf;
									cell.m0 = pt_dsl::kPtEmptyPhase;
									cell.m1 = pt_dsl::kPtEmptyPhase;
									cell.prox_a = 0.0f;
									cell.prox_b = 0.0f;
									cell.is_uniform = false;
									cell.safe_step = 0.02f;
									if (p_pt_mode == 2) {
										cell = pt_dsl::sample_pt_local_brick_dsl(q_def, bp_min, bp_max, pt_slot, pt_top_grid, pt_coarse_sdf, pt_brick_pool);
										px_pt_bevals += 1u;
										cell.d0 *= s_corr;
										cell.d1 *= s_corr;
										cell.safe_step *= s_corr;
									} else if (p_pt_mode == 3) {
										$if (use_hybrid_skip) {
											// Fast scalar-only brick empty-space skip (ZERO 4-candidate solve, ZERO prox unpack during march!)
											Float3 sk = pt_dsl::sample_pt_brick_skip_dsl(q_def, bp_min, bp_max, pt_slot, pt_top_grid, pt_coarse_sdf, pt_brick_pool);
											px_pt_bevals += 1u;
											Float sk_d0 = sk.x * s_corr;
											Float sk_step = sk.y * s_corr;
											Bool sk_uni = sk.z > 0.5f;
											Bool in_narrow_band = ((!sk_uni) & (sk_d0 < hybrid_band)) | (sk_d0 < 0.0f);
											$if (in_narrow_band) {
												// Exact sub-millimeter Phase8 surface evaluation inside tight narrow band (prox fetched once at hit!)
												cell = eval_pt_analytic_cell(q_def, s_corr, def(true), 0.0f, 0.0f);
											}
											$else {
												// O(1) Sparse 64^3 PhaseBrick empty-space skip outside narrow band!
												cell.d0 = sk_d0;
												cell.d1 = sk_d0;
												cell.is_uniform = true;
												cell.safe_step = max(sk_step, sk_d0 * 0.88f);
											};
										}
										$else {
											cell = eval_pt_analytic_cell(q_def, s_corr, def(false), 0.0f, 0.0f);
										};
									} else {
										$if (use_pt_brick) {
											cell = pt_dsl::sample_pt_local_brick_dsl(q_def, bp_min, bp_max, pt_slot, pt_top_grid, pt_coarse_sdf, pt_brick_pool);
											px_pt_bevals += 1u;
											cell.d0 *= s_corr;
											cell.d1 *= s_corr;
											cell.safe_step *= s_corr;
										}
										$else {
											cell = eval_pt_analytic_cell(q_def, s_corr, def(false), 0.0f, 0.0f);
										};
									}
									return cell;
								};

								auto eval_pt_phase_normal_loc = [&](Float3 lp_q, UInt target_ph, Float e_n) {
									Float3 k0 = make_float3(1.0f, -1.0f, -1.0f);
									Float3 k1 = make_float3(-1.0f, -1.0f, 1.0f);
									Float3 k2 = make_float3(-1.0f, 1.0f, -1.0f);
									Float3 k3 = make_float3(1.0f, 1.0f, 1.0f);
									auto sp_fn = [&](Float3 qn) {
										Float sc_n = def(1.0f);
										Float3 q_d = deform_dsl::warp_local_point_deform(qn, df, sc_n);
										Float rv = def(0.0f);
										if (p_pt_mode == 2) {
											rv = pt_dsl::sample_pt_brick_specific_phase_dsl(q_d, target_ph, bp_min, bp_max, pt_slot, pt_top_grid, pt_coarse_sdf, pt_brick_pool) * sc_n;
										} else {
											$if (use_pt_brick) {
												rv = pt_dsl::sample_pt_brick_specific_phase_dsl(q_d, target_ph, bp_min, bp_max, pt_slot, pt_top_grid, pt_coarse_sdf, pt_brick_pool) * sc_n;
											}
											$else {
												Float grow_n = ite(((dflags & kDeformFlagGrowthEnabled) != 0u) & (df.deform0.w < 0.998f), df.deform0.w, 1.0f);
												Float4 lo_n = def(make_float4(pt_dsl::kPtInf));
												Float4 hi_n = def(make_float4(pt_dsl::kPtInf));
												Float4 uv_n = def(make_float4(0.0f));
												UInt sk_n = def(0u);
												eval_pt_uv_vis(q_d, scene_ops, op_off, op_cnt, grow_n, def(false), lo_n, hi_n, uv_n, sk_n);
												pt_dsl::HFPhase8 ph_n;
												ph_n.lo = lo_n;
												ph_n.hi = hi_n;
												rv = pt_dsl::pt8_get(ph_n, target_ph) * sc_n;
											};
										}
										return rv;
									};
									Float3 g = k0 * sp_fn(lp_q + k0 * e_n) + k1 * sp_fn(lp_q + k1 * e_n) + k2 * sp_fn(lp_q + k2 * e_n) + k3 * sp_fn(lp_q + k3 * e_n);
									Float gl = length(g);
									return ite(gl > 1e-6f, g / gl, make_float3(0.0f, 1.0f, 0.0f));
								};

								Float t_cur = def(ta);
								$for (m_step, 128u) {
									Float3 lp = l_ro + l_rd_raw * t_cur;
									pt_dsl::HFSampledPhaseCell cell = eval_pt_cell(lp);
									Float d_inst = cell.d0 * scale_u;
									Float d_w = def(d_inst);
									Float h_smin = def(1.0f);
									Float wd_hit = def(10.0f);
									Bool smin_used = def(false);

									$if (smin_k > 1e-4f & abs(d_inst) < smin_k * 1.55f) {
										Float3 wp = ro + rd * t_cur;
										Float2 wd = sample_world_sdf_3c(wp, 0u, sdf_tex, ind_grid, u);
										$if (wd.y > 0.5f) {
											Float h_s = clamp(0.5f + 0.5f * (wd.x - d_inst) / smin_k, 0.0f, 1.0f);
											d_w = lerp(wd.x, d_inst, h_s) - smin_k * h_s * (1.0f - h_s);
											h_smin = h_s;
											wd_hit = wd.x;
											smin_used = true;
										};
									};

									total_steps += 1u;
									px_pt_steps += 1u;
									Float eps = max(0.00018f, t_cur * pixel_cone * 0.60f);
									$if (!cell.is_uniform & d_w < eps) {
										Bool floor_hijack = smin_used & (d_inst >= eps) & ((h_smin <= 0.04f) | (wd_hit <= 0.0015f));
										$if (floor_hijack) {
											$break;
										};
										Float t_snap = clamp(t_cur + clamp(d_w * inv_lip_b, -0.008f, 0.004f), ta, tb);
										Float3 hit_lp = l_ro + l_rd_raw * t_snap;
										UInt hit_m = cell.m0;
										UInt pal_u = phase_palettes.read(bp_idx * kMaxPhaseSlots + min(hit_m, kMaxPhaseSlots - 1u));
										UInt pflags = (pal_u >> 16u) & 0xFFu;
										Bool is_trans_phase = pt_refract_on & ((pflags & (kPtPhaseFlagGlass | kPtPhaseFlagWater)) != 0u);

										$if (is_trans_phase) {
											// True Multiphase Interior Refraction (Glass spindle with paint streams / Water in clay bowl!)
											Bool is_glass = (pflags & kPtPhaseFlagGlass) != 0u;
											Float ior = ite(is_glass, 1.50f, 1.333f);
											Float e_tn = max(0.004f, length(bp_max - bp_min) * 0.008f);
											Float3 n_loc_t = eval_pt_phase_normal_loc(hit_lp, hit_m, e_tn);
											$if (dot(n_loc_t, l_rd_unit) > 0.0f) {
												n_loc_t = -n_loc_t;
											};
											Float3 n_w_t = normalize(make_float3(
													dot(inst.fwd_row0.xyz(), n_loc_t),
													dot(inst.fwd_row1.xyz(), n_loc_t),
													dot(inst.fwd_row2.xyz(), n_loc_t)));
											Float cos_i = clamp(-dot(rd, n_w_t), 0.0f, 1.0f);
											Float r0_f = (1.0f - ior) / (1.0f + ior);
											r0_f = r0_f * r0_f;
											Float fres = r0_f + (1.0f - r0_f) * pow(1.0f - cos_i, 4.2f);
											Float rim = pow(1.0f - cos_i, 2.4f);
											Float3 refl_w = reflect(rd, n_w_t);
											Float3 key_approx = normalize(make_float3(0.55f, 0.72f, 0.42f));
											Float spec_hl = pow(max(dot(refl_w, key_approx), 0.0f), ite(is_glass, 110.0f, 75.0f)) * ite(is_glass, 2.6f, 1.9f);
											Float3 sky_r = lerp(make_float3(0.45f, 0.52f, 0.60f), make_float3(0.95f, 0.90f, 0.84f), clamp(refl_w.y * 0.5f + 0.5f, 0.0f, 1.0f));
											Float3 tint_glass = ite(is_glass, make_float3(0.84f, 0.94f, 0.98f), make_float3(0.62f, 0.78f, 0.80f));
											Float3 entry_add = sky_r * (fres * 0.85f) + make_float3(1.0f, 0.96f, 0.88f) * (spec_hl * 0.55f) + tint_glass * (rim * ite(is_glass, 0.34f, 0.22f));
											Float entry_tr = clamp((1.0f - fres * 0.65f) * ite(is_glass, 0.86f, 0.76f), 0.25f, 0.94f);

											// Refract ray inside PhaseTree volume and march to find opaque interior phase!
											Float3 refr_loc = pt_dsl::pt_refract(l_rd_unit, n_loc_t, 1.0f / ior);
											Float3 r_dir_loc = ite(dot(refr_loc, refr_loc) > 1e-4f, normalize(refr_loc), l_rd_unit);
											Float3 r_pos = hit_lp + r_dir_loc * (e_tn * 2.5f);
											UInt cur_in_ph = def(hit_m);
											Bool hit_inner_opaque = def(false);
											Float t_inner_acc = def(t_snap);
											Float3 inner_lp = def(hit_lp);
											UInt inner_m = def(hit_m);
											Float inner_d1 = def(cell.d1);
											Float inner_pw = def(cell.prox_a);
											Float inner_pe = def(cell.prox_b);

											$for (rs, 36u) {
												// Stop if outside local AABB
												Bool out_box = (r_pos.x < bp_min.x - 0.03f) | (r_pos.y < bp_min.y - 0.03f) | (r_pos.z < bp_min.z - 0.03f) |
														(r_pos.x > bp_max.x + 0.03f) | (r_pos.y > bp_max.y + 0.03f) | (r_pos.z > bp_max.z + 0.03f);
												$if (out_box) {
													$break;
												};
												pt_dsl::HFSampledPhaseCell ic = eval_pt_cell(r_pos);
												UInt ic_ph = ite(ic.d0 < 0.0f, ic.m0, pt_dsl::kPtEmptyPhase);
												total_steps += 1u;
												$if (ic_ph != cur_in_ph) {
													$if (ic_ph == pt_dsl::kPtEmptyPhase) {
														// Exited glass wall into hollow interior cavity (e.g. air inside glass tube!) -> continue marching for inner paint streams!
														cur_in_ph = pt_dsl::kPtEmptyPhase;
														Float st_air = max(ic.d0 * 0.85f, e_tn * 1.4f);
														r_pos += r_dir_loc * st_air;
														t_inner_acc += st_air * scale_u;
													}
													$else {
														UInt ipal = phase_palettes.read(bp_idx * kMaxPhaseSlots + min(ic_ph, kMaxPhaseSlots - 1u));
														UInt ipf = (ipal >> 16u) & 0xFFu;
														Bool ip_trans = (ipf & (kPtPhaseFlagGlass | kPtPhaseFlagWater)) != 0u;
														$if (ip_trans) {
															// Entered back wall of glass shell -> skip through it cleanly
															cur_in_ph = ic_ph;
															r_pos += r_dir_loc * max(ic.safe_step * 0.85f, e_tn * 1.6f);
															t_inner_acc += max(ic.safe_step * 0.85f, e_tn * 1.6f) * scale_u;
														}
														$else {
															// Hit opaque interior geometry (swirling paint stream inside glass OR clay bowl floor under water!)
															hit_inner_opaque = true;
															inner_lp = r_pos;
															inner_m = ic_ph;
															inner_d1 = ic.d1;
															inner_pw = max(ic.prox_a, ite(!is_glass, 0.88f, 0.0f));
															inner_pe = ic.prox_b;
															$break;
														};
													};
												}
												$else {
													Float st_in = ite(cur_in_ph == pt_dsl::kPtEmptyPhase, max(ic.d0 * 0.90f, e_tn * 1.2f), max(ic.safe_step * 0.90f, e_tn * 1.2f));
													r_pos += r_dir_loc * st_in;
													t_inner_acc += st_in * scale_u;
												};
											};

											// Always record glass/water Fresnel overlay (transparent front-to-back over whatever lies behind!)
											pt_ov_rgb += pt_ov_trans * entry_add;
											pt_ov_trans *= entry_tr;
											$if (hit_inner_opaque) {
												UInt ipal_hit = phase_palettes.read(bp_idx * kMaxPhaseSlots + min(inner_m, kMaxPhaseSlots - 1u));
												dyn_hit = true;
												debris_hit = false;
												best_is_pt = true;
												t_best = min(t_inner_acc, tb);
												best_inst_idx = idx;
												best_local_p = inner_lp;
												best_dyn_mat = cast<float>(ipal_hit & 0xFFFFu);
												best_pt_phase = inner_m;
												best_pt_d1 = inner_d1;
												best_pt_prox_w = inner_pw;
												best_pt_prox_e = inner_pe;
											};
											$break;
										}
										$else {
											// Opaque PhaseTree surface hit!
											dyn_hit = true;
											debris_hit = false;
											best_is_pt = true;
											t_best = t_snap;
											best_inst_idx = idx;
											best_local_p = hit_lp;
											best_dyn_mat = cast<float>(pal_u & 0xFFFFu);
											best_pt_phase = hit_m;
											best_pt_d1 = cell.d1;
											if (p_pt_mode == 3) {
												$if (use_hybrid_skip & pt_cross_shade_on) {
													Float2 hit_pr = pt_dsl::sample_pt_brick_prox_dsl(hit_lp, bp_min, bp_max, pt_slot, pt_top_grid, pt_brick_pool);
													best_pt_prox_w = hit_pr.x;
													best_pt_prox_e = hit_pr.y;
												}
												$else {
													best_pt_prox_w = cell.prox_a;
													best_pt_prox_e = cell.prox_b;
												};
											} else {
												best_pt_prox_w = cell.prox_a;
												best_pt_prox_e = cell.prox_b;
											}
											$break;
										};
									};

									Float eff_inv_lip = ite(pt_tight_env & (d_w > 0.005f), 0.90f, inv_lip_b);
									Float uni_lip = ite(pt_tight_env, 0.95f, inv_lip_b);
									Float step_loc = ite(cell.is_uniform, cell.safe_step * scale_u * uni_lip, d_w * ite(smin_k > 1e-4f, 0.78f, 0.92f) * eff_inv_lip);
									t_cur += max(step_loc, eps * 0.85f);
									$if (t_cur > tb) {
										$break;
									};
								};
							}
							$else {
								march_legacy_inst();
							};
							} else {
								march_legacy_inst();
							}
						};
					};
				};
			};
		};

		// ---- Spike 5: 16x16 Tiled 512-Slot GPU Physics SDF Debris Fragments Intersection! ----
		UInt td_cnt = min(tile_debris_counts.read(t_idx), kMaxDebrisPerTile);
		$for (di, td_cnt) {
			UInt d_idx = tile_debris_lists.read(t_idx * kMaxDebrisPerTile + di);
			Var<HFGpuDebris> deb = debris_buf.read(d_idx);
			Float3 dp = deb.pos_age.xyz();
			Float dsz = max(deb.vel_size.w, 0.025f);
			Float br = dsz * 1.42f;
			Float3 oc = ro - dp;
			Float b_dot = dot(oc, rd);
			Float c_dot = dot(oc, oc) - br * br;
			Float disc = b_dot * b_dot - c_dot;
			$if (disc > 0.0f) {
				Float sq = sqrt(disc);
				Float ta = max(-b_dot - sq, 0.02f);
				Float tb = min(-b_dot + sq, t_best);
				$if (ta < tb) {
					Float3 drot = deb.rot_spin.xyz();
					UInt dstyle = deb.meta.x;
					Float dseed = cast<float>(deb.meta.w >> 1u) * 0.001f;
					Float t_cur = def(ta);
					$for (ds, 14u) {
						Float3 wp = ro + rd * t_cur;
						Float3 lp = rot_inv_euler_deb(wp - dp, drot);
						Float dd = deform_dsl::eval_debris_sdf_local(lp, dstyle, dsz, dseed);
						total_steps += 1u;
						Float eps = max(0.0020f, t_cur * pixel_cone * 0.85f);
						$if (dd < eps) {
							Float t_snap = clamp(t_cur + clamp(dd, -0.015f, 0.008f), ta, tb);
							debris_hit = true;
							dyn_hit = false;
							t_best = t_snap;
							best_debris_idx = d_idx;
							best_local_p = rot_inv_euler_deb((ro + rd * t_snap) - dp, drot);
							$break;
						};
						t_cur += max(dd * 0.90f, eps * 0.90f);
						$if (t_cur > tb) {
							$break;
						};
					};
				};
			};
		};

		Float steps_norm = clamp(cast<float>(total_steps) / 96.0f, 0.0f, 1.0f);

		$if (debris_hit) {
			Var<HFGpuDebris> deb = debris_buf.read(best_debris_idx);
			Float3 drot = deb.rot_spin.xyz();
			UInt dstyle = deb.meta.x;
			Float dsz = max(deb.vel_size.w, 0.025f);
			Float dseed = cast<float>(deb.meta.w >> 1u) * 0.001f;
			Float e_d = max(0.0025f, dsz * 0.04f);
			Float3 k0 = make_float3(1.0f, -1.0f, -1.0f);
			Float3 k1 = make_float3(-1.0f, -1.0f, 1.0f);
			Float3 k2 = make_float3(-1.0f, 1.0f, -1.0f);
			Float3 k3 = make_float3(1.0f, 1.0f, 1.0f);
			Float d0 = deform_dsl::eval_debris_sdf_local(best_local_p + k0 * e_d, dstyle, dsz, dseed);
			Float d1 = deform_dsl::eval_debris_sdf_local(best_local_p + k1 * e_d, dstyle, dsz, dseed);
			Float d2 = deform_dsl::eval_debris_sdf_local(best_local_p + k2 * e_d, dstyle, dsz, dseed);
			Float d3 = deform_dsl::eval_debris_sdf_local(best_local_p + k3 * e_d, dstyle, dsz, dseed);
			Float3 g_loc = k0 * d0 + k1 * d1 + k2 * d2 + k3 * d3;
			Float gl = length(g_loc);
			Float3 n_loc = ite(gl > 1e-6f, g_loc / gl, make_float3(0.0f, 1.0f, 0.0f));
			Float3 nor_w = normalize(rot_fwd_euler_deb(n_loc, drot));

			UInt mat_id = deb.meta.y & 0xFFu;
			UInt pal_idx = deb.meta.z & 0xFFu;
			Bool is_dense = (mat_id == uint(HF_AMAT_PORCELAIN)) | (mat_id == uint(HF_AMAT_IRON_BRASS)) |
					(mat_id == uint(HF_AMAT_GLOSS_LACQUER)) | (mat_id == uint(HF_AMAT_PRIMER_WHITE)) |
					(mat_id == uint(HF_AMAT_EMISSIVE_LAMP)) | (mat_id == uint(HF_AMAT_GLASS_CONDUIT)) |
					(mat_id == uint(HF_AMAT_TAR_BLACK));
			UInt porous = ite(is_dense, 0u, 1u);
			// Debris entity_id sits in reserved high range 0xFE000..0xFE1FF (part_id = 3)
			UInt packed_entity = (0xFE000u | (best_debris_idx & 0x3FFu)) | (3u << 20u);
			UInt packed_mat = (mat_id & 0xFFu) | (0u << 8u) | ((porous & 1u) << 15u) | (0u << 16u) | ((pal_idx & 0xFFu) << 20u) | (8u << 28u);
			Float emissive_acc = ite(mat_id == uint(HF_AMAT_EMISSIVE_LAMP), 0.95f, 0.0f);
			Float dry_sc = ite(dstyle == uint(HF_DEBRIS_BAKED_CRUST), 0.85f, 0.0f);
			Float paint_c = ite(dstyle == uint(HF_DEBRIS_LACQUER_SHELL) & pal_idx > 0u, 0.82f, 0.0f);

			out_depth.write(px, make_float4(t_best, 0.0f, 0.0f, 0.0f));
			out_entity.write(px, make_uint4(packed_entity, 0u, 0u, 0u));
			out_normal_curv.write(px, make_float4(nor_w, 0.62f));
			out_local_pos.write(px, make_float4(best_local_p, steps_norm));
			out_mat_id.write(px, make_uint4(packed_mat, 0u, 0u, 0u));
			out_gbuf3a.write(px, make_float4(0.0f, 0.50f, 0.0f, dry_sc));
			out_gbuf3b.write(px, make_float4(paint_c, 1.0f, 0.0f, emissive_acc));
			out_pt_overlay.write(px, make_float4(pt_ov_rgb, pt_ov_trans));
			out_surf_uv.write(px, make_float4(0.0f));
		}
		$elif (dyn_hit) {
			Var<HFGpuDynamicInstance> inst = scene_insts.read(best_inst_idx);
			UInt eid_h = inst.ids_meta.x & 0xFFFu;
			Var<HFGpuInstanceDeform> df = deform_buf.read(eid_h);
			UInt dflags = as<uint>(df.deform1.w);
			Var<HFGpuBlueprintDesc> bp = scene_bps.read(inst.ids_meta.y);
			UInt brick_slot = bp.brick_meta.x;
			UInt pt_slot = bp.brick_meta.w;
			UInt op_off = as<uint>(bp.bmin_op_off.w);
			UInt op_cnt = as<uint>(bp.bmax_op_cnt.w);
			Float3 bp_min = bp.bmin_op_off.xyz();
			Float3 bp_max = bp.bmax_op_cnt.xyz();
			Float scale_u = inst.fwd_row0.w;
			Float inv_scale = inst.fwd_row2.w;
			Float slump_smin = ite((dflags & kDeformFlagSlumpEnabled) != 0u, df.anim0.y * 0.24f, 0.0f);
			Float smin_k = inst.fwd_row1.w + slump_smin;

			Bool has_topo_def_h = (((dflags & kDeformFlagShellVoronoi) != 0u) &
					((as<uint>(df.deform0.x) != 0xFFFFFFFFu) | (as<uint>(df.deform0.y) != 0xFFFFFFFFu))) |
					(df.deform0.z > 0.002f) |
					(((dflags & kDeformFlagGrowthEnabled) != 0u) & (df.deform0.w < 0.998f));
			Bool use_pt_brick_h = (p_pt_mode == 2) ? best_is_pt : ((p_pt_mode == 3) ? def(false) : (best_is_pt & (eff_backend == uint(HF_SDF_BACKEND_PHASETREE_BRICK)) & (pt_slot != 0xFFFFFFFFu) & !has_topo_def_h));

			Float e_loc = max(0.00035f, t_best * pixel_cone * 0.65f * inv_scale);
			$if (use_pt_brick_h) {
				Float3 ext_p = max(bp_max - bp_min, make_float3(0.05f));
				e_loc = max(e_loc, max(ext_p.x, max(ext_p.y, ext_p.z)) * (0.28f / float(kPtSubGridDim * kPtSubBrickDim)));
			}
			$elif (!best_is_pt & brick_slot != 0xFFFFFFFFu) {
				Float3 ext = max(bp_max - bp_min, make_float3(0.05f));
				e_loc = max(e_loc, max(ext.x, max(ext.y, ext.z)) * (0.55f / float(kLocalBrickDim)));
			};

			Float peek_r_h = df.peek_cutaway.w;
			Float3 peek_focus_h = df.peek_cutaway.xyz();
			Float3 hit_wp = ro + rd * t_best;

			auto eval_dyn_d = [&](Float3 q_loc) {
				Float dw = def(0.0f);
				if (p_pt_mode > 0) {
					$if (best_is_pt) {
						// Single-phase exact normal evaluation on `best_pt_phase` -> ZERO normal smear across multi-material seams!
						Float sc_h = def(1.0f);
						Float3 q_d = deform_dsl::warp_local_point_deform(q_loc, df, sc_h);
						if (p_pt_mode == 2) {
							dw = pt_dsl::sample_pt_brick_specific_phase_dsl(q_d, best_pt_phase, bp_min, bp_max, pt_slot, pt_top_grid, pt_coarse_sdf, pt_brick_pool) * sc_h * scale_u;
						} else {
							$if (use_pt_brick_h) {
								dw = pt_dsl::sample_pt_brick_specific_phase_dsl(q_d, best_pt_phase, bp_min, bp_max, pt_slot, pt_top_grid, pt_coarse_sdf, pt_brick_pool) * sc_h * scale_u;
							}
							$else {
								Float grow_h = ite(((dflags & kDeformFlagGrowthEnabled) != 0u) & (df.deform0.w < 0.998f), df.deform0.w, 1.0f);
								Float4 lo_h = def(make_float4(pt_dsl::kPtInf));
								Float4 hi_h = def(make_float4(pt_dsl::kPtInf));
								Float4 uv_h = def(make_float4(0.0f));
								UInt sk_h = def(0u);
								eval_pt_uv_vis(q_d, scene_ops, op_off, op_cnt, grow_h, def(false), lo_h, hi_h, uv_h, sk_h);
								pt_dsl::HFPhase8 ph_h;
								ph_h.lo = lo_h;
								ph_h.hi = hi_h;
								dw = pt_dsl::pt8_get(ph_h, best_pt_phase) * sc_h * scale_u;
							};
						}
					}
					$else {
						Float dmy_sc = def(1.0f);
						Float2 r = eval_inst_local_deformed(q_loc, df, brick_slot, bp_min, bp_max, op_off, op_cnt, dmy_sc);
						dw = r.x * scale_u;
					};
				} else {
					Float dmy_sc = def(1.0f);
					Float2 r = eval_inst_local_deformed(q_loc, df, brick_slot, bp_min, bp_max, op_off, op_cnt, dmy_sc);
					dw = r.x * scale_u;
				}
				Float3 wp_off = make_float3(
						dot(inst.fwd_row0.xyz(), q_loc - best_local_p),
						dot(inst.fwd_row1.xyz(), q_loc - best_local_p),
						dot(inst.fwd_row2.xyz(), q_loc - best_local_p)) * scale_u + hit_wp;
				$if (peek_r_h > 0.01f) {
					Float3 pa_c = wp_off - peek_focus_h;
					Float3 ba_c = ro - peek_focus_h;
					Float h_cap = clamp(dot(pa_c, ba_c) / max(dot(ba_c, ba_c), 1e-4f), 0.0f, 1.0f);
					Float d_cut_cap = length(pa_c - ba_c * h_cap) - peek_r_h;
					Float k_cut = 0.08f;
					Float h_cm = clamp(0.5f - 0.5f * (-d_cut_cap - dw) / k_cut, 0.0f, 1.0f);
					dw = lerp(-d_cut_cap, dw, h_cm) + k_cut * h_cm * (1.0f - h_cm);
				};
				$if (smin_k > 1e-4f) {
					Float2 wd = sample_world_sdf_3c(wp_off, 0u, sdf_tex, ind_grid, u);
					$if (wd.y > 0.5f) {
						Float h_s = clamp(0.5f + 0.5f * (wd.x - dw) / smin_k, 0.0f, 1.0f);
						dw = lerp(wd.x, dw, h_s) - smin_k * h_s * (1.0f - h_s);
					};
				};
				return dw;
			};

			Float3 n_loc = def(make_float3(0.0f, 1.0f, 0.0f));
			Float curv = def(0.5f);
			$if (!pt_skip_normal) {
				Float3 k0 = make_float3(1.0f, -1.0f, -1.0f);
				Float3 k1 = make_float3(-1.0f, -1.0f, 1.0f);
				Float3 k2 = make_float3(-1.0f, 1.0f, -1.0f);
				Float3 k3 = make_float3(1.0f, 1.0f, 1.0f);
				Float d0 = eval_dyn_d(best_local_p + k0 * e_loc);
				Float d1 = eval_dyn_d(best_local_p + k1 * e_loc);
				Float d2 = eval_dyn_d(best_local_p + k2 * e_loc);
				Float d3 = eval_dyn_d(best_local_p + k3 * e_loc);
				Float dc = eval_dyn_d(best_local_p);
				px_pt_nevals += 5u;

				if (p_pt_mode >= 1) {
					$if (best_is_pt) {
						Float sc_uv = def(1.0f);
						Float3 q_uv = deform_dsl::warp_local_point_deform(best_local_p, df, sc_uv);
						Float grow_uv = ite(((dflags & kDeformFlagGrowthEnabled) != 0u) & (df.deform0.w < 0.998f), df.deform0.w, 1.0f);
						Float4 lo_uv = def(make_float4(pt_dsl::kPtInf));
						Float4 hi_uv = def(make_float4(pt_dsl::kPtInf));
						UInt sk_uv = def(0u);
						eval_pt_uv_vis(q_uv, scene_ops, op_off, op_cnt, grow_uv, def(false), lo_uv, hi_uv, best_pt_uv, sk_uv);
						px_pt_nevals += 1u;
					};
				}

				Float3 g_loc = k0 * d0 + k1 * d1 + k2 * d2 + k3 * d3;
				Float gl = length(g_loc);
				n_loc = ite(gl > 1e-6f, g_loc / gl, make_float3(0.0f, 1.0f, 0.0f));
				Float lap = ((d0 + d1 + d2 + d3) * 0.25f - dc) / max(e_loc * scale_u, 1e-4f);
				curv = clamp(0.5f - lap * 1.8f, 0.0f, 1.0f);
			};
			Float3 nor_w = normalize(make_float3(
					dot(inst.fwd_row0.xyz(), n_loc),
					dot(inst.fwd_row1.xyz(), n_loc),
					dot(inst.fwd_row2.xyz(), n_loc)));

			// PhaseTree Cross-Phase Micro-Bevel Contact Crevice AO (sharp stop-motion seam relief at phase boundaries!)
			Float4 env_out = clamp(df.env_state, 0.0f, 1.0f);
			$if (best_is_pt & pt_cross_shade_on) {
				Float seam_ao = 1.0f - smoothstep(0.002f, 0.028f, max(best_pt_d1, 0.0f));
				curv = clamp(curv - seam_ao * 0.34f, 0.05f, 1.0f);
				// Cross-phase capillary moisture (prox_w) & kiln warmth (prox_e) flow straight into unified Spike 4 env modifier!
				env_out.x = clamp(max(env_out.x, best_pt_prox_w * 0.88f), 0.0f, 1.0f);
				UInt bp_pal_e = phase_palettes.read(inst.ids_meta.y * kMaxPhaseSlots + min(best_pt_phase, kMaxPhaseSlots - 1u));
				Bool is_self_ember = ((bp_pal_e >> 16u) & kPtPhaseFlagEmber) != 0u;
				$if (!is_self_ember & best_pt_prox_e > 0.15f) {
					env_out.y = clamp(max(env_out.y, 0.50f + best_pt_prox_e * 0.42f), 0.0f, 1.0f);
				};
			};

			UInt mat_ov_enc = (inst.ids_meta.z >> 12u) & 0xFFu;
			UInt raw_dyn_mat = cast<uint>(floor(best_dyn_mat + 0.5f));
			UInt op_mat_id = raw_dyn_mat & 0xFFu;
			UInt op_tint_id = (raw_dyn_mat >> 8u) & 0xFFu;
			UInt mat_id = ite(mat_ov_enc > 0u, mat_ov_enc - 1u, op_mat_id);
			UInt part_id = inst.ids_meta.z & 0xFFFu;
			UInt entity_id = inst.ids_meta.x & 0xFFFFFu;
			UInt packed_entity = entity_id | (part_id << 20u);

			Bool is_dense = (mat_id == uint(HF_AMAT_PORCELAIN)) | (mat_id == uint(HF_AMAT_IRON_BRASS)) |
					(mat_id == uint(HF_AMAT_GLOSS_LACQUER)) | (mat_id == uint(HF_AMAT_BOTANICAL_GLAZE)) |
					(mat_id == uint(HF_AMAT_PRIMER_WHITE)) | (mat_id == uint(HF_AMAT_EMISSIVE_LAMP)) |
					(mat_id == uint(HF_AMAT_GLASS_CONDUIT)) | (mat_id == uint(HF_AMAT_TAR_BLACK)) |
					(mat_id == uint(HF_AMAT_CELADON_GLAZE)) | (mat_id == uint(HF_AMAT_GLOWING_EMBERS_KILN)) |
					(mat_id == uint(HF_AMAT_CRACKLED_GLAZE)) | (mat_id == uint(HF_AMAT_HAMMERED_BRONZE));
			UInt porous = ite(is_dense, 0u, 1u);
			UInt flags = 8u; // bit 3 = dynamic entity (tells Pass 2 local_pos is object-local!)
			UInt ent_pal = cast<uint>(floor(df.coat_state.y + 0.5f)) & 0xFFu;
			// Pack 8-bit op_tint_id: low 7 bits in [8..14], bit 7 in bit 19 (safe because dynamic hit_c in [16..17] is 0!)
			UInt packed_mat = (mat_id & 0xFFu) | ((op_tint_id & 0x7Fu) << 8u) | ((porous & 1u) << 15u) | (((op_tint_id >> 7u) & 1u) << 19u) | (ent_pal << 20u) | ((flags & 0xFu) << 28u);
			Float emissive_acc = ite((mat_id == uint(HF_AMAT_EMISSIVE_LAMP)) | (mat_id == uint(HF_AMAT_GLOWING_EMBERS_KILN)), 0.92f, 0.0f);
			// Warm subtle architectural section-cut lip highlight along active Canopy Peek cutaway arch!
			$if (peek_r_h > 0.01f) {
				Float3 pa_h = hit_wp - peek_focus_h;
				Float3 ba_h = ro - peek_focus_h;
				Float h_ch = clamp(dot(pa_h, ba_h) / max(dot(ba_h, ba_h), 1e-4f), 0.0f, 1.0f);
				Float d_cut_h = length(pa_h - ba_h * h_ch) - peek_r_h;
				Float lip_m = smoothstep(0.095f, 0.0f, abs(d_cut_h)) * smoothstep(0.01f, 0.28f, peek_r_h);
				emissive_acc = max(emissive_acc, lip_m * 0.46f);
			};

			// Diagnostic PhaseTree debug views (13=PHASE_ID, 14=PHASE_PROX) packed cleanly into gbuf_pt_overlay!
			Float4 ov_write = make_float4(pt_ov_rgb, pt_ov_trans);
			UInt dbg_v = u.view_screen.x;
			$if (dbg_v == uint(HF_S2_DEBUG_PHASE_ID)) {
				Float lamb = 0.42f + 0.58f * clamp(dot(nor_w, normalize(make_float3(0.55f, 0.70f, 0.45f))), 0.0f, 1.0f);
				Float3 ph_col = make_float3(0.55f, 0.52f, 0.48f);
				$if (best_is_pt) {
					UInt p_i = best_pt_phase & 7u;
					ph_col = ite(p_i == 0u, make_float3(0.86f, 0.54f, 0.34f),
							ite(p_i == 1u, make_float3(0.90f, 0.20f, 0.18f),
									ite(p_i == 2u, make_float3(0.96f, 0.78f, 0.16f),
											ite(p_i == 3u, make_float3(0.16f, 0.44f, 0.90f),
													ite(p_i == 4u, make_float3(0.24f, 0.84f, 0.88f),
															ite(p_i == 5u, make_float3(0.28f, 0.76f, 0.34f),
																	ite(p_i == 6u, make_float3(0.96f, 0.44f, 0.10f), make_float3(0.78f, 0.44f, 0.88f))))))));
					Float contour = 1.0f - smoothstep(0.002f, 0.014f, max(best_pt_d1, 0.0f));
					ph_col = lerp(ph_col * lamb, make_float3(1.0f, 0.98f, 0.92f), contour * 0.85f);
				}
				$else {
					ph_col = make_float3(0.32f, 0.34f, 0.38f) * lamb;
				};
				ov_write = make_float4(ph_col, 0.0f);
			}
			$elif (dbg_v == uint(HF_S2_DEBUG_PHASE_PROX)) {
				Float d1_vis = 1.0f - smoothstep(0.0f, 0.12f, max(best_pt_d1, 0.0f));
				Float3 pr_col = ite(best_is_pt,
						make_float3(d1_vis * 0.95f + best_pt_prox_e * 0.65f, d1_vis * 0.35f + best_pt_prox_w * 0.65f, best_pt_prox_w * 0.95f + 0.12f),
						make_float3(0.12f, 0.12f, 0.15f));
				ov_write = make_float4(clamp(pr_col, 0.0f, 1.0f), 0.0f);
			};

			out_depth.write(px, make_float4(t_best, 0.0f, 0.0f, 0.0f));
			out_entity.write(px, make_uint4(packed_entity, 0u, 0u, 0u));
			out_normal_curv.write(px, make_float4(nor_w, curv));
			out_local_pos.write(px, make_float4(best_local_p, steps_norm));
			out_mat_id.write(px, make_uint4(packed_mat, 0u, 0u, 0u));
			out_gbuf3a.write(px, env_out);
			out_gbuf3b.write(px, make_float4(clamp(df.coat_state.x, 0.0f, 1.0f), clamp(df.deform1.z, 0.0f, 1.0f), clamp(df.coat_state.z, 0.0f, 1.0f), emissive_acc));
			out_pt_overlay.write(px, ov_write);
			out_surf_uv.write(px, best_pt_uv);
		}
		$elif (hit) {
			Float3 pos = ro + rd * t_hit;
			Float4 nc = calc_brick_normal_curv(pos, hit_c, hit_ub, hit_slot, sdf_tex, u);

			// Sample AttrA & AttrB from the allocated brick slot (POINT for discrete IDs, LINEAR for continuous physical fields)
			Float4 ovs = cascade_origin_vs(hit_c, u);
			Float3 local_v = (pos - ovs.xyz()) / ovs.w - make_float3(hit_ub * kBrickDim);
			UInt3 atlas_orig = slot_to_atlas_origin(hit_slot);
			Float3 inv_atlas = make_float3(1.0f / float(kAtlasW), 1.0f / float(kAtlasH), 1.0f / float(kAtlasD));
			Float3 uvw = (make_float3(atlas_orig) + 1.0f + clamp(local_v, -0.25f, float(kBrickDim) + 0.25f)) * inv_atlas;

			Float4 attr_a_pt = attr_a_tex.sample(uvw, 0.0f, SamplerFilter::POINT, SamplerAddress::EDGE);
			Float4 attr_a_lin = attr_a_tex.sample(uvw, 0.0f, SamplerFilter::LINEAR_POINT, SamplerAddress::EDGE);
			Float4 attr_b_pt = attr_b_tex.sample(uvw, 0.0f, SamplerFilter::POINT, SamplerAddress::EDGE);
			Float4 attr_b_lin = attr_b_tex.sample(uvw, 0.0f, SamplerFilter::LINEAR_POINT, SamplerAddress::EDGE);

			UInt mat_id = cast<uint>(floor(attr_a_pt.x * 255.0f + 0.5f));
			UInt palette_idx = cast<uint>(floor(attr_b_pt.z * 255.0f + 0.5f));
			UInt flags = cast<uint>(floor(attr_b_pt.w * 255.0f + 0.5f));

			// Porosity bit: earth(0), live_clay(1), kiln_brick(3) are porous; porcelain(2), iron(4) are dense/hydrophobic.
			UInt porous = ite((mat_id == uint(HF_WMAT_PORCELAIN_SHARD)) | (mat_id == uint(HF_WMAT_IRON_TROUGH)), 0u, 1u);
			UInt packed_mat = (mat_id & 0xFFu) | (0u << 8u) | ((porous & 1u) << 15u) | ((hit_c & 0xFu) << 16u) | ((palette_idx & 0xFFu) << 20u) | ((flags & 0xFu) << 28u);
			// Static world entity_id = 0, part_or_socket_id = mat_id (Spike 3 writes entity_id > 0 for dynamic instances).
			UInt packed_entity = (mat_id & 0xFFFu) << 20u;

			Float wetness = attr_a_lin.y;
			Float snow_frost = attr_a_lin.z;
			Float paint_cover = attr_a_lin.w;
			Float thermal = attr_b_lin.x;
			Float dry_scorch = attr_b_lin.y;
			Float shelter = ite((flags & kFlagSheltered) != 0u, 1.0f, 0.0f);
			// Only peak incandescent hearth cores emit directly; baked clay slabs emit strictly inside Voronoi cracks!
			Float emissive_acc = smoothstep(0.88f, 1.0f, thermal);

			out_depth.write(px, make_float4(t_hit, 0.0f, 0.0f, 0.0f));
			out_entity.write(px, make_uint4(packed_entity, 0u, 0u, 0u));
			out_normal_curv.write(px, nc);
			out_local_pos.write(px, make_float4(pos, steps_norm));
			out_mat_id.write(px, make_uint4(packed_mat, 0u, 0u, 0u));
			out_gbuf3a.write(px, make_float4(wetness, thermal, snow_frost, dry_scorch));
			out_gbuf3b.write(px, make_float4(paint_cover, 1.0f, shelter, emissive_acc));
			UInt dbg_st = u.view_screen.x;
			Float4 ov_st = ite((dbg_st == uint(HF_S2_DEBUG_PHASE_ID)) | (dbg_st == uint(HF_S2_DEBUG_PHASE_PROX)),
					make_float4(make_float3(0.22f, 0.23f, 0.25f) * (0.45f + 0.55f * clamp(nc.y, 0.0f, 1.0f)), 0.0f),
					make_float4(pt_ov_rgb, pt_ov_trans));
			out_pt_overlay.write(px, ov_st);
			out_surf_uv.write(px, make_float4(0.0f));
		}
		$else {
			out_depth.write(px, make_float4(-1.0f, 0.0f, 0.0f, 0.0f));
			out_entity.write(px, make_uint4(0u, 0u, 0u, 0u));
			out_normal_curv.write(px, make_float4(0.0f, 1.0f, 0.0f, 0.0f));
			out_local_pos.write(px, make_float4(0.0f, 0.0f, 0.0f, steps_norm));
			out_mat_id.write(px, make_uint4(0u, 0u, 0u, 0u));
			out_gbuf3a.write(px, make_float4(0.0f, 0.5f, 0.0f, 0.0f));
			out_gbuf3b.write(px, make_float4(0.0f, 0.0f, 0.0f, 0.0f));
			UInt dbg_sk = u.view_screen.x;
			Float4 ov_sk = ite((dbg_sk == uint(HF_S2_DEBUG_PHASE_ID)) | (dbg_sk == uint(HF_S2_DEBUG_PHASE_PROX)),
					make_float4(make_float3(0.14f, 0.16f, 0.20f), 0.0f),
					make_float4(pt_ov_rgb, pt_ov_trans));
			out_pt_overlay.write(px, ov_sk);
			out_surf_uv.write(px, make_float4(0.0f));
		};

		// Spike 5A: Optional GPU Primary Visibility Anatomy Counters (ZERO overhead when flag is off!)
		$if (pt_vis_cnt_on & px_pt_entered) {
			$if (dyn_hit & best_is_pt) {
				out_vis_counters.atomic(0u).fetch_add(1u);
				out_vis_counters.atomic(1u).fetch_add(px_pt_steps);
				out_vis_counters.atomic(2u).fetch_add(px_pt_aevals);
				out_vis_counters.atomic(3u).fetch_add(px_pt_bevals);
				out_vis_counters.atomic(8u).fetch_add(px_pt_nevals);
			}
			$else {
				out_vis_counters.atomic(4u).fetch_add(1u);
				out_vis_counters.atomic(5u).fetch_add(px_pt_steps);
				out_vis_counters.atomic(6u).fetch_add(px_pt_aevals + px_pt_bevals);
			};
			out_vis_counters.atomic(7u).fetch_max(px_pt_steps);
			out_vis_counters.atomic(9u).fetch_add(px_pt_skips);
		};
		});
	};
	auto k_visibility_legacy = make_visibility_kernel(0);
	auto k_visibility_pt_brick = make_visibility_kernel(2);
	auto k_visibility_pt_analytic = make_visibility_kernel(1);
	auto k_visibility_pt_hybrid = make_visibility_kernel(3);

	// ========================================================================
	// Diagnostic Kernels: 1-Pixel G-Buffer Pick & Seam Continuity Probe
	// ========================================================================

	Kernel1D k_pick_pixel = [&](ImageFloat in_depth,
									ImageUInt in_entity,
									ImageFloat in_normal_curv,
									ImageUInt in_mat_id,
									BufferUInt out_buf,
									UInt target_x,
									UInt target_y,
									Var<HFSpike2Uniforms> u) noexcept {
		set_block_size(32u);
		$if (dispatch_id().x == 0u) {
			UInt2 px = make_uint2(target_x, target_y);
			Float t_hit = in_depth.read(px).x;
			UInt ent = in_entity.read(px).x;
			Float4 nc = in_normal_curv.read(px);
			UInt mat_p = in_mat_id.read(px).x;

			Float2 f_res = make_float2(cast<float>(u.view_screen.y), cast<float>(u.view_screen.z));
			Float2 uv = (make_float2(px) + 0.5f) / max(f_res, make_float2(1.0f));
			Float2 ndc = make_float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
			ndc.x *= u.cam_right_aspect.w;
			Float3 ro = u.cam_ro_focal.xyz();
			Float3 rd = normalize(ndc.x * u.cam_right_aspect.xyz() + ndc.y * u.cam_up_tmax.xyz() + u.cam_ro_focal.w * u.cam_fwd_time.xyz());
			Float3 pos = ro + rd * max(t_hit, 0.0f);

			out_buf.write(0u, ite(t_hit > 0.0f, 1u, 0u));
			out_buf.write(1u, as<uint>(t_hit));
			out_buf.write(2u, as<uint>(pos.x));
			out_buf.write(3u, as<uint>(pos.y));
			out_buf.write(4u, as<uint>(pos.z));
			out_buf.write(5u, as<uint>(nc.x));
			out_buf.write(6u, as<uint>(nc.y));
			out_buf.write(7u, as<uint>(nc.z));
			out_buf.write(8u, mat_p);
			out_buf.write(9u, ent);
		};
	};

	// Automated Seam Continuity Probe over current rendered G-Buffer:
	//   stats[0] = brick_boundary_pairs
	//   stats[1] = brick_seam_violations (normal jump > 12 deg on smooth continuous surface)
	//   stats[2] = brick_max_angle_mdeg (millidegrees)
	//   stats[3] = cascade_boundary_pairs
	//   stats[4] = cascade_hole_count
	//   stats[5] = cascade_max_angle_mdeg
	//   stats[6] = cascade_max_depth_jump_mm
	//   stats[16..47] = 32-bin histogram of brick boundary normal angles (0..31 deg)
	Kernel2D k_probe_seams = [&](ImageFloat in_depth,
									 ImageFloat in_normal_curv,
									 ImageFloat in_local_pos,
									 ImageUInt in_mat_id,
									 BufferUInt stats_buf,
									 Var<HFSpike2Uniforms> u) noexcept {
		set_block_size(16u, 16u, 1u);
		UInt2 px = dispatch_id().xy();
		UInt2 res = dispatch_size().xy();
		$if (px.x < 1u | px.y < 1u | px.x + 3u >= res.x | px.y + 3u >= res.y) {
			$return();
		};

		Float t0 = in_depth.read(px).x;
		Float3 p0 = in_local_pos.read(px).xyz();
		Float3 n0 = normalize(in_normal_curv.read(px).xyz());
		UInt m0 = in_mat_id.read(px).x;
		UInt c0 = (m0 >> 16u) & 3u;

		auto check_neighbor = [&](UInt2 qx, UInt2 prev_px, UInt2 next_qx) {
			Float t1 = in_depth.read(qx).x;
			Float tp = in_depth.read(prev_px).x;
			Float tn = in_depth.read(next_qx).x;

			// Detect potential cascade boundary hole: hit on one side near +-12m C0 edge, miss on neighbor!
			$if (t0 > 0.0f & t1 <= 0.0f & c0 == 0u) {
				Float3 c0_rel = abs(p0 - (u.c0_origin_vs.xyz() + make_float3(12.0f, 6.0f, 12.0f)));
				Float edge_d = abs(max(c0_rel.x, c0_rel.z) - 12.0f);
				$if (edge_d < 0.25f & p0.y < 2.5f) {
					stats_buf.atomic(4u).fetch_add(1u);
				};
			};

			$if (t0 > 0.0f & t1 > 0.0f & tp > 0.0f & tn > 0.0f) {
				Float dt = abs(t1 - t0);
				Float3 p1 = in_local_pos.read(qx).xyz();
				Float3 n1 = normalize(in_normal_curv.read(qx).xyz());
				Float3 np = normalize(in_normal_curv.read(prev_px).xyz());
				Float3 nn = normalize(in_normal_curv.read(next_qx).xyz());
				UInt m1 = in_mat_id.read(qx).x;
				UInt c1 = (m1 >> 16u) & 3u;
				Float dp = length(p1 - p0);

				Float cos_ang = clamp(dot(n0, n1), -1.0f, 1.0f);
				Float ang_deg = acos(cos_ang) * (180.0f / kPi);
				Float prev_ang = acos(clamp(dot(n0, np), -1.0f, 1.0f)) * (180.0f / kPi);
				Float next_ang = acos(clamp(dot(n1, nn), -1.0f, 1.0f)) * (180.0f / kPi);

				// Same cascade -> test Brick boundary continuity between two locally smooth patches (excludes genuine sharp architectural bevels)!
				$if (c0 == c1 & dt < 0.14f & dp < 0.22f & prev_ang < 3.5f & next_ang < 3.5f) {
					Float4 ovs = cascade_origin_vs(c0, u);
					Float bw = ovs.w * float(kBrickDim);
					Int3 b0 = make_int3(floor((p0 - ovs.xyz()) / bw));
					Int3 b1 = make_int3(floor((p1 - ovs.xyz()) / bw));
					Bool crossed_brick = (b0.x != b1.x) | (b0.y != b1.y) | (b0.z != b1.z);
					$if (crossed_brick) {
						stats_buf.atomic(0u).fetch_add(1u);
						UInt mdeg = cast<uint>(ang_deg * 1000.0f);
						stats_buf.atomic(2u).fetch_max(mdeg);
						UInt bin = min(cast<uint>(floor(ang_deg)), 31u);
						stats_buf.atomic(16u + bin).fetch_add(1u);
						$if (ang_deg > 12.0f) {
							stats_buf.atomic(1u).fetch_add(1u);
						};
					};
				}
				// Cascade 0 <-> Cascade 1 transition!
				$elif (((c0 == 0u & c1 == 1u) | (c0 == 1u & c1 == 0u)) & dt < 0.45f & dp < 0.65f) {
					stats_buf.atomic(3u).fetch_add(1u);
					stats_buf.atomic(5u).fetch_max(cast<uint>(ang_deg * 1000.0f));
					stats_buf.atomic(6u).fetch_max(cast<uint>(dt * 1000.0f));
				};
			};
		};

		check_neighbor(make_uint2(px.x + 1u, px.y), make_uint2(px.x - 1u, px.y), make_uint2(px.x + 2u, px.y));
		check_neighbor(make_uint2(px.x, px.y + 1u), make_uint2(px.x, px.y - 1u), make_uint2(px.x, px.y + 2u));
	};

	// Spike 3 ART-BENCH-02 GPU Silhouette Area & Bounding Box Analyzer:
	//   stats[0]=body_pixels, [1]=hat_pixels, [2]=min_x, [3]=min_y, [4]=max_x, [5]=max_y
	Kernel2D k_sil_bounds = [&](ImageUInt in_entity, BufferUInt stats_buf, UInt body_id, UInt hat_id) noexcept {
		set_block_size(16u, 16u, 1u);
		UInt2 px = dispatch_id().xy();
		UInt ent_raw = in_entity.read(px).x;
		UInt eid = ent_raw & 0xFFFFFu;
		$if (eid == 0u) {
			$return();
		};
		UInt pid = (ent_raw >> 20u) & 0xFFFu;
		Bool is_body = ite(body_id > 0u, eid == body_id, pid == 1u);
		Bool is_hat = ite(hat_id > 0u, eid == hat_id, pid == 2u);
		$if (is_body) {
			stats_buf.atomic(0u).fetch_add(1u);
		};
		$if (is_hat) {
			stats_buf.atomic(1u).fetch_add(1u);
		};
		$if (is_body | is_hat) {
			stats_buf.atomic(2u).fetch_min(px.x);
			stats_buf.atomic(3u).fetch_min(px.y);
			stats_buf.atomic(4u).fetch_max(px.x);
			stats_buf.atomic(5u).fetch_max(px.y);
		};
	};

	// Rasterize scale- & translation-normalized 64x64 binary mask (0=bg, 1=body, 2=hat) with 2x2 supersampling.
	Kernel2D k_sil_raster64 = [&](ImageUInt in_entity, BufferUInt stats_buf, BufferUInt mask_buf,
									  UInt body_id, UInt hat_id, UInt screen_w, UInt screen_h) noexcept {
		set_block_size(8u, 8u, 1u);
		UInt2 g = dispatch_id().xy();
		UInt idx = g.y * 64u + g.x;
		UInt min_x = stats_buf.read(2u);
		UInt min_y = stats_buf.read(3u);
		UInt max_x = stats_buf.read(4u);
		UInt max_y = stats_buf.read(5u);
		$if (min_x > max_x | min_y > max_y) {
			mask_buf.write(idx, 0u);
			$return();
		};

		Float bw = cast<float>(max_x - min_x + 1u);
		Float bh = cast<float>(max_y - min_y + 1u);
		Float side = max(bw, bh) * 1.08f;
		Float cx = (cast<float>(min_x) + cast<float>(max_x)) * 0.5f;
		Float cy = (cast<float>(min_y) + cast<float>(max_y)) * 0.5f;

		UInt out_val = def(0u);
		$for (sy_i, 2u) {
			$for (sx_i, 2u) {
				Float u_off = (cast<float>(g.x) + 0.25f + cast<float>(sx_i) * 0.5f) * (1.0f / 64.0f) - 0.5f;
				Float v_off = (cast<float>(g.y) + 0.25f + cast<float>(sy_i) * 0.5f) * (1.0f / 64.0f) - 0.5f;
				Int sx = cast<int>(floor(cx + u_off * side));
				Int sy = cast<int>(floor(cy + v_off * side));
				$if (sx >= 0 & sy >= 0 & sx < cast<int>(screen_w) & sy < cast<int>(screen_h)) {
					UInt ent_raw = in_entity.read(make_uint2(cast<uint>(sx), cast<uint>(sy))).x;
					UInt eid = ent_raw & 0xFFFFFu;
					UInt pid = (ent_raw >> 20u) & 0xFFFu;
					Bool is_hat = ite(hat_id > 0u, eid == hat_id, (eid > 0u) & (pid == 2u));
					Bool is_body = ite(body_id > 0u, eid == body_id, (eid > 0u) & (pid == 1u));
					$if (is_hat) {
						out_val = 2u;
					}
					$elif (is_body & out_val == 0u) {
						out_val = 1u;
					};
				};
			};
		};
		mask_buf.write(idx, out_val);
	};

	impl->sh_visibility.emplace(p_device.compile(k_visibility_legacy));
	impl->sh_visibility_pt_brick.emplace(p_device.compile(k_visibility_pt_brick));
	impl->sh_visibility_pt_analytic.emplace(p_device.compile(k_visibility_pt_analytic));
	impl->sh_visibility_pt_hybrid.emplace(p_device.compile(k_visibility_pt_hybrid));
	impl->sh_pick_pixel.emplace(p_device.compile(k_pick_pixel));
	impl->sh_probe_seams.emplace(p_device.compile(k_probe_seams));
	impl->sh_sil_bounds.emplace(p_device.compile(k_sil_bounds));
	impl->sh_sil_raster64.emplace(p_device.compile(k_sil_raster64));

	double la_ms = 0.0;
	double pp_ms = 0.0;
	double df_ms = 0.0;
	double sq_ms = 0.0;
	if (!impl->lighting_atmo.initialize(p_device, &la_ms)) {
		return false;
	}
	if (!impl->post_process.initialize(p_device, &pp_ms)) {
		return false;
	}
	if (!impl->deformation_system.initialize(p_device, &df_ms)) {
		return false;
	}
	if (!impl->spatial_query.initialize(p_device, &sq_ms)) {
		return false;
	}

	auto t1 = Clock::now();
	impl->compile_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
	if (r_compile_ms) {
		*r_compile_ms = impl->compile_ms;
	}
	impl->ready = true;
	return true;
}

bool HFGBufferPipeline::ensure_screen_targets(Device &p_device, uint32_t p_width, uint32_t p_height) {
	if (!impl || !impl->ready) {
		return false;
	}
	p_width = std::max(p_width, 64u);
	p_height = std::max(p_height, 64u);
	if (impl->screen_w == p_width && impl->screen_h == p_height && impl->gbuf0_depth && impl->lit_hdr_atmo) {
		return true;
	}
	impl->gbuf0_depth = p_device.create_image<float>(PixelStorage::FLOAT1, p_width, p_height);
	impl->gbuf0_entity = p_device.create_image<uint>(PixelStorage::INT1, p_width, p_height);
	impl->gbuf1_normal_curv = p_device.create_image<float>(PixelStorage::HALF4, p_width, p_height);
	impl->gbuf2_local_pos = p_device.create_image<float>(PixelStorage::HALF4, p_width, p_height);
	impl->gbuf2_mat_id = p_device.create_image<uint>(PixelStorage::INT1, p_width, p_height);
	impl->gbuf3a_env_moist = p_device.create_image<float>(PixelStorage::BYTE4, p_width, p_height);
	impl->gbuf3b_coat_shelter = p_device.create_image<float>(PixelStorage::BYTE4, p_width, p_height);
	impl->gbuf_pt_overlay = p_device.create_image<float>(PixelStorage::HALF4, p_width, p_height);
	impl->gbuf_surf_uv = p_device.create_image<float>(PixelStorage::HALF4, p_width, p_height);
	impl->lit_hdr = p_device.create_image<float>(PixelStorage::HALF4, p_width, p_height);
	impl->lit_hdr_atmo = p_device.create_image<float>(PixelStorage::HALF4, p_width, p_height);
	impl->lighting_atmo.ensure_screen_targets(p_device, p_width, p_height);
	impl->post_process.ensure_screen_targets(p_device, p_width, p_height);
	impl->screen_w = p_width;
	impl->screen_h = p_height;
	return true;
}

void HFGBufferPipeline::dispatch_frame(
		Stream &p_stream,
		HFSparseVoxelField &p_field,
		HFSceneManager &p_scene,
		Image<float> &p_output,
		uint32_t p_width,
		uint32_t p_height,
		const HFSpike2Params &p_params,
		uint64_t p_frame_index,
		const HFS2MarkerHooks *p_markers,
		bool p_synchronize,
		std::atomic<bool> *p_output_write_active) {
	if (!impl || !impl->ready || !p_field.is_ready() || !p_scene.is_ready() || !impl->gbuf0_depth || !impl->lit_hdr_atmo || p_width == 0u || p_height == 0u) {
		return;
	}

	HFWorldGpuView gv = p_field.get_gpu_view();
	if (!gv.sdf_atlas || !gv.indirection_grid) {
		return;
	}

	// ---- Spike 5 & 6: Universal Simulation Clock Scaling + Semantic Bus + Bone-Free Rig & Hat-Brim Shelters ----
	float raw_dt = 1.0f / 60.0f;
	if (impl->has_last_frame_time) {
		float d_raw = p_params.time_sec - impl->last_frame_time_sec;
		if (d_raw < -1e-4f) {
			// Time rewound / scene reset: align sim accumulator cleanly
			raw_dt = 0.0f;
			impl->sim_time_accum = double(p_params.time_sec);
		} else {
			raw_dt = std::clamp(d_raw, 0.0f, 0.05f);
		}
	} else {
		impl->sim_time_accum = double(p_params.time_sec);
	}
	impl->last_frame_time_sec = p_params.time_sec;
	impl->has_last_frame_time = true;

	const float t_scale = std::clamp(impl->sim_time_scale.load(std::memory_order_acquire), 0.0f, 4.0f);
	const float sim_dt = raw_dt * t_scale;
	impl->sim_time_accum += double(sim_dt);
	const float sim_time_sec = static_cast<float>(impl->sim_time_accum);

	impl->semantic_bus.step_frame(
			sim_dt, sim_time_sec, p_frame_index,
			p_scene, impl->deformation_system, p_field, impl->lighting_atmo,
			impl->scratch_bus_vols);
	impl->deformation_system.step_cpu(sim_dt, sim_time_sec, p_scene, impl->scratch_auto_vols);
	for (const HFLocalEnvVolumePod &bv : impl->scratch_bus_vols) {
		impl->scratch_auto_vols.push_back(bv);
	}
	impl->lighting_atmo.set_auto_env_volumes(impl->scratch_auto_vols);

	HFSpike2Params cam_params = p_params;
	cam_params.time_sec = sim_time_sec;
	HFDeformationStatsPod dstats = impl->deformation_system.get_stats();
	if (std::fabs(dstats.camera_shake_x) > 1e-4f || std::fabs(dstats.camera_shake_y) > 1e-4f) {
		cam_params.camera_target_x += dstats.camera_shake_x * 0.065f;
		cam_params.camera_target_y += dstats.camera_shake_y * 0.055f;
	}

	HFSpike2Uniforms u = build_render_uniforms(cam_params, p_width, p_height);

	const uint64_t h_cnt = p_field.get_counters_handle();
	const size_t sz_cnt = p_field.get_counters_size_bytes();
	const uint64_t h_sdf = p_field.get_sdf_atlas_handle();
	const uint64_t h_gbuf0 = impl->gbuf0_depth.handle();
	const uint64_t h_lit_atmo = impl->lit_hdr_atmo.handle();
	const uint64_t h_out = p_output.handle();

	auto emit_begin = [&](CommandList &cl, uint64_t dep_buf, size_t dep_sz, uint64_t dep_tex) {
		if (p_markers && p_markers->begin_cmd) {
			if (Command *c = p_markers->begin_cmd(p_markers->user, p_markers->slot, dep_buf, dep_sz, dep_tex)) {
				cl << luisa::unique_ptr<Command>(c);
			}
		}
	};
	auto emit_mark = [&](CommandList &cl, uint32_t mark, uint64_t dep_buf, size_t dep_sz, uint64_t dep_tex) {
		if (p_markers && p_markers->mark_cmd) {
			if (Command *c = p_markers->mark_cmd(p_markers->user, p_markers->slot, mark, dep_buf, dep_sz, dep_tex)) {
				cl << luisa::unique_ptr<Command>(c);
			}
		}
	};

	float night_exp = 1.0f;
	HFPostParamsPod preset_post;
	impl->lighting_atmo.get_resolved_atmosphere(cam_params.time_sec, cam_params.scene_variant, &night_exp, &preset_post);

	CommandList cmd_list;

	// ---- PASS 0: DIRTY BRICK INCREMENTAL UPDATE ----
	emit_begin(cmd_list, h_cnt, sz_cnt, h_sdf);
	p_field.record_pass0_dirty_update(cmd_list, cam_params, p_width, p_height, p_frame_index);
	emit_mark(cmd_list, 1u, h_cnt, sz_cnt, h_sdf); // MARK_AFTER_DIRTY

	// ---- PASS 0.5: TILE INSTANCE/LIGHT CULL + PASS 0B ENV PHYSICAL INTEGRATOR & 512 DEBRIS PHYSICS ----
	p_scene.sync_and_record_tile_cull(cmd_list, cam_params, p_width, p_height);
	HFSceneGpuView sv = p_scene.get_gpu_view();
	u.mark_offsets_cnt = make_uint4(sv.tile_x, sv.tile_y, sv.instance_count, 0u);
	impl->lighting_atmo.sync_and_record_light_cull(cmd_list, u, p_width, p_height, cam_params.time_sec, cam_params.scene_variant);
	if (Buffer<HFGpuEnvVolume> *ev_buf = impl->lighting_atmo.get_env_vols_buffer()) {
		impl->deformation_system.sync_and_record_pass0b(
				cmd_list, gv, sv, *ev_buf,
				impl->lighting_atmo.get_cached_env_uniforms(),
				u, sim_dt, p_width, p_height);
	}
	HFDeformGpuView dv = impl->deformation_system.get_gpu_view();
	emit_mark(cmd_list, 2u, h_cnt, sz_cnt, h_gbuf0); // MARK_AFTER_PRIMARY_PREP

	HFGpuPhaseTreeUniforms ptu = {};
	ptu.mode_flags = make_uint4(cam_params.sdf_backend, cam_params.pt_flags, 0u, 0u);
	ptu.split_params = make_float4(std::clamp(cam_params.compare_split_x, 0.0f, 1.0f), 0.0f, 0.0f, 0.0f);

	// ---- PASS 1: SPARSE VOXEL + TILED DYNAMIC SDF / PHASETREE + 512 DEBRIS VISIBILITY ----
	// Route to the exact specialized kernel (0.00ms regression on Legacy/non-PT scenes; ZERO Phase8 VGPRs in Sparse Brick mode!)
	if ((cam_params.pt_flags & kPtOptVisCounters) != 0u) {
		cmd_list << impl->vis_counters_buf.copy_from(impl->host_vis_zero_counters.data());
	}
	auto &vis_shader = (cam_params.sdf_backend == uint32_t(HF_SDF_BACKEND_LEGACY) || sv.pt_instance_count == 0u)
			? *impl->sh_visibility
			: ((cam_params.sdf_backend == uint32_t(HF_SDF_BACKEND_PHASETREE_ANALYTIC))
					? *impl->sh_visibility_pt_analytic
					: ((cam_params.sdf_backend == uint32_t(HF_SDF_BACKEND_PHASETREE_BRICK))
							? *impl->sh_visibility_pt_brick
							: *impl->sh_visibility_pt_hybrid));
	cmd_list << vis_shader(
			*gv.sdf_atlas,
			*gv.attr_a_atlas,
			*gv.attr_b_atlas,
			*gv.indirection_grid,
			*gv.top_grid_lo,
			*gv.top_grid_hi,
			*gv.top_coarse_dist,
			*sv.ops_buf,
			*sv.blueprints_buf,
			*sv.instances_buf,
			*sv.tile_counts_buf,
			*sv.tile_lists_buf,
			*sv.local_brick_sdf,
			*sv.local_brick_mat,
			*sv.phase_palette_buf,
			*sv.pt_top_grid_buf,
			*sv.pt_coarse_sdf_buf,
			*sv.pt_brick_pool_buf,
			*dv.deform_buf,
			*dv.debris_buf,
			*dv.tile_debris_counts_buf,
			*dv.tile_debris_lists_buf,
			impl->gbuf0_depth,
			impl->gbuf0_entity,
			impl->gbuf1_normal_curv,
			impl->gbuf2_local_pos,
			impl->gbuf2_mat_id,
			impl->gbuf3a_env_moist,
			impl->gbuf3b_coat_shelter,
			impl->gbuf_pt_overlay,
			impl->gbuf_surf_uv,
			impl->vis_counters_buf,
			u,
			ptu)
			.dispatch(p_width, p_height);
	emit_mark(cmd_list, 3u, 0u, 0u, h_gbuf0); // MARK_AFTER_PRIMARY_CORE
	emit_mark(cmd_list, 4u, 0u, 0u, h_gbuf0); // MARK_AFTER_PRIMARY_RESOLVE

	// ---- PASS 2A/2B/2C: HALF-RES SHADOW/AO -> DEFERRED 9-MAT PBR + ENV MODIFIER + LIGHTS -> TRANSPARENT GLASS/WATER + PHASETREE OVERLAY + ATMO ----
	impl->lighting_atmo.record_pass2a_half_shadow_ao(
			cmd_list, gv, sv, impl->gbuf0_depth, impl->gbuf1_normal_curv, impl->gbuf2_mat_id, u, ptu, p_width, p_height);
	impl->lighting_atmo.record_pass2b_deferred_pbr(
			cmd_list, gv, sv, dv,
			impl->gbuf0_depth, impl->gbuf0_entity, impl->gbuf1_normal_curv,
			impl->gbuf2_local_pos, impl->gbuf2_mat_id, impl->gbuf3a_env_moist, impl->gbuf3b_coat_shelter,
			impl->gbuf_surf_uv,
			impl->lit_hdr, u, p_width, p_height);
	impl->lighting_atmo.record_pass2c_transparent_and_atmo(
			cmd_list, gv, impl->gbuf0_depth, impl->gbuf1_normal_curv, impl->gbuf2_mat_id,
			impl->gbuf3a_env_moist, impl->gbuf3b_coat_shelter, impl->gbuf_pt_overlay,
			impl->lit_hdr, impl->lit_hdr_atmo, u, ptu, p_width, p_height);
	emit_mark(cmd_list, 5u, 0u, 0u, h_lit_atmo); // MARK_AFTER_SHADING

	// ---- PASS 3: 5-LEVEL BLOOM + TILT-SHIFT DOF + AGX SOFT-SHOULDER + ACT GRADING + DEBUG OVERLAYS ----
	impl->post_process.record_pass3_post_and_present(
			cmd_list, impl->lit_hdr_atmo,
			impl->gbuf0_depth, impl->gbuf0_entity, impl->gbuf1_normal_curv,
			impl->gbuf2_local_pos, impl->gbuf2_mat_id, impl->gbuf3a_env_moist, impl->gbuf3b_coat_shelter,
			p_output, u, preset_post, night_exp, p_width, p_height);
	emit_mark(cmd_list, 6u, 0u, 0u, h_out); // MARK_AFTER_PRESENT

	// ---- PASS Q: SPATIAL QUERY & AREA REDUCTION (Zero-Stall 8-Slot Ring Async Readback) ----
	if (impl->spatial_query.has_pending_queries()) {
		// Commit render passes through MARK_AFTER_PRESENT first (with output_write_pass_active=true),
		// then turn OFF output_write_pass_active before submitting Pass Q so Luisa never injects
		// spurious output_image layout barriers on cmd_q!
		CommandList cmd_q;
		bool ran_query = false;
		if (Buffer<HFGpuEnvVolume> *ev_buf = impl->lighting_atmo.get_env_vols_buffer()) {
			ran_query = impl->spatial_query.record_pass_q(
					cmd_q, gv, sv, dv,
					*ev_buf, impl->lighting_atmo.get_cached_env_uniforms(),
					impl->gbuf0_depth, impl->gbuf0_entity, impl->gbuf1_normal_curv,
					impl->gbuf2_mat_id, impl->gbuf3a_env_moist, impl->gbuf3b_coat_shelter,
					u, p_width, p_height);
		}
		if (ran_query) {
			emit_mark(cmd_q, 7u, impl->spatial_query.get_dep_buffer_handle(), impl->spatial_query.get_dep_buffer_size_bytes(), 0u);
		} else {
			emit_mark(cmd_q, 7u, 0u, 0u, h_out);
		}
		p_stream << cmd_list.commit();
		if (p_output_write_active) {
			p_output_write_active->store(false, std::memory_order_release);
		}
		if (p_synchronize) {
			p_stream << cmd_q.commit() << synchronize();
		} else {
			p_stream << cmd_q.commit();
		}
	} else {
		emit_mark(cmd_list, 7u, 0u, 0u, h_out); // MARK_AFTER_QUERY (0ms when idle)
		if (p_synchronize) {
			p_stream << cmd_list.commit() << synchronize();
		} else {
			p_stream << cmd_list.commit();
		}
		if (p_output_write_active) {
			p_output_write_active->store(false, std::memory_order_release);
		}
	}
}

void HFGBufferPipeline::set_material_desc(uint32_t p_mat_id, const HFMaterialDescPod &p_desc) {
	if (impl) {
		impl->lighting_atmo.set_material_desc(p_mat_id, p_desc);
	}
}

void HFGBufferPipeline::reset_materials() {
	if (impl) {
		impl->lighting_atmo.reset_materials();
	}
}

void HFGBufferPipeline::set_craft_tint(uint32_t p_tint_id, const HFCraftTintDescPod &p_desc) {
	if (impl) {
		impl->lighting_atmo.set_craft_tint(p_tint_id, p_desc);
	}
}

void HFGBufferPipeline::reset_craft_tints() {
	if (impl) {
		impl->lighting_atmo.reset_craft_tints();
	}
}

void HFGBufferPipeline::set_vfx_arcs(const std::vector<HFVfxArcPod> &p_arcs) {
	if (impl) {
		impl->lighting_atmo.set_vfx_arcs(p_arcs);
	}
}

void HFGBufferPipeline::clear_vfx_arcs() {
	if (impl) {
		impl->lighting_atmo.clear_vfx_arcs();
	}
}

void HFGBufferPipeline::set_lights(const std::vector<HFLightDescPod> &p_lights) {
	if (impl) {
		impl->lighting_atmo.set_lights(p_lights);
	}
}

void HFGBufferPipeline::set_env_volumes(const std::vector<HFLocalEnvVolumePod> &p_volumes) {
	if (impl) {
		impl->lighting_atmo.set_env_volumes(p_volumes);
	}
}

void HFGBufferPipeline::set_global_env_state(const HFGlobalEnvStatePod &p_env) {
	if (impl) {
		impl->lighting_atmo.set_global_env_state(p_env);
	}
}

void HFGBufferPipeline::set_atmosphere_preset(uint32_t p_preset_id, float p_blend_sec) {
	if (impl) {
		impl->lighting_atmo.set_atmosphere_preset(p_preset_id, p_blend_sec);
	}
}

void HFGBufferPipeline::set_atmosphere_params(const HFAtmosphereParamsPod &p_atmo) {
	if (impl) {
		impl->lighting_atmo.set_atmosphere_params(p_atmo);
	}
}

void HFGBufferPipeline::set_post_params(const HFPostParamsPod &p_params, bool p_override_preset) {
	if (impl) {
		impl->post_process.set_post_params(p_params, p_override_preset);
	}
}

void HFGBufferPipeline::clear_post_override() {
	if (impl) {
		impl->post_process.clear_post_override();
	}
}

void HFGBufferPipeline::set_lookdev_overrides(const HFLookDevOverridePod &p_ld) {
	if (impl) {
		impl->lighting_atmo.set_lookdev_overrides(p_ld);
	}
}

void HFGBufferPipeline::set_weather_rt_texture(
		Device &p_device,
		Stream &p_stream,
		const std::vector<uint8_t> &p_rgba8,
		uint32_t p_w,
		uint32_t p_h,
		const HFWeatherRtParamsPod &p_params) {
	if (impl) {
		impl->lighting_atmo.set_weather_rt_texture(p_device, p_stream, p_rgba8, p_w, p_h, p_params);
	}
}

void HFGBufferPipeline::clear_weather_rt_texture() {
	if (impl) {
		impl->lighting_atmo.clear_weather_rt_texture();
	}
}

void HFGBufferPipeline::set_ceramic_ibl_textures(
		Device &p_device,
		Stream &p_stream,
		const std::vector<uint8_t> &p_env_rgba8, uint32_t p_env_w, uint32_t p_env_h,
		const std::vector<uint8_t> &p_brdf_rgba8, uint32_t p_brdf_w, uint32_t p_brdf_h,
		const std::vector<uint8_t> &p_aob_rgba8, uint32_t p_aob_w, uint32_t p_aob_h,
		const HFCeramicIblParamsPod &p_params) {
	if (impl) {
		impl->lighting_atmo.set_ceramic_ibl_textures(
				p_device, p_stream,
				p_env_rgba8, p_env_w, p_env_h,
				p_brdf_rgba8, p_brdf_w, p_brdf_h,
				p_aob_rgba8, p_aob_w, p_aob_h,
				p_params);
	}
}

void HFGBufferPipeline::clear_ceramic_ibl_textures() {
	if (impl) {
		impl->lighting_atmo.clear_ceramic_ibl_textures();
	}
}

HFVisAnatomyStatsPod HFGBufferPipeline::get_vis_anatomy_stats(Stream &p_stream) {
	HFVisAnatomyStatsPod s;
	if (!impl || !impl->ready || !impl->vis_counters_buf) {
		return s;
	}
	std::array<uint32_t, 16u> raw = {};
	p_stream << impl->vis_counters_buf.copy_to(raw.data()) << synchronize();
	s.fg_hit_px = raw[0];
	s.fg_ray_steps = raw[1];
	s.fg_analytic_evals = raw[2];
	s.fg_brick_evals = raw[3];
	s.aabb_miss_px = raw[4];
	s.aabb_miss_steps = raw[5];
	s.aabb_miss_evals = raw[6];
	s.max_ray_steps = raw[7];
	s.normal_evals = raw[8];
	s.tight_env_skips = raw[9];
	return s;
}

void HFGBufferPipeline::set_entity_pose_params(uint32_t p_entity_id, const HFEntityPoseParamsPod &p_params) {
	if (impl) {
		impl->deformation_system.set_entity_pose_params(p_entity_id, p_params);
	}
}

void HFGBufferPipeline::emit_semantic_event(const HFSemanticEventPod &p_event) {
	if (impl) {
		impl->semantic_bus.emit_event(p_event);
	}
}

void HFGBufferPipeline::set_semantic_presets(const HFSemanticPresetConfigPod &p_cfg) {
	if (impl) {
		impl->semantic_bus.set_presets(p_cfg);
	}
}

uint32_t HFGBufferPipeline::spawn_debris_burst(const HFDebrisSpawnRequestPod &p_req) {
	return impl ? impl->deformation_system.spawn_debris_burst(p_req) : 0u;
}

void HFGBufferPipeline::clear_debris() {
	if (impl) {
		impl->deformation_system.clear_debris();
	}
}

void HFGBufferPipeline::clear_deformation_and_semantics() {
	if (impl) {
		impl->semantic_bus.clear_all();
		impl->deformation_system.clear_all();
		impl->spatial_query.clear_all();
		impl->sim_time_scale.store(1.0f, std::memory_order_release);
		impl->sim_time_accum = 0.0;
		impl->has_last_frame_time = false;
	}
}

void HFGBufferPipeline::set_sim_time_scale(float p_scale) {
	if (impl) {
		impl->sim_time_scale.store(std::clamp(p_scale, 0.0f, 4.0f), std::memory_order_release);
	}
}

float HFGBufferPipeline::get_sim_time_scale() const noexcept {
	return impl ? impl->sim_time_scale.load(std::memory_order_acquire) : 1.0f;
}

void HFGBufferPipeline::request_screen_picks(const std::vector<HFScreenPickReqPod> &p_reqs) {
	if (impl) impl->spatial_query.request_screen_picks(p_reqs);
}

void HFGBufferPipeline::request_raycasts(const std::vector<HFRaycastReqPod> &p_reqs) {
	if (impl) impl->spatial_query.request_raycasts(p_reqs);
}

void HFGBufferPipeline::request_surface_probes(const std::vector<HFSurfaceProbeReqPod> &p_reqs) {
	if (impl) impl->spatial_query.request_surface_probes(p_reqs);
}

void HFGBufferPipeline::request_capsule_moves(const std::vector<HFCapsuleMoveReqPod> &p_reqs) {
	if (impl) impl->spatial_query.request_capsule_moves(p_reqs);
}

void HFGBufferPipeline::request_area_coverage(const std::vector<HFAreaCoverageReqPod> &p_reqs) {
	if (impl) impl->spatial_query.request_area_coverage(p_reqs);
}

std::vector<HFScreenPickOutPod> HFGBufferPipeline::consume_screen_pick_results(uint64_t *r_seq) {
	return impl ? impl->spatial_query.consume_screen_pick_results(r_seq) : std::vector<HFScreenPickOutPod>{};
}

std::vector<HFRaycastOutPod> HFGBufferPipeline::consume_raycast_results(uint64_t *r_seq) {
	return impl ? impl->spatial_query.consume_raycast_results(r_seq) : std::vector<HFRaycastOutPod>{};
}

std::vector<HFSurfaceProbeOutPod> HFGBufferPipeline::consume_surface_probe_results(uint64_t *r_seq) {
	return impl ? impl->spatial_query.consume_surface_probe_results(r_seq) : std::vector<HFSurfaceProbeOutPod>{};
}

std::vector<HFCapsuleMoveOutPod> HFGBufferPipeline::consume_capsule_move_results(uint64_t *r_seq) {
	return impl ? impl->spatial_query.consume_capsule_move_results(r_seq) : std::vector<HFCapsuleMoveOutPod>{};
}

std::vector<HFAreaCoverageOutPod> HFGBufferPipeline::consume_area_coverage_results(uint64_t *r_seq) {
	return impl ? impl->spatial_query.consume_area_coverage_results(r_seq) : std::vector<HFAreaCoverageOutPod>{};
}

void HFGBufferPipeline::clear_spatial_queries() {
	if (impl) impl->spatial_query.clear_all();
}

HFSpatialQueryStatsPod HFGBufferPipeline::get_spatial_query_stats() const noexcept {
	return impl ? impl->spatial_query.get_stats() : HFSpatialQueryStatsPod{};
}

HFEntityPhysicalStatePod HFGBufferPipeline::readback_entity_physical_state(Stream &p_stream, uint32_t p_entity_id) {
	if (!impl) {
		return {};
	}
	return impl->deformation_system.readback_entity_physical_state(p_stream, p_entity_id);
}

void HFGBufferPipeline::refresh_deform_counters(Stream &p_stream) {
	if (impl) {
		impl->deformation_system.refresh_gpu_counters(p_stream);
	}
}

HFDeformationStatsPod HFGBufferPipeline::get_deformation_stats() const noexcept {
	return impl ? impl->deformation_system.get_stats() : HFDeformationStatsPod{};
}

HFSemanticBusStatsPod HFGBufferPipeline::get_semantic_bus_stats() const noexcept {
	return impl ? impl->semantic_bus.get_stats() : HFSemanticBusStatsPod{};
}

std::vector<HFRoiDiffResultPod> HFGBufferPipeline::measure_roi_frame_diff(
		Device &p_device,
		Stream &p_stream,
		Image<float> &p_output,
		const std::vector<HFRoiDiffBoxPod> &p_boxes,
		const std::vector<uint32_t> &p_entity_filters,
		bool p_reset_reference) {
	if (!impl || !impl->ready || !impl->gbuf0_entity) {
		return {};
	}
	return impl->post_process.measure_roi_frame_diff(p_device, p_stream, p_output, impl->gbuf0_entity, p_boxes, p_entity_filters, p_reset_reference);
}

HFHistogramReportPod HFGBufferPipeline::analyze_image_histogram(
		Stream &p_stream,
		Image<float> &p_output,
		float p_u0,
		float p_v0,
		float p_u1,
		float p_v1,
		uint32_t p_target_entity_id) {
	if (!impl || !impl->ready || !impl->gbuf0_entity) {
		return {};
	}
	return impl->post_process.analyze_histogram(p_stream, p_output, impl->gbuf0_entity, p_u0, p_v0, p_u1, p_v1, p_target_entity_id);
}

HFSurfaceSamplePod HFGBufferPipeline::sample_surface_state(
		Stream &p_stream,
		HFSceneManager &p_scene,
		Image<float> &p_output,
		float p_u,
		float p_v,
		const HFSpike2Params &p_params) {
	if (!impl || !impl->ready || !impl->gbuf0_depth) {
		return {};
	}
	HFSceneGpuView sv = p_scene.get_gpu_view();
	HFDeformGpuView dv = impl->deformation_system.get_gpu_view();
	HFSpike2Uniforms u = build_render_uniforms(p_params, impl->screen_w, impl->screen_h);
	return impl->lighting_atmo.sample_surface_uv(
			p_stream, sv, dv,
			impl->gbuf0_depth, impl->gbuf0_entity, impl->gbuf1_normal_curv,
			impl->gbuf2_local_pos, impl->gbuf2_mat_id, impl->gbuf3a_env_moist, impl->gbuf3b_coat_shelter,
			p_output, p_u, p_v, u);
}

HFPickResult HFGBufferPipeline::pick_screen_uv(
		Stream &p_stream,
		float p_u,
		float p_v,
		const HFSpike2Params &p_params) {
	HFPickResult r;
	if (!impl || !impl->ready || !impl->gbuf0_depth || impl->screen_w == 0u || impl->screen_h == 0u) {
		return r;
	}
	uint32_t tx = static_cast<uint32_t>(std::clamp(int(std::floor(p_u * float(impl->screen_w))), 0, int(impl->screen_w) - 1));
	uint32_t ty = static_cast<uint32_t>(std::clamp(int(std::floor(p_v * float(impl->screen_h))), 0, int(impl->screen_h) - 1));
	HFSpike2Uniforms u = build_render_uniforms(p_params, impl->screen_w, impl->screen_h);

	std::array<uint32_t, 16u> host_pick = {};
	p_stream
			<< (*impl->sh_pick_pixel)(
					   impl->gbuf0_depth,
					   impl->gbuf0_entity,
					   impl->gbuf1_normal_curv,
					   impl->gbuf2_mat_id,
					   impl->pick_out_buf,
					   tx,
					   ty,
					   u)
					   .dispatch(1u)
			<< impl->pick_out_buf.copy_to(host_pick.data())
			<< synchronize();

	r.hit = (host_pick[0] != 0u);
	r.depth = bits_to_float(host_pick[1]);
	r.px = bits_to_float(host_pick[2]);
	r.py = bits_to_float(host_pick[3]);
	r.pz = bits_to_float(host_pick[4]);
	r.nx = bits_to_float(host_pick[5]);
	r.ny = bits_to_float(host_pick[6]);
	r.nz = bits_to_float(host_pick[7]);
	uint32_t mat_p = host_pick[8];
	uint32_t ent = host_pick[9];
	r.mat_id = mat_p & 0xFFu;
	r.cascade_id = (mat_p >> 16u) & 3u;
	r.entity_id = ent & 0xFFFFFu;
	r.part_id = (ent >> 20u) & 0xFFFu;
	return r;
}

HFSeamContinuityReport HFGBufferPipeline::probe_seam_continuity(
		Stream &p_stream,
		const HFSpike2Params &p_params) {
	HFSeamContinuityReport rep;
	if (!impl || !impl->ready || !impl->gbuf0_depth || impl->screen_w == 0u || impl->screen_h == 0u) {
		return rep;
	}
	HFSpike2Uniforms u = build_render_uniforms(p_params, impl->screen_w, impl->screen_h);
	std::array<uint32_t, 64u> zeros = {};
	std::array<uint32_t, 64u> out = {};
	p_stream
			<< impl->seam_stats_buf.copy_from(zeros.data())
			<< (*impl->sh_probe_seams)(
					   impl->gbuf0_depth,
					   impl->gbuf1_normal_curv,
					   impl->gbuf2_local_pos,
					   impl->gbuf2_mat_id,
					   impl->seam_stats_buf,
					   u)
					   .dispatch(impl->screen_w, impl->screen_h)
			<< impl->seam_stats_buf.copy_to(out.data())
			<< synchronize();

	rep.brick_boundary_pairs = out[0];
	rep.brick_seam_violations = out[1];
	rep.brick_max_normal_angle_deg = float(out[2]) * 0.001f;
	rep.cascade_boundary_pairs = out[3];
	rep.cascade_hole_count = out[4];
	rep.cascade_max_normal_angle_deg = float(out[5]) * 0.001f;
	rep.cascade_max_depth_jump_m = float(out[6]) * 0.001f;

	// Compute p95 brick boundary normal angle from 32-bin histogram
	if (rep.brick_boundary_pairs > 0u) {
		uint64_t target = (uint64_t(rep.brick_boundary_pairs) * 95ull + 99ull) / 100ull;
		uint64_t acc = 0u;
		for (uint32_t b = 0u; b < 32u; ++b) {
			acc += out[16u + b];
			if (acc >= target) {
				rep.brick_p95_normal_angle_deg = float(b) + 0.5f;
				break;
			}
		}
	}
	return rep;
}

HFSilhouetteAnalysisResult HFGBufferPipeline::analyze_silhouette_metrics(
		Stream &p_stream,
		uint32_t p_body_entity_id,
		uint32_t p_hat_entity_id) {
	HFSilhouetteAnalysisResult r;
	if (!impl || !impl->ready || !impl->gbuf0_entity || impl->screen_w == 0u || impl->screen_h == 0u) {
		return r;
	}
	std::array<uint32_t, 16u> init_s = {};
	init_s[2] = 0xFFFFFFFFu;
	init_s[3] = 0xFFFFFFFFu;
	std::array<uint32_t, 16u> out_s = {};
	std::vector<uint32_t> mask_u32(4096u, 0u);

	p_stream
			<< impl->sil_stats_buf.copy_from(init_s.data())
			<< (*impl->sh_sil_bounds)(impl->gbuf0_entity, impl->sil_stats_buf, p_body_entity_id, p_hat_entity_id)
					   .dispatch(impl->screen_w, impl->screen_h)
			<< (*impl->sh_sil_raster64)(
					   impl->gbuf0_entity,
					   impl->sil_stats_buf,
					   impl->sil_mask64_buf,
					   p_body_entity_id,
					   p_hat_entity_id,
					   impl->screen_w,
					   impl->screen_h)
					   .dispatch(64u, 64u)
			<< impl->sil_stats_buf.copy_to(out_s.data())
			<< impl->sil_mask64_buf.copy_to(mask_u32.data())
			<< synchronize();

	r.body_pixels = out_s[0];
	r.hat_pixels = out_s[1];
	r.total_pixels = r.body_pixels + r.hat_pixels;
	r.hat_area_ratio = (r.total_pixels > 0u) ? (float(r.hat_pixels) / float(r.total_pixels)) : 0.0f;
	if (out_s[2] <= out_s[4] && out_s[3] <= out_s[5]) {
		r.bbox_min_x = out_s[2];
		r.bbox_min_y = out_s[3];
		r.bbox_max_x = out_s[4];
		r.bbox_max_y = out_s[5];
	}
	for (size_t i = 0; i < 4096u; ++i) {
		r.mask_64x64[i] = static_cast<uint8_t>(mask_u32[i] & 0xFFu);
	}
	return r;
}

uint32_t HFGBufferPipeline::get_vram_gbuffer_mb() const noexcept {
	return impl ? impl->vram_gbuffer_mb() : 0u;
}

double HFGBufferPipeline::get_compile_ms() const noexcept {
	return impl ? impl->compile_ms : 0.0;
}

bool HFGBufferPipeline::is_ready() const noexcept {
	return impl && impl->ready;
}

void HFGBufferPipeline::release() noexcept {
	if (!impl) {
		return;
	}
	impl->lighting_atmo.release();
	impl->post_process.release();
	impl->deformation_system.release();
	impl->semantic_bus.clear_all();
	impl->spatial_query.release();

	impl->sh_visibility.reset();
	impl->sh_visibility_pt_brick.reset();
	impl->sh_visibility_pt_analytic.reset();
	impl->sh_visibility_pt_hybrid.reset();
	impl->sh_pick_pixel.reset();
	impl->sh_probe_seams.reset();
	impl->sh_sil_bounds.reset();
	impl->sh_sil_raster64.reset();

	impl->gbuf0_depth = {};
	impl->gbuf0_entity = {};
	impl->gbuf1_normal_curv = {};
	impl->gbuf2_local_pos = {};
	impl->gbuf2_mat_id = {};
	impl->gbuf3a_env_moist = {};
	impl->gbuf3b_coat_shelter = {};
	impl->gbuf_pt_overlay = {};
	impl->gbuf_surf_uv = {};
	impl->lit_hdr = {};
	impl->lit_hdr_atmo = {};
	impl->pick_out_buf = {};
	impl->seam_stats_buf = {};
	impl->sil_stats_buf = {};
	impl->sil_mask64_buf = {};
	impl->vis_counters_buf = {};

	impl->screen_w = 0u;
	impl->screen_h = 0u;
	impl->ready = false;
}

#else

struct HFGBufferPipeline::Impl {};
HFGBufferPipeline::HFGBufferPipeline() = default;
HFGBufferPipeline::~HFGBufferPipeline() = default;
bool HFGBufferPipeline::initialize(luisa::compute::Device &, double *) { return false; }
bool HFGBufferPipeline::ensure_screen_targets(luisa::compute::Device &, uint32_t, uint32_t) { return false; }
void HFGBufferPipeline::release() noexcept {}
bool HFGBufferPipeline::is_ready() const noexcept { return false; }
void HFGBufferPipeline::dispatch_frame(luisa::compute::Stream &, HFSparseVoxelField &, HFSceneManager &, luisa::compute::Image<float> &, uint32_t, uint32_t, const hf::HFSpike2Params &, uint64_t, const HFS2MarkerHooks *, bool) {}
void HFGBufferPipeline::set_material_desc(uint32_t, const hf::HFMaterialDescPod &) {}
void HFGBufferPipeline::reset_materials() {}
void HFGBufferPipeline::set_craft_tint(uint32_t, const hf::HFCraftTintDescPod &) {}
void HFGBufferPipeline::reset_craft_tints() {}
void HFGBufferPipeline::set_vfx_arcs(const std::vector<hf::HFVfxArcPod> &) {}
void HFGBufferPipeline::clear_vfx_arcs() {}
void HFGBufferPipeline::set_lights(const std::vector<hf::HFLightDescPod> &) {}
void HFGBufferPipeline::set_env_volumes(const std::vector<hf::HFLocalEnvVolumePod> &) {}
void HFGBufferPipeline::set_global_env_state(const hf::HFGlobalEnvStatePod &) {}
void HFGBufferPipeline::set_atmosphere_preset(uint32_t, float) {}
void HFGBufferPipeline::set_atmosphere_params(const hf::HFAtmosphereParamsPod &) {}
void HFGBufferPipeline::set_post_params(const hf::HFPostParamsPod &, bool) {}
void HFGBufferPipeline::clear_post_override() {}
void HFGBufferPipeline::set_lookdev_overrides(const hf::HFLookDevOverridePod &) {}
void HFGBufferPipeline::set_weather_rt_texture(luisa::compute::Device &, luisa::compute::Stream &, const std::vector<uint8_t> &, uint32_t, uint32_t, const hf::HFWeatherRtParamsPod &) {}
void HFGBufferPipeline::clear_weather_rt_texture() {}
void HFGBufferPipeline::set_ceramic_ibl_textures(luisa::compute::Device &, luisa::compute::Stream &, const std::vector<uint8_t> &, uint32_t, uint32_t, const std::vector<uint8_t> &, uint32_t, uint32_t, const std::vector<uint8_t> &, uint32_t, uint32_t, const hf::HFCeramicIblParamsPod &) {}
void HFGBufferPipeline::clear_ceramic_ibl_textures() {}
hf::HFVisAnatomyStatsPod HFGBufferPipeline::get_vis_anatomy_stats(luisa::compute::Stream &) { return {}; }
void HFGBufferPipeline::set_entity_pose_params(uint32_t, const hf::HFEntityPoseParamsPod &) {}
void HFGBufferPipeline::emit_semantic_event(const hf::HFSemanticEventPod &) {}
void HFGBufferPipeline::set_semantic_presets(const hf::HFSemanticPresetConfigPod &) {}
uint32_t HFGBufferPipeline::spawn_debris_burst(const hf::HFDebrisSpawnRequestPod &) { return 0u; }
void HFGBufferPipeline::clear_debris() {}
void HFGBufferPipeline::clear_deformation_and_semantics() {}
hf::HFEntityPhysicalStatePod HFGBufferPipeline::readback_entity_physical_state(luisa::compute::Stream &, uint32_t) { return {}; }
void HFGBufferPipeline::refresh_deform_counters(luisa::compute::Stream &) {}
hf::HFDeformationStatsPod HFGBufferPipeline::get_deformation_stats() const noexcept { return {}; }
hf::HFSemanticBusStatsPod HFGBufferPipeline::get_semantic_bus_stats() const noexcept { return {}; }
std::vector<hf::HFRoiDiffResultPod> HFGBufferPipeline::measure_roi_frame_diff(luisa::compute::Device &, luisa::compute::Stream &, luisa::compute::Image<float> &, const std::vector<hf::HFRoiDiffBoxPod> &, const std::vector<uint32_t> &, bool) { return {}; }
void HFGBufferPipeline::set_sim_time_scale(float) {}
float HFGBufferPipeline::get_sim_time_scale() const noexcept { return 1.0f; }
void HFGBufferPipeline::request_screen_picks(const std::vector<hf::HFScreenPickReqPod> &) {}
void HFGBufferPipeline::request_raycasts(const std::vector<hf::HFRaycastReqPod> &) {}
void HFGBufferPipeline::request_surface_probes(const std::vector<hf::HFSurfaceProbeReqPod> &) {}
void HFGBufferPipeline::request_capsule_moves(const std::vector<hf::HFCapsuleMoveReqPod> &) {}
void HFGBufferPipeline::request_area_coverage(const std::vector<hf::HFAreaCoverageReqPod> &) {}
std::vector<hf::HFScreenPickOutPod> HFGBufferPipeline::consume_screen_pick_results(uint64_t *r_seq) { if (r_seq) *r_seq = 0u; return {}; }
std::vector<hf::HFRaycastOutPod> HFGBufferPipeline::consume_raycast_results(uint64_t *r_seq) { if (r_seq) *r_seq = 0u; return {}; }
std::vector<hf::HFSurfaceProbeOutPod> HFGBufferPipeline::consume_surface_probe_results(uint64_t *r_seq) { if (r_seq) *r_seq = 0u; return {}; }
std::vector<hf::HFCapsuleMoveOutPod> HFGBufferPipeline::consume_capsule_move_results(uint64_t *r_seq) { if (r_seq) *r_seq = 0u; return {}; }
std::vector<hf::HFAreaCoverageOutPod> HFGBufferPipeline::consume_area_coverage_results(uint64_t *r_seq) { if (r_seq) *r_seq = 0u; return {}; }
void HFGBufferPipeline::clear_spatial_queries() {}
hf::HFSpatialQueryStatsPod HFGBufferPipeline::get_spatial_query_stats() const noexcept { return {}; }
hf::HFPickResult HFGBufferPipeline::pick_screen_uv(luisa::compute::Stream &, float, float, const hf::HFSpike2Params &) { return {}; }
hf::HFSeamContinuityReport HFGBufferPipeline::probe_seam_continuity(luisa::compute::Stream &, const hf::HFSpike2Params &) { return {}; }
hf::HFSilhouetteAnalysisResult HFGBufferPipeline::analyze_silhouette_metrics(luisa::compute::Stream &, uint32_t, uint32_t) { return {}; }
hf::HFHistogramReportPod HFGBufferPipeline::analyze_image_histogram(luisa::compute::Stream &, luisa::compute::Image<float> &, float, float, float, float, uint32_t) { return {}; }
hf::HFSurfaceSamplePod HFGBufferPipeline::sample_surface_state(luisa::compute::Stream &, HFSceneManager &, luisa::compute::Image<float> &, float, float, const hf::HFSpike2Params &) { return {}; }
uint32_t HFGBufferPipeline::get_vram_gbuffer_mb() const noexcept { return 0u; }
double HFGBufferPipeline::get_compile_ms() const noexcept { return 0.0; }

#endif // HF_LUISA_RENDERER_ENABLED
