#include "hf_scene_manager.h"
#include "hf_sdf_ir_dsl.h"
#include "hf_voxel_gpu_resources.h"

#ifdef HF_LUISA_RENDERER_ENABLED

#include <luisa/dsl/dispatch_indirect.h>
#include <luisa/dsl/sugar.h>
#include <luisa/dsl/syntax.h>
#include <luisa/runtime/buffer.h>
#include <luisa/runtime/command_list.h>
#include <luisa/runtime/device.h>
#include <luisa/runtime/dispatch_buffer.h>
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

namespace {

static constexpr float kPi = 3.14159265359f;

struct Mat34 {
	// Row-major 3x3 linear basis (with uniform scale embedded) + translation t
	float m[3][3] = { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } };
	float t[3] = { 0, 0, 0 };
	float scale = 1.0f;
};

static inline Mat34 make_mat34_trs(const float p_pos[3], const float p_rot[3], float p_scale) {
	const float s = std::max(std::fabs(p_scale), 0.02f);
	const float cx = std::cos(p_rot[0]), sx = std::sin(p_rot[0]);
	const float cy = std::cos(p_rot[1]), sy = std::sin(p_rot[1]);
	const float cz = std::cos(p_rot[2]), sz = std::sin(p_rot[2]);

	// R = Rz * Ry * Rx (matches inverse rot_inv_euler order!)
	Mat34 out;
	out.scale = s;
	out.m[0][0] = (cz * cy) * s;
	out.m[0][1] = (cz * sy * sx - sz * cx) * s;
	out.m[0][2] = (cz * sy * cx + sz * sx) * s;

	out.m[1][0] = (sz * cy) * s;
	out.m[1][1] = (sz * sy * sx + cz * cx) * s;
	out.m[1][2] = (sz * sy * cx - cz * sx) * s;

	out.m[2][0] = (-sy) * s;
	out.m[2][1] = (cy * sx) * s;
	out.m[2][2] = (cy * cx) * s;

	out.t[0] = p_pos[0];
	out.t[1] = p_pos[1];
	out.t[2] = p_pos[2];
	return out;
}

static inline Mat34 mul_mat34(const Mat34 &a, const Mat34 &b) {
	Mat34 c;
	c.scale = a.scale * b.scale;
	for (int r = 0; r < 3; ++r) {
		for (int col = 0; col < 3; ++col) {
			c.m[r][col] = a.m[r][0] * b.m[0][col] + a.m[r][1] * b.m[1][col] + a.m[r][2] * b.m[2][col];
		}
		c.t[r] = a.m[r][0] * b.t[0] + a.m[r][1] * b.t[1] + a.m[r][2] * b.t[2] + a.t[r];
	}
	return c;
}

static inline void invert_mat34_uniform(const Mat34 &a, float r_inv_rows[3][4], float r_fwd_unit[3][3]) {
	const float inv_s = 1.0f / std::max(a.scale, 1e-4f);
	const float inv_s2 = inv_s * inv_s;
	// Unit rotation matrix R = a.m / s; Inverse linear part = R^T / s = a.m^T / s^2
	for (int r = 0; r < 3; ++r) {
		for (int c = 0; c < 3; ++c) {
			r_fwd_unit[r][c] = a.m[r][c] * inv_s;
			r_inv_rows[r][c] = a.m[c][r] * inv_s2;
		}
		r_inv_rows[r][3] = -(r_inv_rows[r][0] * a.t[0] + r_inv_rows[r][1] * a.t[1] + r_inv_rows[r][2] * a.t[2]);
	}
}

static inline void transform_aabb_arvo(const Mat34 &m, const float bmin[3], const float bmax[3], float r_wmin[3], float r_wmax[3]) {
	float c_loc[3] = { 0.5f * (bmin[0] + bmax[0]), 0.5f * (bmin[1] + bmax[1]), 0.5f * (bmin[2] + bmax[2]) };
	float e_loc[3] = { 0.5f * (bmax[0] - bmin[0]), 0.5f * (bmax[1] - bmin[1]), 0.5f * (bmax[2] - bmin[2]) };
	for (int r = 0; r < 3; ++r) {
		float wc = m.m[r][0] * c_loc[0] + m.m[r][1] * c_loc[1] + m.m[r][2] * c_loc[2] + m.t[r];
		float we = std::fabs(m.m[r][0]) * e_loc[0] + std::fabs(m.m[r][1]) * e_loc[1] + std::fabs(m.m[r][2]) * e_loc[2];
		r_wmin[r] = wc - we;
		r_wmax[r] = wc + we;
	}
}

static inline float uint_to_float_bits(uint32_t u) {
	float f = 0.0f;
	std::memcpy(&f, &u, sizeof(float));
	return f;
}

static inline HFSpike2Uniforms build_cull_camera_uniforms(const HFSpike2Params &p_params, uint32_t p_w, uint32_t p_h) {
	HFSpike2Uniforms u = {};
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

	float wwx = tx - rox, wwy = ty - roy, wwz = tz - roz;
	float ww_len = std::sqrt(wwx * wwx + wwy * wwy + wwz * wwz);
	if (ww_len < 1e-6f) ww_len = 1.0f;
	wwx /= ww_len; wwy /= ww_len; wwz /= ww_len;

	float uux = -wwz, uuy = 0.0f, uuz = wwx;
	float uu_len = std::sqrt(uux * uux + uuz * uuz);
	if (uu_len < 1e-6f) { uux = 1.0f; uuz = 0.0f; } else { uux /= uu_len; uuz /= uu_len; }
	const float vvx = uuy * wwz - uuz * wwy;
	const float vvy = uuz * wwx - uux * wwz;
	const float vvz = uux * wwy - uuy * wwx;

	const float aspect = float(std::max(p_w, 1u)) / float(std::max(p_h, 1u));
	float focal = 1.85f;
	if (p_params.camera_fov_deg > 1.0f) {
		const float half_fov_rad = std::clamp(p_params.camera_fov_deg, 12.0f, 68.0f) * 0.5f * (kPi / 180.0f);
		focal = 1.0f / std::max(std::tan(half_fov_rad), 0.1f);
	}
	u.cam_ro_focal = make_float4(rox, roy, roz, focal);
	u.cam_right_aspect = make_float4(uux, uuy, uuz, aspect);
	u.cam_up_tmax = make_float4(vvx, vvy, vvz, 260.0f);
	u.cam_fwd_time = make_float4(wwx, wwy, wwz, p_params.time_sec);
	u.view_screen = make_uint4(p_params.debug_view, p_w, p_h, p_params.scene_variant);
	return u;
}

struct BlueprintEntry {
	HFBlueprintPod pod;
	uint32_t gpu_index = 0u;
	uint32_t op_offset = 0u;
	uint32_t op_count = 0u;
	uint32_t local_brick_slot = 0xFFFFFFFFu;
	bool needs_brick_bake = false;
	uint32_t pt_brick_slot = 0xFFFFFFFFu;
	bool needs_pt_bake = false;
};

struct InstanceSlot {
	bool alive = false;
	HFInstanceDescPod desc;
	uint32_t bp_gpu_index = 0u;
	uint32_t depth = 0u;
	uint32_t root_entity_id = 0u;
	Mat34 world_xform;
	Mat34 prev_world_xform;
	bool has_prev_world_xform = false;
	// Spike 5 additive runtime pose offset (applied on top of desc without overwriting user base transform!)
	float pose_pos_off[3] = { 0.0f, 0.0f, 0.0f };
	float pose_rot_off[3] = { 0.0f, 0.0f, 0.0f };
	float pose_scale_mul = 1.0f;
	float aabb_pad_extra = 0.0f;
	bool pose_hidden = false;
};

} // namespace

struct HFSceneManager::Impl {
	// GPU Buffers & Object-Local Brick 3D Atlas
	Buffer<HFGpuSdfOp> ops_buf;
	Buffer<HFGpuBlueprintDesc> blueprints_buf;
	Buffer<HFGpuDynamicInstance> instances_buf;
	Buffer<uint> inst_id_to_idx_buf;
	Buffer<HFGpuInstanceMotion> instance_motion_buf;
	Buffer<HFGpuProjectedInst> projected_buf;
	Buffer<uint> tile_counts_buf;
	Buffer<uint> tile_lists_buf;
	Buffer<uint> scene_counters; // [0]=visible_instances
	IndirectDispatchBuffer scatter_indirect;

	Volume<float> local_brick_sdf; // 136x136x136 HALF1 (~5 MB)
	Volume<float> local_brick_mat; // 136x136x136 BYTE4 (~10 MB)

	// PhaseTree Palette & Sparse 64^3 Top-2 Object-Local PhaseBrick Pool (~33 MB total)
	Buffer<uint> phase_palette_buf;       // kMaxBlueprints * 8 uints (8 KB)
	Buffer<uint> pt_top_grid_buf;         // kMaxPtBrickBlueprints * 512 uints (96 KB)
	Buffer<float> pt_coarse_sdf_buf;      // kMaxPtBrickBlueprints * 512 floats (96 KB)
	Buffer<luisa::uint2> pt_brick_pool_buf; // kMaxPtPoolBricks * 1000 uint2 (32.77 MB)
	Buffer<uint> pt_dirty_bricks_buf;     // 512 uints per-blueprint dirty sub-brick list
	Buffer<uint> pt_bake_counters_buf;    // 16 uints: [0]=pool_used, [1]=cur_bp_active, [2]=total_logical
	IndirectDispatchBuffer pt_bake_indirect;

	// Strict-XIR Kernels
	std::optional<Shader3D<
			Buffer<HFGpuSdfOp>, Volume<float>, Volume<float>,
			float3, float3, uint, uint, uint>>
			sh_bake_local_brick;
	std::optional<Shader1D<Buffer<uint>, uint>> sh_pt_reset_bp_counter;
	std::optional<Shader1D<
			Buffer<HFGpuSdfOp>, Buffer<uint>, Buffer<float>, Buffer<uint>, Buffer<uint>,
			float3, float3, uint, uint, uint, float>>
			sh_pt_classify_bricks;
	std::optional<Shader1D<Buffer<uint>, IndirectDispatchBuffer>> sh_pt_prep_bake_indirect;
	std::optional<Shader1D<
			Buffer<HFGpuSdfOp>, Buffer<uint>, Buffer<uint>, Buffer<uint>, Buffer<luisa::uint2>,
			float3, float3, uint, uint, uint, uint>>
			sh_pt_bake_bricks;
	std::optional<Shader1D<Buffer<uint>, Buffer<uint>, uint>> sh_clear_tiles;
	std::optional<Shader1D<
			Buffer<HFGpuDynamicInstance>, Buffer<HFGpuProjectedInst>, Buffer<uint>,
			uint, uint, uint, HFSpike2Uniforms>>
			sh_project_instances;
	std::optional<Shader1D<Buffer<uint>, IndirectDispatchBuffer>> sh_prep_scatter_indirect;
	std::optional<Shader1D<
			Buffer<HFGpuProjectedInst>, Buffer<uint>, Buffer<uint>,
			uint, uint>>
			sh_scatter_tiles;

