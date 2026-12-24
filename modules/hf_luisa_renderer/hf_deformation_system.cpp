#include "hf_deformation_system.h"
#include "hf_deformation_gpu.h"
#include "hf_material_library.h"
#include "hf_scene_manager.h"
#include "hf_sdf_ir_dsl.h"
#include "hf_voxel_gpu_resources.h"

#ifdef HF_LUISA_RENDERER_ENABLED

#include <luisa/dsl/sugar.h>
#include <luisa/dsl/syntax.h>
#include <luisa/runtime/buffer.h>
#include <luisa/runtime/command_list.h>
#include <luisa/runtime/device.h>
#include <luisa/runtime/shader.h>
#include <luisa/runtime/stream.h>
#include <luisa/runtime/volume.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <optional>
#include <unordered_map>

using namespace luisa;
using namespace luisa::compute;
using namespace hf;

// Per-entity CPU->GPU control payload consumed by Pass 0B k_env_physical_integrator (never clobbers GPU integrated env_state!)
struct HFGpuDeformControl {
	luisa::float4 anim0;       // x=squash_y, y=manual_slump_or_neg1, z=shiver_amp, w=t_pose
	luisa::float4 anim1;       // xyz=move_vel, w=arm_action_phase
	luisa::float4 deform0;     // x=as_float(shell_lo), y=as_float(shell_hi), z=split_offset, w=growth_t
	luisa::float4 deform1;     // x=kintsugi_glow, y=kintsugi_wave_y, z=shell_integrity, w=as_float(ctrl_flags)
	luisa::float4 env_impulse; // x=wet_add_or_set, y=thermal_target, z=thermal_blend, w=snow_mul
	luisa::float4 env_extra;   // x=dry_mul, y=porosity, z=paint_cover, w=paint_palette_f
	luisa::float4 env_set_val; // x=init_wet, y=init_thermal, z=init_snow, w=init_dry (used when ctrl_ops bit 0 set!)
	luisa::float4 crack0;      // xyz=local_hit0, w=radius0
	luisa::float4 crack1;      // xyz=local_hit1, w=radius1
	luisa::float4 peek_cutaway; // xyz=world_focus_pos, w=cutaway_radius_m (<=0 off)
	luisa::uint4 ctrl_ops;     // x=op_mask (b0=hard_set_env, b1=apply_impulse, b2=set_paint, b3=tracked), y=0, z=0, w=0
};

LUISA_STRUCT(HFGpuDeformControl,
		anim0, anim1, deform0, deform1,
		env_impulse, env_extra, env_set_val,
		crack0, crack1, peek_cutaway, ctrl_ops) {};

struct HFGpuDebrisSpawnCmd {
	luisa::float4 pos_life;   // xyz=world_pos, w=lifetime_sec
	luisa::float4 vel_size;   // xyz=vel, w=size
	luisa::float4 rot_spin;   // xyz=rot, w=spin
	luisa::uint4 meta_slot;   // x=style, y=mat_id, z=palette_idx, w=slot | (seed<<10)
};

LUISA_STRUCT(HFGpuDebrisSpawnCmd, pos_life, vel_size, rot_spin, meta_slot) {};

namespace {

static constexpr float kPiDef = 3.14159265359f;

static inline float u32_to_f32_bits(uint32_t u) {
	float f = 0.0f;
	std::memcpy(&f, &u, sizeof(float));
	return f;
}

static inline uint32_t f32_to_u32_bits(float f) {
	uint32_t u = 0u;
	std::memcpy(&u, &f, sizeof(uint32_t));
	return u;
}

static inline uint32_t popcount64(uint64_t x) {
	uint32_t c = 0u;
	while (x != 0ull) {
		x &= (x - 1ull);
		++c;
	}
	return c;
}

static inline uint32_t lcg_next(uint32_t &state) {
	state = state * 1664525u + 1013904223u;
	return state;
}

static inline float lcg_float01(uint32_t &state) {
	return float((lcg_next(state) >> 8u) & 0x00FFFFFFu) * (1.0f / 16777216.0f);
}

// Host-side CPU mirror of voronoi chunk center for radial shell chunk peeling
static inline void shell_chunk_center_approx(uint32_t cid, float r_lp[3]) {
	uint32_t cx = cid & 3u;
	uint32_t cz = (cid >> 2u) & 3u;
	uint32_t cy = (cid >> 4u) & 3u;
	r_lp[0] = (float(cx) + 0.5f - 2.0f) / 2.55f;
	r_lp[1] = (float(cy) + 0.5f - 0.35f) / 2.15f;
	r_lp[2] = (float(cz) + 0.5f - 2.0f) / 2.55f;
}

struct EntityTrack {
	bool active = false;
	uint32_t entity_id = 0u;

	// Dual-track clock
	uint32_t anim_clock_mode = HF_CLOCK_CONTINUOUS_NATIVE;
	float phase_offset = 0.0f;
	float hitstop_freeze_sec = 0.0f;
	double sim_time = 0.0;
	int64_t last_quantized_step = -999999;
	bool force_latch = true;

	// Continuous spring states (latched at 12fps when STEPPED_12FPS is active!)
	float sim_squash_y = 1.0f;
	float sim_squash_vel = 0.0f;
	float target_squash_y = 1.0f;

	float sim_hat_tilt[3] = { 0.0f, 0.0f, 0.0f };
	float sim_hat_vel[3] = { 0.0f, 0.0f, 0.0f };
	float target_hat_tilt[3] = { 0.0f, 0.0f, 0.0f };

	// Latched visual outputs (frozen between 12fps ticks for exact 5-frame cadence @ 60fps!)
	float latched_t_pose = 0.0f;
	uint32_t latched_fp_phase = 0u;
	float latched_squash_y = 1.0f;
	float latched_hat_tilt[3] = { 0.0f, 0.0f, 0.0f };
	float latched_breathe_y = 0.0f;

	// Articulated & deformation params
	float move_vel[3] = { 0.0f, 0.0f, 0.0f };
	uint32_t arm_action_pose = HF_POSE_IDLE;
	float arm_action_phase = 0.0f;
	float breathe_amp = 0.0f;
	float shiver_amp = 0.0f;

	bool slump_enabled = false;
	float manual_slump = -1.0f; // >= 0 overrides GPU integrated slump for 1 frame
	float base_smin_k = 0.0f;

	bool shell_voronoi_enabled = false;
	bool hollow_shell = false;
	uint64_t shell_chunk_bitmask = 0xFFFFFFFFFFFFFFFFull;
	float split_offset = 0.0f;
	float kintsugi_glow = 0.15f;
	float kintsugi_wave_y = -1.0f;
	bool growth_enabled = false;
	float growth_t = 1.0f;

	float shelter_brim_radius = 0.0f;
	float shelter_brim_height = 1.65f;
	float shelter_y_offset = -0.02f;

	float porosity = 1.0f;
	bool hidden = false;

	// Pass 1 architectural canopy cutaway (Pass 2A shadows stay 100% solid!)
	float canopy_peek_focus[3] = { 0.0f, 0.0f, 0.0f };
	float canopy_peek_radius = 0.0f;

	// Radial porcelain cracks (max 2)
	uint32_t crack_count = 0u;
	float crack0[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	float crack1[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

	// One-shot GPU env override / impulse flags (cleared after upload!)
	bool pending_hard_env_set = false;
	float set_wet = 0.0f, set_thermal = 0.5f, set_snow = 0.0f, set_dry = 0.0f;

	bool pending_env_impulse = false;
	float imp_wet_add = 0.0f, imp_thermal_target = 0.5f, imp_thermal_blend = 0.0f;
	float imp_snow_mul = 1.0f, imp_dry_mul = 1.0f;

	bool pending_paint_set = false;
	float paint_cover = 0.0f;
	uint32_t paint_palette = 0u;
};

} // namespace

struct HFDeformationSystem::Impl {
	Buffer<HFGpuInstanceDeform> deform_buf;
	Buffer<HFGpuDeformControl> ctrl_buf;
	Buffer<HFGpuDebris> debris_buf;
	Buffer<HFGpuDebrisSpawnCmd> debris_spawn_buf;
	Buffer<uint> debris_counters; // [0]=active_count, [1]=reclaimed_total, [2]=spawned_total
	Buffer<uint> tile_debris_counts_buf;
	Buffer<uint> tile_debris_lists_buf;
	Buffer<float> readback_slump_rate_buf; // [kMaxDeformEntities] stores last frame's slump_rate for Gate 3 verification!

	std::optional<Shader1D<Buffer<HFGpuInstanceDeform>, Buffer<float>, Buffer<HFGpuDebris>, Buffer<uint>, uint>> sh_init_deform;
	std::optional<Shader1D<
			Buffer<HFGpuDynamicInstance>,
			Buffer<uint>,
			Buffer<HFGpuDeformControl>,
			Buffer<HFGpuInstanceDeform>,
			Buffer<float>,
			Buffer<HFGpuEnvVolume>,
			HFGpuEnvLightingUniforms,
			uint, uint, float>>
			sh_env_integrator;
	std::optional<Shader1D<Buffer<HFGpuDebris>, Buffer<HFGpuDebrisSpawnCmd>, Buffer<uint>, uint>> sh_inject_debris;
	std::optional<Shader1D<Buffer<HFGpuDebris>, Buffer<uint>>> sh_clear_debris;
	std::optional<Shader1D<Buffer<uint>, Buffer<uint>, uint>> sh_clear_debris_tiles;
	std::optional<Shader1D<
			Buffer<HFGpuDebris>,
			Volume<float>,
			Buffer<uint>,
			Buffer<uint>,
			Buffer<uint>,
			Buffer<uint>,
			HFSpike2Uniforms,
			uint, uint, float>>
			sh_step_and_cull_debris;

	// Persistent host staging buffers (kept alive across async GPU commits!)
	std::vector<HFGpuDeformControl> host_ctrl;
	std::vector<HFGpuDebrisSpawnCmd> host_spawn_cmds;

	mutable std::mutex mtx;
	std::array<EntityTrack, kMaxDeformEntities> entities = {};
	std::vector<HFGpuDebrisSpawnCmd> queued_debris_spawns;
	uint32_t debris_write_cursor = 0u;
	bool pending_clear_all_gpu = false;
	bool pending_clear_debris_gpu = false;

	// Camera shake spring for hitstop / gear jam feedback
	float shake_amp = 0.0f;
	float shake_x = 0.0f;
	float shake_y = 0.0f;

