#include "hf_semantic_bus.h"
#include "hf_deformation_system.h"
#include "hf_lighting_atmosphere.h"
#include "hf_scene_manager.h"
#include "hf_sdf_ir.h"
#include "hf_sparse_voxel_field.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <mutex>
#include <string>
#include <vector>

using namespace hf;

namespace {

static constexpr float kPiBus = 3.14159265359f;

static inline std::string to_upper_ascii(const std::string &s) {
	std::string out;
	out.reserve(s.size());
	for (unsigned char c : s) {
		out.push_back(static_cast<char>(std::toupper(c)));
	}
	return out;
}

static inline uint32_t parse_debris_style(const std::string &s) {
	std::string u = to_upper_ascii(s);
	if (u.find("CRUST") != std::string::npos || u.find("SLUDGE") != std::string::npos) {
		return HF_DEBRIS_BAKED_CRUST;
	}
	if (u.find("PORCELAIN") != std::string::npos || u.find("CERAMIC") != std::string::npos) {
		return HF_DEBRIS_PORCELAIN_SHARD;
	}
	if (u.find("MUD") != std::string::npos || u.find("WATER") != std::string::npos || u.find("CLAY") != std::string::npos) {
		return HF_DEBRIS_MUD_CLUMP;
	}
	if (u.find("SPARK") != std::string::npos || u.find("GLASS") != std::string::npos || u.find("BRASS") != std::string::npos) {
		return HF_DEBRIS_SPARK_GLASS;
	}
	return HF_DEBRIS_LACQUER_SHELL;
}

static inline uint32_t parse_paint_palette(const std::string &s) {
	std::string u = to_upper_ascii(s);
	if (u.find("CRIMSON") != std::string::npos || u.find("RED") != std::string::npos) return 1u;
	if (u.find("GOLD") != std::string::npos || u.find("YELLOW") != std::string::npos) return 2u;
	if (u.find("COBALT") != std::string::npos || u.find("BLUE") != std::string::npos) return 3u;
	if (u.find("TAR") != std::string::npos || u.find("BLACK") != std::string::npos || u.find("DIRTY") != std::string::npos) return 4u;
	return 0u; // Pure white primer
}

static inline float default_shelter_radius_for_hat(const std::string &bp_id) {
	std::string u = to_upper_ascii(bp_id);
	if (u.find("DOULI") != std::string::npos || u.find("HAT_02") != std::string::npos) {
		return 0.78f; // Broad ceramic douli brim = Private Sky!
	}
	if (u.find("STRAW") != std::string::npos || u.find("HAT_04") != std::string::npos) {
		return 0.52f;
	}
	return 0.0f;
}

enum TimelineKind : uint32_t {
	TL_EQUIP_HAT_DROP = 0u,
	TL_DETACHED_PROP_PHYSICS = 1u,
	TL_WEATHER_LERP = 2u,
	TL_TOD_LERP = 3u,
	TL_HEAT_BAKE_PULSE = 4u,
	TL_STEAM_BURST = 5u,
	TL_KINTSUGI_REPAIR = 6u,
	TL_GEAR_RIG = 7u,
	TL_PLANT_BLOOM = 8u,
};

struct ActiveTimeline {
	TimelineKind kind = TL_EQUIP_HAT_DROP;
	bool alive = true;
	float elapsed = 0.0f;
	float duration = 1.0f;

	uint32_t entity_id = 0u;
	uint32_t secondary_id = 0u;
	uint32_t tertiary_id = 0u;

	// Generic timeline numeric payload
	float pos[3] = { 0.0f, 0.0f, 0.0f };
	float vel[3] = { 0.0f, 0.0f, 0.0f };
	float rot[3] = { 0.0f, 0.0f, 0.0f };
	float spin[3] = { 0.0f, 0.0f, 0.0f };
	float radius = 1.0f;
	float intensity = 1.0f;
	float start_vals[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	float target_vals[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	float speeds[3] = { 0.0f, 0.0f, 0.0f };
	float angles[3] = { 0.0f, 0.0f, 0.0f };
	float jam_timer = 0.0f;
	uint32_t step_counter = 0u;
	bool flag0 = false;
};

} // namespace

struct HFSemanticBus::Impl {
	mutable std::mutex mtx;
	HFSemanticPresetConfigPod presets;
	uint32_t presets_revision = 1u;

	std::vector<HFSemanticEventPod> event_queue;
	std::vector<ActiveTimeline> timelines;