	// Persistent Host Staging Storage (kept alive across async GPU commits!)
	std::vector<HFGpuSdfOp> host_ops;
	std::vector<HFGpuBlueprintDesc> host_blueprints;
	std::vector<uint32_t> host_phase_palettes;
	std::array<uint32_t, 16u> host_pt_zero_counters = {};
	std::vector<HFGpuDynamicInstance> host_instances;
	std::array<uint32_t, kMaxDynamicInstances> host_id_to_idx = {};
	std::vector<HFGpuInstanceMotion> host_motion;
	bool motion_had_nonzero = false;
	bool motion_reset_pending = false;

	mutable std::mutex scene_mtx;
	std::unordered_map<std::string, uint32_t> bp_name_to_idx;
	std::vector<BlueprintEntry> blueprints;
	uint32_t next_brick_slot = 0u;
	bool pt_pool_needs_reset = false;
	bool palettes_dirty = false;
	uint32_t cached_pt_pool_used = 0u;
	uint32_t cached_pt_logical_bricks = 0u;
	double pt_last_bake_ms = 0.0;

	std::unordered_map<uint32_t, uint32_t> id_to_slot;
	std::vector<InstanceSlot> instance_slots;
	uint32_t next_instance_id = 1u;

	bool ops_dirty = false;
	bool blueprints_dirty = false;
	bool instances_dirty = false;

	uint32_t active_instance_count = 0u;
	uint32_t active_pt_instance_count = 0u;
	uint32_t cached_visible_instances = 0u;
	uint32_t static_stamp_count = 0u;
	uint32_t current_tile_x = 0u;
	uint32_t current_tile_y = 0u;
	double last_cpu_sync_ms = 0.0;
	double last_reload_ms = 0.0;
	double compile_ms = 0.0;
	bool ready = false;

	void rebuild_op_stream_locked() {
		host_ops.clear();
		host_blueprints.clear();
		host_blueprints.resize(kMaxBlueprints);
		host_phase_palettes.assign(kMaxBlueprints * kMaxPhaseSlots, HF_AMAT_LIVE_CLAY);

		uint32_t next_pt_slot = 0u;
		bool any_pt_cached = false;
		for (uint32_t bi = 0u; bi < blueprints.size(); ++bi) {
			BlueprintEntry &be = blueprints[bi];
			be.gpu_index = bi;
			be.op_offset = static_cast<uint32_t>(host_ops.size());
			be.op_count = static_cast<uint32_t>(be.pod.ops.size());
			for (uint32_t ph = 0u; ph < kMaxPhaseSlots; ++ph) {
				host_phase_palettes[bi * kMaxPhaseSlots + ph] = be.pod.phase_palette[ph];
			}
			for (const HFSdfOpPod &op : be.pod.ops) {
				if (host_ops.size() >= kMaxSdfOps) {
					break;
				}
				HFGpuSdfOp g = {};
				g.p0 = make_float4(op.p0[0], op.p0[1], op.p0[2], op.p0[3]);
				g.p1 = make_float4(op.p1[0], op.p1[1], op.p1[2], op.p1[3]);
				g.p2 = make_float4(op.p2[0], op.p2[1], op.p2[2], op.p2[3]);
				g.meta = make_uint4(op.op_code, op.combine_op, op.mat_id, op.aux);
				host_ops.push_back(g);
			}

			if (be.pod.is_phasetree) {
				// PhaseTree blueprints use Sparse 64^3 Top-2 PhaseBrick pool (never the tint-dropping 32^3 legacy atlas)
				be.local_brick_slot = 0xFFFFFFFFu;
				be.needs_brick_bake = false;
				if (be.pod.allow_brick_cache && next_pt_slot < kMaxPtBrickBlueprints) {
					be.pt_brick_slot = next_pt_slot++;
					be.needs_pt_bake = true;
					any_pt_cached = true;
				} else {
					be.pt_brick_slot = 0xFFFFFFFFu;
					be.needs_pt_bake = false;
				}
			} else {
				be.pt_brick_slot = 0xFFFFFFFFu;
				be.needs_pt_bake = false;
				// Auto-assign legacy Object-Local Brick slot for rigid complex v1 blueprints (> 24 ops)!
				if (be.pod.rigid && be.pod.allow_brick_cache && be.op_count > kAutoBakeOpThreshold) {
					if (be.local_brick_slot == 0xFFFFFFFFu && next_brick_slot < kMaxLocalBrickSlots) {
						be.local_brick_slot = next_brick_slot++;
					}
					if (be.local_brick_slot != 0xFFFFFFFFu) {
						be.needs_brick_bake = true;
					}
				} else {
					be.local_brick_slot = 0xFFFFFFFFu;
					be.needs_brick_bake = false;
				}
			}

			uint32_t lip_q = static_cast<uint32_t>(std::clamp(int(std::round(std::max(be.pod.lip_bound, 1.0f) * 32.0f)), 32, 255));
			uint32_t bp_flags = (be.pod.rigid ? kBpFlagRigid : 0u) |
					(be.pod.is_phasetree ? kBpFlagPhaseTree : 0u) |
					(be.pod.has_transparent_phase ? kBpFlagHasTransparent : 0u) |
					((lip_q & 0xFFu) << 16u);
			HFGpuBlueprintDesc bd = {};
			bd.bmin_op_off = make_float4(be.pod.bounds_min[0], be.pod.bounds_min[1], be.pod.bounds_min[2], uint_to_float_bits(be.op_offset));
			bd.bmax_op_cnt = make_float4(be.pod.bounds_max[0], be.pod.bounds_max[1], be.pod.bounds_max[2], uint_to_float_bits(be.op_count));
			bd.brick_meta = make_uint4(be.local_brick_slot, be.pod.default_mat_id, bp_flags, be.pt_brick_slot);
			host_blueprints[bi] = bd;
		}
		if (host_ops.size() < kMaxSdfOps) {
			host_ops.resize(kMaxSdfOps);
		}
		if (any_pt_cached) {
			pt_pool_needs_reset = true;
		}
		ops_dirty = true;
		blueprints_dirty = true;
		palettes_dirty = true;
	}

	void solve_hierarchy_locked() {
		using Clock = std::chrono::steady_clock;
		auto t0 = Clock::now();

		// 1. Compute hierarchy depth (0..3) and resolve blueprint GPU indices.
		for (InstanceSlot &slot : instance_slots) {
			if (!slot.alive) {
				continue;
			}
			auto bp_it = bp_name_to_idx.find(slot.desc.blueprint_id);
			if (bp_it == bp_name_to_idx.end()) {
				slot.bp_gpu_index = 0xFFFFFFFFu;
				continue;
			}
			slot.bp_gpu_index = bp_it->second;

			uint32_t d = 0u;
			uint32_t cur_parent = slot.desc.parent_id;
			uint32_t root_id = slot.desc.instance_id;
			while (cur_parent != 0u && d < 4u) {
				auto pit = id_to_slot.find(cur_parent);
				if (pit == id_to_slot.end() || !instance_slots[pit->second].alive) {
					break;
				}
				root_id = cur_parent;
				cur_parent = instance_slots[pit->second].desc.parent_id;
				++d;
			}
			slot.depth = std::min(d, 3u);
			slot.root_entity_id = root_id;
		}

		// 2. Solve transforms level-by-level (0 -> 1 -> 2 -> 3) supporting 4-level socket nesting!
		host_instances.clear();
		host_id_to_idx.fill(0xFFFFFFFFu);
		for (uint32_t lv = 0u; lv < 4u; ++lv) {
			for (InstanceSlot &slot : instance_slots) {
				if (!slot.alive || slot.bp_gpu_index == 0xFFFFFFFFu || slot.depth != lv) {
					continue;
				}
				float eff_pos[3] = {
					slot.desc.pos[0] + slot.pose_pos_off[0],
					slot.desc.pos[1] + slot.pose_pos_off[1],
					slot.desc.pos[2] + slot.pose_pos_off[2]
				};
				float eff_rot[3] = {
					slot.desc.rot_rad[0] + slot.pose_rot_off[0],
					slot.desc.rot_rad[1] + slot.pose_rot_off[1],
					slot.desc.rot_rad[2] + slot.pose_rot_off[2]
				};
				float eff_scale = std::max(slot.desc.scale * slot.pose_scale_mul, 0.02f);
				Mat34 local_m = make_mat34_trs(eff_pos, eff_rot, eff_scale);
				if (lv > 0u && slot.desc.parent_id != 0u) {
					auto pit = id_to_slot.find(slot.desc.parent_id);
					if (pit != id_to_slot.end() && instance_slots[pit->second].alive) {
						const InstanceSlot &parent = instance_slots[pit->second];
						Mat34 parent_xform = parent.world_xform;
						// Apply parent blueprint named socket offset if specified!
						if (!slot.desc.socket_name.empty() && parent.bp_gpu_index < blueprints.size()) {
							const HFBlueprintPod &pbp = blueprints[parent.bp_gpu_index].pod;
							for (const HFSocketPod &sock : pbp.sockets) {
								if (sock.name == slot.desc.socket_name) {
									Mat34 sock_m = make_mat34_trs(sock.pos, sock.rot_rad, 1.0f);
									parent_xform = mul_mat34(parent_xform, sock_m);
									break;
								}
							}
						}
						slot.world_xform = mul_mat34(parent_xform, local_m);
					} else {
						slot.world_xform = local_m;
					}
				} else {
					slot.world_xform = local_m;
				}

				if (slot.pose_hidden || host_instances.size() >= kMaxDynamicInstances) {
					continue;
				}
				const HFBlueprintPod &bp = blueprints[slot.bp_gpu_index].pod;
				float inv_r[3][4];
				float fwd_u[3][3];
				invert_mat34_uniform(slot.world_xform, inv_r, fwd_u);

				float wmin[3], wmax[3];
				transform_aabb_arvo(slot.world_xform, bp.bounds_min, bp.bounds_max, wmin, wmax);
				// Pad slightly by smin_world_k + deformation AABB expansion so smooth fusion / split / squash is never clipped!
				const float pad = std::max(slot.desc.smin_world_k, 0.0f) + std::max(slot.aabb_pad_extra, 0.0f) + 0.02f;
				for (int a = 0; a < 3; ++a) {
					wmin[a] -= pad;
					wmax[a] += pad;
				}

				HFGpuDynamicInstance gi = {};
				gi.inv_row0 = make_float4(inv_r[0][0], inv_r[0][1], inv_r[0][2], inv_r[0][3]);
				gi.inv_row1 = make_float4(inv_r[1][0], inv_r[1][1], inv_r[1][2], inv_r[1][3]);
				gi.inv_row2 = make_float4(inv_r[2][0], inv_r[2][1], inv_r[2][2], inv_r[2][3]);
				gi.fwd_row0 = make_float4(fwd_u[0][0], fwd_u[0][1], fwd_u[0][2], slot.world_xform.scale);
				gi.fwd_row1 = make_float4(fwd_u[1][0], fwd_u[1][1], fwd_u[1][2], std::max(slot.desc.smin_world_k, 0.0f));
				gi.fwd_row2 = make_float4(fwd_u[2][0], fwd_u[2][1], fwd_u[2][2], 1.0f / std::max(slot.world_xform.scale, 1e-4f));
				gi.world_aabb_min = make_float4(wmin[0], wmin[1], wmin[2], uint_to_float_bits(slot.root_entity_id));
				gi.world_aabb_max = make_float4(wmax[0], wmax[1], wmax[2], 0.0f);

				uint32_t mat_enc = (slot.desc.material_override >= 0) ? (uint32_t(slot.desc.material_override) + 1u) : 0u;
				uint32_t packed_pm = (slot.desc.part_id & 0xFFFu) | ((mat_enc & 0xFFu) << 12u);
				gi.ids_meta = make_uint4(slot.desc.instance_id, slot.bp_gpu_index, packed_pm, slot.desc.flags);
				const uint32_t gpu_slot_idx = static_cast<uint32_t>(host_instances.size());
				if (slot.desc.instance_id < kMaxDynamicInstances) {
					host_id_to_idx[slot.desc.instance_id] = gpu_slot_idx;
				}
				host_instances.push_back(gi);
			}
		}

		active_instance_count = static_cast<uint32_t>(host_instances.size());
		uint32_t pt_cnt = 0u;
		for (uint32_t ii = 0u; ii < active_instance_count; ++ii) {
			uint32_t bpi = host_instances[ii].ids_meta.y;
			if (bpi < blueprints.size() && blueprints[bpi].pod.is_phasetree) {
				++pt_cnt;
			}
		}
		active_pt_instance_count = pt_cnt;
		if (host_instances.size() < kMaxDynamicInstances) {
			host_instances.resize(kMaxDynamicInstances);
		}
		instances_dirty = false;

		auto t1 = Clock::now();
		last_cpu_sync_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
	}
};