	// Cached stats
	uint32_t cached_active_debris = 0u;
	uint32_t cached_spawned_debris = 0u;
	uint32_t cached_reclaimed_debris = 0u;
	uint32_t last_auto_shelters = 0u;
	uint32_t current_tile_x = 0u;
	uint32_t current_tile_y = 0u;
	double compile_ms = 0.0;
	bool ready = false;
};

HFDeformationSystem::HFDeformationSystem() :
		impl(std::make_unique<Impl>()) {}

HFDeformationSystem::~HFDeformationSystem() {
	release();
}

bool HFDeformationSystem::initialize(Device &p_device, double *r_compile_ms) {
	using Clock = std::chrono::steady_clock;
	auto t0 = Clock::now();

	impl->deform_buf = p_device.create_buffer<HFGpuInstanceDeform>(kMaxDeformEntities);
	impl->ctrl_buf = p_device.create_buffer<HFGpuDeformControl>(kMaxDeformEntities);
	impl->readback_slump_rate_buf = p_device.create_buffer<float>(kMaxDeformEntities);
	impl->debris_buf = p_device.create_buffer<HFGpuDebris>(kMaxDebrisSlots);
	impl->debris_spawn_buf = p_device.create_buffer<HFGpuDebrisSpawnCmd>(kMaxDebrisSlots);
	impl->debris_counters = p_device.create_buffer<uint>(16u);

	const uint32_t max_tiles = kMaxTileX * kMaxTileY;
	impl->tile_debris_counts_buf = p_device.create_buffer<uint>(max_tiles);
	impl->tile_debris_lists_buf = p_device.create_buffer<uint>(max_tiles * kMaxDebrisPerTile);

	impl->host_ctrl.resize(kMaxDeformEntities);
	impl->host_spawn_cmds.resize(kMaxDebrisSlots);

	// Helper: 3-cascade world SDF sampler for debris ground bounce!
	Callable slot_to_atlas_origin_d = [](UInt slot) noexcept {
		UInt slice = kPoolBX * kPoolBZ;
		UInt py = slot / slice;
		UInt rem = slot - py * slice;
		UInt pz = rem / kPoolBX;
		UInt px = rem - pz * kPoolBX;
		return make_uint3(px * kBrickPad, py * kBrickPad, pz * kBrickPad);
	};

	Callable cascade_origin_vs_d = [](UInt c, Var<HFSpike2Uniforms> u) noexcept {
		return ite(c == 0u, u.c0_origin_vs, ite(c == 1u, u.c1_origin_vs, u.c2_origin_vs));
	};

	Callable cascade_grid_dims_d = [](UInt c) noexcept {
		return ite(c == 0u, make_uint3(kC0BX, kC0BY, kC0BZ),
				ite(c == 1u, make_uint3(kC1BX, kC1BY, kC1BZ), make_uint3(kC2BX, kC2BY, kC2BZ)));
	};

	Callable cascade_brick_offset_d = [](UInt c) noexcept {
		return ite(c == 0u, kC0BrickOffset, ite(c == 1u, kC1BrickOffset, kC2BrickOffset));
	};

	Callable sample_world_sdf_debris = [&](Float3 p, VolumeFloat sdf_tex, BufferUInt ind_grid, Var<HFSpike2Uniforms> u) noexcept {
		Float out_d = def(p.y); // fallback to y=0 plane if outside all cascades
		Bool resolved = def(false);
		$for (ci, 2u) {
			$if (!resolved) {
				Float4 ovs = cascade_origin_vs_d(ci, u);
				UInt3 gdims = cascade_grid_dims_d(ci);
				Float vs = ovs.w;
				Float inv_vs = 1.0f / vs;
				Float3 v_pos = (p - ovs.xyz()) * inv_vs;
				Int3 b = make_int3(floor(v_pos * (1.0f / float(kBrickDim))));
				Bool in_b = (b.x >= 0) & (b.y >= 0) & (b.z >= 0) &
						(b.x < cast<int>(gdims.x)) & (b.y < cast<int>(gdims.y)) & (b.z < cast<int>(gdims.z));
				$if (in_b) {
					UInt3 ub = make_uint3(b);
					UInt b_idx = cascade_brick_offset_d(ci) + ub.x + ub.z * gdims.x + ub.y * (gdims.x * gdims.z);
					UInt ind = ind_grid.read(b_idx);
					$if ((ind & kIndAllocatedBit) != 0u) {
						UInt slot = ind & kIndSlotMask;
						Float3 local_v = v_pos - make_float3(ub * kBrickDim);
						UInt3 ao = slot_to_atlas_origin_d(slot);
						Float3 inv_atlas = make_float3(1.0f / float(kAtlasW), 1.0f / float(kAtlasH), 1.0f / float(kAtlasD));
						Float3 uvw = (make_float3(ao) + 1.0f + clamp(local_v, -0.5f, float(kBrickDim) + 0.5f)) * inv_atlas;
						out_d = sdf_tex.sample(uvw, 0.0f, SamplerFilter::LINEAR_POINT, SamplerAddress::EDGE).x;
						resolved = true;
					}
					$elif ((ind & kIndEmptyInside) != 0u) {
						out_d = -vs * 4.0f;
						resolved = true;
					};
				};
			};
		};
		return out_d;
	};

	// 1. Initialize/reset all 4096 entity deform slots + 512 debris slots + counters to deterministic zeros
	Kernel1D k_init_deform = [&](BufferVar<HFGpuInstanceDeform> dbuf,
									 BufferFloat srate,
									 BufferVar<HFGpuDebris> debris,
									 BufferUInt d_cnt,
									 UInt count) noexcept {
		set_block_size(256u);
		UInt i = dispatch_id().x;
		$if (i < count) {
			Var<HFGpuInstanceDeform> d;
			d.anim0 = make_float4(1.0f, 0.0f, 0.0f, 0.0f);
			d.anim1 = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
			d.deform0 = make_float4(as<float>(0xFFFFFFFFu), as<float>(0xFFFFFFFFu), 0.0f, 1.0f);
			d.deform1 = make_float4(0.15f, -1.0f, 1.0f, as<float>(0u));
			d.env_state = make_float4(0.0f, 0.50f, 0.0f, 0.0f);
			d.coat_state = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
			d.crack0 = make_float4(0.0f);
			d.crack1 = make_float4(0.0f);
			d.peek_cutaway = make_float4(0.0f);
			dbuf.write(i, d);
			srate.write(i, 0.0f);
		};
		$if (i < kMaxDebrisSlots) {
			Var<HFGpuDebris> z;
			z.pos_age = make_float4(0.0f);
			z.vel_size = make_float4(0.0f);
			z.rot_spin = make_float4(0.0f);
			z.meta = make_uint4(0u);
			debris.write(i, z);
		};
		$if (i < 16u) {
			d_cnt.write(i, 0u);
		};
	};

	// 2. Pass 0B · EnvPhysicalIntegrator (coupled Rain/Snow/Water/Fire/Shelter/Freeze-Lock evolution per entity!)
	// Dispatched over tracked entity IDs [0..max_eid] so even newly hidden/shattered entities sync their GPU deform state!
	Kernel1D k_env_integrator = [&](BufferVar<HFGpuDynamicInstance> insts,
										BufferUInt inst_id_to_idx,
										BufferVar<HFGpuDeformControl> ctrls,
										BufferVar<HFGpuInstanceDeform> dbuf,
										BufferFloat srate_buf,
										BufferVar<HFGpuEnvVolume> env_vols,
										Var<HFGpuEnvLightingUniforms> eu,
										UInt max_eid_cnt,
										UInt inst_count,
										Float dt) noexcept {
		set_block_size(128u);
		UInt eid = dispatch_id().x;
		$if (eid == 0u | eid >= max_eid_cnt | eid >= kMaxDeformEntities) {
			$return();
		};
		Var<HFGpuDeformControl> ctrl = ctrls.read(eid);
		UInt op_mask = ctrl.ctrl_ops.x;
		Bool tracked = (op_mask & 8u) != 0u;
		UInt slot_idx = inst_id_to_idx.read(eid);
		Bool has_inst = (slot_idx < inst_count);
		$if (!tracked & !has_inst) {
			$return();
		};

		Var<HFGpuInstanceDeform> prev = dbuf.read(eid);
		$if (!has_inst) {
			// Hidden or shattered entity: sync authoritative CPU deform/hidden/shell_mask directly to GPU!
			Var<HFGpuInstanceDeform> hid = prev;
			hid.anim0 = make_float4(ctrl.anim0.x, prev.anim0.y, ctrl.anim0.z, ctrl.anim0.w);
			hid.anim1 = ctrl.anim1;
			hid.deform0 = ctrl.deform0;
			hid.deform1 = ctrl.deform1;
			hid.crack0 = ctrl.crack0;
			hid.crack1 = ctrl.crack1;
			hid.peek_cutaway = ctrl.peek_cutaway;
			dbuf.write(eid, hid);
			srate_buf.write(eid, 0.0f);
			$return();
		};

		Var<HFGpuDynamicInstance> inst = insts.read(slot_idx);
		Float3 wmin = inst.world_aabb_min.xyz();
		Float3 wmax = inst.world_aabb_max.xyz();
		Float3 wcenter = (wmin + wmax) * 0.5f;
		Float height = max(wmax.y - wmin.y, 0.25f);
		// Multi-zone probe points: foot, shoulder/body, top
		Float3 p_foot = make_float3(wcenter.x, wmin.y + min(0.10f, height * 0.15f), wcenter.z);
		Float3 p_shoulder = make_float3(wcenter.x, wmin.y + height * 0.58f, wcenter.z);

		Float rain = eu.env_rain_snow_temp.x;
		Float snow_g = eu.env_rain_snow_temp.y;
		Float amb_temp = eu.env_rain_snow_temp.z;
		UInt vol_cnt = min(eu.counts_flags.y, kMaxLocalEnvVolumes);

		// Evaluate active LocalEnvVolume[] fields at shoulder & foot zones
		Float shelter = def(0.0f);
		Float water_sub = def(0.0f);
		Float water_cap = def(0.0f);
		Float fire_rad = def(0.0f);
		Float paint_vol = def(0.0f);
		Float paint_vol_pal = def(0.0f);

		$for (vi, vol_cnt) {
			Var<HFGpuEnvVolume> vol = env_vols.read(vi);
			UInt vtype = as<uint>(vol.pos_type.w);
			Float3 vc = vol.pos_type.xyz();
			Float3 ve = vol.ext_p0.xyz();

			$if (vtype == uint(HF_ENV_VOL_SHELTER)) {
				Float shape = vol.p1_p2_p3_pad.x;
				Float soft = max(vol.ext_p0.w, 0.04f);
				$if (shape > 0.5f) {
					// Conical hat-brim shelter cone
					Float horiz = length(p_shoulder.xz() - vc.xz());
					Float in_r = 1.0f - smoothstep(ve.x - soft, ve.x + soft, horiz);
					Float under_roof = smoothstep(vc.y + 0.06f, vc.y - 0.10f, p_shoulder.y) *
							smoothstep(vc.y - ve.y - 0.25f, vc.y - ve.y + 0.05f, p_shoulder.y);
					shelter = max(shelter, in_r * under_roof);
				}
				$else {
					// Box roof shelter (Old Brick Kiln)
					Float3 dbox = abs(p_shoulder - vc) - ve;
					Float m_xz = 1.0f - smoothstep(-soft, soft, max(dbox.x, dbox.z));
					Float m_y = smoothstep(vc.y + ve.y + 0.05f, vc.y + ve.y - 0.15f, p_shoulder.y) *
							smoothstep(vc.y - ve.y - 0.25f, vc.y - ve.y + 0.05f, p_shoulder.y);
					shelter = max(shelter, m_xz * m_y);
				};
			}
			$elif (vtype == uint(HF_ENV_VOL_WATER)) {
				Float water_y = vc.y + ve.y;
				Float2 d_xz = abs(p_foot.xz() - vc.xz()) - ve.xz();
				Float dist_xz = max(d_xz.x, d_xz.y);
				Float horiz_in = 1.0f - smoothstep(-0.08f, 0.45f, dist_xz);
				$if (horiz_in > 0.01f) {
					Float h_above = p_foot.y - water_y;
					$if (h_above <= 0.12f & p_foot.y >= vc.y - ve.y - 0.40f) {
						water_sub = max(water_sub, horiz_in);
					}
					$elif (h_above > 0.12f & h_above < 0.42f) {
						water_cap = max(water_cap, exp(-h_above / 0.14f) * horiz_in);
					};
				};
			}
			$elif (vtype == uint(HF_ENV_VOL_FIRE_HEAT)) {
				Float outer_r = max(ve.x, 0.5f);
				Float core_r = max(ve.y, 0.25f);
				Float inten = max(vol.ext_p0.w, 0.0f);
				Float d_f = length(p_shoulder - vc);
				$if (d_f < outer_r * 1.15f) {
					Float t_core = 1.0f - smoothstep(core_r * 0.55f, core_r * 1.15f, d_f);
					Float t_mid = 1.0f - smoothstep(core_r * 0.45f, outer_r, d_f);
					Float fv = clamp((t_mid * 0.78f + t_core * 0.32f) * inten, 0.0f, 1.0f);
					fire_rad = max(fire_rad, fv);
				};
			}
			$elif (vtype == uint(HF_ENV_VOL_PAINT_SPRAY)) {
				Float rad = max(ve.x, 0.2f);
				Float d_p = length(p_shoulder - vc);
				Float mp = (1.0f - smoothstep(rad * 0.65f, rad, d_p)) * vol.ext_p0.w;
				$if (mp > paint_vol) {
					paint_vol = mp;
					paint_vol_pal = vol.p1_p2_p3_pad.x;
				};
			};
		};

		// Unpack previous integrated state (or apply one-shot hard set from CPU reset/config!)
		Float wet = def(prev.env_state.x);
		Float therm = def(prev.env_state.y);
		Float snow = def(prev.env_state.z);
		Float dry = def(prev.env_state.w);
		Float paint_cov = def(prev.coat_state.x);
		Float paint_pal = def(prev.coat_state.y);
		Float freeze_r = def(prev.coat_state.w);
		Float slump = def(prev.anim0.y);
		UInt prev_flags = as<uint>(prev.deform1.w);
		Bool was_frozen = (prev_flags & kDeformFlagFreezeLocked) != 0u;

		$if ((op_mask & 1u) != 0u) {
			wet = ctrl.env_set_val.x;
			therm = ctrl.env_set_val.y;
			snow = ctrl.env_set_val.z;
			dry = ctrl.env_set_val.w;
			was_frozen = (wet > 0.30f) & (therm < 0.28f);
			freeze_r = ite(was_frozen, 1.0f, 0.0f);
		};
		$if ((op_mask & 2u) != 0u) {
			wet = clamp(wet + ctrl.env_impulse.x, 0.0f, 1.0f);
			therm = clamp(lerp(therm, ctrl.env_impulse.y, ctrl.env_impulse.z), 0.0f, 1.0f);
			snow = clamp(snow * ctrl.env_impulse.w, 0.0f, 1.0f);
			dry = clamp(dry * ctrl.env_extra.x, 0.0f, 1.0f);
		};
		$if ((op_mask & 4u) != 0u) {
			paint_cov = ctrl.env_extra.z;
			paint_pal = ctrl.env_extra.w;
		};
		$if (paint_vol > paint_cov) {
			paint_cov = paint_vol;
			paint_pal = paint_vol_pal;
		};

		Float porosity = ite((op_mask & 8u) != 0u, ctrl.env_extra.y, 1.0f);
		Float exposed = 1.0f - clamp(shelter, 0.0f, 1.0f);
		Float step_dt = clamp(dt, 0.0f, 0.1f);

		// ---- Coupled Thermal / Snow-Melt / Moisture / Freeze-Lock Differential Equations ----
		Float base_amb = clamp(
				amb_temp - water_sub * 0.22f - rain * exposed * 0.10f - snow_g * exposed * 0.12f,
				0.02f, 1.0f);
		// Active fire heat radiates strongly even inside a freezing blizzard!
		Float fire_temp = clamp(0.32f + fire_rad * 0.72f, 0.02f, 1.0f);
		Float target_therm = clamp(ite(fire_rad > 0.05f, max(base_amb, fire_temp), base_amb) - water_sub * 0.20f, 0.02f, 1.0f);
		Float therm_rate = ite(fire_rad > 0.10f, 3.25f, 1.65f);
		therm = lerp(therm, target_therm, clamp(step_dt * therm_rate, 0.0f, 1.0f));

		// Snow accumulation when cold & exposed; rapid melt when thermal > 0.48 (injects meltwater into wetness!)
		Float cold_m = smoothstep(0.42f, 0.24f, therm);
		Float snow_add = snow_g * exposed * cold_m * (1.0f - water_sub) * step_dt * 1.15f;
		snow = clamp(snow + snow_add, 0.0f, 1.0f);

		Float melt_rate = smoothstep(0.42f, 0.66f, therm) * 2.65f + water_sub * 4.0f;
		Float dsnow = min(snow, melt_rate * step_dt);
		snow = max(snow - dsnow, 0.0f);

		// Meltwater surges directly into wetness (forms transient dark wet melt ring during snow thawing!)
		Float melt_wet_inject = dsnow * 1.65f;
		Float rain_wet_add = rain * exposed * (0.28f + 0.72f * porosity) * step_dt * 1.85f;
		Float water_target = max(water_sub, water_cap * porosity);
		wet = clamp(max(wet + rain_wet_add + melt_wet_inject, water_target), 0.0f, 1.0f);

		// Evaporation: only strongly evaporates once snow has mostly melted or in intense fire core / hot sun!
		Float dry_evap = (smoothstep(0.68f, 0.94f, therm) * (1.0f - smoothstep(0.08f, 0.35f, snow)) * 0.75f +
								 smoothstep(0.72f, 0.96f, amb_temp) * exposed * 0.55f +
								 ite(rain < 0.05f & water_sub < 0.05f & snow < 0.02f & exposed < 0.5f, 0.35f, 0.0f)) *
				step_dt;
		wet = max(wet - dry_evap * (1.0f - water_sub), 0.0f);
		// Sheltered entity under clear/rain dries steadily so hat brim protection stays crisp (wetness <= 0.15!)
		$if (shelter > 0.65f & water_sub < 0.05f & dsnow < 1e-4f) {
			wet = max(wet - step_dt * 1.25f, 0.0f);
		};

		// Dry cracking under scorching sun / fire core vs healing in water/wet clay
		Float dry_add = (smoothstep(0.72f, 0.96f, amb_temp) * exposed * (1.0f - wet) * 0.75f +
								smoothstep(0.76f, 0.96f, therm) * 1.15f) *
				step_dt * porosity;
		Float dry_heal = (water_sub * 2.25f + smoothstep(0.45f, 0.92f, wet) * 0.65f) * step_dt;
		dry = clamp(dry + dry_add - dry_heal, 0.0f, 1.0f);

		// Freeze Lock Coupling (Spike 5 Section II.2):
		//   wetness > 0.30 AND thermal < 0.28 -> FREEZE LOCK! slump rate strictly = 0 until warmed!
		Bool freeze_now = ite(was_frozen, (wet > 0.24f) & (therm < 0.34f), (wet > 0.30f) & (therm < 0.28f));
		freeze_r = clamp(freeze_r + ite(freeze_now, step_dt * 3.0f, -step_dt * 3.0f), 0.0f, 1.0f);

		UInt ctrl_flags = as<uint>(ctrl.deform1.w);
		Bool slump_en = (ctrl_flags & kDeformFlagSlumpEnabled) != 0u;

		Float slump_rate = def(0.0f);
		$if (tracked & ctrl.anim0.y >= 0.0f) {
			slump = clamp(ctrl.anim0.y, 0.0f, 1.0f);
			slump_rate = 0.0f;
		}
		$elif (slump_en) {
			$if (freeze_now) {
				// STRICTLY ZERO slump velocity while frozen!
				slump_rate = 0.0f;
			}
			$else {
				Float target_slump = smoothstep(0.32f, 0.85f, wet) * exposed * 0.92f;
				Float prev_slump = slump;
				Float sl_k = ite(target_slump > slump, 0.95f, 0.55f);
				slump = lerp(slump, target_slump, clamp(step_dt * sl_k, 0.0f, 1.0f));
				slump_rate = (slump - prev_slump) / max(step_dt, 1e-4f);
			};
		}
		$else {
			slump = 0.0f;
			slump_rate = 0.0f;
		};

		// Merge control animation/deformation channels with GPU integrated physical channels
		Var<HFGpuInstanceDeform> out_d = prev;
		$if (tracked) {
			out_d.anim0 = make_float4(ctrl.anim0.x, slump, ctrl.anim0.z, ctrl.anim0.w);
			out_d.anim1 = ctrl.anim1;
			out_d.deform0 = ctrl.deform0;
			UInt merged_flags = (ctrl_flags & ~kDeformFlagFreezeLocked) | ite(freeze_now, kDeformFlagFreezeLocked, 0u);
			out_d.deform1 = make_float4(ctrl.deform1.x, ctrl.deform1.y, ctrl.deform1.z, as<float>(merged_flags));
			out_d.crack0 = ctrl.crack0;
			out_d.crack1 = ctrl.crack1;
			out_d.peek_cutaway = ctrl.peek_cutaway;
		}
		$else {
			out_d.anim0 = make_float4(1.0f, slump, 0.0f, eu.env_rain_snow_temp.w);
			out_d.deform0 = make_float4(as<float>(0xFFFFFFFFu), as<float>(0xFFFFFFFFu), 0.0f, 1.0f);
			UInt merged_flags = ite(freeze_now, kDeformFlagFreezeLocked, 0u);
			out_d.deform1 = make_float4(0.15f, -1.0f, 1.0f, as<float>(merged_flags));
			out_d.peek_cutaway = make_float4(0.0f);
		};
		out_d.env_state = make_float4(wet, therm, snow, dry);
		out_d.coat_state = make_float4(paint_cov, paint_pal, clamp(shelter, 0.0f, 1.0f), freeze_r);

		dbuf.write(eid, out_d);
		srate_buf.write(eid, slump_rate);
	};

	// 3. Inject newly spawned debris fragments into GPU 512-slot pool (zero full-buffer CPU/GPU race!)
	Kernel1D k_inject_debris = [&](BufferVar<HFGpuDebris> debris,
									   BufferVar<HFGpuDebrisSpawnCmd> cmds,
									   BufferUInt cnt,
									   UInt cmd_count) noexcept {
		set_block_size(64u);
		UInt i = dispatch_id().x;
		$if (i >= cmd_count) {
			$return();
		};
		Var<HFGpuDebrisSpawnCmd> c = cmds.read(i);
		UInt slot = c.meta_slot.w & 0x3FFu;
		UInt seed = c.meta_slot.w >> 10u;
		$if (slot < kMaxDebrisSlots) {
			Var<HFGpuDebris> prev = debris.read(slot);
			$if ((prev.meta.w & 1u) != 0u) {
				// Overwriting a still-active slot -> account as cleanly reclaimed for 100% conservation!
				cnt.atomic(1u).fetch_add(1u);
			};
			Var<HFGpuDebris> d;
			d.pos_age = c.pos_life;
			d.vel_size = c.vel_size;
			d.rot_spin = c.rot_spin;
			d.meta = make_uint4(c.meta_slot.x, c.meta_slot.y, c.meta_slot.z, 1u | (seed << 1u));
			debris.write(slot, d);
			cnt.atomic(2u).fetch_add(1u);
		};
	};

	// 4. Cleanly reclaim all active debris slots (for scene reset / 50-cycle leak verification)
	Kernel1D k_clear_debris = [&](BufferVar<HFGpuDebris> debris, BufferUInt cnt) noexcept {
		set_block_size(128u);
		UInt i = dispatch_id().x;
		$if (i >= kMaxDebrisSlots) {
			$return();
		};
		Var<HFGpuDebris> d = debris.read(i);
		$if ((d.meta.w & 1u) != 0u) {
			cnt.atomic(1u).fetch_add(1u);
		};
		d.pos_age = make_float4(0.0f);
		d.vel_size = make_float4(0.0f);
		d.rot_spin = make_float4(0.0f);
		d.meta = make_uint4(0u);
		debris.write(i, d);
		$if (i == 0u) {
			cnt.write(0u, 0u);
		};
	};

	// 5. Clear debris 16x16 screen tile counts & per-frame active debris counter
	Kernel1D k_clear_debris_tiles = [&](BufferUInt t_cnt, BufferUInt cnt, UInt num_tiles) noexcept {
		set_block_size(256u);
		UInt i = dispatch_id().x;
		$if (i < num_tiles) {
			t_cnt.write(i, 0u);
		};
		$if (i == 0u) {
			cnt.write(0u, 0u);
		};
	};

	// 6. Step 512 GPU SDF debris physics (gravity + WorldBrickField SDF bounce + spin + auto reclaim)
	//    AND scatter visible debris directly into 16x16 screen tiles in a single ultra-fast kernel!
	Kernel1D k_step_and_cull_debris = [&](BufferVar<HFGpuDebris> debris,
											  VolumeFloat sdf_tex,
											  BufferUInt ind_grid,
											  BufferUInt cnt,
											  BufferUInt t_counts,
											  BufferUInt t_lists,
											  Var<HFSpike2Uniforms> u,
											  UInt tile_x,
											  UInt tile_y,
											  Float dt) noexcept {
		set_block_size(128u);
		UInt idx = dispatch_id().x;
		$if (idx >= kMaxDebrisSlots) {
			$return();
		};
		Var<HFGpuDebris> d = debris.read(idx);
		$if ((d.meta.w & 1u) == 0u) {
			$return();
		};

		Float step_dt = clamp(dt, 0.0f, 0.06f);
		Float life = d.pos_age.w - step_dt;
		$if (life <= 0.0f) {
			d.pos_age.w = 0.0f;
			d.meta.w = d.meta.w & ~1u;
			debris.write(idx, d);
			cnt.atomic(1u).fetch_add(1u);
			$return();
		};

		Float3 pos = d.pos_age.xyz();
		Float3 vel = d.vel_size.xyz();
		Float sz = max(d.vel_size.w, 0.025f);
		Float3 rot = d.rot_spin.xyz();
		Float spin = d.rot_spin.w;

		// Gravity & integration
		vel.y -= 14.8f * step_dt;
		pos += vel * step_dt;
		Float speed = length(vel);
		Float rot_scale = clamp(speed * 0.45f, 0.0f, 1.0f) * spin;
		rot += make_float3(rot_scale * 1.15f, rot_scale * 0.82f, rot_scale * 0.94f) * step_dt;

		// WorldBrickField SDF collision & bounce!
		Float sd_w = sample_world_sdf_debris(pos, sdf_tex, ind_grid, u);
		Float rad_c = sz * 0.72f;
		$if (sd_w < rad_c) {
			// Estimate world ground normal via compact central finite differences
			Float e = 0.045f;
			Float gx = sample_world_sdf_debris(pos + make_float3(e, 0.0f, 0.0f), sdf_tex, ind_grid, u) - sd_w;
			Float gy = sample_world_sdf_debris(pos + make_float3(0.0f, e, 0.0f), sdf_tex, ind_grid, u) - sd_w;
			Float gz = sample_world_sdf_debris(pos + make_float3(0.0f, 0.0f, e), sdf_tex, ind_grid, u) - sd_w;
			Float3 gn = make_float3(gx, gy, gz);
			Float gl = length(gn);
			Float3 nor = ite(gl > 1e-4f, gn / gl, make_float3(0.0f, 1.0f, 0.0f));
			pos += nor * (rad_c - sd_w + 0.004f);
			Float vn = dot(vel, nor);
			$if (vn < 0.0f) {
				Float rest = ite(d.meta.x == uint(HF_DEBRIS_MUD_CLUMP), 0.14f, 0.36f);
				vel -= nor * ((1.0f + rest) * vn);
				// Tangential rolling friction
				Float3 vt = vel - nor * dot(vel, nor);
				vel = nor * dot(vel, nor) + vt * 0.70f;
				spin *= 0.68f;
			};
		};
		// Hard safety floor
		$if (pos.y < -12.0f) {
			pos.y = -12.0f;
			vel = make_float3(0.0f);
		};

		d.pos_age = make_float4(pos, life);
		d.vel_size = make_float4(vel, sz);
		d.rot_spin = make_float4(rot, spin);
		debris.write(idx, d);

		cnt.atomic(0u).fetch_add(1u);

		// Project bounding sphere to screen 16x16 tiles!
		Float3 ro = u.cam_ro_focal.xyz();
		Float focal = u.cam_ro_focal.w;
		Float3 uu = u.cam_right_aspect.xyz();
		Float aspect = u.cam_right_aspect.w;
		Float3 vv = u.cam_up_tmax.xyz();
		Float t_max = u.cam_up_tmax.w;
		Float3 ww = u.cam_fwd_time.xyz();
		Float fw = cast<float>(u.view_screen.y);
		Float fh = cast<float>(u.view_screen.z);

		Float3 rel = pos - ro;
		Float rz = dot(rel, ww);
		Float bound_r = sz * 1.42f;
		$if (rz <= 0.15f | rz > t_max) {
			$return();
		};
		Float inv_z = focal / rz;
		Float sx_c = ((dot(rel, uu) * inv_z) / aspect * 0.5f + 0.5f) * fw;
		Float sy_c = (0.5f - (dot(rel, vv) * inv_z) * 0.5f) * fh;
		Float rx_px = (bound_r * inv_z / aspect) * 0.5f * fw + 2.0f;
		Float ry_px = (bound_r * inv_z) * 0.5f * fh + 2.0f;

		$if (sx_c + rx_px < 0.0f | sy_c + ry_px < 0.0f | sx_c - rx_px >= fw | sy_c - ry_px >= fh) {
			$return();
		};

		Int tx0 = clamp(cast<int>(floor((sx_c - rx_px) * (1.0f / float(kTileSize)))), 0, cast<int>(tile_x) - 1);
		Int ty0 = clamp(cast<int>(floor((sy_c - ry_px) * (1.0f / float(kTileSize)))), 0, cast<int>(tile_y) - 1);
		Int tx1 = clamp(cast<int>(floor((sx_c + rx_px) * (1.0f / float(kTileSize)))), 0, cast<int>(tile_x) - 1);
		Int ty1 = clamp(cast<int>(floor((sy_c + ry_px) * (1.0f / float(kTileSize)))), 0, cast<int>(tile_y) - 1);
		// Cap per-debris tile box to 12x12 so very close shards never bottleneck a single thread
		tx1 = min(tx1, tx0 + 11);
		ty1 = min(ty1, ty0 + 11);

		$for (ty, ty0, ty1 + 1) {
			$for (tx, tx0, tx1 + 1) {
				UInt t_idx = cast<uint>(ty) * tile_x + cast<uint>(tx);
				UInt slot = t_counts.atomic(t_idx).fetch_add(1u);
				$if (slot < kMaxDebrisPerTile) {
					t_lists.write(t_idx * kMaxDebrisPerTile + slot, idx);
				};
			};
		};
	};

	impl->sh_init_deform.emplace(p_device.compile(k_init_deform));
	impl->sh_env_integrator.emplace(p_device.compile(k_env_integrator));
	impl->sh_inject_debris.emplace(p_device.compile(k_inject_debris));
	impl->sh_clear_debris.emplace(p_device.compile(k_clear_debris));
	impl->sh_clear_debris_tiles.emplace(p_device.compile(k_clear_debris_tiles));
	impl->sh_step_and_cull_debris.emplace(p_device.compile(k_step_and_cull_debris));

	impl->pending_clear_all_gpu = true;
	impl->pending_clear_debris_gpu = false;

	auto t1 = Clock::now();
	impl->compile_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
	if (r_compile_ms) {
		*r_compile_ms = impl->compile_ms;
	}
	impl->ready = true;
	return true;
}

void HFDeformationSystem::set_entity_pose_params(uint32_t p_entity_id, const HFEntityPoseParamsPod &p_params) {
	if (p_entity_id == 0u || p_entity_id >= kMaxDeformEntities) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->mtx);
	EntityTrack &e = impl->entities[p_entity_id];
	if (!e.active) {
		e = EntityTrack{};
		e.active = true;
		e.entity_id = p_entity_id;
	}
	if (p_params.has_clock_mode) e.anim_clock_mode = p_params.anim_clock_mode;
	if (p_params.has_phase_offset) e.phase_offset = p_params.phase_offset;
	if (p_params.has_hitstop) e.hitstop_freeze_sec = std::max(e.hitstop_freeze_sec, p_params.hitstop_freeze_sec);
	if (p_params.has_move_vel) {
		for (int i = 0; i < 3; ++i) e.move_vel[i] = p_params.move_vel[i];
	}
	if (p_params.has_squash_y) {
		e.target_squash_y = std::clamp(p_params.squash_y, 0.55f, 1.55f);
		e.sim_squash_y = e.target_squash_y;
		e.sim_squash_vel = 0.0f;
	}
	if (p_params.has_squash_impulse) {
		e.sim_squash_vel += p_params.squash_impulse * 16.0f;
		e.sim_squash_y = std::clamp(e.sim_squash_y + p_params.squash_impulse * 0.55f, 0.62f, 1.45f);
	}
	if (p_params.has_arm_pose) {
		e.arm_action_pose = p_params.arm_action_pose;
		e.arm_action_phase = p_params.arm_action_phase;
	}
	if (p_params.has_hat_spring_impulse) {
		for (int i = 0; i < 3; ++i) {
			e.sim_hat_vel[i] += p_params.hat_spring_impulse[i] * 8.5f;
			e.sim_hat_tilt[i] = std::clamp(e.sim_hat_tilt[i] + p_params.hat_spring_impulse[i] * 0.45f, -0.95f, 0.95f);
		}
	}
	if (p_params.has_hat_tilt) {
		for (int i = 0; i < 3; ++i) {
			e.target_hat_tilt[i] = p_params.hat_tilt_rad[i];
			e.sim_hat_tilt[i] = p_params.hat_tilt_rad[i];
			e.sim_hat_vel[i] = 0.0f;
		}
	}
	if (p_params.has_breathe_amp) e.breathe_amp = std::clamp(p_params.breathe_amp, 0.0f, 0.15f);
	if (p_params.has_slump_enabled) e.slump_enabled = p_params.slump_enabled;
	if (p_params.has_slump_amount) e.manual_slump = p_params.slump_amount;
	if (p_params.has_shiver_amp) e.shiver_amp = std::clamp(p_params.shiver_amp, 0.0f, 1.0f);
	if (p_params.has_shell_voronoi) e.shell_voronoi_enabled = p_params.shell_voronoi_enabled;
	if (p_params.has_shell_mask) e.shell_chunk_bitmask = p_params.shell_chunk_bitmask;
	if (p_params.has_hollow_shell) e.hollow_shell = p_params.hollow_shell;
	if (p_params.has_split_offset) e.split_offset = std::clamp(p_params.split_offset, 0.0f, 1.5f);
	if (p_params.has_kintsugi_glow) e.kintsugi_glow = std::clamp(p_params.kintsugi_glow, 0.0f, 4.0f);
	if (p_params.has_kintsugi_wave_y) e.kintsugi_wave_y = p_params.kintsugi_wave_y;
	if (p_params.has_growth_t) {
		e.growth_enabled = true;
		e.growth_t = std::clamp(p_params.growth_t, 0.0f, 1.0f);
	}
	if (p_params.has_shelter_brim) {
		e.shelter_brim_radius = std::max(p_params.shelter_brim_radius, 0.0f);
		e.shelter_brim_height = std::max(p_params.shelter_brim_height, 0.5f);
		e.shelter_y_offset = p_params.shelter_y_offset;
	}
	if (p_params.has_env_override) {
		e.pending_hard_env_set = true;
		e.set_wet = std::clamp(p_params.init_wetness, 0.0f, 1.0f);
		e.set_thermal = std::clamp(p_params.init_thermal, 0.0f, 1.0f);
		e.set_snow = std::clamp(p_params.init_snow_frost, 0.0f, 1.0f);
		e.set_dry = std::clamp(p_params.init_dry_crack, 0.0f, 1.0f);
	}
	if (p_params.has_paint_override) {
		e.pending_paint_set = true;
		e.paint_cover = std::clamp(p_params.paint_cover, 0.0f, 1.0f);
		e.paint_palette = p_params.paint_palette;
	}
	if (p_params.has_hidden) e.hidden = p_params.hidden;
	if (p_params.has_porosity) e.porosity = std::clamp(p_params.porosity, 0.0f, 1.0f);
	if (p_params.has_base_smin_k) e.base_smin_k = std::max(p_params.base_smin_k, 0.0f);
	if (p_params.has_canopy_peek) {
		e.canopy_peek_focus[0] = p_params.canopy_peek_focus[0];
		e.canopy_peek_focus[1] = p_params.canopy_peek_focus[1];
		e.canopy_peek_focus[2] = p_params.canopy_peek_focus[2];
		e.canopy_peek_radius = std::clamp(p_params.canopy_peek_radius, 0.0f, 8.0f);
	}

