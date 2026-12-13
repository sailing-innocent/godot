#include "hf_gbuffer_pipeline.h"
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
	const float dist = std::clamp(p_params.camera_dist, 2.0f, 135.0f);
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
	u.cam_ro_focal = make_float4(rox, roy, roz, 1.85f);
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
	Image<float> lit_hdr;               // HALF4  (RGBA16F)    : Pass 2 linear HDR lighting + AO in alpha

	Buffer<uint> pick_out_buf;          // 16 uints for 1-pixel screen pick
	Buffer<uint> seam_stats_buf;        // 64 uints for G-Buffer continuity probe
	Buffer<uint> sil_stats_buf;         // 16 uints for ART-BENCH-02 silhouette area & tight bbox
	Buffer<uint> sil_mask64_buf;        // 4096 uints for 64x64 normalized silhouette mask

	uint32_t screen_w = 0u;
	uint32_t screen_h = 0u;
	double compile_ms = 0.0;
	bool ready = false;

	// Pass 1 · SparseVoxelVisibility (3-Cascade WorldBrickField + 16x16 Tiled Dynamic SDF/LocalBrick -> Unified G-Buffer)
	std::optional<Shader2D<
			Volume<float>, Volume<float>, Volume<float>,
			Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>,
			Buffer<HFGpuSdfOp>, Buffer<HFGpuBlueprintDesc>, Buffer<HFGpuDynamicInstance>,
			Buffer<uint>, Buffer<uint>, Volume<float>, Volume<float>,
			Image<float>, Image<uint>, Image<float>, Image<float>, Image<uint>, Image<float>, Image<float>,
			HFSpike2Uniforms>>
			sh_visibility;

	// Pass 2 · BaseShadingAndShadow (Multi-Cascade + Tiled Dynamic Soft Shadow + 5-Step Cone AO + 12-Mat Shading -> lit_hdr)
	std::optional<Shader2D<
			Volume<float>, Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<uint>,
			Buffer<HFGpuSdfOp>, Buffer<HFGpuBlueprintDesc>, Buffer<HFGpuDynamicInstance>,
			Buffer<uint>, Buffer<uint>, Volume<float>, Volume<float>,
			Image<float>, Image<float>, Image<float>, Image<uint>, Image<float>, Image<float>,
			Image<float>, HFSpike2Uniforms>>
			sh_base_shading;

	// Pass 3 · DebugOverlayAndPresent (Lit/Normals/BrickHeatmap/RaySteps/CascadeLOD/EnvChannels/CurvAO/Silhouette/EntityID/Sil64)
	std::optional<Shader2D<
			Image<float>, Image<float>, Image<uint>, Image<float>, Image<float>, Image<uint>, Image<float>, Image<float>,
			Image<float>, HFSpike2Uniforms>>
			sh_debug_present;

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
		// gbuf0(4+4) + gbuf1(8) + gbuf2(8+4) + gbuf3a(4) + gbuf3b(4) + lit_hdr(8) = 44 B/px
		const uint64_t bytes = px * 44ull;
		return static_cast<uint32_t>((bytes + (1024ull * 1024ull - 1ull)) / (1024ull * 1024ull));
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

	Callable hash33 = [](Float3 p) noexcept {
		Float3 q = fract(p * make_float3(0.1031f, 0.1030f, 0.0973f));
		q += dot(q, q.yxz() + 33.33f);
		return fract((q.xxy() + q.yxx()) * q.zyx());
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
	// Pass 1 · SparseVoxelVisibility (WorldBrickField + 16x16 Tiled Dynamic SDF) -> Unified 7-Target G-Buffer
	// ========================================================================
	Callable eval_ir_vis = dsl_ir::make_eval_sdf_ir_callable();
	Callable sample_lbrick_vis = dsl_ir::make_sample_local_brick_callable();

	Kernel2D k_visibility_3cascade = [&](VolumeFloat sdf_tex,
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
											 ImageFloat out_depth,
											 ImageUInt out_entity,
											 ImageFloat out_normal_curv,
											 ImageFloat out_local_pos,
											 ImageUInt out_mat_id,
											 ImageFloat out_gbuf3a,
											 ImageFloat out_gbuf3b,
											 Var<HFSpike2Uniforms> u) noexcept {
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

		// ---- Spike 3: 16x16 Tiled Dynamic SDF & Object-Local Brick Intersection ----
		Bool dyn_hit = def(false);
		Float t_best = def(ite(hit, t_hit, t_max));
		UInt best_inst_idx = def(0u);
		Float3 best_local_p = def(make_float3(0.0f));
		Float best_dyn_mat = def(float(HF_AMAT_LIVE_CLAY));

		UInt dyn_total_cnt = u.mark_offsets_cnt.z;
		$if (dyn_total_cnt > 0u) {
			UInt tile_x = max(u.mark_offsets_cnt.x, 1u);
			UInt tile_y = max(u.mark_offsets_cnt.y, 1u);
			UInt tx = min(px.x >> 4u, tile_x - 1u);
			UInt ty = min(px.y >> 4u, tile_y - 1u);
			UInt t_idx = ty * tile_x + tx;
			UInt t_cnt = min(tile_counts.read(t_idx), kMaxInstancesPerTile);

			$for (li, t_cnt) {
				UInt idx = tile_lists.read(t_idx * kMaxInstancesPerTile + li);
				Var<HFGpuDynamicInstance> inst = scene_insts.read(idx);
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
					Float smin_k = inst.fwd_row1.w;
					Float pad_loc = smin_k * inst.fwd_row2.w + 0.015f;
					Float2 l_iv = ray_aabb(l_ro, 1.0f / safe_lrd, bp_min - pad_loc, bp_max + pad_loc);
					Float ta = max(wt0, l_iv.x);
					Float tb = min(wt1, l_iv.y);

					$if (ta < tb) {
						UInt brick_slot = bp.brick_meta.x;
						UInt op_off = as<uint>(bp.bmin_op_off.w);
						UInt op_cnt = as<uint>(bp.bmax_op_cnt.w);

						Float t_cur = def(ta);
						$for (m_step, 48u) {
							Float3 lp = l_ro + l_rd_raw * t_cur;
							Float2 ir = def(make_float2(1e4f, float(HF_AMAT_LIVE_CLAY)));
							$if (brick_slot != 0xFFFFFFFFu) {
								ir = sample_lbrick_vis(lp, bp_min, bp_max, brick_slot, local_brick_sdf, local_brick_mat);
							}
							$else {
								ir = eval_ir_vis(lp, scene_ops, op_off, op_cnt);
							};
							Float d_w = ir.x * scale_u;
							$if (smin_k > 1e-4f & abs(d_w) < smin_k * 1.45f) {
								Float3 wp = ro + rd * t_cur;
								Float2 wd = sample_world_sdf_3c(wp, 0u, sdf_tex, ind_grid, u);
								$if (wd.y > 0.5f) {
									Float h_s = clamp(0.5f + 0.5f * (wd.x - d_w) / smin_k, 0.0f, 1.0f);
									d_w = lerp(wd.x, d_w, h_s) - smin_k * h_s * (1.0f - h_s);
								};
							};
							total_steps += 1u;
							Float eps = max(0.0016f, t_cur * pixel_cone * 0.75f);
							$if (d_w < eps) {
								Float t_snap = clamp(t_cur + clamp(d_w, -0.02f, 0.01f), ta, tb);
								dyn_hit = true;
								t_best = t_snap;
								best_inst_idx = idx;
								best_local_p = l_ro + l_rd_raw * t_snap;
								best_dyn_mat = ir.y;
								$break;
							};
							t_cur += max(d_w * 0.90f, eps * 0.85f);
							$if (t_cur > tb) {
								$break;
							};
						};
					};
				};
			};
		};

		Float steps_norm = clamp(cast<float>(total_steps) / 96.0f, 0.0f, 1.0f);

		$if (dyn_hit) {
			Var<HFGpuDynamicInstance> inst = scene_insts.read(best_inst_idx);
			Var<HFGpuBlueprintDesc> bp = scene_bps.read(inst.ids_meta.y);
			UInt brick_slot = bp.brick_meta.x;
			UInt op_off = as<uint>(bp.bmin_op_off.w);
			UInt op_cnt = as<uint>(bp.bmax_op_cnt.w);
			Float3 bp_min = bp.bmin_op_off.xyz();
			Float3 bp_max = bp.bmax_op_cnt.xyz();
			Float scale_u = inst.fwd_row0.w;
			Float inv_scale = inst.fwd_row2.w;
			Float smin_k = inst.fwd_row1.w;

			Float e_loc = max(0.0022f, t_best * pixel_cone * 0.72f * inv_scale);
			$if (brick_slot != 0xFFFFFFFFu) {
				Float3 ext = max(bp_max - bp_min, make_float3(0.05f));
				e_loc = max(e_loc, max(ext.x, max(ext.y, ext.z)) * (0.55f / float(kLocalBrickDim)));
			};

			auto eval_dyn_d = [&](Float3 q_loc) {
				Float2 r = def(make_float2(1e4f, 0.0f));
				$if (brick_slot != 0xFFFFFFFFu) {
					r = sample_lbrick_vis(q_loc, bp_min, bp_max, brick_slot, local_brick_sdf, local_brick_mat);
				}
				$else {
					r = eval_ir_vis(q_loc, scene_ops, op_off, op_cnt);
				};
				Float dw = r.x * scale_u;
				$if (smin_k > 1e-4f) {
					Float3 wp_off = make_float3(
							dot(inst.fwd_row0.xyz(), q_loc - best_local_p),
							dot(inst.fwd_row1.xyz(), q_loc - best_local_p),
							dot(inst.fwd_row2.xyz(), q_loc - best_local_p)) * scale_u + (ro + rd * t_best);
					Float2 wd = sample_world_sdf_3c(wp_off, 0u, sdf_tex, ind_grid, u);
					$if (wd.y > 0.5f) {
						Float h_s = clamp(0.5f + 0.5f * (wd.x - dw) / smin_k, 0.0f, 1.0f);
						dw = lerp(wd.x, dw, h_s) - smin_k * h_s * (1.0f - h_s);
					};
				};
				return dw;
			};

			Float3 k0 = make_float3(1.0f, -1.0f, -1.0f);
			Float3 k1 = make_float3(-1.0f, -1.0f, 1.0f);
			Float3 k2 = make_float3(-1.0f, 1.0f, -1.0f);
			Float3 k3 = make_float3(1.0f, 1.0f, 1.0f);
			Float d0 = eval_dyn_d(best_local_p + k0 * e_loc);
			Float d1 = eval_dyn_d(best_local_p + k1 * e_loc);
			Float d2 = eval_dyn_d(best_local_p + k2 * e_loc);
			Float d3 = eval_dyn_d(best_local_p + k3 * e_loc);
			Float dc = eval_dyn_d(best_local_p);

			Float3 g_loc = k0 * d0 + k1 * d1 + k2 * d2 + k3 * d3;
			Float gl = length(g_loc);
			Float3 n_loc = ite(gl > 1e-6f, g_loc / gl, make_float3(0.0f, 1.0f, 0.0f));
			Float3 nor_w = normalize(make_float3(
					dot(inst.fwd_row0.xyz(), n_loc),
					dot(inst.fwd_row1.xyz(), n_loc),
					dot(inst.fwd_row2.xyz(), n_loc)));
			Float lap = ((d0 + d1 + d2 + d3) * 0.25f - dc) / max(e_loc * scale_u, 1e-4f);
			Float curv = clamp(0.5f - lap * 1.8f, 0.0f, 1.0f);

			UInt mat_ov_enc = (inst.ids_meta.z >> 12u) & 0xFFu;
			UInt mat_id = ite(mat_ov_enc > 0u, mat_ov_enc - 1u, cast<uint>(floor(best_dyn_mat + 0.5f)));
			UInt part_id = inst.ids_meta.z & 0xFFFu;
			UInt entity_id = inst.ids_meta.x & 0xFFFFFu;
			UInt packed_entity = entity_id | (part_id << 20u);

			Bool is_dense = (mat_id == uint(HF_AMAT_PORCELAIN)) | (mat_id == uint(HF_AMAT_IRON_BRASS)) |
					(mat_id == uint(HF_AMAT_GLOSS_LACQUER)) | (mat_id == uint(HF_AMAT_BOTANICAL_GLAZE)) |
					(mat_id == uint(HF_AMAT_PRIMER_WHITE)) | (mat_id == uint(HF_AMAT_EMISSIVE_LAMP));
			UInt porous = ite(is_dense, 0u, 1u);
			UInt flags = 8u; // bit 3 = dynamic entity (tells Pass 2 local_pos is object-local!)
			UInt packed_mat = (mat_id & 0xFFu) | ((porous & 0xFFu) << 8u) | (0u << 16u) | (0u << 20u) | ((flags & 0xFu) << 28u);
			Float emissive_acc = ite(mat_id == uint(HF_AMAT_EMISSIVE_LAMP), 0.92f, 0.0f);

			out_depth.write(px, make_float4(t_best, 0.0f, 0.0f, 0.0f));
			out_entity.write(px, make_uint4(packed_entity, 0u, 0u, 0u));
			out_normal_curv.write(px, make_float4(nor_w, curv));
			out_local_pos.write(px, make_float4(best_local_p, steps_norm));
			out_mat_id.write(px, make_uint4(packed_mat, 0u, 0u, 0u));
			out_gbuf3a.write(px, make_float4(0.06f, 0.50f, 0.0f, 0.0f));
			out_gbuf3b.write(px, make_float4(0.0f, 1.0f, 0.0f, emissive_acc));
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
			UInt packed_mat = (mat_id & 0xFFu) | ((porous & 0xFFu) << 8u) | ((hit_c & 0xFu) << 16u) | ((palette_idx & 0xFFu) << 20u) | ((flags & 0xFu) << 28u);
			// Static world entity_id = 0, part_or_socket_id = mat_id (Spike 3 writes entity_id > 0 for dynamic instances).
			UInt packed_entity = (mat_id & 0xFFFu) << 20u;

			Float wetness = attr_a_lin.y;
			Float snow_frost = attr_a_lin.z;
			Float paint_cover = attr_a_lin.w;
			Float thermal = attr_b_lin.x;
			Float dry_scorch = attr_b_lin.y;
			Float shelter = ite((flags & kFlagSheltered) != 0u, 1.0f, 0.0f);
			Float emissive_acc = smoothstep(0.76f, 1.0f, thermal);

			out_depth.write(px, make_float4(t_hit, 0.0f, 0.0f, 0.0f));
			out_entity.write(px, make_uint4(packed_entity, 0u, 0u, 0u));
			out_normal_curv.write(px, nc);
			out_local_pos.write(px, make_float4(pos, steps_norm));
			out_mat_id.write(px, make_uint4(packed_mat, 0u, 0u, 0u));
			out_gbuf3a.write(px, make_float4(wetness, thermal, snow_frost, dry_scorch));
			out_gbuf3b.write(px, make_float4(paint_cover, 1.0f, shelter, emissive_acc));
		}
		$else {
			out_depth.write(px, make_float4(-1.0f, 0.0f, 0.0f, 0.0f));
			out_entity.write(px, make_uint4(0u, 0u, 0u, 0u));
			out_normal_curv.write(px, make_float4(0.0f, 1.0f, 0.0f, 0.0f));
			out_local_pos.write(px, make_float4(0.0f, 0.0f, 0.0f, steps_norm));
			out_mat_id.write(px, make_uint4(0u, 0u, 0u, 0u));
			out_gbuf3a.write(px, make_float4(0.0f, 0.5f, 0.0f, 0.0f));
			out_gbuf3b.write(px, make_float4(0.0f, 0.0f, 0.0f, 0.0f));
		};
	};

	// ========================================================================
	// Pass 2 · BaseShadingAndShadow (Multi-Cascade Soft Shadow + 5-Step Cone AO)
	// ========================================================================

	Callable sparse_soft_shadow_3c = [&](Float3 ro, Float3 rd, UInt start_c,
											 VolumeFloat sdf_tex, BufferUInt ind_grid,
											 BufferUInt top_lo, BufferUInt top_hi, BufferUInt top_dist,
											 Var<HFSpike2Uniforms> u) noexcept {
		Float res = def(1.0f);
		Float vs0 = cascade_origin_vs(start_c, u).w;
		Float t = def(vs0 * 2.4f);
		Float max_t = 68.0f;

		$for (step, 24u) {
			Float3 pos = ro + rd * t;
			// Automatically promote shadow ray to coarser cascade at distance for huge 160m shadow speed!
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
			// If outside C0/C1, fall back to C2!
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
					t += bw * 0.65f;
				}
				$else {
					UInt b_idx = cascade_brick_offset(c) + ub.x + ub.z * gdims.x + ub.y * (gdims.x * gdims.z);
					UInt ind = ind_grid.read(b_idx);
					$if ((ind & kIndAllocatedBit) != 0u) {
						Float h = sample_slot_sdf(pos, c, ub, ind & kIndSlotMask, sdf_tex, u);
						res = min(res, 7.0f * h / max(t, 1e-3f));
						t += clamp(h, vs * 1.1f, bw * 0.9f);
					}
					$elif ((ind & kIndEmptyInside) != 0u) {
						res = 0.0f;
						$break;
					}
					$else {
						t += bw * 0.55f;
					};
				};
			};
			$if (res < 0.02f | t > max_t) {
				$break;
			};
		};
		return clamp(res, 0.0f, 1.0f);
	};

	Callable sparse_cone_ao_3c = [&](Float3 pos, Float3 nor, UInt hit_c,
										 VolumeFloat sdf_tex, BufferUInt ind_grid,
										 Var<HFSpike2Uniforms> u) noexcept {
		// World-space consistent 5-step multi-cascade Cone AO (eliminates C0/C1 brightness steps & brick contours!):
		// Each world radius h picks the finest cascade whose unclamped narrow band (>= 4.5*vs) safely covers h.
		Float occ = def(0.0f);
		Float sca = def(1.0f);
		$for (i, 5u) {
			Float h = ite(i == 0u, 0.10f, ite(i == 1u, 0.24f, ite(i == 2u, 0.48f, ite(i == 3u, 0.95f, 1.85f))));
			UInt req_c = ite(h <= 0.13f, 0u, ite(h <= 0.52f, 1u, 2u));
			UInt sample_c = max(hit_c, req_c);
			Float2 sd = sample_world_sdf_3c(pos + nor * h, sample_c, sdf_tex, ind_grid, u);
			Float d = ite(sd.y > 0.5f, sd.x, ite(sd.y < -0.5f, -h, h));
			occ += max(h * 0.94f - d, 0.0f) * sca / max(h, 1e-4f);
			sca *= 0.62f;
		};
		return clamp(1.0f - 0.62f * occ, 0.16f, 1.0f);
	};

	Callable eval_ir_sha = dsl_ir::make_eval_sdf_ir_callable();
	Callable sample_lbrick_sha = dsl_ir::make_sample_local_brick_callable();

	Kernel2D k_base_shading_shadow = [&](VolumeFloat sdf_tex,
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
											 ImageFloat in_depth,
											 ImageFloat in_normal_curv,
											 ImageFloat in_local_pos,
											 ImageUInt in_mat_id,
											 ImageFloat in_gbuf3a,
											 ImageFloat in_gbuf3b,
											 ImageFloat out_lit_hdr,
											 Var<HFSpike2Uniforms> u) noexcept {
		set_block_size(16u, 16u, 1u);
		UInt2 px = dispatch_id().xy();
		UInt2 res = dispatch_size().xy();
		Float2 f_res = make_float2(res);
		Float2 uv = (make_float2(px) + 0.5f) / f_res;
		Float2 ndc = make_float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
		ndc.x *= u.cam_right_aspect.w;

		Float3 ro = u.cam_ro_focal.xyz();
		Float3 rd = normalize(ndc.x * u.cam_right_aspect.xyz() + ndc.y * u.cam_up_tmax.xyz() + u.cam_ro_focal.w * u.cam_fwd_time.xyz());

		Float t_hit = in_depth.read(px).x;
		UInt scene_var = u.view_screen.w;
		Float sky_t = clamp(uv.y, 0.0f, 1.0f);
		Float3 bg = def(make_float3(0.0f));
		$if (scene_var == 1u) {
			// ART-BENCH-02 clean warm kiln-atelier studio backdrop
			bg = lerp(make_float3(0.46f, 0.45f, 0.43f), make_float3(0.28f, 0.27f, 0.26f), sky_t);
		}
		$else {
			// Act-1 dusk wasteland sky gradient
			Float3 sky_top = make_float3(0.11f, 0.14f, 0.21f);
			Float3 sky_mid = make_float3(0.32f, 0.24f, 0.19f);
			Float3 sky_bot = make_float3(0.15f, 0.13f, 0.12f);
			bg = lerp(lerp(sky_top, sky_mid, smoothstep(0.0f, 0.55f, sky_t)), sky_bot, smoothstep(0.55f, 1.0f, sky_t));
		};

		$if (t_hit <= 0.0f) {
			out_lit_hdr.write(px, make_float4(bg, 1.0f));
			$return();
		};

		Float3 pos = ro + rd * t_hit;
		Float4 nc = in_normal_curv.read(px);
		Float3 nor = normalize(nc.xyz());
		Float curv = nc.w;
		Float3 local_p = in_local_pos.read(px).xyz();

		UInt packed_mat = in_mat_id.read(px).x;
		UInt mat_id = packed_mat & 0xFFu;
		UInt porous = (packed_mat >> 8u) & 0xFFu;
		UInt hit_c = (packed_mat >> 16u) & 0xFu;
		UInt palette_idx = (packed_mat >> 20u) & 0xFFu;
		UInt mat_flags = (packed_mat >> 28u) & 0xFu;
		Bool is_dyn = (mat_flags & 8u) != 0u;

		Float4 env_a = in_gbuf3a.read(px); // wetness, thermal, snow_frost, dry_crack_scorch
		Float4 env_b = in_gbuf3b.read(px); // paint_cover, shell_integrity, shelter, emissive_acc
		Float wetness = env_a.x;
		Float thermal = env_a.y;
		Float snow_frost = env_a.z;
		Float dry_scorch = env_a.w;
		Float paint_cover = env_b.x;
		Float emissive_acc = env_b.w;

		// Unified 12-Material Archetype Palette (Spike 2 World + Spike 3 Pure-Code DSL Assets)
		Float3 base_col = def(make_float3(0.34f, 0.27f, 0.22f)); // 0: Wasteland earth
		Float rough = def(0.86f);
		Float spec_str = def(0.08f);
		$if (mat_id == uint(HF_AMAT_LIVE_CLAY)) {
			base_col = make_float3(0.56f, 0.37f, 0.25f);
			rough = 0.78f;
		}
		$elif (mat_id == uint(HF_AMAT_PORCELAIN)) {
			base_col = make_float3(0.79f, 0.80f, 0.78f);
			rough = 0.24f;
			spec_str = 0.48f;
		}
		$elif (mat_id == uint(HF_AMAT_KILN_BRICK)) {
			base_col = make_float3(0.46f, 0.21f, 0.16f);
			rough = 0.84f;
		}
		$elif (mat_id == uint(HF_AMAT_IRON_BRASS)) {
			base_col = ite(is_dyn, make_float3(0.50f, 0.39f, 0.22f), make_float3(0.24f, 0.22f, 0.23f));
			rough = ite(is_dyn, 0.34f, 0.42f);
			spec_str = 0.58f;
		}
		$elif (mat_id == uint(HF_AMAT_FACTORY_STONE)) {
			base_col = make_float3(0.26f, 0.24f, 0.25f);
			rough = 0.88f;
		}
		$elif (mat_id == uint(HF_AMAT_KINTSUGI_CLAY)) {
			// Hearth God kintsugi: aged terracotta clay with subtle procedural gold lacquer crack seams!
			Float seam = abs(sin(local_p.x * 13.5f + sin(local_p.y * 8.2f + local_p.z * 7.4f) * 1.9f));
			Float gold_mask = 1.0f - smoothstep(0.03f, 0.11f, seam);
			base_col = lerp(make_float3(0.44f, 0.30f, 0.22f), make_float3(0.92f, 0.70f, 0.22f), gold_mask);
			rough = lerp(0.80f, 0.22f, gold_mask);
			spec_str = lerp(0.10f, 0.72f, gold_mask);
		}
		$elif (mat_id == uint(HF_AMAT_GLOSS_LACQUER)) {
			base_col = make_float3(0.68f, 0.15f, 0.13f);
			rough = 0.18f;
			spec_str = 0.62f;
		}
		$elif (mat_id == uint(HF_AMAT_BOTANICAL_GLAZE)) {
			base_col = make_float3(0.27f, 0.49f, 0.28f);
			rough = 0.34f;
			spec_str = 0.34f;
		}
		$elif (mat_id == uint(HF_AMAT_PRIMER_WHITE)) {
			base_col = make_float3(0.91f, 0.90f, 0.87f);
			rough = 0.40f;
			spec_str = 0.26f;
		}
		$elif (mat_id == uint(HF_AMAT_WOOD_STRAW)) {
			Float grain = 0.92f + 0.08f * sin(local_p.x * 24.0f + local_p.z * 16.0f);
			base_col = make_float3(0.62f, 0.47f, 0.27f) * grain;
			rough = 0.82f;
			spec_str = 0.10f;
		}
		$elif (mat_id == uint(HF_AMAT_EMISSIVE_LAMP)) {
			base_col = make_float3(0.96f, 0.78f, 0.36f);
			rough = 0.25f;
			spec_str = 0.45f;
			emissive_acc = max(emissive_acc, 0.92f);
		};

		// Curvature subtle ridge wear
		base_col *= (0.90f + 0.20f * curv);

		// Lightweight physical preview of AttrA/AttrB env channels right inside Lit mode
		Float pore_f = ite(porous != 0u, 1.0f, 0.0f);
		base_col = lerp(base_col, base_col * 0.45f, wetness * pore_f);
		rough = lerp(rough, 0.16f, wetness * 0.85f);
		spec_str = lerp(spec_str, 0.65f, wetness);

		// Heat scorch & ember glow
		Float scorch_m = smoothstep(0.62f, 0.96f, thermal);
		base_col = lerp(base_col, make_float3(0.09f, 0.07f, 0.06f), scorch_m * 0.75f);
		base_col = lerp(base_col, make_float3(0.68f, 0.60f, 0.50f), dry_scorch * (1.0f - scorch_m) * smoothstep(0.45f, 0.85f, curv) * 0.35f);

		// Snow / frost on upward faces & cold thermal
		Float snow_m = clamp(snow_frost * smoothstep(0.20f, 0.68f, nor.y + 0.35f * snow_frost), 0.0f, 1.0f);
		base_col = lerp(base_col, make_float3(0.84f, 0.89f, 0.94f), snow_m * 0.88f);
		rough = lerp(rough, 0.55f, snow_m * 0.6f);

		// Paint cover (palette 0 = pure white primer; 1=crimson, 2=gold, 3=cobalt)
		Float3 paint_col = ite(palette_idx == 0u, make_float3(0.92f, 0.92f, 0.90f),
				ite(palette_idx == 1u, make_float3(0.75f, 0.10f, 0.10f),
						ite(palette_idx == 2u, make_float3(0.86f, 0.60f, 0.12f), make_float3(0.10f, 0.28f, 0.76f))));
		base_col = lerp(base_col, paint_col, paint_cover);
		rough = lerp(rough, 0.32f, paint_cover);
		spec_str = lerp(spec_str, 0.35f, paint_cover);

		// Multi-Cascade Sparse Soft Shadow + Lightweight O(1) Tiled Dynamic Instance Shadow + 5-Step Cone AO
		Float3 lig_dir = normalize(make_float3(0.55f, 0.62f, 0.56f));
		Float vs_hit = cascade_origin_vs(hit_c, u).w;
		Float sha = def(sparse_soft_shadow_3c(pos + nor * (vs_hit * 1.5f), lig_dir, hit_c, sdf_tex, ind_grid, top_lo, top_hi, top_dist, u));

		UInt dyn_total_cnt = u.mark_offsets_cnt.z;
		$if (dyn_total_cnt > 0u & sha > 0.05f) {
			UInt tile_x = max(u.mark_offsets_cnt.x, 1u);
			UInt tile_y = max(u.mark_offsets_cnt.y, 1u);
			UInt tx0 = min(px.x >> 4u, tile_x - 1u);
			UInt ty0 = min(px.y >> 4u, tile_y - 1u);

			Float3 s_ro = pos + nor * 0.032f;
			Float3 s_inv_rd = 1.0f / make_float3(
					ite(abs(lig_dir.x) < 1e-6f, 1e-6f, lig_dir.x),
					ite(abs(lig_dir.y) < 1e-6f, 1e-6f, lig_dir.y),
					ite(abs(lig_dir.z) < 1e-6f, 1e-6f, lig_dir.z));

			auto project_sun_tile = [&](Float dist_m) {
				Float3 sun_probe = pos + lig_dir * dist_m;
				Float3 rel_sp = sun_probe - ro;
				Float sp_z = max(dot(rel_sp, u.cam_fwd_time.xyz()), 0.25f);
				Float sp_ndc_x = (dot(rel_sp, u.cam_right_aspect.xyz()) * u.cam_ro_focal.w) / (sp_z * max(u.cam_right_aspect.w, 1e-4f));
				Float sp_ndc_y = (dot(rel_sp, u.cam_up_tmax.xyz()) * u.cam_ro_focal.w) / sp_z;
				Int txp = clamp(cast<int>(floor((sp_ndc_x * 0.5f + 0.5f) * f_res.x * (1.0f / float(kTileSize)))), 0, cast<int>(tile_x) - 1);
				Int typ = clamp(cast<int>(floor((0.5f - sp_ndc_y * 0.5f) * f_res.y * (1.0f / float(kTileSize)))), 0, cast<int>(tile_y) - 1);
				return cast<uint>(typ) * tile_x + cast<uint>(txp);
			};

			auto trace_tile_shadow = [&](UInt t_idx) {
				UInt t_cnt = min(tile_counts.read(t_idx), 10u);
				$for (li, t_cnt) {
					$if (sha <= 0.06f) {
						$break;
					};
					UInt idx = tile_lists.read(t_idx * kMaxInstancesPerTile + li);
					Var<HFGpuDynamicInstance> inst = scene_insts.read(idx);
					Float2 w_iv = ray_aabb(s_ro, s_inv_rd, inst.world_aabb_min.xyz(), inst.world_aabb_max.xyz());
					Float wt0 = max(w_iv.x, 0.015f);
					Float wt1 = min(w_iv.y, 10.0f);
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
						UInt op_off = as<uint>(bp.bmin_op_off.w);
						UInt op_cnt = as<uint>(bp.bmax_op_cnt.w);
						Float3 bp_min = bp.bmin_op_off.xyz();
						Float3 bp_max = bp.bmax_op_cnt.xyz();
						Float scale_u = inst.fwd_row0.w;

						Float t_s = def(wt0);
						$for (ss, 12u) {
							Float3 lp = l_ro + l_rd * t_s;
							Float2 ir = def(make_float2(1e4f, 0.0f));
							$if (brick_slot != 0xFFFFFFFFu) {
								ir = sample_lbrick_sha(lp, bp_min, bp_max, brick_slot, local_brick_sdf, local_brick_mat);
							}
							$else {
								ir = eval_ir_sha(lp, scene_ops, op_off, op_cnt);
							};
							Float dw = ir.x * scale_u;
							sha = min(sha, clamp(6.5f * dw / max(t_s, 0.06f), 0.0f, 1.0f));
							t_s += max(dw * 0.90f, 0.025f);
							$if (sha <= 0.06f | t_s > wt1) {
								$break;
							};
						};
					};
				};
			};

			// Walk up to 5 deduplicated tiles along projected sun ray (covers ~4.5m cast shadows cleanly!)
			UInt t0 = ty0 * tile_x + tx0;
			UInt t1 = project_sun_tile(0.60f);
			UInt t2 = project_sun_tile(1.35f);
			UInt t3 = project_sun_tile(2.35f);
			UInt t4 = project_sun_tile(3.60f);

			trace_tile_shadow(t0);
			$if (t1 != t0 & sha > 0.06f) {
				trace_tile_shadow(t1);
			};
			$if (t2 != t0 & t2 != t1 & sha > 0.06f) {
				trace_tile_shadow(t2);
			};
			$if (t3 != t0 & t3 != t1 & t3 != t2 & sha > 0.06f) {
				trace_tile_shadow(t3);
			};
			$if (t4 != t0 & t4 != t1 & t4 != t2 & t4 != t3 & sha > 0.06f) {
				trace_tile_shadow(t4);
			};
		};

		Float ao = sparse_cone_ao_3c(pos, nor, hit_c, sdf_tex, ind_grid, u);

		Float3 v_dir = -rd;
		Float3 h_vec = normalize(lig_dir + v_dir);
		Float ndotl = clamp(dot(nor, lig_dir), 0.0f, 1.0f);
		Float ndoth = clamp(dot(nor, h_vec), 0.0f, 1.0f);
		Float spec_exp = lerp(12.0f, 128.0f, pow(1.0f - rough, 1.6f));
		Float spec = spec_str * pow(ndoth, spec_exp) * ((spec_exp + 2.0f) * 0.04f) * ndotl;

		Float3 key_col = ite(scene_var == 1u, make_float3(2.35f, 2.22f, 2.05f), make_float3(2.45f, 2.00f, 1.55f));
		Float3 sky_col = ite(scene_var == 1u, make_float3(0.55f, 0.58f, 0.64f), make_float3(0.32f, 0.42f, 0.58f));
		Float3 bou_col = ite(scene_var == 1u, make_float3(0.36f, 0.32f, 0.28f), make_float3(0.28f, 0.20f, 0.14f));
		Float sky_w = clamp(0.5f + 0.5f * nor.y, 0.0f, 1.0f);
		Float bou_w = clamp(0.5f - 0.5f * nor.y, 0.0f, 1.0f);

		Float3 direct = (base_col * (ndotl / kPi) + make_float3(spec)) * key_col * sha;
		Float3 indirect = base_col * (sky_w * sky_col + bou_w * bou_col) * ao;
		Float3 emissive = ite(mat_id == uint(HF_AMAT_EMISSIVE_LAMP), make_float3(2.10f, 1.45f, 0.45f), make_float3(1.65f, 0.38f, 0.06f)) * (emissive_acc * 0.90f);
		Float3 col = direct + indirect + emissive;

		// Subtle 160m aerial perspective in Wasteland / Act 1 modes (disabled in clean Mode A studio!)
		$if (scene_var != 1u) {
			Float fog = 1.0f - exp(-0.000048f * t_hit * t_hit);
			col = lerp(col, bg * 1.12f, clamp(fog, 0.0f, 0.72f));
		};

		out_lit_hdr.write(px, make_float4(col, ao));
	};

	// ========================================================================
	// Pass 3 · DebugOverlayAndPresent (AgX Linear->sRGB + 7 Debug Views)
	// ========================================================================

	Callable agx_tonemap = [](Float3 col) noexcept {
		Float3 c = max(col, make_float3(0.0f));
		Float3 v = make_float3(
				0.84247906f * c.x + 0.07843360f * c.y + 0.07922375f * c.z,
				0.04232824f * c.x + 0.87846864f * c.y + 0.07916613f * c.z,
				0.04237565f * c.x + 0.07843360f * c.y + 0.87914297f * c.z);
		v = clamp(log2(max(v, make_float3(1e-6f))), -12.47393f, 4.026069f);
		v = (v + 12.47393f) / (4.026069f + 12.47393f);
		Float3 x2 = v * v;
		Float3 x4 = x2 * x2;
		v = 15.5f * x4 * x2 - 40.14f * x4 * v + 31.96f * x4 - 6.868f * x2 * v + 0.4298f * x2 + 0.1191f * v - 0.00232f;
		Float3 out = make_float3(
				1.19687900f * v.x - 0.09802088f * v.y - 0.09902975f * v.z,
				-0.05289685f * v.x + 1.15190313f * v.y - 0.09896118f * v.z,
				-0.05297163f * v.x - 0.09804345f * v.y + 1.15107367f * v.z);
		out = clamp(out, 0.0f, 1.0f);
		Float luma = dot(out, make_float3(0.2126f, 0.7152f, 0.0722f));
		out = pow(out, make_float3(1.16f));
		out = lerp(make_float3(luma), out, 1.15f);
		return clamp(out, 0.0f, 1.0f);
	};

	Kernel2D k_debug_overlay_present = [&](ImageFloat in_lit_hdr,
											   ImageFloat in_depth,
											   ImageUInt in_entity,
											   ImageFloat in_normal_curv,
											   ImageFloat in_local_pos,
											   ImageUInt in_mat_id,
											   ImageFloat in_gbuf3a,
											   ImageFloat in_gbuf3b,
											   ImageFloat out_img,
											   Var<HFSpike2Uniforms> u) noexcept {
		set_block_size(16u, 16u, 1u);
		UInt2 px = dispatch_id().xy();
		UInt2 res = dispatch_size().xy();
		UInt debug_view = u.view_screen.x;

		Float4 lit_ao = in_lit_hdr.read(px);
		Float t_hit = in_depth.read(px).x;
		UInt ent_raw = in_entity.read(px).x;
		UInt ent_id = ent_raw & 0xFFFFFu;
		UInt part_id = (ent_raw >> 20u) & 0xFFFu;
		Float4 lp_steps = in_local_pos.read(px);

		$if (debug_view == uint(HF_S2_DEBUG_LIT)) {
			Float3 rgb = agx_tonemap(lit_ao.xyz() * 1.12f);
			out_img.write(px, make_float4(rgb, 1.0f));
			$return();
		};

		$if (debug_view == uint(HF_S2_DEBUG_SILHOUETTE)) {
			// ART-BENCH-02 Pure Black Silhouette Inspection: actors/hats = #030303, backdrop/floor = #ECECE9
			Float3 sil_col = ite(ent_id > 0u, make_float3(0.015f, 0.015f, 0.015f), make_float3(0.925f, 0.925f, 0.910f));
			out_img.write(px, make_float4(sil_col, 1.0f));
			$return();
		};

		$if (debug_view == uint(HF_S2_DEBUG_SILHOUETTE_64)) {
			// ART-BENCH-02 Live 64x64 Quantized Thumbnail Silhouette Preview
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
			Float3 bg = agx_tonemap(lit_ao.xyz() * 0.75f);
			out_img.write(px, make_float4(bg, 1.0f));
			$return();
		};

		Float4 nc = in_normal_curv.read(px);
		Float3 nor = normalize(nc.xyz());
		Float curv = nc.w;
		Float3 pos = lp_steps.xyz();
		UInt packed_mat = in_mat_id.read(px).x;
		UInt hit_c = (packed_mat >> 16u) & 0xFu;
		Float lambert = 0.35f + 0.65f * clamp(dot(nor, normalize(make_float3(0.55f, 0.62f, 0.56f))), 0.0f, 1.0f);

		$if (debug_view == uint(HF_S2_DEBUG_ENTITY_ID)) {
			$if (ent_id == 0u) {
				out_img.write(px, make_float4(make_float3(0.24f, 0.25f, 0.27f) * lambert, 1.0f));
			}
			$else {
				Float3 ec = hash33(make_float3(cast<float>(ent_id) * 1.37f, cast<float>(part_id) * 7.13f, cast<float>(ent_id ^ (part_id * 31u)) * 0.71f));
				Float3 vivid = clamp(ec * 0.78f + 0.18f, 0.0f, 1.0f);
				// Give hats (part_id==2) extra bright accent so body-vs-hat boundary is unmistakable!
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
			Float4 ovs = cascade_origin_vs(hit_c, u);
			Float bw = ovs.w * float(kBrickDim);
			Float3 bcoord = (pos - ovs.xyz()) / bw;
			Float3 bf = abs(fract(bcoord) - 0.5f);
			Float edge = max(bf.x, max(bf.y, bf.z));
			Float grid = smoothstep(0.455f, 0.495f, edge);
			Float3 bcol = hash33(floor(bcoord) + make_float3(cast<float>(hit_c) * 19.0f)) * 0.65f + 0.25f;
			Float3 vis = lerp(bcol * lambert, make_float3(1.0f, 0.96f, 0.62f), grid);
			out_img.write(px, make_float4(clamp(vis, 0.0f, 1.0f), 1.0f));
		}
		$elif (debug_view == uint(HF_S2_DEBUG_CASCADE_LOD)) {
			Float3 c_col = ite(hit_c == 0u, make_float3(0.20f, 0.86f, 0.48f),
					ite(hit_c == 1u, make_float3(0.95f, 0.68f, 0.18f), make_float3(0.24f, 0.52f, 0.96f)));
			// Crisp cascade square border highlight strictly at C0 (+-12m box) and C1 (+-32m box)
			Float3 c0_rel = abs(pos - (u.c0_origin_vs.xyz() + make_float3(12.0f, 6.0f, 12.0f)));
			Float d_c0_edge = abs(max(c0_rel.x, c0_rel.z) - 12.0f);
			Float3 c1_rel = abs(pos - (u.c1_origin_vs.xyz() + make_float3(32.0f, 16.0f, 32.0f)));
			Float d_c1_edge = abs(max(c1_rel.x, c1_rel.z) - 32.0f);
			Float ring = max(1.0f - smoothstep(0.0f, 0.14f, d_c0_edge), 1.0f - smoothstep(0.0f, 0.35f, d_c1_edge));
			Float3 vis = lerp(c_col * lambert * lit_ao.w, make_float3(1.0f, 1.0f, 1.0f), ring * 0.85f);
			out_img.write(px, make_float4(clamp(vis, 0.0f, 1.0f), 1.0f));
		}
		$elif (debug_view == uint(HF_S2_DEBUG_ENV_CHANNELS)) {
			Float4 env_a = in_gbuf3a.read(px); // wet, therm, snow, dry_scorch
			Float4 env_b = in_gbuf3b.read(px); // paint, shell, shelter, emissive
			Float3 vis = make_float3(0.24f, 0.25f, 0.27f) * lambert;
			// Wetness -> Vivid Sapphire Cyan
			vis = lerp(vis, make_float3(0.06f, 0.62f, 0.98f) * (0.45f + 0.55f * lambert), env_a.x);
			// Hot Thermal (> 0.55) -> Kiln Orange-Red
			Float hot = smoothstep(0.55f, 0.98f, env_a.y);
			vis = lerp(vis, make_float3(1.00f, 0.26f, 0.04f) * (0.65f + 0.35f * lambert), hot);
			// Snow / Frost -> Crisp Ice Cyan-White
			Float cold_snow = clamp(env_a.z + smoothstep(0.42f, 0.05f, env_a.y) * 0.65f, 0.0f, 1.0f);
			vis = lerp(vis, make_float3(0.82f, 0.96f, 1.00f) * (0.55f + 0.45f * lambert), cold_snow);
			// Pure White Paint Cover -> Chalk White with Magenta rim tint
			vis = lerp(vis, make_float3(0.98f, 0.90f, 0.98f) * (0.55f + 0.45f * lambert), env_b.x);
			out_img.write(px, make_float4(clamp(vis, 0.0f, 1.0f), 1.0f));
		}
		$else {
			// Curvature / AO diagnostic
			out_img.write(px, make_float4(clamp(make_float3(lit_ao.w, curv, lambert), 0.0f, 1.0f), 1.0f));
		};
	};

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
		UInt c0 = (m0 >> 16u) & 0xFu;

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
				UInt c1 = (m1 >> 16u) & 0xFu;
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

	impl->sh_visibility.emplace(p_device.compile(k_visibility_3cascade));
	impl->sh_base_shading.emplace(p_device.compile(k_base_shading_shadow));
	impl->sh_debug_present.emplace(p_device.compile(k_debug_overlay_present));
	impl->sh_pick_pixel.emplace(p_device.compile(k_pick_pixel));
	impl->sh_probe_seams.emplace(p_device.compile(k_probe_seams));
	impl->sh_sil_bounds.emplace(p_device.compile(k_sil_bounds));
	impl->sh_sil_raster64.emplace(p_device.compile(k_sil_raster64));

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
	if (impl->screen_w == p_width && impl->screen_h == p_height && impl->gbuf0_depth) {
		return true;
	}
	impl->gbuf0_depth = p_device.create_image<float>(PixelStorage::FLOAT1, p_width, p_height);
	impl->gbuf0_entity = p_device.create_image<uint>(PixelStorage::INT1, p_width, p_height);
	impl->gbuf1_normal_curv = p_device.create_image<float>(PixelStorage::HALF4, p_width, p_height);
	impl->gbuf2_local_pos = p_device.create_image<float>(PixelStorage::HALF4, p_width, p_height);
	impl->gbuf2_mat_id = p_device.create_image<uint>(PixelStorage::INT1, p_width, p_height);
	impl->gbuf3a_env_moist = p_device.create_image<float>(PixelStorage::BYTE4, p_width, p_height);
	impl->gbuf3b_coat_shelter = p_device.create_image<float>(PixelStorage::BYTE4, p_width, p_height);
	impl->lit_hdr = p_device.create_image<float>(PixelStorage::HALF4, p_width, p_height);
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
		bool p_synchronize) {
	if (!impl || !impl->ready || !p_field.is_ready() || !p_scene.is_ready() || !impl->gbuf0_depth || p_width == 0u || p_height == 0u) {
		return;
	}

	HFWorldGpuView gv = p_field.get_gpu_view();
	if (!gv.sdf_atlas || !gv.indirection_grid) {
		return;
	}

	HFSpike2Uniforms u = build_render_uniforms(p_params, p_width, p_height);

	const uint64_t h_cnt = p_field.get_counters_handle();
	const size_t sz_cnt = p_field.get_counters_size_bytes();
	const uint64_t h_sdf = p_field.get_sdf_atlas_handle();
	const uint64_t h_gbuf0 = impl->gbuf0_depth.handle();
	const uint64_t h_lit = impl->lit_hdr.handle();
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

	CommandList cmd_list;

	// ---- PASS 0: DIRTY BRICK INCREMENTAL UPDATE ----
	emit_begin(cmd_list, h_cnt, sz_cnt, h_sdf);
	p_field.record_pass0_dirty_update(cmd_list, p_params, p_width, p_height, p_frame_index);
	emit_mark(cmd_list, 1u, h_cnt, sz_cnt, h_sdf); // MARK_AFTER_DIRTY

	// ---- PASS 0.5: DYNAMIC SCENE SYNC & 16x16 TILE INSTANCE CULLING (timed in primary_prep_ms!) ----
	p_scene.sync_and_record_tile_cull(cmd_list, p_params, p_width, p_height);
	HFSceneGpuView sv = p_scene.get_gpu_view();
	u.mark_offsets_cnt = make_uint4(sv.tile_x, sv.tile_y, sv.instance_count, 0u);
	emit_mark(cmd_list, 2u, h_cnt, sz_cnt, h_gbuf0); // MARK_AFTER_PRIMARY_PREP

	// ---- PASS 1: SPARSE VOXEL + TILED DYNAMIC SDF VISIBILITY (-> UNIFIED G-BUFFER) ----
	cmd_list << (*impl->sh_visibility)(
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
			impl->gbuf0_depth,
			impl->gbuf0_entity,
			impl->gbuf1_normal_curv,
			impl->gbuf2_local_pos,
			impl->gbuf2_mat_id,
			impl->gbuf3a_env_moist,
			impl->gbuf3b_coat_shelter,
			u)
			.dispatch(p_width, p_height);
	emit_mark(cmd_list, 3u, 0u, 0u, h_gbuf0); // MARK_AFTER_PRIMARY_CORE
	emit_mark(cmd_list, 4u, 0u, 0u, h_gbuf0); // MARK_AFTER_PRIMARY_RESOLVE

	// ---- PASS 2: BASE SHADING & SOFT SHADOW + 5-STEP CONE AO (-> lit_hdr) ----
	cmd_list << (*impl->sh_base_shading)(
			*gv.sdf_atlas,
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
			impl->gbuf0_depth,
			impl->gbuf1_normal_curv,
			impl->gbuf2_local_pos,
			impl->gbuf2_mat_id,
			impl->gbuf3a_env_moist,
			impl->gbuf3b_coat_shelter,
			impl->lit_hdr,
			u)
			.dispatch(p_width, p_height);
	emit_mark(cmd_list, 5u, 0u, 0u, h_lit); // MARK_AFTER_SHADING

	// ---- PASS 3: DEBUG OVERLAY & PRESENT (LINEAR->SRGB/AGX -> SHARED VKIMAGE) ----
	cmd_list << (*impl->sh_debug_present)(
			impl->lit_hdr,
			impl->gbuf0_depth,
			impl->gbuf0_entity,
			impl->gbuf1_normal_curv,
			impl->gbuf2_local_pos,
			impl->gbuf2_mat_id,
			impl->gbuf3a_env_moist,
			impl->gbuf3b_coat_shelter,
			p_output,
			u)
			.dispatch(p_width, p_height);
	emit_mark(cmd_list, 6u, 0u, 0u, h_out); // MARK_AFTER_PRESENT

	if (p_synchronize) {
		p_stream << cmd_list.commit() << synchronize();
	} else {
		p_stream << cmd_list.commit();
	}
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
	r.cascade_id = (mat_p >> 16u) & 0xFu;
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
	impl->sh_visibility.reset();
	impl->sh_base_shading.reset();
	impl->sh_debug_present.reset();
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
	impl->lit_hdr = {};
	impl->pick_out_buf = {};
	impl->seam_stats_buf = {};
	impl->sil_stats_buf = {};
	impl->sil_mask64_buf = {};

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
hf::HFPickResult HFGBufferPipeline::pick_screen_uv(luisa::compute::Stream &, float, float, const hf::HFSpike2Params &) { return {}; }
hf::HFSeamContinuityReport HFGBufferPipeline::probe_seam_continuity(luisa::compute::Stream &, const hf::HFSpike2Params &) { return {}; }
hf::HFSilhouetteAnalysisResult HFGBufferPipeline::analyze_silhouette_metrics(luisa::compute::Stream &, uint32_t, uint32_t) { return {}; }
uint32_t HFGBufferPipeline::get_vram_gbuffer_mb() const noexcept { return 0u; }
double HFGBufferPipeline::get_compile_ms() const noexcept { return 0.0; }

#endif // HF_LUISA_RENDERER_ENABLED