HFSceneManager::HFSceneManager() :
		impl(std::make_unique<Impl>()) {}

HFSceneManager::~HFSceneManager() {
	release();
}

bool HFSceneManager::initialize(Device &p_device, double *r_compile_ms) {
	using Clock = std::chrono::steady_clock;
	auto t0 = Clock::now();

	impl->ops_buf = p_device.create_buffer<HFGpuSdfOp>(kMaxSdfOps);
	impl->blueprints_buf = p_device.create_buffer<HFGpuBlueprintDesc>(kMaxBlueprints);
	impl->instances_buf = p_device.create_buffer<HFGpuDynamicInstance>(kMaxDynamicInstances);
	impl->inst_id_to_idx_buf = p_device.create_buffer<uint>(kMaxDynamicInstances);
	impl->instance_motion_buf = p_device.create_buffer<HFGpuInstanceMotion>(kMaxDynamicInstances);
	impl->projected_buf = p_device.create_buffer<HFGpuProjectedInst>(kMaxDynamicInstances);

	const uint32_t max_tiles = kMaxTileX * kMaxTileY;
	impl->tile_counts_buf = p_device.create_buffer<uint>(max_tiles);
	impl->tile_lists_buf = p_device.create_buffer<uint>(max_tiles * kMaxInstancesPerTile);
	impl->scene_counters = p_device.create_buffer<uint>(16u);
	impl->scatter_indirect = p_device.create_indirect_dispatch_buffer(1u);

	impl->local_brick_sdf = p_device.create_volume<float>(PixelStorage::HALF1, kLocalBrickAtlasDim, kLocalBrickAtlasDim, kLocalBrickAtlasDim);
	impl->local_brick_mat = p_device.create_volume<float>(PixelStorage::BYTE4, kLocalBrickAtlasDim, kLocalBrickAtlasDim, kLocalBrickAtlasDim);

	impl->phase_palette_buf = p_device.create_buffer<uint>(kMaxBlueprints * kMaxPhaseSlots);
	impl->pt_top_grid_buf = p_device.create_buffer<uint>(kMaxPtBrickBlueprints * kPtSubBricksPerBp);
	impl->pt_coarse_sdf_buf = p_device.create_buffer<float>(kMaxPtBrickBlueprints * kPtSubBricksPerBp);
	impl->pt_brick_pool_buf = p_device.create_buffer<luisa::uint2>(kMaxPtPoolBricks * 1000u);
	impl->pt_dirty_bricks_buf = p_device.create_buffer<uint>(kPtSubBricksPerBp);
	impl->pt_bake_counters_buf = p_device.create_buffer<uint>(16u);
	impl->pt_bake_indirect = p_device.create_indirect_dispatch_buffer(1u);

	impl->host_ops.resize(kMaxSdfOps);
	impl->host_blueprints.resize(kMaxBlueprints);
	impl->host_phase_palettes.assign(kMaxBlueprints * kMaxPhaseSlots, HF_AMAT_LIVE_CLAY);
	impl->host_pt_zero_counters.fill(0u);
	impl->host_instances.resize(kMaxDynamicInstances);
	impl->host_id_to_idx.fill(0xFFFFFFFFu);
	impl->host_motion.resize(kMaxDynamicInstances);
	for (HFGpuInstanceMotion &hm : impl->host_motion) {
		hm.delta_row0 = make_float4(1.0f, 0.0f, 0.0f, 0.0f);
		hm.delta_row1 = make_float4(0.0f, 1.0f, 0.0f, 0.0f);
		hm.delta_row2 = make_float4(0.0f, 0.0f, 1.0f, 0.0f);
		hm.motion_meta = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
	}
	impl->motion_had_nonzero = true; // Ensure identity motion buffer is uploaded on first frame!

	// Shared HF-DSL v1 & PhaseTree evaluators for Object-Local Brick baking
	auto eval_ir = dsl_ir::make_eval_sdf_ir_callable();
	auto eval_pt = pt_dsl::make_eval_phasetree_ir_callable();

	// 1. Legacy Object-Local Brick Baker (34x34x34 padded rigid blueprint cache)
	Kernel3D k_bake_local_brick = [&](BufferVar<HFGpuSdfOp> ops,
										  VolumeFloat out_sdf,
										  VolumeFloat out_mat,
										  Float3 bmin,
										  Float3 bmax,
										  UInt op_offset,
										  UInt op_count,
										  UInt slot) noexcept {
		set_block_size(4u, 4u, 4u);
		UInt3 tid = dispatch_id().xyz();
		$if (tid.x >= kLocalBrickPad | tid.y >= kLocalBrickPad | tid.z >= kLocalBrickPad) {
			$return();
		};
		UInt gz = slot / (kLocalBrickAtlasGrid * kLocalBrickAtlasGrid);
		UInt rem = slot - gz * (kLocalBrickAtlasGrid * kLocalBrickAtlasGrid);
		UInt gy = rem / kLocalBrickAtlasGrid;
		UInt gx = rem - gy * kLocalBrickAtlasGrid;
		UInt3 origin = make_uint3(gx * kLocalBrickPad, gy * kLocalBrickPad, gz * kLocalBrickPad);

		// Map texel [1 .. 32] -> [0 .. 1] of local AABB; texel 0 and 33 are 1-voxel halo border!
		Float3 norm_p = (make_float3(tid) - 1.0f) * (1.0f / float(kLocalBrickDim - 1u));
		Float3 local_p = lerp(bmin, bmax, norm_p);
		Float2 dm = eval_ir(local_p, ops, op_offset, op_count);
		out_sdf.write(origin + tid, make_float4(dm.x, 0.0f, 0.0f, 0.0f));
		Float pure_mat = cast<float>(cast<uint>(floor(dm.y + 0.5f)) & 0xFFu);
		out_mat.write(origin + tid, make_float4(pure_mat * (1.0f / 255.0f), 0.0f, 0.0f, 0.0f));
	};

	// 1B. PhaseTree Sparse 64^3 Top-2 PhaseBrick Baker (3 micro-kernels: Reset -> Classify -> Bake!)
	Kernel1D k_pt_reset_bp_counter = [&](BufferUInt cnt, UInt reset_pool) noexcept {
		set_block_size(32u);
		$if (dispatch_id().x == 0u) {
			$if (reset_pool != 0u) {
				cnt.write(0u, 0u);
				cnt.write(2u, 0u);
			};
			cnt.write(1u, 0u);
		};
	};

	Kernel1D k_pt_classify_bricks = [&](BufferVar<HFGpuSdfOp> ops,
											BufferUInt top_grid,
											BufferFloat coarse_sdf,
											BufferUInt dirty_list,
											BufferUInt cnt,
											Float3 bmin,
											Float3 bmax,
											UInt op_offset,
											UInt op_count,
											UInt pt_slot,
											Float lip_bound) noexcept {
		set_block_size(64u);
		UInt sub_idx = dispatch_id().x;
		$if (sub_idx >= kPtSubBricksPerBp) {
			$return();
		};
		UInt bz = sub_idx / (kPtSubGridDim * kPtSubGridDim);
		UInt rem = sub_idx - bz * (kPtSubGridDim * kPtSubGridDim);
		UInt by = rem / kPtSubGridDim;
		UInt bx = rem - by * kPtSubGridDim;

		Float3 ext = max(bmax - bmin, make_float3(1e-3f));
		Float3 brick_sz = ext * (1.0f / float(kPtSubGridDim));
		Float3 center = bmin + (make_float3(cast<float>(bx) + 0.5f, cast<float>(by) + 0.5f, cast<float>(bz) + 0.5f)) * brick_sz;
		Float half_diag = 0.5f * length(brick_sz);
		Float voxel_sz = max(brick_sz.x, max(brick_sz.y, brick_sz.z)) * (1.0f / float(kPtSubBrickDim));
		// Lipschitz-safe culling radius (+1.15 voxels for halo safety, never drops thin walls when lip_bound > 1!)
		Float safe_r = (half_diag + voxel_sz * 1.15f) * max(lip_bound, 1.0f);

		Float4 lo = def(make_float4(pt_dsl::kPtInf));
		Float4 hi = def(make_float4(pt_dsl::kPtInf));
		eval_pt(center, ops, op_offset, op_count, 1.0f, lo, hi);
		pt_dsl::HFPhase8 ph;
		ph.lo = lo;
		ph.hi = hi;

		Float min_p = pt_dsl::pt8_min_phase(ph);
		Float min_abs_if = pt_dsl::pt8_min_abs_interface(ph);
		UInt flat_idx = pt_slot * kPtSubBricksPerBp + sub_idx;
		coarse_sdf.write(flat_idx, min_p);

		$if (sub_idx == 0u) {
			cnt.atomic(2u).fetch_add(kPtSubBricksPerBp);
		};

		$if (min_abs_if > safe_r) {
			// Guaranteed NO exterior surface AND NO internal phase interface inside this 8^3 sub-brick -> 0 pool bytes!
			$if (min_p > 0.0f) {
				top_grid.write(flat_idx, 0xFFFFFFFFu);
			}
			$else {
				UInt solid_m = pt_dsl::pt8_min_index(ph);
				top_grid.write(flat_idx, 0x80000000u | (solid_m & 0x7Fu));
			};
		}
		$else {
			UInt pool_slot = cnt.atomic(0u).fetch_add(1u);
			$if (pool_slot < kMaxPtPoolBricks) {
				top_grid.write(flat_idx, pool_slot);
				UInt d_i = cnt.atomic(1u).fetch_add(1u);
				$if (d_i < kPtSubBricksPerBp) {
					dirty_list.write(d_i, (sub_idx & 0xFFFFu) | ((pool_slot & 0xFFFFu) << 16u));
				};
			}
			$else {
				// Graceful overflow fallback: mark empty/solid conservatively
				top_grid.write(flat_idx, ite(min_p > 0.0f, 0xFFFFFFFFu, 0x80000000u | (pt_dsl::pt8_min_index(ph) & 0x7Fu)));
			};
		};
	};

	Kernel1D k_pt_prep_bake_indirect = [&](BufferUInt cnt, IndirectDispatchBufferVar ind_buf) noexcept {
		set_block_size(32u);
		$if (dispatch_id().x == 0u) {
			UInt n = min(cnt.read(1u), kPtSubBricksPerBp);
			$if (n == 0u) {
				ind_buf->set_dispatch_count(0u);
			}
			$else {
				ind_buf->set_dispatch_count(1u);
				ind_buf->set_kernel(0u, make_uint3(256u, 1u, 1u), make_uint3(n * 256u, 1u, 1u));
			};
		};
	};

	Kernel1D k_pt_bake_bricks = [&](BufferVar<HFGpuSdfOp> ops,
										BufferUInt phase_palettes,
										BufferUInt dirty_list,
										BufferUInt cnt,
										BufferVar<luisa::uint2> brick_pool,
										Float3 bmin,
										Float3 bmax,
										UInt op_offset,
										UInt op_count,
										UInt bp_index,
										UInt pt_slot) noexcept {
		(void)pt_slot;
		set_block_size(256u);
		UInt d_idx = block_id().x;
		UInt tid = thread_id().x;
		UInt active_cnt = min(cnt.read(1u), kPtSubBricksPerBp);
		$if (d_idx >= active_cnt) {
			$return();
		};
		UInt packed_ref = dirty_list.read(d_idx);
		UInt sub_idx = packed_ref & 0xFFFFu;
		UInt pool_slot = (packed_ref >> 16u) & 0xFFFFu;

		UInt bz = sub_idx / (kPtSubGridDim * kPtSubGridDim);
		UInt rem = sub_idx - bz * (kPtSubGridDim * kPtSubGridDim);
		UInt by = rem / kPtSubGridDim;
		UInt bx = rem - by * kPtSubGridDim;

		Float3 ext = max(bmax - bmin, make_float3(1e-3f));
		Float3 brick_sz = ext * (1.0f / float(kPtSubGridDim));
		Float3 vox_sz = brick_sz * (1.0f / float(kPtSubBrickDim));
		Float3 brick_orig = bmin + make_float3(cast<float>(bx), cast<float>(by), cast<float>(bz)) * brick_sz;

		// Pre-fetch water & ember phase bitmasks for this blueprint from phase_palettes (8 reads total)
		UInt water_mask = def(0u);
		UInt ember_mask = def(0u);
		$for (ph_k, kMaxPhaseSlots) {
			UInt pal_u = phase_palettes.read(bp_index * kMaxPhaseSlots + ph_k);
			UInt pflags = (pal_u >> 16u) & 0xFFu;
			$if ((pflags & kPtPhaseFlagWater) != 0u) {
				water_mask |= (1u << ph_k);
			};
			$if ((pflags & kPtPhaseFlagEmber) != 0u) {
				ember_mask |= (1u << ph_k);
			};
		};

		UInt base = pool_slot * 1000u;
		$for (k, 4u) {
			UInt linear = tid + k * 256u;
			$if (linear < 1000u) {
				UInt lz = linear / 100u;
				UInt lrem = linear - lz * 100u;
				UInt ly = lrem / 10u;
				UInt lx = lrem - ly * 10u;
				// Grid corner coordinates matching sample_pt_local_brick_dsl: px = c0 + 1 -> [0..9] covers [-1..8] voxels!
				Float3 vp = brick_orig + make_float3(cast<float>(lx) - 1.0f, cast<float>(ly) - 1.0f, cast<float>(lz) - 1.0f) * vox_sz;
				Float4 lo = def(make_float4(pt_dsl::kPtInf));
				Float4 hi = def(make_float4(pt_dsl::kPtInf));
				eval_pt(vp, ops, op_offset, op_count, 1.0f, lo, hi);
				pt_dsl::HFPhase8 ph;
				ph.lo = lo;
				ph.hi = hi;

				Float4 t2 = pt_dsl::pt8_top2(ph);
				Float d0 = t2.x;
				Float d1 = t2.y;
				UInt m0 = cast<uint>(t2.z + 0.5f);
				UInt m1 = cast<uint>(t2.w + 0.5f);

				Float prox_a = def(0.0f);
				Float prox_b = def(0.0f);
				$if (water_mask != 0u) {
					Float min_dw = def(pt_dsl::kPtInf);
					$for (pi, kMaxPhaseSlots) {
						$if ((water_mask & (1u << pi)) != 0u) {
							min_dw = min(min_dw, max(pt_dsl::pt8_get(ph, pi), 0.0f));
						};
					};
					prox_a = exp(-min_dw / 0.28f);
				};
				$if (ember_mask != 0u) {
					Float min_de = def(pt_dsl::kPtInf);
					$for (pi, kMaxPhaseSlots) {
						$if ((ember_mask & (1u << pi)) != 0u) {
							min_de = min(min_de, max(pt_dsl::pt8_get(ph, pi), 0.0f));
						};
					};
					prox_b = exp(-min_de / 0.55f);
				};

				brick_pool.write(base + linear, pt_dsl::pack_pt_voxel(d0, d1, m0, m1, prox_a, prox_b));
			};
		};
	};

	// 2. Clear screen 16x16 tile counts & visible instance counter
	Kernel1D k_clear_tiles = [&](BufferUInt t_counts, BufferUInt cnt, UInt num_tiles) noexcept {
		set_block_size(256u);
		UInt i = dispatch_id().x;
		$if (i < num_tiles) {
			t_counts.write(i, 0u);
		};
		$if (i == 0u) {
			cnt.write(0u, 0u);
		};
	};

	// 3. Project all active dynamic instances' world AABBs to screen 16x16 tiles (frustum cull + near-plane guard)
	Kernel1D k_project_instances = [&](BufferVar<HFGpuDynamicInstance> insts,
										   BufferVar<HFGpuProjectedInst> proj_out,
										   BufferUInt cnt,
										   UInt inst_count,
										   UInt tile_x,
										   UInt tile_y,
										   Var<HFSpike2Uniforms> u) noexcept {
		set_block_size(128u);
		UInt idx = dispatch_id().x;
		$if (idx >= inst_count) {
			$return();
		};
		Var<HFGpuDynamicInstance> ins = insts.read(idx);
		// Pad tile-cull AABB slightly (+0.25m) so Pass 2A dynamic contact AO never clips at screen tile boundaries!
		Float3 bmin = ins.world_aabb_min.xyz() - 0.25f;
		Float3 bmax = ins.world_aabb_max.xyz() + 0.25f;

		Float3 ro = u.cam_ro_focal.xyz();
		Float focal = u.cam_ro_focal.w;
		Float3 uu = u.cam_right_aspect.xyz();
		Float aspect = u.cam_right_aspect.w;
		Float3 vv = u.cam_up_tmax.xyz();
		Float t_max = u.cam_up_tmax.w;
		Float3 ww = u.cam_fwd_time.xyz();
		Float fw = cast<float>(u.view_screen.y);
		Float fh = cast<float>(u.view_screen.z);

		Float min_sx = def(1e9f);
		Float max_sx = def(-1e9f);
		Float min_sy = def(1e9f);
		Float max_sy = def(-1e9f);
		Float min_z = def(1e9f);
		Float max_z = def(-1e9f);
		Bool any_behind = def(false);
		Bool any_front = def(false);

		$for (ci, 8u) {
			Float3 corner = make_float3(
					ite((ci & 1u) != 0u, bmax.x, bmin.x),
					ite((ci & 2u) != 0u, bmax.y, bmin.y),
					ite((ci & 4u) != 0u, bmax.z, bmin.z));
			Float3 rel = corner - ro;
			Float rz = dot(rel, ww);
			min_z = min(min_z, rz);
			max_z = max(max_z, rz);
			$if (rz <= 0.08f) {
				any_behind = true;
			}
			$else {
				any_front = true;
				Float inv_z = focal / rz;
				Float sx = ((dot(rel, uu) * inv_z) / aspect * 0.5f + 0.5f) * fw;
				Float sy = (0.5f - (dot(rel, vv) * inv_z) * 0.5f) * fh;
				min_sx = min(min_sx, sx);
				max_sx = max(max_sx, sx);
				min_sy = min(min_sy, sy);
				max_sy = max(max_sy, sy);
			};
		};

		// Completely behind camera or beyond t_max -> frustum culled!
		$if (!any_front | min_z > t_max) {
			$return();
		};
		$if (any_behind) {
			// Straddles near plane -> conservative full viewport coverage (zero pop!)
			min_sx = 0.0f;
			min_sy = 0.0f;
			max_sx = fw;
			max_sy = fh;
		};
		$if (max_sx < 0.0f | max_sy < 0.0f | min_sx >= fw | min_sy >= fh) {
			$return();
		};

		Int tx0 = clamp(cast<int>(floor(min_sx * (1.0f / float(kTileSize)))), 0, cast<int>(tile_x) - 1);
		Int ty0 = clamp(cast<int>(floor(min_sy * (1.0f / float(kTileSize)))), 0, cast<int>(tile_y) - 1);
		Int tx1 = clamp(cast<int>(floor(max_sx * (1.0f / float(kTileSize)))), 0, cast<int>(tile_x) - 1);
		Int ty1 = clamp(cast<int>(floor(max_sy * (1.0f / float(kTileSize)))), 0, cast<int>(tile_y) - 1);

		UInt out_i = cnt.atomic(0u).fetch_add(1u);
		$if (out_i < kMaxDynamicInstances) {
			Var<HFGpuProjectedInst> p;
			p.tile_rect = make_uint4(cast<uint>(tx0), cast<uint>(ty0), cast<uint>(tx1), cast<uint>(ty1));
			p.inst_idx = make_uint4(idx, as<uint>(max(min_z, 0.0f)), 0u, 0u);
			proj_out.write(out_i, p);
		};
	};

	// 4. Prepare IndirectDispatchBuffer (1 workgroup of 64 threads per visible instance)
	Kernel1D k_prep_scatter_indirect = [&](BufferUInt cnt, IndirectDispatchBufferVar ind_buf) noexcept {
		set_block_size(32u);
		$if (dispatch_id().x == 0u) {
			UInt n = min(cnt.read(0u), kMaxDynamicInstances);
			$if (n == 0u) {
				ind_buf->set_dispatch_count(0u);
			}
			$else {
				ind_buf->set_dispatch_count(1u);
				ind_buf->set_kernel(0u, make_uint3(64u, 1u, 1u), make_uint3(n * 64u, 1u, 1u));
			};
		};
	};

	// 5. Cooperative instance-centric scatter into 16x16 screen tile lists!
	Kernel1D k_scatter_tiles = [&](BufferVar<HFGpuProjectedInst> proj_in,
									   BufferUInt t_counts,
									   BufferUInt t_lists,
									   UInt tile_x,
									   UInt tile_y) noexcept {
		(void)tile_y;
		set_block_size(64u);
		UInt vis_i = block_id().x;
		UInt tid = thread_id().x;

		Var<HFGpuProjectedInst> p = proj_in.read(vis_i);
		UInt tx0 = p.tile_rect.x;
		UInt ty0 = p.tile_rect.y;
		UInt tx1 = p.tile_rect.z;
		UInt ty1 = p.tile_rect.w;
		UInt tw = tx1 - tx0 + 1u;
		UInt th = ty1 - ty0 + 1u;
		UInt area = tw * th;
		UInt inst_idx = p.inst_idx.x;

		UInt k = def(tid);
		$while (k < area) {
			UInt ly = k / tw;
			UInt lx = k - ly * tw;
			UInt t_idx = (ty0 + ly) * tile_x + (tx0 + lx);
			UInt slot = t_counts.atomic(t_idx).fetch_add(1u);
			$if (slot < kMaxInstancesPerTile) {
				t_lists.write(t_idx * kMaxInstancesPerTile + slot, inst_idx);
			};
			k += 64u;
		};
	};

	impl->sh_bake_local_brick.emplace(p_device.compile(k_bake_local_brick));
	impl->sh_pt_reset_bp_counter.emplace(p_device.compile(k_pt_reset_bp_counter));
	impl->sh_pt_classify_bricks.emplace(p_device.compile(k_pt_classify_bricks));
	impl->sh_pt_prep_bake_indirect.emplace(p_device.compile(k_pt_prep_bake_indirect));
	impl->sh_pt_bake_bricks.emplace(p_device.compile(k_pt_bake_bricks));
	impl->sh_clear_tiles.emplace(p_device.compile(k_clear_tiles));
	impl->sh_project_instances.emplace(p_device.compile(k_project_instances));
	impl->sh_prep_scatter_indirect.emplace(p_device.compile(k_prep_scatter_indirect));
	impl->sh_scatter_tiles.emplace(p_device.compile(k_scatter_tiles));

	auto t1 = Clock::now();
	impl->compile_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
	if (r_compile_ms) {
		*r_compile_ms = impl->compile_ms;
	}
	impl->ready = true;
	return true;
}