	// Immediately latch on discrete pose/action commands so response latency is strictly <= 1 frame,
	// without breaking the authentic 12fps stepped clay cadence on continuous move_vel updates!
	const bool discrete_change =
			p_params.has_squash_y || p_params.has_squash_impulse ||
			p_params.has_arm_pose || p_params.has_hat_spring_impulse || p_params.has_hat_tilt ||
			p_params.has_slump_amount || p_params.has_shell_voronoi || p_params.has_shell_mask ||
			p_params.has_hollow_shell || p_params.has_split_offset ||
			p_params.has_kintsugi_glow || p_params.has_kintsugi_wave_y ||
			p_params.has_growth_t || p_params.has_env_override || p_params.has_paint_override ||
			p_params.has_hidden || p_params.has_hitstop;
	if (discrete_change) {
		e.force_latch = true;
	}
}

void HFDeformationSystem::remove_entity(uint32_t p_entity_id) {
	if (p_entity_id == 0u || p_entity_id >= kMaxDeformEntities) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->mtx);
	impl->entities[p_entity_id] = EntityTrack{};
}

void HFDeformationSystem::clear_all() {
	std::lock_guard<std::mutex> lock(impl->mtx);
	for (EntityTrack &e : impl->entities) {
		e = EntityTrack{};
	}
	impl->queued_debris_spawns.clear();
	impl->pending_clear_all_gpu = true;
	impl->pending_clear_debris_gpu = false;
	impl->shake_amp = 0.0f;
	impl->shake_x = 0.0f;
	impl->shake_y = 0.0f;
}