	uint64_t total_events_processed = 0u;
	uint64_t last_event_frame = 0u;
	uint32_t rng_seed = 1337u;
};

HFSemanticBus::HFSemanticBus() :
		impl(std::make_unique<Impl>()) {}

HFSemanticBus::~HFSemanticBus() = default;

void HFSemanticBus::set_presets(const HFSemanticPresetConfigPod &p_cfg) {
	std::lock_guard<std::mutex> lock(impl->mtx);
	impl->presets = p_cfg;
	++impl->presets_revision;
}

HFSemanticPresetConfigPod HFSemanticBus::get_presets() const {
	std::lock_guard<std::mutex> lock(impl->mtx);
	return impl->presets;
}

void HFSemanticBus::emit_event(const HFSemanticEventPod &p_event) {
	std::lock_guard<std::mutex> lock(impl->mtx);
	impl->event_queue.push_back(p_event);
}

void HFSemanticBus::clear_all() {
	std::lock_guard<std::mutex> lock(impl->mtx);
	impl->event_queue.clear();
	impl->timelines.clear();
}

void HFSemanticBus::step_frame(
		float p_dt,
		float p_time_sec,
		uint64_t p_frame_index,
		HFSceneManager &p_scene,
		HFDeformationSystem &p_deform,
		HFSparseVoxelField &p_voxel_field,
		HFLightingAtmosphere &p_lighting,
		std::vector<HFLocalEnvVolumePod> &r_bus_env_volumes) {
	r_bus_env_volumes.clear();
	const float dt = std::clamp(p_dt, 0.0f, 0.08f);

	std::vector<HFSemanticEventPod> events;
	HFSemanticPresetConfigPod cfg;
	{
		std::lock_guard<std::mutex> lock(impl->mtx);
		events.swap(impl->event_queue);
		cfg = impl->presets;
	}

	auto remove_timelines_for = [&](TimelineKind k, uint32_t eid) {
		for (ActiveTimeline &tl : impl->timelines) {
			if (tl.alive && tl.kind == k && (eid == 0u || tl.entity_id == eid)) {
				tl.alive = false;
			}
		}
	};

	// ========================================================================
	// 1. Immediately consume queued semantic events (<= 1 frame visible latency!)
	// ========================================================================
	for (const HFSemanticEventPod &ev : events) {
		const std::string cmd = to_upper_ascii(ev.name);
		++impl->total_events_processed;
		impl->last_event_frame = p_frame_index;
		++impl->rng_seed;

		if (cmd == "EQUIP_HAT") {
			// Pop old hat off head_socket, equip new hat blueprint (or existing instance),
			// squash-bounce protagonist at 12fps & update Private Sky conical shelter!
			uint32_t actor_id = ev.entity_id;
			std::string hat_bp = ev.string_param0;
			std::string sock = ev.string_param1.empty() ? std::string("head_socket") : ev.string_param1;

			// Detach & remove any previous hat on this socket (pop upwards briefly as debris/toss)
			std::vector<uint32_t> old_hats = p_scene.get_children_of(actor_id, sock);
			for (uint32_t oh : old_hats) {
				if (oh == ev.secondary_id) {
					continue;
				}
				float oh_pos[3] = { 0.0f, 1.3f, 0.0f };
				p_scene.get_instance_world_info(oh, nullptr, oh_pos, nullptr);
				p_deform.remove_entity(oh);
				p_scene.remove_instance(oh);
				// Small playful clay/dust pop puff where old hat popped off
				HFDebrisSpawnRequestPod puff;
				puff.origin[0] = oh_pos[0]; puff.origin[1] = oh_pos[1] + 0.1f; puff.origin[2] = oh_pos[2];
				puff.dir_bias[1] = 1.6f;
				puff.count = 4u;
				puff.size_min = 0.03f; puff.size_max = 0.055f;
				puff.speed_min = 1.2f; puff.speed_max = 2.6f;
				puff.lifetime_sec = 0.8f;
				puff.style = HF_DEBRIS_MUD_CLUMP;
				puff.mat_id = HF_AMAT_LIVE_CLAY;
				puff.seed = impl->rng_seed;
				p_deform.spawn_debris_burst(puff);
			}

			uint32_t hat_id = ev.secondary_id;
			float zero3[3] = { 0.0f, 0.0f, 0.0f };
			float drop_pos[3] = { 0.0f, cfg.equip_pop_height * 0.45f, 0.0f };
			if (hat_id == 0u && !hat_bp.empty()) {
				HFInstanceDescPod hd;
				hd.blueprint_id = hat_bp;
				hd.parent_id = actor_id;
				hd.socket_name = sock;
				hd.pos[1] = drop_pos[1];
				hd.scale = 1.0f;
				hd.part_id = 2u;
				hat_id = p_scene.spawn_instance(hd);
			} else if (hat_id != 0u) {
				p_scene.attach_to_socket(hat_id, actor_id, sock, drop_pos, zero3, 1.0f);
			}

			if (hat_id != 0u) {
				float sh_r = ev.has_scalar0 ? ev.scalar0 : default_shelter_radius_for_hat(hat_bp);
				HFEntityPoseParamsPod hp;
				hp.has_clock_mode = true;
				hp.anim_clock_mode = HF_CLOCK_STEPPED_12FPS;
				hp.has_shelter_brim = true;
				hp.shelter_brim_radius = sh_r;
				hp.shelter_brim_height = 1.65f;
				hp.shelter_y_offset = -0.02f;
				hp.has_hat_spring_impulse = true;
				hp.hat_spring_impulse[0] = 0.22f;
				hp.hat_spring_impulse[2] = -0.18f;
				p_deform.set_entity_pose_params(hat_id, hp);

				ActiveTimeline tl;
				tl.kind = TL_EQUIP_HAT_DROP;
				tl.entity_id = hat_id;
				tl.secondary_id = actor_id;
				tl.duration = std::max(ev.duration > 0.05f ? ev.duration : cfg.equip_duration, 0.08f);
				tl.start_vals[0] = drop_pos[1];
				impl->timelines.push_back(tl);
			}

			// Protagonist 12fps squash-and-bounce + arm raise reaction immediately on frame 0!
			p_deform.impulse_squash(actor_id, cfg.equip_squash_impulse);
			HFEntityPoseParamsPod ap;
			ap.has_arm_pose = true;
			ap.arm_action_pose = HF_POSE_RAISE_HAT;
			ap.arm_action_phase = 0.85f;
			p_deform.set_entity_pose_params(actor_id, ap);
		} else if (cmd == "KNOCK_HAT") {
			uint32_t actor_id = ev.entity_id;
			uint32_t hat_id = ev.secondary_id;
			if (hat_id == 0u) {
				std::vector<uint32_t> hats = p_scene.get_children_of(actor_id, "head_socket");
				if (!hats.empty()) {
					hat_id = hats[0];
				}
			}
			float imp[3] = {
				ev.has_vec3_a ? ev.vec3_a[0] : 2.6f,
				ev.has_vec3_a ? ev.vec3_a[1] : 3.2f,
				ev.has_vec3_a ? ev.vec3_a[2] : 1.2f
			};
			bool detach = ev.bool_param0;
			p_deform.impulse_squash(actor_id, -0.22f);
			p_deform.trigger_hitstop(actor_id, 0.045f, 0.14f);

			if (hat_id != 0u) {
				if (!detach) {
					// Strong spring tilt wobble while staying on head_socket!
					float tilt_imp[3] = {
						std::clamp(imp[2] * 0.28f * cfg.knock_tilt_scale, -0.85f, 0.85f),
						0.0f,
						std::clamp(-imp[0] * 0.34f * cfg.knock_tilt_scale, -0.85f, 0.85f)
					};
					p_deform.impulse_hat_spring(hat_id, tilt_imp);
				} else {
					// Detach hat from head_socket into world ballistic bounce & roll!
					float wpos[3] = { 0.0f, 1.35f, 0.0f };
					p_scene.get_instance_world_info(hat_id, nullptr, wpos, nullptr);
					float zero_rot[3] = { 0.25f, 0.0f, -0.35f };
					// Immediately displace visibly on frame 0 (<= 1 frame latency!)
					wpos[0] += imp[0] * 0.04f;
					wpos[1] += std::max(imp[1] * 0.04f, 0.08f);
					wpos[2] += imp[2] * 0.04f;
					p_scene.attach_to_socket(hat_id, 0u, "", wpos, zero_rot, 1.0f);

					// Revoke hat-brim shelter while knocked off head!
					HFEntityPoseParamsPod hp;
					hp.has_clock_mode = true;
					hp.anim_clock_mode = HF_CLOCK_CONTINUOUS_NATIVE;
					hp.has_shelter_brim = true;
					hp.shelter_brim_radius = 0.0f;
					hp.has_hat_tilt = true;
					p_deform.set_entity_pose_params(hat_id, hp);

					remove_timelines_for(TL_DETACHED_PROP_PHYSICS, hat_id);
					ActiveTimeline tl;
					tl.kind = TL_DETACHED_PROP_PHYSICS;
					tl.entity_id = hat_id;
					tl.duration = 4.5f;
					for (int i = 0; i < 3; ++i) {
						tl.pos[i] = wpos[i];
						tl.vel[i] = imp[i];
						tl.rot[i] = zero_rot[i];
					}
					tl.spin[0] = 5.5f;
					tl.spin[1] = 3.2f;
					tl.spin[2] = -6.8f;
					impl->timelines.push_back(tl);
				}
			}
		} else if (cmd == "APPLY_WEATHER_IMPULSE") {
			HFGlobalEnvStatePod cur = p_lighting.get_global_env_state();
			HFGlobalEnvStatePod tgt = cur;
			if (ev.has_scalar0) tgt.rain_intensity = std::clamp(ev.scalar0, 0.0f, 1.0f);
			if (ev.has_scalar1) tgt.sun_intensity = std::clamp(ev.scalar1, 0.05f, 2.0f);
			if (ev.has_scalar2) tgt.snow_intensity = std::clamp(ev.scalar2, 0.0f, 1.0f);
			if (ev.has_scalar3) tgt.ambient_temp = std::clamp(ev.scalar3, 0.0f, 1.0f);
			if (ev.has_vec3_a) {
				tgt.wind[0] = ev.vec3_a[0];
				tgt.wind[1] = ev.vec3_a[1];
				tgt.wind[2] = ev.vec3_a[2];
			}
			remove_timelines_for(TL_WEATHER_LERP, 0u);
			if (ev.bool_param0 || ev.duration <= 0.05f) {
				p_lighting.set_global_env_state(tgt);
			} else {
				// Apply 15% immediately so frame-0 shows visible start of transition
				HFGlobalEnvStatePod step0 = cur;
				step0.rain_intensity = cur.rain_intensity + (tgt.rain_intensity - cur.rain_intensity) * 0.20f;
				step0.sun_intensity = cur.sun_intensity + (tgt.sun_intensity - cur.sun_intensity) * 0.20f;
				step0.snow_intensity = cur.snow_intensity + (tgt.snow_intensity - cur.snow_intensity) * 0.20f;
				step0.ambient_temp = cur.ambient_temp + (tgt.ambient_temp - cur.ambient_temp) * 0.20f;
				p_lighting.set_global_env_state(step0);

				ActiveTimeline tl;
				tl.kind = TL_WEATHER_LERP;
				tl.duration = ev.duration;
				tl.start_vals[0] = cur.rain_intensity;
				tl.start_vals[1] = cur.sun_intensity;
				tl.start_vals[2] = cur.snow_intensity;
				tl.start_vals[3] = cur.ambient_temp;
				tl.target_vals[0] = tgt.rain_intensity;
				tl.target_vals[1] = tgt.sun_intensity;
				tl.target_vals[2] = tgt.snow_intensity;
				tl.target_vals[3] = tgt.ambient_temp;
				for (int i = 0; i < 3; ++i) tl.vel[i] = tgt.wind[i];
				impl->timelines.push_back(tl);
			}
		} else if (cmd == "TIME_OF_DAY_TRANSITION") {
			HFGlobalEnvStatePod cur = p_lighting.get_global_env_state();
			float target_h = std::fmod(ev.scalar0, 24.0f);
			if (target_h < 0.0f) target_h += 24.0f;
			remove_timelines_for(TL_TOD_LERP, 0u);
			cur.use_time_of_day = true;
			if (ev.bool_param0 || ev.duration <= 0.05f) {
				cur.time_of_day_hours = target_h;
				p_lighting.set_global_env_state(cur);
			} else {
				float diff = target_h - cur.time_of_day_hours;
				if (diff > 12.0f) diff -= 24.0f;
				if (diff < -12.0f) diff += 24.0f;
				cur.time_of_day_hours = std::fmod(cur.time_of_day_hours + diff * 0.15f + 24.0f, 24.0f);
				p_lighting.set_global_env_state(cur);

				ActiveTimeline tl;
				tl.kind = TL_TOD_LERP;
				tl.duration = ev.duration;
				tl.start_vals[0] = cur.time_of_day_hours;
				tl.target_vals[0] = cur.time_of_day_hours + diff * 0.85f;
				impl->timelines.push_back(tl);
			}
		} else if (cmd == "WATER_SOAK_SPLASH") {
			float wp[3] = { ev.vec3_a[0], ev.vec3_a[1], ev.vec3_a[2] };
			if (!ev.has_vec3_a && ev.entity_id != 0u) {
				p_scene.get_instance_world_info(ev.entity_id, nullptr, wp, nullptr);
			}
			float rad = std::clamp(ev.radius, 0.35f, 8.0f);
			float inten = std::clamp(ev.intensity, 0.1f, 1.5f);

			// 1. Immediately soak voxel terrain (clears dry cracks, melts snow, cools heat!)
			HFVoxelBrushPod vb;
			vb.px = wp[0]; vb.py = wp[1]; vb.pz = wp[2];
			vb.radius = rad;
			vb.smooth_k = std::max(rad * 0.35f, 0.25f);
			vb.shape = HF_VBRUSH_SHAPE_SPHERE;
			vb.op = HF_VBRUSH_OP_WATER;
			vb.strength = std::clamp(inten, 0.0f, 1.0f);
			p_voxel_field.submit_brush(vb);

			// 2. Immediately soak target entity & any nearby dynamic entities within radius!
			if (ev.entity_id != 0u) {
				p_deform.apply_entity_env_impulse(ev.entity_id, 0.95f * inten, 0.34f, 0.75f, 0.05f, 0.05f, -1.0f, -1);
			}
			std::vector<uint32_t> alive_ids = p_scene.list_alive_instance_ids();
			for (uint32_t id : alive_ids) {
				if (id == ev.entity_id) continue;
				float ep[3] = { 0.0f, 0.0f, 0.0f };
				if (p_scene.get_instance_world_info(id, nullptr, ep, nullptr)) {
					float dx = ep[0] - wp[0], dz = ep[2] - wp[2];
					if (dx * dx + dz * dz <= (rad + 0.6f) * (rad + 0.6f)) {
						p_deform.apply_entity_env_impulse(id, 0.90f * inten, 0.34f, 0.70f, 0.08f, 0.08f, -1.0f, -1);
					}
				}
			}

			// 3. Emit splash droplets into GPU debris pool!
			HFDebrisSpawnRequestPod splash;
			splash.origin[0] = wp[0]; splash.origin[1] = wp[1] + 0.20f; splash.origin[2] = wp[2];
			splash.dir_bias[1] = 1.9f;
			splash.spread_radius = std::min(rad * 0.45f, 0.65f);
			splash.speed_min = 2.0f; splash.speed_max = 4.6f;
			splash.size_min = 0.035f; splash.size_max = 0.075f;
			splash.lifetime_sec = 1.25f;
			splash.count = (ev.int_param0 > 0) ? uint32_t(ev.int_param0) : cfg.splash_droplet_count;
			splash.style = HF_DEBRIS_MUD_CLUMP;
			splash.mat_id = HF_AMAT_GLASS_CONDUIT;
			splash.seed = impl->rng_seed;
			p_deform.spawn_debris_burst(splash);

			// 4. If splashing near ANY fire/heat zone (or explicitly flagged), trigger dramatic rising white steam column!
			bool near_fire = ev.bool_param0;
			for (const ActiveTimeline &tl : impl->timelines) {
				if (tl.alive && tl.kind == TL_HEAT_BAKE_PULSE) {
					float dx = tl.pos[0] - wp[0], dz = tl.pos[2] - wp[2];
					if (dx * dx + dz * dz <= (tl.radius + rad + 2.0f) * (tl.radius + rad + 2.0f)) {
						near_fire = true;
						break;
					}
				}
			}
			// Always check lighting's static/scene FIRE_HEAT volumes too via a burst steam volume
			if (near_fire || p_lighting.has_fire_volume_near(wp[0], wp[1], wp[2], rad + 2.2f)) {
				ActiveTimeline st;
				st.kind = TL_STEAM_BURST;
				st.duration = std::max(ev.duration > 0.2f ? ev.duration : 3.2f, 1.0f);
				st.pos[0] = wp[0]; st.pos[1] = wp[1]; st.pos[2] = wp[2];
				st.radius = std::max(rad * 1.15f, 1.5f);
				st.intensity = cfg.splash_steam_boost * inten;
				impl->timelines.push_back(st);
			}
		} else if (cmd == "HEAT_BAKE_PULSE") {
			float wp[3] = { ev.vec3_a[0], ev.vec3_a[1], ev.vec3_a[2] };
			float rad = std::clamp(ev.radius, 0.5f, 8.0f);
			float inten = std::clamp(ev.intensity, 0.2f, 1.5f);
			float dur = (ev.duration > 0.05f) ? ev.duration : cfg.bake_default_duration;

			// Immediately stamp initial baking heat brush on frame 0 so crust starts forming with <= 1 frame latency!
			HFVoxelBrushPod hb;
			hb.px = wp[0]; hb.py = wp[1]; hb.pz = wp[2];
			hb.radius = rad * 0.65f;
			hb.smooth_k = std::max(rad * 0.30f, 0.25f);
			hb.shape = HF_VBRUSH_SHAPE_NOISE_BLOB;
			hb.op = HF_VBRUSH_OP_HEAT;
			hb.strength = std::clamp(0.45f * inten, 0.2f, 1.0f);
			p_voxel_field.submit_brush(hb);

			ActiveTimeline tl;
			tl.kind = TL_HEAT_BAKE_PULSE;
			tl.duration = dur + cfg.bake_fire_volume_linger;
			tl.start_vals[0] = dur; // baking ramp window (default 1.5s)
			tl.pos[0] = wp[0]; tl.pos[1] = wp[1]; tl.pos[2] = wp[2];
			tl.radius = rad;
			tl.intensity = inten;
			tl.step_counter = 1u;
			impl->timelines.push_back(tl);
		} else if (cmd == "SHATTER_CRUST_OR_SHELL") {
			uint32_t target_id = ev.entity_id;
			uint32_t style = parse_debris_style(ev.string_param0);
			std::string stage = to_upper_ascii(ev.string_param1);
			float rad = std::clamp(ev.radius, 0.25f, 6.0f);
			float hit_w[3] = { ev.vec3_a[0], ev.vec3_a[1], ev.vec3_a[2] };
			if (!ev.has_vec3_a && target_id != 0u) {
				p_scene.get_instance_world_info(target_id, nullptr, hit_w, nullptr);
				hit_w[1] += 0.85f;
			}

			// Trigger snappy 0.06s hitstop + subtle camera shake!
			p_deform.trigger_hitstop(target_id, cfg.shatter_hitstop_sec, cfg.shatter_shake_amp);

			if (style == HF_DEBRIS_BAKED_CRUST) {
				// SEM-03: Carve baked mud crust via SUB + WET voxel brushes to re-expose dark wet flowing sludge!
				HFVoxelBrushPod sub_b;
				sub_b.px = hit_w[0]; sub_b.py = hit_w[1] + 0.14f; sub_b.pz = hit_w[2];
				sub_b.radius = rad * 0.72f;
				sub_b.smooth_k = 0.18f;
				sub_b.shape = HF_VBRUSH_SHAPE_NOISE_BLOB;
				sub_b.op = HF_VBRUSH_OP_SUB;
				sub_b.strength = 0.95f;
				p_voxel_field.submit_brush(sub_b);

				HFVoxelBrushPod wet_b;
				wet_b.px = hit_w[0]; wet_b.py = hit_w[1]; wet_b.pz = hit_w[2];
				wet_b.radius = rad * 0.92f;
				wet_b.smooth_k = 0.25f;
				wet_b.shape = HF_VBRUSH_SHAPE_SPHERE;
				wet_b.op = HF_VBRUSH_OP_WET;
				wet_b.strength = 1.0f;
				p_voxel_field.submit_brush(wet_b);

				HFDebrisSpawnRequestPod db;
				db.origin[0] = hit_w[0]; db.origin[1] = hit_w[1] + 0.22f; db.origin[2] = hit_w[2];
				db.dir_bias[1] = 1.85f;
				db.spread_radius = std::min(rad * 0.60f, 0.85f);
				db.speed_min = 2.6f; db.speed_max = 6.0f;
				db.size_min = 0.07f; db.size_max = 0.14f;
				db.lifetime_sec = cfg.debris_lifetime_sec;
				db.count = (ev.int_param0 > 0) ? uint32_t(ev.int_param0) : cfg.crust_debris_count;
				db.style = HF_DEBRIS_BAKED_CRUST;
				db.mat_id = HF_AMAT_KILN_BRICK;
				db.seed = impl->rng_seed;
				p_deform.spawn_debris_burst(db);
			} else if (style == HF_DEBRIS_PORCELAIN_SHARD) {
				// SEM-07: Brittle Porcelain -> Stage 1 = radial sharp dark cracks (ZERO clay dent!), Stage 2 = hollow white shard burst!
				float ent_w[3] = { hit_w[0], hit_w[1] - 0.7f, hit_w[2] };
				if (target_id != 0u) {
					p_scene.get_instance_world_info(target_id, nullptr, ent_w, nullptr);
				}
				float local_hit[3] = { hit_w[0] - ent_w[0], hit_w[1] - ent_w[1], hit_w[2] - ent_w[2] };

				if (stage == "CRACK" || (stage.empty() && ev.intensity < 0.75f)) {
					p_deform.add_porcelain_crack(target_id, local_hit, std::max(rad * 0.45f, 0.38f));
					// Small sharp ceramic chips flying off crack impact
					HFDebrisSpawnRequestPod chips;
					chips.origin[0] = hit_w[0]; chips.origin[1] = hit_w[1]; chips.origin[2] = hit_w[2];
					chips.dir_bias[1] = 1.1f;
					chips.spread_radius = 0.18f;
					chips.speed_min = 2.2f; chips.speed_max = 4.4f;
					chips.size_min = 0.035f; chips.size_max = 0.065f;
					chips.lifetime_sec = cfg.debris_lifetime_sec * 0.8f;
					chips.count = 8u;
					chips.style = HF_DEBRIS_PORCELAIN_SHARD;
					chips.mat_id = HF_AMAT_PORCELAIN;
					chips.seed = impl->rng_seed;
					p_deform.spawn_debris_burst(chips);
				} else {
					// Full hollow shatter: hide primary porcelain actor & launch 16-24 thin hollow curved white porcelain shards!
					if (target_id != 0u) {
						p_deform.set_entity_hidden(target_id, true);
					}
					HFDebrisSpawnRequestPod burst;
					burst.origin[0] = ent_w[0]; burst.origin[1] = ent_w[1] + 0.72f; burst.origin[2] = ent_w[2];
					burst.dir_bias[1] = 1.35f;
					burst.spread_radius = 0.34f;
					burst.speed_min = 2.8f; burst.speed_max = 6.6f;
					burst.size_min = 0.065f; burst.size_max = 0.135f;
					burst.lifetime_sec = cfg.debris_lifetime_sec;
					burst.count = (ev.int_param0 > 0) ? uint32_t(ev.int_param0) : cfg.porcelain_debris_count;
					burst.style = HF_DEBRIS_PORCELAIN_SHARD;
					burst.mat_id = HF_AMAT_PORCELAIN;
					burst.seed = impl->rng_seed;
					p_deform.spawn_debris_burst(burst);
				}
			} else {
				// SEM-04: Thick Lacquer Shell peeling (Paint Clown / Pure White Colossus)!
				float ent_w[3] = { hit_w[0], hit_w[1] - 0.85f, hit_w[2] };
				if (target_id != 0u) {
					p_scene.get_instance_world_info(target_id, nullptr, ent_w, nullptr);
				}
				float local_hit[3] = { hit_w[0] - ent_w[0], hit_w[1] - ent_w[1], hit_w[2] - ent_w[2] };
				uint32_t chunks_to_peel = (ev.int_param0 > 0) ? uint32_t(ev.int_param0) : cfg.peel_chunks_per_hit;
				if (stage == "SHATTER") {
					chunks_to_peel = 64u;
				}
				uint64_t new_mask = 0xFFFFFFFFFFFFFFFFull;
				uint32_t peeled = p_deform.peel_shell_chunks(target_id, local_hit, rad, chunks_to_peel, &new_mask);
				p_deform.impulse_squash(target_id, -0.18f);

				// Increase inner scared clay core shivering as more lacquer armor falls off!
				if (ev.secondary_id != 0u) {
					uint32_t remain = 0u;
					uint64_t tmp = new_mask;
					while (tmp) { tmp &= (tmp - 1ull); ++remain; }
					float exposed_f = 1.0f - float(remain) / 64.0f;
					HFEntityPoseParamsPod core_p;
					core_p.has_shiver_amp = true;
					core_p.shiver_amp = 0.25f + exposed_f * 0.75f;
					core_p.has_arm_pose = true;
					core_p.arm_action_pose = HF_POSE_SHIVER;
					core_p.arm_action_phase = exposed_f;
					p_deform.set_entity_pose_params(ev.secondary_id, core_p);
				}
				if (new_mask == 0ull && target_id != 0u) {
					p_deform.set_entity_hidden(target_id, true);
				}

				// Launch thick curved Paint-Guild lacquer shell debris chunks!
				HFDebrisSpawnRequestPod burst;
				burst.origin[0] = hit_w[0]; burst.origin[1] = hit_w[1]; burst.origin[2] = hit_w[2];
				burst.dir_bias[1] = 1.25f;
				burst.spread_radius = 0.36f;
				burst.speed_min = 2.6f; burst.speed_max = 6.2f;
				burst.size_min = 0.075f; burst.size_max = 0.145f;
				burst.lifetime_sec = cfg.debris_lifetime_sec;
				burst.count = (peeled > 0u) ? std::max(cfg.lacquer_debris_count, uint32_t(12u)) : 12u;
				burst.style = HF_DEBRIS_LACQUER_SHELL;
				burst.mat_id = HF_AMAT_GLOSS_LACQUER;
				burst.palette_idx = 0u; // Auto-cycles crimson/gold/cobalt
				burst.seed = impl->rng_seed;
				p_deform.spawn_debris_burst(burst);
			}
		} else if (cmd == "PAINT_SPLAT") {
			float wp[3] = { ev.vec3_a[0], ev.vec3_a[1], ev.vec3_a[2] };
			if (!ev.has_vec3_a && ev.entity_id != 0u) {
				p_scene.get_instance_world_info(ev.entity_id, nullptr, wp, nullptr);
			}
			float rad = std::clamp(ev.radius, 0.35f, 8.0f);
			uint32_t pal = (ev.int_param0 > 0) ? uint32_t(ev.int_param0) : parse_paint_palette(ev.string_param0);

			// 1. Stamp persistent paint / pure-white primer brush into WorldBrickField
			HFVoxelBrushPod pb;
			pb.px = wp[0]; pb.py = wp[1]; pb.pz = wp[2];
			pb.radius = rad;
			pb.smooth_k = std::max(rad * 0.25f, 0.18f);
			pb.shape = HF_VBRUSH_SHAPE_NOISE_BLOB;
			pb.op = HF_VBRUSH_OP_PAINT;
			pb.strength = std::clamp(ev.intensity, 0.1f, 1.0f);
			pb.paint_palette_idx = pal;
			p_voxel_field.submit_brush(pb);

			// 2. Coat target & nearby dynamic entities!
			if (ev.entity_id != 0u) {
				p_deform.apply_entity_env_impulse(ev.entity_id, 0.0f, 0.5f, 0.0f, 1.0f, 0.4f, std::clamp(ev.intensity, 0.0f, 1.0f), int32_t(pal));
			}
			HFDebrisSpawnRequestPod splat;
			splat.origin[0] = wp[0]; splat.origin[1] = wp[1] + 0.25f; splat.origin[2] = wp[2];
			splat.dir_bias[1] = 1.6f;
			splat.spread_radius = std::min(rad * 0.4f, 0.55f);
			splat.speed_min = 1.8f; splat.speed_max = 4.2f;
			splat.size_min = 0.035f; splat.size_max = 0.075f;
			splat.lifetime_sec = 1.4f;
			splat.count = 12u;
			splat.style = HF_DEBRIS_MUD_CLUMP;
			splat.mat_id = (pal == 0u) ? HF_AMAT_PRIMER_WHITE : ((pal == 4u) ? HF_AMAT_TAR_BLACK : HF_AMAT_GLOSS_LACQUER);
			splat.palette_idx = pal;
			splat.seed = impl->rng_seed;
			p_deform.spawn_debris_burst(splat);
		} else if (cmd == "KINTSUGI_REPAIR") {
			uint32_t eid = ev.entity_id;
			float dur = (ev.duration > 0.05f) ? ev.duration : cfg.kintsugi_default_duration;
			remove_timelines_for(TL_KINTSUGI_REPAIR, eid);

			// Immediate frame-0 visual ignition (start pulling severed halves together & ignite base gold pulse!)
			float init_split = ev.has_scalar0 ? ev.scalar0 : 0.48f;
			HFEntityPoseParamsPod kp;
			kp.has_clock_mode = true;
			kp.anim_clock_mode = HF_CLOCK_STEPPED_12FPS;
			kp.has_split_offset = true;
			kp.split_offset = init_split * 0.88f;
			kp.has_kintsugi_glow = true;
			kp.kintsugi_glow = cfg.kintsugi_peak_glow * 0.65f;
			kp.has_kintsugi_wave_y = true;
			kp.kintsugi_wave_y = 0.15f;
			p_deform.set_entity_pose_params(eid, kp);

			ActiveTimeline tl;
			tl.kind = TL_KINTSUGI_REPAIR;
			tl.entity_id = eid;
			tl.duration = dur;
			tl.start_vals[0] = init_split;
			tl.target_vals[0] = cfg.kintsugi_peak_glow;
			tl.flag0 = false;
			impl->timelines.push_back(tl);
		} else if (cmd == "GEAR_CONTROL") {
			// Controls 1..3 concentric brass gears at full native 120fps + optional catastrophic JAM trigger!
			uint32_t g0 = ev.entity_id;
			uint32_t g1 = ev.secondary_id;
			uint32_t g2 = ev.tertiary_id;
			if (!ev.entity_ids.empty()) {
				g0 = ev.entity_ids[0];
				if (ev.entity_ids.size() > 1) g1 = ev.entity_ids[1];
				if (ev.entity_ids.size() > 2) g2 = ev.entity_ids[2];
			}

			// Find existing gear timeline for g0 or create new
			ActiveTimeline *gear_tl = nullptr;
			for (ActiveTimeline &tl : impl->timelines) {
				if (tl.alive && tl.kind == TL_GEAR_RIG && tl.entity_id == g0) {
					gear_tl = &tl;
					break;
				}
			}
			if (!gear_tl) {
				ActiveTimeline nt;
				nt.kind = TL_GEAR_RIG;
				nt.entity_id = g0;
				nt.secondary_id = g1;
				nt.tertiary_id = g2;
				nt.duration = 1e9f; // continuous until cleared
				impl->timelines.push_back(nt);
				gear_tl = &impl->timelines.back();
			} else {
				if (g1 != 0u) gear_tl->secondary_id = g1;
				if (g2 != 0u) gear_tl->tertiary_id = g2;
			}

			if (ev.has_vec3_b) {
				gear_tl->speeds[0] = ev.vec3_b[0];
				gear_tl->speeds[1] = ev.vec3_b[1];
				gear_tl->speeds[2] = ev.vec3_b[2];
			} else if (ev.has_vec3_a && !ev.bool_param0) {
				gear_tl->speeds[0] = ev.vec3_a[0];
				gear_tl->speeds[1] = ev.vec3_a[1];
				gear_tl->speeds[2] = ev.vec3_a[2];
			}

			if (ev.bool_param0) {
				// JAM TRIGGER: freeze concentric rotation, metallic hitstop shudder, steam blast & spark/glass shatter!
				gear_tl->speeds[0] = 0.0f;
				gear_tl->speeds[1] = 0.0f;
				gear_tl->speeds[2] = 0.0f;
				gear_tl->jam_timer = cfg.gear_jam_shake_sec;

				float vent_p[3] = { 0.0f, 1.0f, 0.0f };
				if (ev.has_vec3_a) {
					vent_p[0] = ev.vec3_a[0]; vent_p[1] = ev.vec3_a[1]; vent_p[2] = ev.vec3_a[2];
				} else if (g0 != 0u) {
					p_scene.get_instance_world_info(g0, nullptr, vent_p, nullptr);
				}

				p_deform.trigger_hitstop(g0, 0.08f, cfg.gear_jam_shake_amp);
				if (g1 != 0u) p_deform.trigger_hitstop(g1, 0.08f, cfg.gear_jam_shake_amp);
				if (g2 != 0u) p_deform.trigger_hitstop(g2, 0.08f, cfg.gear_jam_shake_amp);

				// High-pressure white steam vent plume!
				ActiveTimeline st;
				st.kind = TL_STEAM_BURST;
				st.duration = 2.8f;
				st.pos[0] = vent_p[0]; st.pos[1] = vent_p[1] + 0.15f; st.pos[2] = vent_p[2];
				st.radius = 2.2f;
				st.intensity = 1.45f;
				impl->timelines.push_back(st);

				// Overhead glass / brass sparks shower!
				HFDebrisSpawnRequestPod sparks;
				sparks.origin[0] = vent_p[0]; sparks.origin[1] = vent_p[1] + 0.55f; sparks.origin[2] = vent_p[2];
				sparks.dir_bias[1] = 2.2f;
				sparks.spread_radius = 0.95f;
				sparks.speed_min = 3.2f; sparks.speed_max = 7.4f;
				sparks.size_min = 0.04f; sparks.size_max = 0.09f;
				sparks.lifetime_sec = 3.2f;
				sparks.count = cfg.gear_jam_spark_count;
				sparks.style = HF_DEBRIS_SPARK_GLASS;
				sparks.mat_id = HF_AMAT_EMISSIVE_LAMP;
				sparks.seed = impl->rng_seed;
				p_deform.spawn_debris_burst(sparks);
			}
		} else if (cmd == "PLANT_BLOOM") {
			uint32_t eid = ev.entity_id;
			float target_p = ev.has_scalar0 ? std::clamp(ev.scalar0, 0.0f, 1.0f) : 1.0f;
			float dur = (ev.duration > 0.05f) ? ev.duration : cfg.plant_default_duration;

			// Optionally pop off protagonist's old hat before blooming the natural wreath!
			if (ev.secondary_id != 0u) {
				std::vector<uint32_t> old_hats = p_scene.get_children_of(ev.secondary_id, "head_socket");
				for (uint32_t oh : old_hats) {
					if (oh != eid) {
						p_deform.set_entity_hidden(oh, true);
					}
				}
			}

			remove_timelines_for(TL_PLANT_BLOOM, eid);
			float start_p = ev.has_scalar1 ? std::clamp(ev.scalar1, 0.0f, 1.0f) : (target_p > 0.5f ? 0.05f : 1.0f);
			// Immediate frame-0 visibility update
			float step0 = start_p + (target_p - start_p) * (dur <= 0.05f ? 1.0f : 0.14f);
			HFEntityPoseParamsPod pp;
			pp.has_growth_t = true;
			pp.growth_t = step0;
			pp.has_hidden = true;
			pp.hidden = (step0 < 0.01f);
			p_deform.set_entity_pose_params(eid, pp);

			if (dur > 0.05f) {
				ActiveTimeline tl;
				tl.kind = TL_PLANT_BLOOM;
				tl.entity_id = eid;
				tl.duration = dur;
				tl.start_vals[0] = start_p;
				tl.target_vals[0] = target_p;
				impl->timelines.push_back(tl);
			}
		}
	}

	// ========================================================================
	// 2. Step all active data-driven timelines!
	// ========================================================================
	for (ActiveTimeline &tl : impl->timelines) {
		if (!tl.alive) {
			continue;
		}
		tl.elapsed += dt;
		float u = (tl.duration > 1e-4f) ? std::clamp(tl.elapsed / tl.duration, 0.0f, 1.0f) : 1.0f;

		switch (tl.kind) {
			case TL_EQUIP_HAT_DROP: {
				// Elastic drop onto head_socket (y -> 0)
				float s = 1.0f - u * u * (3.0f - 2.0f * u);
				float y = tl.start_vals[0] * s;
				float lpos[3] = { 0.0f, y, 0.0f };
				float lrot[3] = { 0.0f, 0.0f, 0.0f };
				p_scene.update_instance_transform(tl.entity_id, lpos, lrot, 1.0f);
				if (u >= 1.0f) {
					// Return protagonist arms smoothly to idle
					HFEntityPoseParamsPod idle_p;
					idle_p.has_arm_pose = true;
					idle_p.arm_action_pose = HF_POSE_IDLE;
					idle_p.arm_action_phase = 0.0f;
					p_deform.set_entity_pose_params(tl.secondary_id, idle_p);
					tl.alive = false;
				}
			} break;

			case TL_DETACHED_PROP_PHYSICS: {
				// Parabolic bounce & roll to rest on plaza floor y ~= 0.14m
				tl.vel[1] -= cfg.knock_detach_gravity * dt;
				for (int i = 0; i < 3; ++i) {
					tl.pos[i] += tl.vel[i] * dt;
					tl.rot[i] += tl.spin[i] * dt;
				}
				if (tl.pos[1] < 0.16f) {
					tl.pos[1] = 0.16f;
					if (tl.vel[1] < -0.35f) {
						tl.vel[1] = -tl.vel[1] * cfg.knock_detach_bounce;
					} else {
						tl.vel[1] = 0.0f;
					}
					tl.vel[0] *= std::max(0.0f, 1.0f - dt * 4.5f);
					tl.vel[2] *= std::max(0.0f, 1.0f - dt * 4.5f);
					for (int i = 0; i < 3; ++i) tl.spin[i] *= std::max(0.0f, 1.0f - dt * 5.0f);
				}
				p_scene.update_instance_transform(tl.entity_id, tl.pos, tl.rot, 1.0f);
				float spd2 = tl.vel[0] * tl.vel[0] + tl.vel[1] * tl.vel[1] + tl.vel[2] * tl.vel[2];
				if (u >= 1.0f || (tl.pos[1] <= 0.165f && spd2 < 0.002f && tl.elapsed > 0.6f)) {
					tl.alive = false;
				}
			} break;

			case TL_WEATHER_LERP: {
				float s = u * u * (3.0f - 2.0f * u);
				HFGlobalEnvStatePod env = p_lighting.get_global_env_state();
				env.rain_intensity = tl.start_vals[0] + (tl.target_vals[0] - tl.start_vals[0]) * s;
				env.sun_intensity = tl.start_vals[1] + (tl.target_vals[1] - tl.start_vals[1]) * s;
				env.snow_intensity = tl.start_vals[2] + (tl.target_vals[2] - tl.start_vals[2]) * s;
				env.ambient_temp = tl.start_vals[3] + (tl.target_vals[3] - tl.start_vals[3]) * s;
				for (int i = 0; i < 3; ++i) env.wind[i] = tl.vel[i];
				p_lighting.set_global_env_state(env);
				if (u >= 1.0f) tl.alive = false;
			} break;

			case TL_TOD_LERP: {
				float s = u * u * (3.0f - 2.0f * u);
				HFGlobalEnvStatePod env = p_lighting.get_global_env_state();
				env.use_time_of_day = true;
				float h = tl.start_vals[0] + (tl.target_vals[0] - tl.start_vals[0]) * s;
				h = std::fmod(h, 24.0f);
				if (h < 0.0f) h += 24.0f;
				env.time_of_day_hours = h;
				p_lighting.set_global_env_state(env);
				if (u >= 1.0f) tl.alive = false;
			} break;

			case TL_HEAT_BAKE_PULSE: {
				float bake_dur = std::max(tl.start_vals[0], 0.25f);
				float bake_u = std::clamp(tl.elapsed / bake_dur, 0.0f, 1.0f);
				// Progressive voxel baking pulses across the 1.5s baking window -> crisp matte cracked crust!
				uint32_t target_step = 1u + static_cast<uint32_t>(bake_u * 4.0f);
				if (target_step > tl.step_counter && tl.step_counter < 5u) {
					tl.step_counter = target_step;
					HFVoxelBrushPod hb;
					hb.px = tl.pos[0]; hb.py = tl.pos[1]; hb.pz = tl.pos[2];
					hb.radius = tl.radius * (0.65f + 0.35f * bake_u);
					hb.smooth_k = std::max(tl.radius * 0.28f, 0.22f);
					hb.shape = HF_VBRUSH_SHAPE_NOISE_BLOB;
					hb.op = HF_VBRUSH_OP_HEAT;
					hb.strength = std::clamp((0.55f + 0.45f * bake_u) * tl.intensity, 0.2f, 1.0f);
					p_voxel_field.submit_brush(hb);
				}

				// Emit live FIRE_HEAT_VOLUME (drives Melt Ring, drying, ember glow & water-fire steam!)
				float fade = (tl.elapsed > bake_dur)
						? std::clamp(1.0f - (tl.elapsed - bake_dur) / std::max(tl.duration - bake_dur, 0.2f), 0.0f, 1.0f)
						: 1.0f;
				HFLocalEnvVolumePod fv = {};
				fv.type = HF_ENV_VOL_FIRE_HEAT;
				fv.pos[0] = tl.pos[0]; fv.pos[1] = tl.pos[1] + 0.25f; fv.pos[2] = tl.pos[2];
				fv.extents[0] = tl.radius * 1.45f;
				fv.extents[1] = tl.radius * 0.72f;
				fv.extents[2] = tl.radius * 1.45f;
				fv.param0 = tl.intensity * (0.5f + 0.65f * bake_u) * fade;
				fv.param1 = 0.75f * fade; // white steam along wet sludge boundary!
				r_bus_env_volumes.push_back(fv);

				if (u >= 1.0f) tl.alive = false;
			} break;

			case TL_STEAM_BURST: {
				float env_f = std::sin(u * kPiBus);
				HFLocalEnvVolumePod sv = {};
				sv.type = HF_ENV_VOL_FIRE_HEAT;
				sv.pos[0] = tl.pos[0]; sv.pos[1] = tl.pos[1]; sv.pos[2] = tl.pos[2];
				sv.extents[0] = tl.radius;
				sv.extents[1] = 0.15f;
				sv.extents[2] = tl.radius;
				sv.param0 = 0.12f * env_f; // mild glow, strong rising white steam plume!
				sv.param1 = tl.intensity * env_f;
				r_bus_env_volumes.push_back(sv);
				if (u >= 1.0f) tl.alive = false;
			} break;

			case TL_KINTSUGI_REPAIR: {
				// Phase 0..0.55: severed halves magnetically pull together; Phase 0.45..1.0: golden light wave sweeps up + 12fps wakeup bounce!
				float snap_u = std::clamp(u / 0.55f, 0.0f, 1.0f);
				float ease_snap = 1.0f - std::pow(1.0f - snap_u, 3.0f);
				float split = tl.start_vals[0] * (1.0f - ease_snap);
				float wave_y = -0.2f + u * 2.6f;
				float glow = 0.45f + tl.target_vals[0] * std::sin(std::clamp(u * 1.15f, 0.0f, 1.0f) * kPiBus * 0.85f);
				if (u >= 0.55f && !tl.flag0) {
					tl.flag0 = true;
					// Clumsy 12fps awakening squash-and-rise right as the two halves fuse!
					p_deform.impulse_squash(tl.entity_id, cfg.kintsugi_wakeup_squash);
				}
				HFEntityPoseParamsPod kp;
				kp.has_split_offset = true;
				kp.split_offset = split;
				kp.has_kintsugi_glow = true;
				kp.kintsugi_glow = (u >= 1.0f) ? 1.35f : glow; // Remain warmly luminous after awakening!
				kp.has_kintsugi_wave_y = true;
				kp.kintsugi_wave_y = (u >= 1.0f) ? 1.15f : wave_y;
				kp.has_breathe_amp = true;
				kp.breathe_amp = (u >= 0.55f) ? 0.032f : 0.0f;
				p_deform.set_entity_pose_params(tl.entity_id, kp);
				if (u >= 1.0f) tl.alive = false;
			} break;

			case TL_GEAR_RIG: {
				uint32_t gids[3] = { tl.entity_id, tl.secondary_id, tl.tertiary_id };
				float shake_off = 0.0f;
				if (tl.jam_timer > 0.0f) {
					tl.jam_timer = std::max(tl.jam_timer - dt, 0.0f);
					shake_off = std::sin(p_time_sec * 92.0f) * 0.055f * (tl.jam_timer / std::max(cfg.gear_jam_shake_sec, 0.05f));
				}
				for (int gi = 0; gi < 3; ++gi) {
					if (gids[gi] == 0u) continue;
					tl.angles[gi] += tl.speeds[gi] * dt;
					HFInstanceDescPod desc;
					if (p_scene.get_instance_world_info(gids[gi], &desc, nullptr, nullptr)) {
						float new_rot[3] = { desc.rot_rad[0], tl.angles[gi] + shake_off, desc.rot_rad[2] };
						p_scene.update_instance_transform(gids[gi], desc.pos, new_rot, desc.scale);
					}
				}
			} break;

			case TL_PLANT_BLOOM: {
				float s = u * u * (3.0f - 2.0f * u);
				float gt = tl.start_vals[0] + (tl.target_vals[0] - tl.start_vals[0]) * s;
				HFEntityPoseParamsPod pp;
				pp.has_growth_t = true;
				pp.growth_t = gt;
				pp.has_hidden = true;
				pp.hidden = (gt < 0.01f);
				p_deform.set_entity_pose_params(tl.entity_id, pp);
				if (u >= 1.0f) tl.alive = false;
			} break;
		}
	}

	// Compact finished timelines
	impl->timelines.erase(
			std::remove_if(impl->timelines.begin(), impl->timelines.end(),
					[](const ActiveTimeline &t) { return !t.alive; }),
			impl->timelines.end());
}

HFSemanticBusStatsPod HFSemanticBus::get_stats() const noexcept {
	std::lock_guard<std::mutex> lock(impl->mtx);
	HFSemanticBusStatsPod s;
	s.queued_events = static_cast<uint32_t>(impl->event_queue.size());
	s.active_timelines = static_cast<uint32_t>(impl->timelines.size());
	s.total_events_processed = impl->total_events_processed;
	s.last_event_frame = impl->last_event_frame;
	s.presets_revision = impl->presets_revision;
	return s;
}