bool HFSceneManager::register_blueprint(const HFBlueprintPod &p_bp, std::string *r_err) {
	std::string err;
	if (!validate_blueprint_pod(p_bp, err)) {
		if (r_err) *r_err = err;
		return false;
	}
	std::lock_guard<std::mutex> lock(impl->scene_mtx);
	auto it = impl->bp_name_to_idx.find(p_bp.blueprint_id);
	if (it != impl->bp_name_to_idx.end()) {
		impl->blueprints[it->second].pod = p_bp;
	} else {
		if (impl->blueprints.size() >= kMaxBlueprints) {
			if (r_err) *r_err = "max blueprints (256) reached";
			return false;
		}
		BlueprintEntry be;
		be.pod = p_bp;
		uint32_t idx = static_cast<uint32_t>(impl->blueprints.size());
		impl->blueprints.push_back(std::move(be));
		impl->bp_name_to_idx[p_bp.blueprint_id] = idx;
	}
	impl->rebuild_op_stream_locked();
	impl->instances_dirty = true;
	return true;
}

bool HFSceneManager::reload_blueprint(const HFBlueprintPod &p_bp, uint32_t *r_affected_instances, double *r_reload_ms, std::string *r_err) {
	using Clock = std::chrono::steady_clock;
	auto t0 = Clock::now();
	if (!register_blueprint(p_bp, r_err)) {
		return false;
	}
	uint32_t affected = 0u;
	{
		std::lock_guard<std::mutex> lock(impl->scene_mtx);
		for (const InstanceSlot &s : impl->instance_slots) {
			if (s.alive && s.desc.blueprint_id == p_bp.blueprint_id) {
				++affected;
			}
		}
		impl->solve_hierarchy_locked();
		auto t1 = Clock::now();
		impl->last_reload_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
		if (r_reload_ms) *r_reload_ms = impl->last_reload_ms;
	}
	if (r_affected_instances) *r_affected_instances = affected;
	return true;
}