uint32_t HFDeformationSystem::peel_shell_chunks(
		uint32_t p_entity_id,
		const float p_local_hit[3],
		float p_radius,
		uint32_t p_target_count,
		uint64_t *r_new_mask) {
	if (p_entity_id == 0u || p_entity_id >= kMaxDeformEntities) {
		return 0u;
	}
	std::lock_guard<std::mutex> lock(impl->mtx);
	EntityTrack &e = impl->entities[p_entity_id];
	if (!e.active) {
		e = EntityTrack{};
		e.active = true;
		e.entity_id = p_entity_id;
	}
	e.shell_voronoi_enabled = true;
	e.hollow_shell = true;

	// Rank intact chunks by distance to p_local_hit so peeling starts right around the impact point
	// and cleanly strips ~1/3 of shell per heavy hit (3 hits strip the whole clown shell!).
	struct ChunkCand {
		uint32_t cid;
		float dist2;
	};
	std::vector<ChunkCand> cands;
	cands.reserve(64u);
	for (uint32_t cid = 0u; cid < 64u; ++cid) {
		if (((e.shell_chunk_bitmask >> cid) & 1ull) == 0ull) {
			continue;
		}
		float cpos[3];
		shell_chunk_center_approx(cid, cpos);
		float dx = cpos[0] - p_local_hit[0];
		float dy = cpos[1] - p_local_hit[1];
		float dz = cpos[2] - p_local_hit[2];
		float d2 = dx * dx + dy * dy + dz * dz;
		cands.push_back({ cid, d2 });
	}
	std::sort(cands.begin(), cands.end(), [](const ChunkCand &a, const ChunkCand &b) {
		return a.dist2 < b.dist2;
	});

	uint32_t want = std::max(p_target_count, 1u);
	if (cands.size() <= want + 4u) {
		// Finish cleanly on final blow so no stray 1-2 micro chips linger!
		want = static_cast<uint32_t>(cands.size());
	}
	uint32_t peeled = 0u;
	const float max_r2 = std::max(p_radius * p_radius * 6.0f, 4.0f);
	for (const ChunkCand &c : cands) {
		if (peeled >= want) {
			break;
		}
		if (c.dist2 <= max_r2 || peeled < want) {
			e.shell_chunk_bitmask &= ~(1ull << c.cid);
			++peeled;
		}
	}
	if (r_new_mask) {
		*r_new_mask = e.shell_chunk_bitmask;
	}
	e.force_latch = true;
	return peeled;
}