bool HFSceneManager::has_blueprint(const std::string &p_id) const {
	std::lock_guard<std::mutex> lock(impl->scene_mtx);
	return impl->bp_name_to_idx.find(p_id) != impl->bp_name_to_idx.end();
}

uint32_t HFSceneManager::spawn_instance(const HFInstanceDescPod &p_desc) {
	std::lock_guard<std::mutex> lock(impl->scene_mtx);
	if (impl->bp_name_to_idx.find(p_desc.blueprint_id) == impl->bp_name_to_idx.end()) {
		return 0u;
	}
	uint32_t new_id = impl->next_instance_id++;
	if (impl->next_instance_id >= 0xFFFF0u) {
		impl->next_instance_id = 1u;
	}
	InstanceSlot slot;
	slot.alive = true;
	slot.desc = p_desc;
	slot.desc.instance_id = new_id;

	uint32_t slot_idx = static_cast<uint32_t>(impl->instance_slots.size());
	for (uint32_t i = 0u; i < impl->instance_slots.size(); ++i) {
		if (!impl->instance_slots[i].alive) {
			slot_idx = i;
			break;
		}
	}
	if (slot_idx == impl->instance_slots.size()) {
		impl->instance_slots.push_back(std::move(slot));
	} else {
		impl->instance_slots[slot_idx] = std::move(slot);
	}
	impl->id_to_slot[new_id] = slot_idx;
	impl->instances_dirty = true;
	return new_id;
}

bool HFSceneManager::remove_instance(uint32_t p_instance_id) {
	std::lock_guard<std::mutex> lock(impl->scene_mtx);
	auto it = impl->id_to_slot.find(p_instance_id);
	if (it == impl->id_to_slot.end()) {
		return false;
	}
	impl->instance_slots[it->second].alive = false;
	impl->id_to_slot.erase(it);
	impl->instances_dirty = true;
	return true;
}

void HFSceneManager::clear_instances() {
	std::lock_guard<std::mutex> lock(impl->scene_mtx);
	impl->instance_slots.clear();
	impl->id_to_slot.clear();
	impl->active_instance_count = 0u;
	impl->active_pt_instance_count = 0u;
	impl->motion_reset_pending = true;
	impl->motion_had_nonzero = true;
	impl->instances_dirty = true;
}

bool HFSceneManager::update_instance_transform(uint32_t p_instance_id, const float p_pos[3], const float p_rot_rad[3], float p_scale) {
	std::lock_guard<std::mutex> lock(impl->scene_mtx);
	auto it = impl->id_to_slot.find(p_instance_id);
	if (it == impl->id_to_slot.end() || !impl->instance_slots[it->second].alive) {
		return false;
	}
	InstanceSlot &s = impl->instance_slots[it->second];
	for (int i = 0; i < 3; ++i) {
		s.desc.pos[i] = p_pos[i];
		s.desc.rot_rad[i] = p_rot_rad[i];
	}
	s.desc.scale = p_scale;
	impl->instances_dirty = true;
	return true;
}

bool HFSceneManager::update_instance_material(uint32_t p_instance_id, int32_t p_mat_override, uint32_t p_part_id, float p_smin_k) {
	std::lock_guard<std::mutex> lock(impl->scene_mtx);
	auto it = impl->id_to_slot.find(p_instance_id);
	if (it == impl->id_to_slot.end() || !impl->instance_slots[it->second].alive) {
		return false;
	}
	InstanceSlot &s = impl->instance_slots[it->second];
	s.desc.material_override = p_mat_override;
	s.desc.part_id = p_part_id;
	s.desc.smin_world_k = p_smin_k;
	impl->instances_dirty = true;
	return true;
}

bool HFSceneManager::attach_to_socket(
		uint32_t p_instance_id,
		uint32_t p_parent_id,
		const std::string &p_socket_name,
		const float p_local_pos[3],
		const float p_local_rot_rad[3],
		float p_scale) {
	std::lock_guard<std::mutex> lock(impl->scene_mtx);
	auto it = impl->id_to_slot.find(p_instance_id);
	if (it == impl->id_to_slot.end() || !impl->instance_slots[it->second].alive) {
		return false;
	}
	InstanceSlot &s = impl->instance_slots[it->second];
	s.desc.parent_id = p_parent_id;
	s.desc.socket_name = p_socket_name;
	for (int i = 0; i < 3; ++i) {
		s.desc.pos[i] = p_local_pos[i];
		s.desc.rot_rad[i] = p_local_rot_rad[i];
	}
	s.desc.scale = p_scale;
	impl->instances_dirty = true;
	return true;
}

bool HFSceneManager::set_instance_pose_offset(
		uint32_t p_instance_id,
		const float p_pos_off[3],
		const float p_rot_off_rad[3],
		float p_scale_mul,
		bool p_hidden,
		float p_aabb_pad_extra) {
	std::lock_guard<std::mutex> lock(impl->scene_mtx);
	auto it = impl->id_to_slot.find(p_instance_id);
	if (it == impl->id_to_slot.end() || !impl->instance_slots[it->second].alive) {
		return false;
	}
	InstanceSlot &s = impl->instance_slots[it->second];
	bool changed = (s.pose_hidden != p_hidden) ||
			(std::fabs(s.pose_scale_mul - p_scale_mul) > 1e-5f) ||
			(std::fabs(s.aabb_pad_extra - p_aabb_pad_extra) > 1e-4f);
	for (int i = 0; i < 3; ++i) {
		if (std::fabs(s.pose_pos_off[i] - p_pos_off[i]) > 1e-5f ||
				std::fabs(s.pose_rot_off[i] - p_rot_off_rad[i]) > 1e-5f) {
			changed = true;
		}
		s.pose_pos_off[i] = p_pos_off[i];
		s.pose_rot_off[i] = p_rot_off_rad[i];
	}
	s.pose_scale_mul = p_scale_mul;
	s.pose_hidden = p_hidden;
	s.aabb_pad_extra = p_aabb_pad_extra;
	if (changed) {
		impl->instances_dirty = true;
	}
	return true;
}

bool HFSceneManager::set_instance_smin_world_k(uint32_t p_instance_id, float p_smin_k) {
	std::lock_guard<std::mutex> lock(impl->scene_mtx);
	auto it = impl->id_to_slot.find(p_instance_id);
	if (it == impl->id_to_slot.end() || !impl->instance_slots[it->second].alive) {
		return false;
	}
	InstanceSlot &s = impl->instance_slots[it->second];
	if (std::fabs(s.desc.smin_world_k - p_smin_k) > 1e-4f) {
		s.desc.smin_world_k = p_smin_k;
		impl->instances_dirty = true;
	}
	return true;
}

bool HFSceneManager::get_instance_world_info(
		uint32_t p_instance_id,
		HFInstanceDescPod *r_desc,
		float r_world_pos[3],
		float r_world_rot_basis_up[3]) const {
	std::lock_guard<std::mutex> lock(impl->scene_mtx);
	auto it = impl->id_to_slot.find(p_instance_id);
	if (it == impl->id_to_slot.end() || !impl->instance_slots[it->second].alive) {
		return false;
	}
	if (impl->instances_dirty) {
		// Ensure world_xform is freshly solved for newly spawned/moved instances!
		impl->solve_hierarchy_locked();
		// Keep dirty true so GPU upload still runs during sync_and_record_tile_cull!
		impl->instances_dirty = true;
	}
	const InstanceSlot &s = impl->instance_slots[it->second];
	if (r_desc) {
		*r_desc = s.desc;
	}
	if (r_world_pos) {
		r_world_pos[0] = s.world_xform.t[0];
		r_world_pos[1] = s.world_xform.t[1];
		r_world_pos[2] = s.world_xform.t[2];
	}
	if (r_world_rot_basis_up) {
		float inv_s = 1.0f / std::max(s.world_xform.scale, 1e-4f);
		r_world_rot_basis_up[0] = s.world_xform.m[0][1] * inv_s;
		r_world_rot_basis_up[1] = s.world_xform.m[1][1] * inv_s;
		r_world_rot_basis_up[2] = s.world_xform.m[2][1] * inv_s;
	}
	return true;
}

bool HFSceneManager::get_socket_world_pos(uint32_t p_parent_id, const std::string &p_socket_name, float r_world_pos[3]) const {
	std::lock_guard<std::mutex> lock(impl->scene_mtx);
	auto it = impl->id_to_slot.find(p_parent_id);
	if (it == impl->id_to_slot.end() || !impl->instance_slots[it->second].alive) {
		return false;
	}
	if (impl->instances_dirty) {
		impl->solve_hierarchy_locked();
		impl->instances_dirty = true;
	}
	const InstanceSlot &parent = impl->instance_slots[it->second];
	Mat34 m = parent.world_xform;
	if (!p_socket_name.empty() && parent.bp_gpu_index < impl->blueprints.size()) {
		const HFBlueprintPod &pbp = impl->blueprints[parent.bp_gpu_index].pod;
		for (const HFSocketPod &sock : pbp.sockets) {
			if (sock.name == p_socket_name) {
				Mat34 sm = make_mat34_trs(sock.pos, sock.rot_rad, 1.0f);
				m = mul_mat34(m, sm);
				break;
			}
		}
	}
	r_world_pos[0] = m.t[0];
	r_world_pos[1] = m.t[1];
	r_world_pos[2] = m.t[2];
	return true;
}

std::vector<uint32_t> HFSceneManager::get_children_of(uint32_t p_parent_id, const std::string &p_socket_filter) const {
	std::lock_guard<std::mutex> lock(impl->scene_mtx);
	std::vector<uint32_t> out;
	for (const InstanceSlot &s : impl->instance_slots) {
		if (!s.alive || s.desc.parent_id != p_parent_id) {
			continue;
		}
		if (!p_socket_filter.empty() && s.desc.socket_name != p_socket_filter) {
			continue;
		}
		out.push_back(s.desc.instance_id);
	}
	return out;
}

std::vector<uint32_t> HFSceneManager::list_alive_instance_ids() const {
	std::lock_guard<std::mutex> lock(impl->scene_mtx);
	std::vector<uint32_t> out;
	out.reserve(impl->id_to_slot.size());
	for (const InstanceSlot &s : impl->instance_slots) {
		if (s.alive) {
			out.push_back(s.desc.instance_id);
		}
	}
	return out;
}

bool HFSceneManager::build_world_stamp_desc(const HFWorldStampPod &p_stamp, HFGpuStampDesc &r_gpu_desc) const {
	std::lock_guard<std::mutex> lock(impl->scene_mtx);
	auto it = impl->bp_name_to_idx.find(p_stamp.blueprint_id);
	if (it == impl->bp_name_to_idx.end()) {
		return false;
	}
	const BlueprintEntry &be = impl->blueprints[it->second];
	Mat34 wm = make_mat34_trs(p_stamp.pos, p_stamp.rot_rad, p_stamp.scale);
	float inv_r[3][4];
	float fwd_u[3][3];
	invert_mat34_uniform(wm, inv_r, fwd_u);

	float wmin[3], wmax[3];
	transform_aabb_arvo(wm, be.pod.bounds_min, be.pod.bounds_max, wmin, wmax);
	const float pad = std::max(p_stamp.smooth_k, 0.05f) + 0.15f;
	for (int a = 0; a < 3; ++a) {
		wmin[a] -= pad;
		wmax[a] += pad;
	}

	r_gpu_desc = {};
	r_gpu_desc.inv_row0 = make_float4(inv_r[0][0], inv_r[0][1], inv_r[0][2], inv_r[0][3]);
	r_gpu_desc.inv_row1 = make_float4(inv_r[1][0], inv_r[1][1], inv_r[1][2], inv_r[1][3]);
	r_gpu_desc.inv_row2 = make_float4(inv_r[2][0], inv_r[2][1], inv_r[2][2], inv_r[2][3]);
	r_gpu_desc.aabb_min_scale = make_float4(wmin[0], wmin[1], wmin[2], wm.scale);
	r_gpu_desc.aabb_max_k = make_float4(wmax[0], wmax[1], wmax[2], std::max(p_stamp.smooth_k, 0.02f));
	uint32_t mat_enc = (p_stamp.mat_override >= 0) ? (uint32_t(p_stamp.mat_override) + 1u) : 0u;
	uint32_t rev_flag = p_stamp.revert_only ? (1u << 16u) : 0u;
	r_gpu_desc.op_meta = make_uint4(be.op_offset, be.op_count, p_stamp.combine_op, (mat_enc & 0xFFu) | rev_flag);
	return true;
}

void HFSceneManager::record_static_stamp_count(uint32_t p_delta, bool p_reset) {
	std::lock_guard<std::mutex> lock(impl->scene_mtx);
	if (p_reset) {
		impl->static_stamp_count = 0u;
	} else {
		impl->static_stamp_count += p_delta;
	}
}

void HFSceneManager::flush_ops_to_gpu(Stream &p_stream) {
	if (!impl || !impl->ready) {
		return;
	}
	std::lock_guard<std::mutex> lock(impl->scene_mtx);
	if (impl->ops_dirty) {
		p_stream << impl->ops_buf.copy_from(impl->host_ops.data()) << synchronize();
		impl->ops_dirty = false;
	}
	if (impl->blueprints_dirty) {
		p_stream << impl->blueprints_buf.copy_from(impl->host_blueprints.data()) << synchronize();
		impl->blueprints_dirty = false;
	}
	if (impl->palettes_dirty) {
		p_stream << impl->phase_palette_buf.copy_from(impl->host_phase_palettes.data()) << synchronize();
		impl->palettes_dirty = false;
	}
}

double HFSceneManager::flush_phasetree_bakes_sync(Stream &p_stream) {
	if (!impl || !impl->ready) {
		return 0.0;
	}
	using Clock = std::chrono::steady_clock;
	struct PendingPtBake {
		float3 bmin;
		float3 bmax;
		uint32_t op_off;
		uint32_t op_cnt;
		uint32_t bp_idx;
		uint32_t pt_slot;
		float lip_bound = 1.0f;
	};
	std::vector<PendingPtBake> pt_bakes;
	bool upload_ops = false;
	bool upload_bps = false;
	bool upload_pals = false;
	bool reset_pool = false;
	{
		std::lock_guard<std::mutex> lock(impl->scene_mtx);
		if (impl->ops_dirty) { upload_ops = true; impl->ops_dirty = false; }
		if (impl->blueprints_dirty) { upload_bps = true; impl->blueprints_dirty = false; }
		if (impl->palettes_dirty) { upload_pals = true; impl->palettes_dirty = false; }
		if (impl->pt_pool_needs_reset) { reset_pool = true; impl->pt_pool_needs_reset = false; }
		for (BlueprintEntry &be : impl->blueprints) {
			if (be.needs_pt_bake && be.pt_brick_slot != 0xFFFFFFFFu) {
				PendingPtBake pb;
				pb.bmin = make_float3(be.pod.bounds_min[0], be.pod.bounds_min[1], be.pod.bounds_min[2]);
				pb.bmax = make_float3(be.pod.bounds_max[0], be.pod.bounds_max[1], be.pod.bounds_max[2]);
				pb.op_off = be.op_offset;
				pb.op_cnt = be.op_count;
				pb.bp_idx = be.gpu_index;
				pb.pt_slot = be.pt_brick_slot;
				pb.lip_bound = std::max(be.pod.lip_bound, 1.0f);
				pt_bakes.push_back(pb);
				be.needs_pt_bake = false;
			}
		}
	}
	if (!upload_ops && !upload_bps && !upload_pals && pt_bakes.empty()) {
		return 0.0;
	}
	CommandList cl;
	if (upload_ops) cl << impl->ops_buf.copy_from(impl->host_ops.data());
	if (upload_bps) cl << impl->blueprints_buf.copy_from(impl->host_blueprints.data());
	if (upload_pals) cl << impl->phase_palette_buf.copy_from(impl->host_phase_palettes.data());
	if (reset_pool) {
		cl << (*impl->sh_pt_reset_bp_counter)(impl->pt_bake_counters_buf, 1u).dispatch(1u);
	}
	for (const PendingPtBake &pb : pt_bakes) {
		cl << (*impl->sh_pt_reset_bp_counter)(impl->pt_bake_counters_buf, 0u).dispatch(1u)
		   << (*impl->sh_pt_classify_bricks)(
					  impl->ops_buf,
					  impl->pt_top_grid_buf,
					  impl->pt_coarse_sdf_buf,
					  impl->pt_dirty_bricks_buf,
					  impl->pt_bake_counters_buf,
					  pb.bmin, pb.bmax, pb.op_off, pb.op_cnt, pb.pt_slot, pb.lip_bound)
					  .dispatch(kPtSubBricksPerBp)
		   << (*impl->sh_pt_prep_bake_indirect)(impl->pt_bake_counters_buf, impl->pt_bake_indirect).dispatch(1u)
		   << (*impl->sh_pt_bake_bricks)(
					  impl->ops_buf,
					  impl->phase_palette_buf,
					  impl->pt_dirty_bricks_buf,
					  impl->pt_bake_counters_buf,
					  impl->pt_brick_pool_buf,
					  pb.bmin, pb.bmax, pb.op_off, pb.op_cnt, pb.bp_idx, pb.pt_slot)
					  .dispatch(impl->pt_bake_indirect, 0u, 1u);
	}
	auto t0 = Clock::now();
	p_stream << cl.commit() << synchronize();
	auto t1 = Clock::now();
	double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
	std::array<uint32_t, 16u> pt_cnt = {};
	p_stream << impl->pt_bake_counters_buf.copy_to(pt_cnt.data()) << synchronize();
	{
		std::lock_guard<std::mutex> lock(impl->scene_mtx);
		impl->cached_pt_pool_used = pt_cnt[0];
		impl->cached_pt_logical_bricks = pt_cnt[2];
		impl->pt_last_bake_ms = ms;
	}
	return ms;
}