uint32_t HFDeformationSystem::add_porcelain_crack(uint32_t p_entity_id, const float p_local_hit[3], float p_radius) {
	if (p_entity_id == 0u || p_entity_id >= kMaxDeformEntities) {
		return 0u;
	}
	std::lock_guard<std::mutex> lock(impl->mtx);
	EntityTrack &e = impl->entities[p_entity_id];
	if (!e.active) {
		e = EntityTrack{};
		e.active = true;
		e.entity_id = p_entity_id;
	}
	float r = std::clamp(p_radius, 0.12f, 1.5f);
	if (e.crack_count == 0u) {
		e.crack0[0] = p_local_hit[0];
		e.crack0[1] = p_local_hit[1];
		e.crack0[2] = p_local_hit[2];
		e.crack0[3] = r;
		e.crack_count = 1u;
	} else {
		e.crack1[0] = p_local_hit[0];
		e.crack1[1] = p_local_hit[1];
		e.crack1[2] = p_local_hit[2];
		e.crack1[3] = r;
		e.crack_count = 2u;
	}
	e.force_latch = true;
	return e.crack_count;
}

void HFDeformationSystem::apply_entity_env_impulse(
		uint32_t p_entity_id,
		float p_wet_add,
		float p_thermal_target,
		float p_thermal_blend,
		float p_snow_mul,
		float p_dry_mul,
		float p_paint_cover,
		int32_t p_paint_palette) {
	if (p_entity_id == 0u || p_entity_id >= kMaxDeformEntities) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->mtx);
	EntityTrack &e = impl->entities[p_entity_id];
	if (!e.active) {
		e = EntityTrack{};
		e.active = true;
		e.entity_id = p_entity_id;
	}
	e.pending_env_impulse = true;
	e.imp_wet_add = std::clamp(e.imp_wet_add + p_wet_add, -1.0f, 1.0f);
	e.imp_thermal_target = std::clamp(p_thermal_target, 0.0f, 1.0f);
	e.imp_thermal_blend = std::clamp(std::max(e.imp_thermal_blend, p_thermal_blend), 0.0f, 1.0f);
	e.imp_snow_mul = std::min(e.imp_snow_mul, std::clamp(p_snow_mul, 0.0f, 1.0f));
	e.imp_dry_mul = std::min(e.imp_dry_mul, std::clamp(p_dry_mul, 0.0f, 1.0f));
	if (p_paint_cover >= 0.0f) {
		e.pending_paint_set = true;
		e.paint_cover = std::clamp(p_paint_cover, 0.0f, 1.0f);
		if (p_paint_palette >= 0) {
			e.paint_palette = static_cast<uint32_t>(p_paint_palette);
		}
	}
	e.force_latch = true;
}