bool HFSceneManager::sync_and_record_tile_cull(
		CommandList &p_cmd_list,
		const HFSpike2Params &p_params,
		uint32_t p_screen_w,
		uint32_t p_screen_h) {
	if (!impl || !impl->ready) {
		return false;
	}

	uint32_t tx = std::min((p_screen_w + kTileSize - 1u) / kTileSize, kMaxTileX);
	uint32_t ty = std::min((p_screen_h + kTileSize - 1u) / kTileSize, kMaxTileY);
	impl->current_tile_x = tx;
	impl->current_tile_y = ty;
	const uint32_t num_tiles = tx * ty;

	bool upload_ops = false;
	bool upload_bps = false;
	bool upload_pals = false;
	bool reset_pt_pool = false;
	bool upload_insts = false;
	bool upload_motion = false;
	uint32_t motion_upload_count = 0u;
	uint32_t inst_cnt = 0u;

	struct PendingBake {
		float3 bmin;
		float3 bmax;
		uint32_t op_off;
		uint32_t op_cnt;
		uint32_t slot;
	};
	struct PendingPtBake {
		float3 bmin;
		float3 bmax;
		uint32_t op_off;
		uint32_t op_cnt;
		uint32_t bp_idx;
		uint32_t pt_slot;
		float lip_bound = 1.0f;
	};
	std::vector<PendingBake> bakes;
	std::vector<PendingPtBake> pt_bakes;

	{
		std::lock_guard<std::mutex> lock(impl->scene_mtx);
		if (impl->ops_dirty) {
			upload_ops = true;
			impl->ops_dirty = false;
		}
		if (impl->blueprints_dirty) {
			upload_bps = true;
			impl->blueprints_dirty = false;
		}
		if (impl->palettes_dirty) {
			upload_pals = true;
			impl->palettes_dirty = false;
		}
		if (impl->pt_pool_needs_reset) {
			reset_pt_pool = true;
			impl->pt_pool_needs_reset = false;
		}
		for (BlueprintEntry &be : impl->blueprints) {
			if (be.needs_brick_bake && be.local_brick_slot != 0xFFFFFFFFu) {
				PendingBake pb;
				pb.bmin = make_float3(be.pod.bounds_min[0], be.pod.bounds_min[1], be.pod.bounds_min[2]);
				pb.bmax = make_float3(be.pod.bounds_max[0], be.pod.bounds_max[1], be.pod.bounds_max[2]);
				pb.op_off = be.op_offset;
				pb.op_cnt = be.op_count;
				pb.slot = be.local_brick_slot;
				bakes.push_back(pb);
				be.needs_brick_bake = false;
			}
			if (be.needs_pt_bake && be.pt_brick_slot != 0xFFFFFFFFu) {
				PendingPtBake ptb;
				ptb.bmin = make_float3(be.pod.bounds_min[0], be.pod.bounds_min[1], be.pod.bounds_min[2]);
				ptb.bmax = make_float3(be.pod.bounds_max[0], be.pod.bounds_max[1], be.pod.bounds_max[2]);
				ptb.op_off = be.op_offset;
				ptb.op_cnt = be.op_count;
				ptb.bp_idx = be.gpu_index;
				ptb.pt_slot = be.pt_brick_slot;
				ptb.lip_bound = std::max(be.pod.lip_bound, 1.0f);
				pt_bakes.push_back(ptb);
				be.needs_pt_bake = false;
			}
		}
		if (impl->instances_dirty) {
			impl->solve_hierarchy_locked();
			upload_insts = true;
		}
		inst_cnt = impl->active_instance_count;

		// Spike 6: Compute exact per-instance rigid frame-to-frame motion delta M_curr * inv(M_prev)
		// once per rendered frame so rotating gears & moving platforms carry capsules with zero slip!
		if (impl->motion_reset_pending) {
			for (HFGpuInstanceMotion &hm : impl->host_motion) {
				hm.delta_row0 = make_float4(1.0f, 0.0f, 0.0f, 0.0f);
				hm.delta_row1 = make_float4(0.0f, 1.0f, 0.0f, 0.0f);
				hm.delta_row2 = make_float4(0.0f, 0.0f, 1.0f, 0.0f);
				hm.motion_meta = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
			}
			impl->motion_reset_pending = false;
		}
		bool any_motion = false;
		uint32_t max_eid = 0u;
		for (InstanceSlot &slot : impl->instance_slots) {
			if (!slot.alive || slot.desc.instance_id >= kMaxDynamicInstances) {
				continue;
			}
			const uint32_t eid = slot.desc.instance_id;
			if (eid > max_eid) {
				max_eid = eid;
			}
			HFGpuInstanceMotion hm = {};
			hm.delta_row0 = make_float4(1.0f, 0.0f, 0.0f, 0.0f);
			hm.delta_row1 = make_float4(0.0f, 1.0f, 0.0f, 0.0f);
			hm.delta_row2 = make_float4(0.0f, 0.0f, 1.0f, 0.0f);
			hm.motion_meta = make_float4(0.0f, 0.0f, 0.0f, 0.0f);

			if (slot.has_prev_world_xform) {
				float inv_p[3][4];
				float fwd_p[3][3];
				invert_mat34_uniform(slot.prev_world_xform, inv_p, fwd_p);

				float dm[3][4] = {};
				for (int r = 0; r < 3; ++r) {
					for (int c = 0; c < 3; ++c) {
						dm[r][c] = slot.world_xform.m[r][0] * inv_p[0][c] +
								slot.world_xform.m[r][1] * inv_p[1][c] +
								slot.world_xform.m[r][2] * inv_p[2][c];
					}
					dm[r][3] = slot.world_xform.m[r][0] * inv_p[0][3] +
							slot.world_xform.m[r][1] * inv_p[1][3] +
							slot.world_xform.m[r][2] * inv_p[2][3] +
							slot.world_xform.t[r];
				}
				const float dyaw = std::atan2(dm[0][2], dm[0][0]);
				const float dx = slot.world_xform.t[0] - slot.prev_world_xform.t[0];
				const float dy = slot.world_xform.t[1] - slot.prev_world_xform.t[1];
				const float dz = slot.world_xform.t[2] - slot.prev_world_xform.t[2];
				const float move_mag = std::fabs(dyaw) + std::fabs(dx) + std::fabs(dy) + std::fabs(dz);
				if (move_mag > 1e-6f) {
					hm.delta_row0 = make_float4(dm[0][0], dm[0][1], dm[0][2], dm[0][3]);
					hm.delta_row1 = make_float4(dm[1][0], dm[1][1], dm[1][2], dm[1][3]);
					hm.delta_row2 = make_float4(dm[2][0], dm[2][1], dm[2][2], dm[2][3]);
					hm.motion_meta = make_float4(dyaw, 1.0f, std::sqrt(dx * dx + dy * dy + dz * dz), 0.0f);
					any_motion = true;
				}
			}
			impl->host_motion[eid] = hm;
			slot.prev_world_xform = slot.world_xform;
			slot.has_prev_world_xform = true;
		}
		if (any_motion || impl->motion_had_nonzero) {
			upload_motion = true;
			motion_upload_count = std::min(std::max(max_eid + 1u, 1u), kMaxDynamicInstances);
			if (impl->motion_had_nonzero && !any_motion) {
				// Clear full range once when all motion stops (or after clear_instances)
				motion_upload_count = kMaxDynamicInstances;
			}
		}
		impl->motion_had_nonzero = any_motion;
	}

	if (upload_ops) {
		p_cmd_list << impl->ops_buf.copy_from(impl->host_ops.data());
	}
	if (upload_bps) {
		p_cmd_list << impl->blueprints_buf.copy_from(impl->host_blueprints.data());
	}
	if (upload_pals) {
		p_cmd_list << impl->phase_palette_buf.copy_from(impl->host_phase_palettes.data());
	}
	for (const PendingBake &pb : bakes) {
		p_cmd_list << (*impl->sh_bake_local_brick)(
				impl->ops_buf,
				impl->local_brick_sdf,
				impl->local_brick_mat,
				pb.bmin,
				pb.bmax,
				pb.op_off,
				pb.op_cnt,
				pb.slot)
				.dispatch(kLocalBrickPad, kLocalBrickPad, kLocalBrickPad);
	}
	if (reset_pt_pool) {
		p_cmd_list << (*impl->sh_pt_reset_bp_counter)(impl->pt_bake_counters_buf, 1u).dispatch(1u);
	}
	for (const PendingPtBake &ptb : pt_bakes) {
		p_cmd_list
				<< (*impl->sh_pt_reset_bp_counter)(impl->pt_bake_counters_buf, 0u).dispatch(1u)
				<< (*impl->sh_pt_classify_bricks)(
						   impl->ops_buf,
						   impl->pt_top_grid_buf,
						   impl->pt_coarse_sdf_buf,
						   impl->pt_dirty_bricks_buf,
						   impl->pt_bake_counters_buf,
						   ptb.bmin,
						   ptb.bmax,
						   ptb.op_off,
						   ptb.op_cnt,
						   ptb.pt_slot,
						   ptb.lip_bound)
						   .dispatch(kPtSubBricksPerBp)
				<< (*impl->sh_pt_prep_bake_indirect)(impl->pt_bake_counters_buf, impl->pt_bake_indirect).dispatch(1u)
				<< (*impl->sh_pt_bake_bricks)(
						   impl->ops_buf,
						   impl->phase_palette_buf,
						   impl->pt_dirty_bricks_buf,
						   impl->pt_bake_counters_buf,
						   impl->pt_brick_pool_buf,
						   ptb.bmin,
						   ptb.bmax,
						   ptb.op_off,
						   ptb.op_cnt,
						   ptb.bp_idx,
						   ptb.pt_slot)
						   .dispatch(impl->pt_bake_indirect, 0u, 1u);
	}
	if (upload_insts) {
		if (inst_cnt > 0u) {
			p_cmd_list << impl->instances_buf.view(0u, inst_cnt).copy_from(impl->host_instances.data());
		}
		p_cmd_list << impl->inst_id_to_idx_buf.copy_from(impl->host_id_to_idx.data());
	}
	if (upload_motion && motion_upload_count > 0u) {
		p_cmd_list << impl->instance_motion_buf.view(0u, motion_upload_count).copy_from(impl->host_motion.data());
	}

	// Always clear screen tile counts (cost ~0.004ms) so Pass 1 safely sees 0 when inst_cnt == 0.
	p_cmd_list << (*impl->sh_clear_tiles)(impl->tile_counts_buf, impl->scene_counters, num_tiles).dispatch(num_tiles);

	if (inst_cnt == 0u) {
		return false;
	}

	HFSpike2Uniforms u = build_cull_camera_uniforms(p_params, p_screen_w, p_screen_h);
	p_cmd_list
			<< (*impl->sh_project_instances)(
					   impl->instances_buf,
					   impl->projected_buf,
					   impl->scene_counters,
					   inst_cnt,
					   tx,
					   ty,
					   u)
					   .dispatch(inst_cnt)
			<< (*impl->sh_prep_scatter_indirect)(impl->scene_counters, impl->scatter_indirect).dispatch(1u)
			<< (*impl->sh_scatter_tiles)(
					   impl->projected_buf,
					   impl->tile_counts_buf,
					   impl->tile_lists_buf,
					   tx,
					   ty)
					   .dispatch(impl->scatter_indirect, 0u, 1u);
	return true;
}