void HFDeformationSystem::trigger_hitstop(uint32_t p_entity_id, float p_freeze_sec, float p_shake_amp) {
	std::lock_guard<std::mutex> lock(impl->mtx);
	if (p_entity_id > 0u && p_entity_id < kMaxDeformEntities) {
		EntityTrack &e = impl->entities[p_entity_id];
		if (!e.active) {
			e = EntityTrack{};
			e.active = true;
			e.entity_id = p_entity_id;
		}
		e.hitstop_freeze_sec = std::max(e.hitstop_freeze_sec, std::max(p_freeze_sec, 0.0f));
		e.force_latch = true;
	}
	impl->shake_amp = std::max(impl->shake_amp, std::clamp(p_shake_amp, 0.0f, 1.0f));
}

void HFDeformationSystem::impulse_hat_spring(uint32_t p_entity_id, const float p_impulse_rad[3]) {
	if (p_entity_id == 0u || p_entity_id >= kMaxDeformEntities) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->mtx);
	EntityTrack &e = impl->entities[p_entity_id];
	if (!e.active) {
		e = EntityTrack{};
		e.active = true;
		e.entity_id = p_entity_id;
	}
	for (int i = 0; i < 3; ++i) {
		e.sim_hat_vel[i] += p_impulse_rad[i] * 9.5f;
		e.sim_hat_tilt[i] = std::clamp(e.sim_hat_tilt[i] + p_impulse_rad[i] * 0.45f, -0.95f, 0.95f);
	}
	e.force_latch = true;
}

void HFDeformationSystem::impulse_squash(uint32_t p_entity_id, float p_impulse) {
	if (p_entity_id == 0u || p_entity_id >= kMaxDeformEntities) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->mtx);
	EntityTrack &e = impl->entities[p_entity_id];
	if (!e.active) {
		e = EntityTrack{};
		e.active = true;
		e.entity_id = p_entity_id;
	}
	e.sim_squash_vel += p_impulse * 15.0f;
	e.sim_squash_y = std::clamp(e.sim_squash_y + p_impulse * 0.55f, 0.62f, 1.45f);
	e.force_latch = true;
}

void HFDeformationSystem::set_entity_hidden(uint32_t p_entity_id, bool p_hidden) {
	if (p_entity_id == 0u || p_entity_id >= kMaxDeformEntities) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->mtx);
	EntityTrack &e = impl->entities[p_entity_id];
	if (!e.active) {
		e = EntityTrack{};
		e.active = true;
		e.entity_id = p_entity_id;
	}
	e.hidden = p_hidden;
	e.force_latch = true;
}