void HFSceneManager::refresh_gpu_counters(Stream &p_stream) {
	if (!impl || !impl->ready) {
		return;
	}
	std::array<uint32_t, 16u> host_c = {};
	std::array<uint32_t, 16u> pt_c = {};
	p_stream
			<< impl->scene_counters.copy_to(host_c.data())
			<< impl->pt_bake_counters_buf.copy_to(pt_c.data())
			<< synchronize();
	impl->cached_visible_instances = host_c[0];
	impl->cached_pt_pool_used = pt_c[0];
	impl->cached_pt_logical_bricks = pt_c[2];
}

HFSceneGpuView HFSceneManager::get_gpu_view() const noexcept {
	HFSceneGpuView v;
	if (impl && impl->ready) {
		v.ops_buf = &impl->ops_buf;
		v.blueprints_buf = &impl->blueprints_buf;
		v.instances_buf = &impl->instances_buf;
		v.inst_id_to_idx_buf = &impl->inst_id_to_idx_buf;
		v.instance_motion_buf = &impl->instance_motion_buf;
		v.tile_counts_buf = &impl->tile_counts_buf;
		v.tile_lists_buf = &impl->tile_lists_buf;
		v.local_brick_sdf = &impl->local_brick_sdf;
		v.local_brick_mat = &impl->local_brick_mat;
		v.phase_palette_buf = &impl->phase_palette_buf;
		v.pt_top_grid_buf = &impl->pt_top_grid_buf;
		v.pt_coarse_sdf_buf = &impl->pt_coarse_sdf_buf;
		v.pt_brick_pool_buf = &impl->pt_brick_pool_buf;
		v.instance_count = impl->active_instance_count;
		v.pt_instance_count = impl->active_pt_instance_count;
		v.tile_x = impl->current_tile_x;
		v.tile_y = impl->current_tile_y;
	}
	return v;
}

uint64_t HFSceneManager::get_tile_counts_handle() const noexcept {
	return (impl && impl->ready) ? impl->tile_counts_buf.handle() : 0u;
}

size_t HFSceneManager::get_tile_counts_size_bytes() const noexcept {
	return (impl && impl->ready) ? impl->tile_counts_buf.size_bytes() : 0u;
}

HFSceneManagerStats HFSceneManager::get_stats() const noexcept {
	HFSceneManagerStats s;
	if (!impl) {
		return s;
	}
	std::lock_guard<std::mutex> lock(impl->scene_mtx);
	s.blueprint_count = static_cast<uint32_t>(impl->blueprints.size());
	uint32_t ops_sum = 0u;
	uint32_t baked_sum = 0u;
	uint32_t pt_bp_sum = 0u;
	uint32_t pt_baked_sum = 0u;
	for (const BlueprintEntry &be : impl->blueprints) {
		ops_sum += be.op_count;
		if (be.local_brick_slot != 0xFFFFFFFFu) {
			++baked_sum;
		}
		if (be.pod.is_phasetree) {
			++pt_bp_sum;
			if (be.pt_brick_slot != 0xFFFFFFFFu) {
				++pt_baked_sum;
			}
		}
	}
	s.total_ir_ops = ops_sum;
	s.baked_local_bricks = baked_sum;
	s.active_instances = impl->active_instance_count;
	s.visible_instances_last = impl->cached_visible_instances;
	s.static_stamp_count = impl->static_stamp_count;
	s.last_cpu_sync_ms = impl->last_cpu_sync_ms;
	s.last_reload_ms = impl->last_reload_ms;
	s.pt_blueprint_count = pt_bp_sum;
	s.pt_baked_blueprints = pt_baked_sum;
	s.pt_pool_used_bricks = impl->cached_pt_pool_used;
	s.pt_pool_capacity = kMaxPtPoolBricks;
	s.pt_logical_bricks = impl->cached_pt_logical_bricks;
	s.pt_vram_mb = 33u; // 4096 * 1000 * 8B (32.77 MB) + 192 KB topgrid/coarse + 8 KB palettes
	s.pt_last_bake_ms = impl->pt_last_bake_ms;
	// 136^3 * 6B (~15 MB) + ops/instances/tile buffers (~7 MB) + PhaseBrick pool (33 MB) = 55 MB
	s.vram_scene_mb = 22u + s.pt_vram_mb;
	return s;
}

double HFSceneManager::get_compile_ms() const noexcept {
	return impl ? impl->compile_ms : 0.0;
}

bool HFSceneManager::is_ready() const noexcept {
	return impl && impl->ready;
}

void HFSceneManager::release() noexcept {
	if (!impl) {
		return;
	}
	impl->sh_bake_local_brick.reset();
	impl->sh_pt_reset_bp_counter.reset();
	impl->sh_pt_classify_bricks.reset();
	impl->sh_pt_prep_bake_indirect.reset();
	impl->sh_pt_bake_bricks.reset();
	impl->sh_clear_tiles.reset();
	impl->sh_project_instances.reset();
	impl->sh_prep_scatter_indirect.reset();
	impl->sh_scatter_tiles.reset();

	impl->ops_buf = {};
	impl->blueprints_buf = {};
	impl->phase_palette_buf = {};
	impl->pt_top_grid_buf = {};
	impl->pt_coarse_sdf_buf = {};
	impl->pt_brick_pool_buf = {};
	impl->pt_dirty_bricks_buf = {};
	impl->pt_bake_counters_buf = {};
	impl->pt_bake_indirect = {};
	impl->instances_buf = {};
	impl->inst_id_to_idx_buf = {};
	impl->instance_motion_buf = {};
	impl->projected_buf = {};
	impl->tile_counts_buf = {};
	impl->tile_lists_buf = {};
	impl->scene_counters = {};
	impl->scatter_indirect = {};
	impl->local_brick_sdf = {};
	impl->local_brick_mat = {};

	impl->ready = false;
}

#else

struct HFSceneManager::Impl {};
HFSceneManager::HFSceneManager() = default;
HFSceneManager::~HFSceneManager() = default;
bool HFSceneManager::initialize(luisa::compute::Device &, double *) { return false; }
void HFSceneManager::release() noexcept {}
bool HFSceneManager::is_ready() const noexcept { return false; }
bool HFSceneManager::register_blueprint(const hf::HFBlueprintPod &, std::string *) { return false; }
bool HFSceneManager::reload_blueprint(const hf::HFBlueprintPod &, uint32_t *, double *, std::string *) { return false; }
bool HFSceneManager::has_blueprint(const std::string &) const { return false; }
uint32_t HFSceneManager::spawn_instance(const hf::HFInstanceDescPod &) { return 0u; }
bool HFSceneManager::remove_instance(uint32_t) { return false; }
void HFSceneManager::clear_instances() {}
bool HFSceneManager::update_instance_transform(uint32_t, const float[3], const float[3], float) { return false; }
bool HFSceneManager::update_instance_material(uint32_t, int32_t, uint32_t, float) { return false; }
bool HFSceneManager::attach_to_socket(uint32_t, uint32_t, const std::string &, const float[3], const float[3], float) { return false; }
bool HFSceneManager::set_instance_pose_offset(uint32_t, const float[3], const float[3], float, bool, float) { return false; }
bool HFSceneManager::set_instance_smin_world_k(uint32_t, float) { return false; }
bool HFSceneManager::get_instance_world_info(uint32_t, hf::HFInstanceDescPod *, float[3], float[3]) const { return false; }
bool HFSceneManager::get_socket_world_pos(uint32_t, const std::string &, float[3]) const { return false; }
std::vector<uint32_t> HFSceneManager::get_children_of(uint32_t, const std::string &) const { return {}; }
std::vector<uint32_t> HFSceneManager::list_alive_instance_ids() const { return {}; }
bool HFSceneManager::build_world_stamp_desc(const hf::HFWorldStampPod &, hf::HFGpuStampDesc &) const { return false; }
void HFSceneManager::record_static_stamp_count(uint32_t, bool) {}
bool HFSceneManager::sync_and_record_tile_cull(luisa::compute::CommandList &, const hf::HFSpike2Params &, uint32_t, uint32_t) { return false; }
void HFSceneManager::flush_ops_to_gpu(luisa::compute::Stream &) {}
double HFSceneManager::flush_phasetree_bakes_sync(luisa::compute::Stream &) { return 0.0; }
void HFSceneManager::refresh_gpu_counters(luisa::compute::Stream &) {}
uint64_t HFSceneManager::get_tile_counts_handle() const noexcept { return 0u; }
size_t HFSceneManager::get_tile_counts_size_bytes() const noexcept { return 0u; }
hf::HFSceneManagerStats HFSceneManager::get_stats() const noexcept { return {}; }
double HFSceneManager::get_compile_ms() const noexcept { return 0.0; }

#endif // HF_LUISA_RENDERER_ENABLED