uint32_t HFDeformationSystem::spawn_debris_burst(const HFDebrisSpawnRequestPod &p_req) {
	std::lock_guard<std::mutex> lock(impl->mtx);
	uint32_t n = std::min(p_req.count, kMaxDebrisSlots);
	if (n == 0u) {
		return 0u;
	}
	uint32_t rng = p_req.seed * 747796405u + 2891336453u + impl->debris_write_cursor * 17u;
	uint32_t spawned = 0u;
	for (uint32_t i = 0u; i < n; ++i) {
		if (impl->queued_debris_spawns.size() >= kMaxDebrisSlots) {
			break;
		}
		float theta = lcg_float01(rng) * 2.0f * kPiDef;
		float u = lcg_float01(rng) * 2.0f - 1.0f;
		float s = std::sqrt(std::max(1.0f - u * u, 0.0f));
		float dir[3] = { s * std::cos(theta), std::fabs(u) * 0.75f + 0.35f, s * std::sin(theta) };
		dir[0] += p_req.dir_bias[0] * 0.65f;
		dir[1] += p_req.dir_bias[1] * 0.65f;
		dir[2] += p_req.dir_bias[2] * 0.65f;
		float dl = std::sqrt(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
		if (dl < 1e-4f) dl = 1.0f;
		dir[0] /= dl; dir[1] /= dl; dir[2] /= dl;

		float spd = p_req.speed_min + (p_req.speed_max - p_req.speed_min) * lcg_float01(rng);
		float sz = p_req.size_min + (p_req.size_max - p_req.size_min) * lcg_float01(rng);
		float off_r = p_req.spread_radius * std::cbrt(lcg_float01(rng));

		uint32_t slot = impl->debris_write_cursor % kMaxDebrisSlots;
		impl->debris_write_cursor = (impl->debris_write_cursor + 1u) % kMaxDebrisSlots;

		HFGpuDebrisSpawnCmd cmd = {};
		cmd.pos_life = make_float4(
				p_req.origin[0] + dir[0] * off_r,
				p_req.origin[1] + (lcg_float01(rng) - 0.35f) * p_req.spread_radius * 1.4f,
				p_req.origin[2] + dir[2] * off_r,
				std::max(p_req.lifetime_sec * (0.75f + 0.5f * lcg_float01(rng)), 0.35f));
		cmd.vel_size = make_float4(dir[0] * spd, dir[1] * spd + 1.4f, dir[2] * spd, sz);
		cmd.rot_spin = make_float4(
				lcg_float01(rng) * 6.283f,
				lcg_float01(rng) * 6.283f,
				lcg_float01(rng) * 6.283f,
				4.5f + lcg_float01(rng) * 9.5f);
		uint32_t pal = p_req.palette_idx;
		if (p_req.style == HF_DEBRIS_LACQUER_SHELL && pal == 0u) {
			// Distribute Paint-Guild signature Crimson / Fake Gold / Cobalt across lacquer chunks!
			pal = 1u + (i % 3u);
		}
		uint32_t seed_bits = (lcg_next(rng) & 0x3FFFFFu);
		cmd.meta_slot = make_uint4(p_req.style, p_req.mat_id, pal, (slot & 0x3FFu) | (seed_bits << 10u));
		impl->queued_debris_spawns.push_back(cmd);
		++spawned;
	}
	return spawned;
}

void HFDeformationSystem::clear_debris() {
	std::lock_guard<std::mutex> lock(impl->mtx);
	impl->queued_debris_spawns.clear();
	impl->pending_clear_debris_gpu = true;
}

uint32_t HFDeformationSystem::get_active_debris_count() const noexcept {
	std::lock_guard<std::mutex> lock(impl->mtx);
	return impl->cached_active_debris;
}

void HFDeformationSystem::step_cpu(
		float p_dt,
		float p_time_sec,
		HFSceneManager &p_scene,
		std::vector<HFLocalEnvVolumePod> &r_auto_env_volumes) {
	r_auto_env_volumes.clear();
	const float dt = std::clamp(p_dt, 0.0f, 0.08f);

	std::lock_guard<std::mutex> lock(impl->mtx);

	// Decay hitstop camera shake
	if (impl->shake_amp > 1e-4f) {
		impl->shake_amp = std::max(impl->shake_amp - dt * 1.45f, 0.0f);
		impl->shake_x = std::sin(p_time_sec * 64.0f) * impl->shake_amp;
		impl->shake_y = std::cos(p_time_sec * 53.0f) * impl->shake_amp * 0.75f;
	} else {
		impl->shake_x = 0.0f;
		impl->shake_y = 0.0f;
	}

	uint32_t auto_shelters = 0u;
	for (uint32_t eid = 1u; eid < kMaxDeformEntities; ++eid) {
		EntityTrack &e = impl->entities[eid];
		if (!e.active) {
			continue;
		}

		// 1. Hitstop freeze timer & dual-track clock update
		bool in_hitstop = false;
		if (e.hitstop_freeze_sec > 0.0f) {
			e.hitstop_freeze_sec = std::max(e.hitstop_freeze_sec - dt, 0.0f);
			in_hitstop = true;
		} else {
			e.sim_time = double(p_time_sec);
		}

		// 2. Step continuous second-order springs (Squash & Stretch + Hat Tilt!)
		if (!in_hitstop && dt > 0.0f) {
			// Squash spring (k=145, damp=12.5 -> snappy 0.18s clay bounce!)
			float f_sq = (e.target_squash_y - e.sim_squash_y) * 145.0f - e.sim_squash_vel * 12.5f;
			e.sim_squash_vel += f_sq * dt;
			e.sim_squash_y = std::clamp(e.sim_squash_y + e.sim_squash_vel * dt, 0.58f, 1.48f);

			// Hat second-order spring tilt (k=72, damp=5.8 -> lively comical hat wobble!)
			for (int a = 0; a < 3; ++a) {
				float f_ht = (e.target_hat_tilt[a] - e.sim_hat_tilt[a]) * 72.0f - e.sim_hat_vel[a] * 5.8f;
				e.sim_hat_vel[a] += f_ht * dt;
				e.sim_hat_tilt[a] = std::clamp(e.sim_hat_tilt[a] + e.sim_hat_vel[a] * dt, -1.05f, 1.05f);
			}
		}

		// 3. Latch visual outputs according to anim_clock_mode!
		//    STEPPED_12FPS: strictly updates ONLY when floor((t + phase) * 12.0 + 1e-4) advances -> exact 5-frame period @ 60fps!
		bool should_latch = e.force_latch;
		if (e.anim_clock_mode == HF_CLOCK_STEPPED_12FPS) {
			int64_t q_step = static_cast<int64_t>(std::floor((e.sim_time + double(e.phase_offset)) * 12.0 + 1e-4));
			if (q_step != e.last_quantized_step) {
				e.last_quantized_step = q_step;
				should_latch = true;
			}
			if (should_latch) {
				e.latched_t_pose = float(double(q_step) / 12.0);
				e.latched_fp_phase = static_cast<uint32_t>(((q_step % 3) + 3) % 3);
				e.latched_squash_y = e.sim_squash_y;
				for (int a = 0; a < 3; ++a) {
					e.latched_hat_tilt[a] = e.sim_hat_tilt[a];
				}
				e.latched_breathe_y = (e.breathe_amp > 1e-4f) ? (std::sin(e.latched_t_pose * 2.8f + e.phase_offset) * e.breathe_amp) : 0.0f;
			}
		} else {
			e.latched_t_pose = float(e.sim_time + double(e.phase_offset));
			e.latched_fp_phase = 0u;
			e.latched_squash_y = e.sim_squash_y;
			for (int a = 0; a < 3; ++a) {
				e.latched_hat_tilt[a] = e.sim_hat_tilt[a];
			}
			e.latched_breathe_y = (e.breathe_amp > 1e-4f) ? (std::sin(e.latched_t_pose * 2.8f + e.phase_offset) * e.breathe_amp) : 0.0f;
		}
		e.force_latch = false;

		// 4. Push additive pose offset, hidden flag & AABB expansion to HFSceneManager
		float pos_off[3] = { 0.0f, e.latched_breathe_y, 0.0f };
		if (in_hitstop) {
			// Crisp micro hit-shake vibration during 0.06s hitstop freeze!
			pos_off[0] += std::sin(p_time_sec * 110.0f) * 0.025f;
			pos_off[2] += std::cos(p_time_sec * 95.0f) * 0.025f;
		}
		float pad_extra = std::max(e.split_offset * 1.15f, std::fabs(e.latched_squash_y - 1.0f) * 0.45f);
		if (e.slump_enabled) {
			pad_extra = std::max(pad_extra, 0.25f);
		}
		p_scene.set_instance_pose_offset(eid, pos_off, e.latched_hat_tilt, 1.0f, e.hidden, pad_extra);

		// 5. Auto-emit "Private Sky" Conical Hat-Brim SHELTER_VOLUME below any wide-brim hat!
		if (e.shelter_brim_radius > 0.05f && !e.hidden && auto_shelters < kMaxAutoEnvVolumes) {
			float wpos[3] = { 0.0f, 0.0f, 0.0f };
			if (p_scene.get_instance_world_info(eid, nullptr, wpos, nullptr)) {
				HFLocalEnvVolumePod sh = {};
				sh.type = HF_ENV_VOL_SHELTER;
				sh.pos[0] = wpos[0];
				sh.pos[1] = wpos[1] + e.shelter_y_offset; // Right under brim rim -> hat top stays WET/SNOWY, shoulders DRY!
				sh.pos[2] = wpos[2];
				sh.extents[0] = e.shelter_brim_radius;
				sh.extents[1] = e.shelter_brim_height;
				sh.extents[2] = e.shelter_brim_radius;
				sh.param0 = 0.06f; // crisp brim shelter falloff
				sh.param1 = 1.0f;  // conical hat-brim shelter
				r_auto_env_volumes.push_back(sh);
				++auto_shelters;
			}
		}

		// 6. Pack host control struct for Pass 0B GPU EnvPhysicalIntegrator
		HFGpuDeformControl c = {};
		float eff_squash = e.latched_squash_y * (1.0f + e.latched_breathe_y * 0.85f);
		c.anim0 = make_float4(eff_squash, e.manual_slump, e.shiver_amp, e.latched_t_pose);
		c.anim1 = make_float4(e.move_vel[0], e.move_vel[1], e.move_vel[2], e.arm_action_phase);

		uint32_t mask_lo = static_cast<uint32_t>(e.shell_chunk_bitmask & 0xFFFFFFFFull);
		uint32_t mask_hi = static_cast<uint32_t>((e.shell_chunk_bitmask >> 32u) & 0xFFFFFFFFull);
		c.deform0 = make_float4(u32_to_f32_bits(mask_lo), u32_to_f32_bits(mask_hi), e.split_offset, e.growth_t);

		float integrity = float(popcount64(e.shell_chunk_bitmask)) / 64.0f;
		uint32_t pflags = (e.crack_count & 0xFFu);
		if (e.anim_clock_mode == HF_CLOCK_STEPPED_12FPS) pflags |= kDeformFlag12Fps;
		if (e.shell_voronoi_enabled) pflags |= kDeformFlagShellVoronoi;
		if (e.hollow_shell) pflags |= kDeformFlagHollowShell;
		if (e.hidden) pflags |= kDeformFlagHidden;
		if (e.growth_enabled) pflags |= kDeformFlagGrowthEnabled;
		if (e.slump_enabled) pflags |= kDeformFlagSlumpEnabled;
		if (e.shiver_amp > 0.05f) pflags |= kDeformFlagShiverCore;
		pflags |= ((e.arm_action_pose & 0xFFu) << 16u);
		pflags |= ((e.latched_fp_phase & 0xFFu) << 24u);
		c.deform1 = make_float4(e.kintsugi_glow, e.kintsugi_wave_y, integrity, u32_to_f32_bits(pflags));

		c.env_impulse = make_float4(e.imp_wet_add, e.imp_thermal_target, e.imp_thermal_blend, e.imp_snow_mul);
		c.env_extra = make_float4(e.imp_dry_mul, e.porosity, e.paint_cover, float(e.paint_palette));
		c.env_set_val = make_float4(e.set_wet, e.set_thermal, e.set_snow, e.set_dry);
		c.crack0 = make_float4(e.crack0[0], e.crack0[1], e.crack0[2], e.crack0[3]);
		c.crack1 = make_float4(e.crack1[0], e.crack1[1], e.crack1[2], e.crack1[3]);
		c.peek_cutaway = make_float4(e.canopy_peek_focus[0], e.canopy_peek_focus[1], e.canopy_peek_focus[2], e.canopy_peek_radius);

		uint32_t ops = 8u; // bit 3 = tracked
		if (e.pending_hard_env_set) ops |= 1u;
		if (e.pending_env_impulse) ops |= 2u;
		if (e.pending_paint_set) ops |= 4u;
		c.ctrl_ops = make_uint4(ops, 0u, 0u, 0u);
		impl->host_ctrl[eid] = c;

		// Consume one-shot triggers after staging into host_ctrl
		e.manual_slump = -1.0f;
		e.pending_hard_env_set = false;
		e.pending_env_impulse = false;
		e.imp_wet_add = 0.0f;
		e.imp_thermal_blend = 0.0f;
		e.imp_snow_mul = 1.0f;
		e.imp_dry_mul = 1.0f;
		e.pending_paint_set = false;
	}
	impl->last_auto_shelters = auto_shelters;
}

void HFDeformationSystem::sync_and_record_pass0b(
		CommandList &p_cmd_list,
		const HFWorldGpuView &p_wv,
		const HFSceneGpuView &p_sv,
		Buffer<HFGpuEnvVolume> &p_env_vols,
		const HFGpuEnvLightingUniforms &p_eu,
		const HFSpike2Uniforms &p_u,
		float p_dt,
		uint32_t p_screen_w,
		uint32_t p_screen_h) {
	if (!impl || !impl->ready) {
		return;
	}

	uint32_t tx = std::min((p_screen_w + kTileSize - 1u) / kTileSize, kMaxTileX);
	uint32_t ty = std::min((p_screen_h + kTileSize - 1u) / kTileSize, kMaxTileY);
	impl->current_tile_x = tx;
	impl->current_tile_y = ty;
	const uint32_t num_tiles = tx * ty;

	bool do_clear_all = false;
	bool do_clear_debris = false;
	uint32_t spawn_cnt = 0u;
	uint32_t max_tracked_eid = 0u;
	{
		std::lock_guard<std::mutex> lock(impl->mtx);
		do_clear_all = impl->pending_clear_all_gpu;
		impl->pending_clear_all_gpu = false;
		do_clear_debris = impl->pending_clear_debris_gpu;
		impl->pending_clear_debris_gpu = false;

		spawn_cnt = static_cast<uint32_t>(std::min<size_t>(impl->queued_debris_spawns.size(), kMaxDebrisSlots));
		for (uint32_t i = 0u; i < spawn_cnt; ++i) {
			impl->host_spawn_cmds[i] = impl->queued_debris_spawns[i];
		}
		impl->queued_debris_spawns.clear();

		for (uint32_t eid = 1u; eid < kMaxDeformEntities; ++eid) {
			if (impl->entities[eid].active) {
				max_tracked_eid = eid;
			}
		}
	}

	if (do_clear_all) {
		p_cmd_list << (*impl->sh_init_deform)(impl->deform_buf, impl->readback_slump_rate_buf, impl->debris_buf, impl->debris_counters, kMaxDeformEntities)
							  .dispatch(kMaxDeformEntities);
	}
	if (do_clear_debris && !do_clear_all) {
		p_cmd_list << (*impl->sh_clear_debris)(impl->debris_buf, impl->debris_counters)
							  .dispatch(kMaxDebrisSlots);
	}

	// Upload only up to max_tracked_eid + 1 control structs (tiny: e.g. 64 entities = 10 KB!)
	if (max_tracked_eid > 0u) {
		uint32_t upload_n = std::min(max_tracked_eid + 1u, kMaxDeformEntities);
		p_cmd_list << impl->ctrl_buf.view(0u, upload_n).copy_from(impl->host_ctrl.data());
	}

	// Run Pass 0B EnvPhysicalIntegrator across all tracked + active entity IDs (also syncs hidden/shattered entities!)
	uint32_t dispatch_eids = std::min(std::max(max_tracked_eid + 1u, p_sv.instance_count + 1u), kMaxDeformEntities);
	if (p_sv.instances_buf && p_sv.inst_id_to_idx_buf && dispatch_eids > 1u) {
		p_cmd_list << (*impl->sh_env_integrator)(
							  *p_sv.instances_buf,
							  *p_sv.inst_id_to_idx_buf,
							  impl->ctrl_buf,
							  impl->deform_buf,
							  impl->readback_slump_rate_buf,
							  p_env_vols,
							  p_eu,
							  dispatch_eids,
							  p_sv.instance_count,
							  p_dt)
							  .dispatch(dispatch_eids);
	}

	// Inject newly spawned debris bursts & run GPU physics + 16x16 tile scatter
	if (spawn_cnt > 0u) {
		p_cmd_list << impl->debris_spawn_buf.view(0u, spawn_cnt).copy_from(impl->host_spawn_cmds.data())
				   << (*impl->sh_inject_debris)(impl->debris_buf, impl->debris_spawn_buf, impl->debris_counters, spawn_cnt)
							  .dispatch(spawn_cnt);
	}

	p_cmd_list << (*impl->sh_clear_debris_tiles)(impl->tile_debris_counts_buf, impl->debris_counters, num_tiles)
						  .dispatch(num_tiles);

	if (p_wv.sdf_atlas && p_wv.indirection_grid) {
		p_cmd_list << (*impl->sh_step_and_cull_debris)(
							  impl->debris_buf,
							  *p_wv.sdf_atlas,
							  *p_wv.indirection_grid,
							  impl->debris_counters,
							  impl->tile_debris_counts_buf,
							  impl->tile_debris_lists_buf,
							  p_u,
							  tx,
							  ty,
							  p_dt)
							  .dispatch(kMaxDebrisSlots);
	}
}

HFEntityPhysicalStatePod HFDeformationSystem::readback_entity_physical_state(Stream &p_stream, uint32_t p_entity_id) {
	HFEntityPhysicalStatePod out;
	out.entity_id = p_entity_id;
	if (!impl || !impl->ready || p_entity_id == 0u || p_entity_id >= kMaxDeformEntities) {
		return out;
	}
	HFGpuInstanceDeform gd = {};
	float sr = 0.0f;
	p_stream
			<< impl->deform_buf.view(p_entity_id, 1u).copy_to(&gd)
			<< impl->readback_slump_rate_buf.view(p_entity_id, 1u).copy_to(&sr)
			<< synchronize();

	uint32_t pflags = f32_to_u32_bits(gd.deform1.w);
	uint64_t mask = uint64_t(f32_to_u32_bits(gd.deform0.x)) | (uint64_t(f32_to_u32_bits(gd.deform0.y)) << 32u);

	out.valid = true;
	out.wetness = gd.env_state.x;
	out.thermal = gd.env_state.y;
	out.snow_frost = gd.env_state.z;
	out.dry_crack_scorch = gd.env_state.w;
	out.shelter_factor = gd.coat_state.z;
	out.slump_amount = gd.anim0.y;
	out.slump_rate = sr;
	out.freeze_ratio = gd.coat_state.w;
	out.freeze_locked = (pflags & kDeformFlagFreezeLocked) != 0u;
	out.shell_integrity = gd.deform1.z;
	out.intact_shell_chunks = popcount64(mask);
	out.split_offset = gd.deform0.z;
	out.kintsugi_glow = gd.deform1.x;
	out.growth_t = gd.deform0.w;
	out.t_pose = gd.anim0.w;
	out.fingerprint_phase = (pflags >> 24u) & 0xFFu;
	out.anim_clock_mode = ((pflags & kDeformFlag12Fps) != 0u) ? HF_CLOCK_STEPPED_12FPS : HF_CLOCK_CONTINUOUS_NATIVE;
	out.crack_count = pflags & 0xFFu;
	out.hidden = (pflags & kDeformFlagHidden) != 0u;
	return out;
}

void HFDeformationSystem::refresh_gpu_counters(Stream &p_stream) {
	if (!impl || !impl->ready) {
		return;
	}
	std::array<uint32_t, 16u> c = {};
	p_stream << impl->debris_counters.copy_to(c.data()) << synchronize();
	std::lock_guard<std::mutex> lock(impl->mtx);
	impl->cached_active_debris = c[0];
	impl->cached_reclaimed_debris = c[1];
	impl->cached_spawned_debris = c[2];
}

HFDeformGpuView HFDeformationSystem::get_gpu_view() const noexcept {
	HFDeformGpuView v;
	if (impl && impl->ready) {
		v.deform_buf = &impl->deform_buf;
		v.debris_buf = &impl->debris_buf;
		v.tile_debris_counts_buf = &impl->tile_debris_counts_buf;
		v.tile_debris_lists_buf = &impl->tile_debris_lists_buf;
		v.active_debris_hint = impl->cached_active_debris;
		v.tile_x = impl->current_tile_x;
		v.tile_y = impl->current_tile_y;
	}
	return v;
}

HFDeformationStatsPod HFDeformationSystem::get_stats() const noexcept {
	HFDeformationStatsPod s;
	if (!impl) {
		return s;
	}
	std::lock_guard<std::mutex> lock(impl->mtx);
	for (uint32_t i = 1u; i < kMaxDeformEntities; ++i) {
		if (impl->entities[i].active) {
			++s.tracked_entities;
			if (impl->entities[i].anim_clock_mode == HF_CLOCK_STEPPED_12FPS) {
				++s.stepped_12fps_entities;
			} else {
				++s.continuous_entities;
			}
		}
	}
	s.auto_shelter_volumes = impl->last_auto_shelters;
	s.debris_pool_capacity = kMaxDebrisSlots;
	s.active_debris_count = impl->cached_active_debris;
	s.spawned_debris_total = impl->cached_spawned_debris;
	s.reclaimed_debris_total = impl->cached_reclaimed_debris;
	s.camera_shake_x = impl->shake_x;
	s.camera_shake_y = impl->shake_y;
	// deform(512KB) + ctrl(640KB) + debris(64KB) + debris tiles(2.8MB) = ~4 MB
	s.vram_deform_mb = 4u;
	s.compile_ms = impl->compile_ms;
	return s;
}

double HFDeformationSystem::get_compile_ms() const noexcept {
	return impl ? impl->compile_ms : 0.0;
}

bool HFDeformationSystem::is_ready() const noexcept {
	return impl && impl->ready;
}

void HFDeformationSystem::release() noexcept {
	if (!impl) {
		return;
	}
	impl->sh_init_deform.reset();
	impl->sh_env_integrator.reset();
	impl->sh_inject_debris.reset();
	impl->sh_clear_debris.reset();
	impl->sh_clear_debris_tiles.reset();
	impl->sh_step_and_cull_debris.reset();

	impl->deform_buf = {};
	impl->ctrl_buf = {};
	impl->readback_slump_rate_buf = {};
	impl->debris_buf = {};
	impl->debris_spawn_buf = {};
	impl->debris_counters = {};
	impl->tile_debris_counts_buf = {};
	impl->tile_debris_lists_buf = {};

	impl->ready = false;
}

#else

struct HFDeformationSystem::Impl {};
HFDeformationSystem::HFDeformationSystem() = default;
HFDeformationSystem::~HFDeformationSystem() = default;
bool HFDeformationSystem::initialize(luisa::compute::Device &, double *) { return false; }
void HFDeformationSystem::release() noexcept {}
bool HFDeformationSystem::is_ready() const noexcept { return false; }
void HFDeformationSystem::set_entity_pose_params(uint32_t, const hf::HFEntityPoseParamsPod &) {}
void HFDeformationSystem::remove_entity(uint32_t) {}
void HFDeformationSystem::clear_all() {}
uint32_t HFDeformationSystem::peel_shell_chunks(uint32_t, const float[3], float, uint32_t, uint64_t *) { return 0u; }
uint32_t HFDeformationSystem::add_porcelain_crack(uint32_t, const float[3], float) { return 0u; }
void HFDeformationSystem::apply_entity_env_impulse(uint32_t, float, float, float, float, float, float, int32_t) {}
void HFDeformationSystem::trigger_hitstop(uint32_t, float, float) {}
void HFDeformationSystem::impulse_hat_spring(uint32_t, const float[3]) {}
void HFDeformationSystem::impulse_squash(uint32_t, float) {}
void HFDeformationSystem::set_entity_hidden(uint32_t, bool) {}
uint32_t HFDeformationSystem::spawn_debris_burst(const hf::HFDebrisSpawnRequestPod &) { return 0u; }
void HFDeformationSystem::clear_debris() {}
uint32_t HFDeformationSystem::get_active_debris_count() const noexcept { return 0u; }
void HFDeformationSystem::step_cpu(float, float, HFSceneManager &, std::vector<hf::HFLocalEnvVolumePod> &) {}
void HFDeformationSystem::sync_and_record_pass0b(luisa::compute::CommandList &, const hf::HFWorldGpuView &, const hf::HFSceneGpuView &, luisa::compute::Buffer<HFGpuEnvVolume> &, const HFGpuEnvLightingUniforms &, const HFSpike2Uniforms &, float, uint32_t, uint32_t) {}
hf::HFEntityPhysicalStatePod HFDeformationSystem::readback_entity_physical_state(luisa::compute::Stream &, uint32_t) { return {}; }
void HFDeformationSystem::refresh_gpu_counters(luisa::compute::Stream &) {}
hf::HFDeformGpuView HFDeformationSystem::get_gpu_view() const noexcept { return {}; }
hf::HFDeformationStatsPod HFDeformationSystem::get_stats() const noexcept { return {}; }
double HFDeformationSystem::get_compile_ms() const noexcept { return 0.0; }

#endif // HF_LUISA_RENDERER_ENABLED
