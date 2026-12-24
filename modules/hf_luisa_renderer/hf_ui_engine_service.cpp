#include "hf_ui_engine_service.h"

#ifdef HF_LUISA_RENDERER_ENABLED

#include "core/io/file_access.h"
#include "core/math/math_funcs.h"
#include "core/object/class_db.h"

#include <algorithm>
#include <cmath>
#include <sstream>

HFUiEngineService *HFUiEngineService::singleton = nullptr;

HFUiEngineService::HFUiEngineService() {
	singleton = this;
	origin_tp = std::chrono::steady_clock::now();
	trace_events.reserve(1024);

	static const char *DEFAULT_ZONE_NAMES[16] = {
		"frame_cpu_us",
		"input_aim_us",
		"sim_step_us",
		"adapter_tick_us",
		"adapter_render_us",
		"hud_overlay_us",
		"camera_render_us",
		"ui_interaction_arb_us",
		"ui_world_overlay_us",
		"ui_screen_hud_us",
		"ui_modal_sync_us",
		"ui_modal_draw_us",
		"ui_theme_cache_us",
		"ui_overlap_solve_us",
		"ui_projection_batch_us",
		"ui_custom_0_us",
	};
	for (uint32_t i = 0; i < MAX_ZONES; ++i) {
		zones[i].name = (i < 16u) ? DEFAULT_ZONE_NAMES[i] : ("ui_zone_" + std::to_string(i));
	}
}

HFUiEngineService::~HFUiEngineService() {
	if (singleton == this) {
		singleton = nullptr;
	}
}

int64_t HFUiEngineService::_now_ns() const {
	auto now = std::chrono::steady_clock::now();
	return std::chrono::duration_cast<std::chrono::nanoseconds>(now - origin_tp).count();
}

bool HFUiEngineService::is_tracy_enabled() const {
	return HF_TRACY_ACTIVE != 0;
}

void HFUiEngineService::register_zone(int p_zone_id, const String &p_name) {
	if (p_zone_id < 0 || p_zone_id >= static_cast<int>(MAX_ZONES)) {
		return;
	}
	MutexLock lock(prof_mtx);
	std::string utf8 = p_name.utf8().get_data();
	zones[static_cast<uint32_t>(p_zone_id)].name = utf8;
	named_zone_ids[utf8] = p_zone_id;
}

void HFUiEngineService::begin_zone(int p_zone_id) {
	if (p_zone_id < 0 || p_zone_id >= static_cast<int>(MAX_ZONES)) {
		return;
	}
	MutexLock lock(prof_mtx);
	ZoneRing &zr = zones[static_cast<uint32_t>(p_zone_id)];
	zr.active_start_ns = _now_ns();
	zr.active = true;
}

double HFUiEngineService::end_zone(int p_zone_id) {
	if (p_zone_id < 0 || p_zone_id >= static_cast<int>(MAX_ZONES)) {
		return 0.0;
	}
	const int64_t end_ns = _now_ns();
	MutexLock lock(prof_mtx);
	ZoneRing &zr = zones[static_cast<uint32_t>(p_zone_id)];
	if (!zr.active) {
		return 0.0;
	}
	zr.active = false;
	const double dt_us = static_cast<double>(end_ns - zr.active_start_ns) * 0.001;
	const double start_us = static_cast<double>(zr.active_start_ns) * 0.001;
	_record_zone_locked(static_cast<uint32_t>(p_zone_id), dt_us, start_us);
	return dt_us;
}

int HFUiEngineService::begin_named_zone(const String &p_name) {
	MutexLock lock(prof_mtx);
	std::string utf8 = p_name.utf8().get_data();
	int zid = -1;
	auto it = named_zone_ids.find(utf8);
	if (it != named_zone_ids.end()) {
		zid = it->second;
	} else if (next_dynamic_zone_id < static_cast<int>(MAX_ZONES)) {
		zid = next_dynamic_zone_id++;
		named_zone_ids[utf8] = zid;
		zones[static_cast<uint32_t>(zid)].name = utf8;
	}
	if (zid >= 0) {
		ZoneRing &zr = zones[static_cast<uint32_t>(zid)];
		zr.active_start_ns = _now_ns();
		zr.active = true;
	}
	return zid;
}

double HFUiEngineService::end_named_zone(const String &p_name) {
	const int64_t end_ns = _now_ns();
	MutexLock lock(prof_mtx);
	std::string utf8 = p_name.utf8().get_data();
	auto it = named_zone_ids.find(utf8);
	if (it == named_zone_ids.end()) {
		return 0.0;
	}
	const uint32_t zid = static_cast<uint32_t>(it->second);
	ZoneRing &zr = zones[zid];
	if (!zr.active) {
		return 0.0;
	}
	zr.active = false;
	const double dt_us = static_cast<double>(end_ns - zr.active_start_ns) * 0.001;
	const double start_us = static_cast<double>(zr.active_start_ns) * 0.001;
	_record_zone_locked(zid, dt_us, start_us);
	return dt_us;
}

void HFUiEngineService::record_zone_us(int p_zone_id, double p_us) {
	if (p_zone_id < 0 || p_zone_id >= static_cast<int>(MAX_ZONES)) {
		return;
	}
	const double now_us = static_cast<double>(_now_ns()) * 0.001;
	MutexLock lock(prof_mtx);
	_record_zone_locked(static_cast<uint32_t>(p_zone_id), p_us, std::max(0.0, now_us - p_us));
}

void HFUiEngineService::_record_zone_locked(uint32_t p_zone_id, double p_us, double p_start_us) {
	ZoneRing &zr = zones[p_zone_id];
	const double clamped = p_us > 0.0 ? p_us : 0.0;
	zr.samples[zr.cursor] = clamped;
	zr.cursor = (zr.cursor + 1u) % RING_CAP;
	if (zr.count < RING_CAP) {
		zr.count++;
	}
	zr.total_calls++;

	if (trace_capture_enabled) {
		if (trace_events.size() >= MAX_TRACE_EVENTS) {
			trace_events.erase(trace_events.begin(), trace_events.begin() + (MAX_TRACE_EVENTS / 4u));
		}
		trace_events.push_back(TraceEvent{ zr.name, p_start_us, clamped, p_zone_id });
	}
}

void HFUiEngineService::plot_counter(const String &p_name, double p_value) {
	HF_TRACY_ZONE_N("HFUiEngineService::plot_counter");
	MutexLock lock(prof_mtx);
	std::string utf8 = p_name.utf8().get_data();
	CounterSlot &c = counters[utf8];
	c.current = p_value;
	if (p_value > c.peak) {
		c.peak = p_value;
	}
}

void HFUiEngineService::add_counter(const String &p_name, double p_delta) {
	MutexLock lock(prof_mtx);
	std::string utf8 = p_name.utf8().get_data();
	CounterSlot &c = counters[utf8];
	c.frame_accum += p_delta;
	c.current = c.frame_accum;
	if (c.current > c.peak) {
		c.peak = c.current;
	}
}

void HFUiEngineService::mark_frame(double p_dt_sec) {
	HF_TRACY_FRAME_MARK;
	MutexLock lock(prof_mtx);
	frame_index++;
	last_frame_dt_ms = p_dt_sec * 1000.0;
	for (auto &kv : counters) {
		if (kv.second.frame_accum != 0.0) {
			kv.second.last_frame = kv.second.frame_accum;
			kv.second.frame_accum = 0.0;
		} else {
			kv.second.last_frame = kv.second.current;
		}
	}
}

void HFUiEngineService::set_trace_capture_enabled(bool p_enabled) {
	MutexLock lock(prof_mtx);
	trace_capture_enabled = p_enabled;
}

bool HFUiEngineService::is_trace_capture_enabled() const {
	MutexLock lock(prof_mtx);
	return trace_capture_enabled;
}

void HFUiEngineService::clear_trace_events() {
	MutexLock lock(prof_mtx);
	trace_events.clear();
}

bool HFUiEngineService::export_chrome_trace_json(const String &p_abs_path) const {
	std::vector<TraceEvent> snap;
	{
		MutexLock lock(prof_mtx);
		snap = trace_events;
	}

	Ref<FileAccess> f = FileAccess::open(p_abs_path, FileAccess::WRITE);
	if (f.is_null()) {
		return false;
	}

	std::ostringstream oss;
	oss << "{\"traceEvents\":[";
	for (size_t i = 0; i < snap.size(); ++i) {
		const TraceEvent &ev = snap[i];
		if (i > 0) {
			oss << ",";
		}
		oss << "{\"name\":\"" << ev.name << "\",\"cat\":\"hf_ui_perf\",\"ph\":\"X\",\"pid\":1,\"tid\":1,"
			<< "\"ts\":" << ev.ts_us << ",\"dur\":" << ev.dur_us << "}";
	}
	oss << "],\"displayTimeUnit\":\"ms\"}\n";
	const std::string out = oss.str();
	f->store_string(String::utf8(out.c_str(), static_cast<int>(out.size())));
	f->close();
	return true;
}

Dictionary HFUiEngineService::_build_zone_stats_locked(uint32_t p_zone_id) const {
	const ZoneRing &zr = zones[p_zone_id];
	Dictionary d;
	d["name"] = String::utf8(zr.name.c_str());
	d["count"] = static_cast<int>(zr.count);
	d["total_calls"] = static_cast<int64_t>(zr.total_calls);
	if (zr.count == 0u) {
		d["avg"] = 0.0;
		d["p50"] = 0.0;
		d["p95"] = 0.0;
		d["p99"] = 0.0;
		d["max"] = 0.0;
		return d;
	}
	std::array<double, RING_CAP> sorted{};
	double sum = 0.0;
	for (uint32_t i = 0; i < zr.count; ++i) {
		const double v = zr.samples[i];
		sorted[i] = v;
		sum += v;
	}
	std::sort(sorted.begin(), sorted.begin() + zr.count);
	const uint32_t n = zr.count;
	const uint32_t idx50 = n / 2u;
	const uint32_t idx95 = std::min(n - 1u, static_cast<uint32_t>(static_cast<double>(n - 1u) * 0.95));
	const uint32_t idx99 = std::min(n - 1u, static_cast<uint32_t>(static_cast<double>(n - 1u) * 0.99));
	d["avg"] = std::round((sum / static_cast<double>(n)) * 10.0) * 0.1;
	d["p50"] = std::round(sorted[idx50] * 10.0) * 0.1;
	d["p95"] = std::round(sorted[idx95] * 10.0) * 0.1;
	d["p99"] = std::round(sorted[idx99] * 10.0) * 0.1;
	d["max"] = std::round(sorted[n - 1u] * 10.0) * 0.1;
	return d;
}

Dictionary HFUiEngineService::get_zone_stats(int p_zone_id) const {
	if (p_zone_id < 0 || p_zone_id >= static_cast<int>(MAX_ZONES)) {
		return Dictionary();
	}
	MutexLock lock(prof_mtx);
	return _build_zone_stats_locked(static_cast<uint32_t>(p_zone_id));
}

Dictionary HFUiEngineService::get_all_profile_stats() const {
	MutexLock lock(prof_mtx);
	Dictionary out;
	out["tracy_enabled"] = (HF_TRACY_ACTIVE != 0);
	out["frame_index"] = static_cast<int64_t>(frame_index);
	out["last_frame_dt_ms"] = std::round(last_frame_dt_ms * 100.0) * 0.01;
	out["trace_event_count"] = static_cast<int>(trace_events.size());

	Dictionary zdict;
	for (uint32_t i = 0; i < MAX_ZONES; ++i) {
		if (zones[i].count > 0u || i < 12u) {
			zdict[String::utf8(zones[i].name.c_str())] = _build_zone_stats_locked(i);
		}
	}
	out["zones_us"] = zdict;

	Dictionary cdict;
	for (const auto &kv : counters) {
		Dictionary cd;
		cd["current"] = kv.second.current;
		cd["last_frame"] = kv.second.last_frame;
		cd["peak"] = kv.second.peak;
		cdict[String::utf8(kv.first.c_str())] = cd;
	}
	out["counters"] = cdict;
	return out;
}

void HFUiEngineService::reset_profiler() {
	MutexLock lock(prof_mtx);
	for (uint32_t i = 0; i < MAX_ZONES; ++i) {
		zones[i].samples.fill(0.0);
		zones[i].cursor = 0u;
		zones[i].count = 0u;
		zones[i].total_calls = 0u;
		zones[i].active = false;
	}
	counters.clear();
	trace_events.clear();
	frame_index = 0u;
	origin_tp = std::chrono::steady_clock::now();
}

// ---------------------------------------------------------------------------
// Generic C++ UI & Spatial Math Primitives
// ---------------------------------------------------------------------------

PackedVector2Array HFUiEngineService::project_world_points_batch(
		const PackedVector3Array &p_world_pts,
		const Vector3 &p_cam_ro,
		const Vector3 &p_cam_uu,
		const Vector3 &p_cam_vv,
		const Vector3 &p_cam_ww,
		float p_focal,
		const Vector2 &p_screen_size) const {
	HF_TRACY_ZONE_N("HFUiEngineService::project_world_points_batch");
	const int n = p_world_pts.size();
	PackedVector2Array out;
	if (n <= 0) {
		return out;
	}
	out.resize(n);
	Vector2 *dst = out.ptrw();
	const Vector3 *src = p_world_pts.ptr();

	const float sw = p_screen_size.x > 1.0f ? p_screen_size.x : 1920.0f;
	const float sh = p_screen_size.y > 1.0f ? p_screen_size.y : 1080.0f;
	const float inv_aspect = sh / sw;
	const float half_w = sw * 0.5f;
	const float half_h = sh * 0.5f;

	for (int i = 0; i < n; ++i) {
		const Vector3 rel = src[i] - p_cam_ro;
		const float rz = rel.dot(p_cam_ww);
		if (rz <= 0.1f) {
			dst[i] = Vector2(-1e9f, -1e9f);
			continue;
		}
		const float inv = p_focal / rz;
		const float sx = (rel.dot(p_cam_uu) * inv * inv_aspect + 1.0f) * half_w;
		const float sy = (1.0f - rel.dot(p_cam_vv) * inv) * half_h;
		dst[i] = Vector2(sx, sy);
	}
	return out;
}

PackedVector2Array HFUiEngineService::resolve_rect_overlaps_2d(
		const PackedVector2Array &p_centers,
		const PackedVector2Array &p_sizes,
		const Rect2 &p_viewport_bounds,
		float p_padding,
		int p_iterations) const {
	HF_TRACY_ZONE_N("HFUiEngineService::resolve_rect_overlaps_2d");
	const int n = p_centers.size();
	if (n <= 0 || p_sizes.size() != n) {
		return p_centers;
	}
	PackedVector2Array out = p_centers;
	Vector2 *pos = out.ptrw();
	const Vector2 *sz = p_sizes.ptr();
	const float pad = p_padding > 0.0f ? p_padding : 0.0f;
	const int iters = std::clamp(p_iterations, 1, 12);
	const bool clamp_bounds = (p_viewport_bounds.size.x > 1.0f && p_viewport_bounds.size.y > 1.0f);

	for (int it = 0; it < iters; ++it) {
		for (int i = 0; i < n; ++i) {
			for (int j = i + 1; j < n; ++j) {
				const float min_dx = (sz[i].x + sz[j].x) * 0.5f + pad;
				const float min_dy = (sz[i].y + sz[j].y) * 0.5f + pad;
				const float dx = pos[j].x - pos[i].x;
				const float dy = pos[j].y - pos[i].y;
				const float ox = min_dx - std::abs(dx);
				const float oy = min_dy - std::abs(dy);
				if (ox > 0.0f && oy > 0.0f) {
					// Prefer vertical stacking push for readability unless horizontal separation is much smaller
					if (oy <= ox * 1.35f) {
						const float push_y = oy * 0.52f;
						if (dy >= 0.0f) {
							pos[i].y -= push_y;
							pos[j].y += push_y;
						} else {
							pos[i].y += push_y;
							pos[j].y -= push_y;
						}
					} else {
						const float push_x = ox * 0.52f;
						if (dx >= 0.0f) {
							pos[i].x -= push_x;
							pos[j].x += push_x;
						} else {
							pos[i].x += push_x;
							pos[j].x -= push_x;
						}
					}
				}
			}
		}
		if (clamp_bounds) {
			const float bx0 = p_viewport_bounds.position.x;
			const float by0 = p_viewport_bounds.position.y;
			const float bx1 = bx0 + p_viewport_bounds.size.x;
			const float by1 = by0 + p_viewport_bounds.size.y;
			for (int i = 0; i < n; ++i) {
				const float hw = sz[i].x * 0.5f;
				const float hh = sz[i].y * 0.5f;
				pos[i].x = std::clamp(pos[i].x, bx0 + hw, std::max(bx0 + hw, bx1 - hw));
				pos[i].y = std::clamp(pos[i].y, by0 + hh, std::max(by0 + hh, by1 - hh));
			}
		}
	}
	return out;
}

Dictionary HFUiEngineService::arbitrate_focus_2d(
		const Vector2 &p_origin_xz,
		const Vector2 &p_facing_xz,
		const Vector2 &p_hover_xz,
		bool p_use_hover,
		const PackedVector2Array &p_cand_pos_xz,
		const PackedFloat32Array &p_cand_radii,
		const PackedFloat32Array &p_cand_priorities,
		const PackedInt32Array &p_cand_enabled) const {
	HF_TRACY_ZONE_N("HFUiEngineService::arbitrate_focus_2d");
	Dictionary res;
	res["index"] = -1;
	res["score"] = 1e9;
	res["dist"] = 1e9;

	const int n = p_cand_pos_xz.size();
	if (n <= 0 || p_cand_radii.size() != n || p_cand_priorities.size() != n || p_cand_enabled.size() != n) {
		return res;
	}

	Vector2 fwd = p_facing_xz;
	const float flen = fwd.length();
	if (flen > 1e-5f) {
		fwd /= flen;
	} else {
		fwd = Vector2(0.0f, -1.0f);
	}

	const Vector2 *cpos = p_cand_pos_xz.ptr();
	const float *crad = p_cand_radii.ptr();
	const float *cpri = p_cand_priorities.ptr();
	const int32_t *cena = p_cand_enabled.ptr();

	int best_idx = -1;
	float best_score = 1e9f;
	float best_dist = 1e9f;

	for (int i = 0; i < n; ++i) {
		if (cena[i] == 0) {
			continue;
		}
		const float rad = crad[i] > 0.05f ? crad[i] : 2.2f;
		const Vector2 delta = cpos[i] - p_origin_xz;
		const float dist = delta.length();
		if (dist > rad) {
			continue;
		}
		float facing_dot = 1.0f;
		if (dist > 1e-4f) {
			facing_dot = std::clamp((delta / dist).dot(fwd), -1.0f, 1.0f);
		}
		float hover_bonus = 0.0f;
		if (p_use_hover) {
			const float hd = (cpos[i] - p_hover_xz).length();
			if (hd <= std::max(rad * 0.65f, 1.15f)) {
				hover_bonus = 0.30f;
			}
		}
		const float score = (dist / rad) * 0.65f + (1.0f - facing_dot) * 0.25f - hover_bonus - cpri[i] * 0.10f;
		if (score < best_score) {
			best_score = score;
			best_idx = i;
			best_dist = dist;
		}
	}

	res["index"] = best_idx;
	res["score"] = best_score;
	res["dist"] = best_dist;
	return res;
}

void HFUiEngineService::_bind_methods() {
	ClassDB::bind_method(D_METHOD("is_tracy_enabled"), &HFUiEngineService::is_tracy_enabled);
	ClassDB::bind_method(D_METHOD("register_zone", "zone_id", "name"), &HFUiEngineService::register_zone);
	ClassDB::bind_method(D_METHOD("begin_zone", "zone_id"), &HFUiEngineService::begin_zone);
	ClassDB::bind_method(D_METHOD("end_zone", "zone_id"), &HFUiEngineService::end_zone);
	ClassDB::bind_method(D_METHOD("begin_named_zone", "name"), &HFUiEngineService::begin_named_zone);
	ClassDB::bind_method(D_METHOD("end_named_zone", "name"), &HFUiEngineService::end_named_zone);
	ClassDB::bind_method(D_METHOD("record_zone_us", "zone_id", "us"), &HFUiEngineService::record_zone_us);

	ClassDB::bind_method(D_METHOD("plot_counter", "name", "value"), &HFUiEngineService::plot_counter);
	ClassDB::bind_method(D_METHOD("add_counter", "name", "delta"), &HFUiEngineService::add_counter);
	ClassDB::bind_method(D_METHOD("mark_frame", "dt_sec"), &HFUiEngineService::mark_frame);

	ClassDB::bind_method(D_METHOD("set_trace_capture_enabled", "enabled"), &HFUiEngineService::set_trace_capture_enabled);
	ClassDB::bind_method(D_METHOD("is_trace_capture_enabled"), &HFUiEngineService::is_trace_capture_enabled);
	ClassDB::bind_method(D_METHOD("clear_trace_events"), &HFUiEngineService::clear_trace_events);
	ClassDB::bind_method(D_METHOD("export_chrome_trace_json", "abs_path"), &HFUiEngineService::export_chrome_trace_json);

	ClassDB::bind_method(D_METHOD("get_zone_stats", "zone_id"), &HFUiEngineService::get_zone_stats);
	ClassDB::bind_method(D_METHOD("get_all_profile_stats"), &HFUiEngineService::get_all_profile_stats);
	ClassDB::bind_method(D_METHOD("reset_profiler"), &HFUiEngineService::reset_profiler);

	ClassDB::bind_method(
			D_METHOD("project_world_points_batch", "world_pts", "cam_ro", "cam_uu", "cam_vv", "cam_ww", "focal", "screen_size"),
			&HFUiEngineService::project_world_points_batch);
	ClassDB::bind_method(
			D_METHOD("resolve_rect_overlaps_2d", "centers", "sizes", "viewport_bounds", "padding", "iterations"),
			&HFUiEngineService::resolve_rect_overlaps_2d, DEFVAL(6.0f), DEFVAL(4));
	ClassDB::bind_method(
			D_METHOD("arbitrate_focus_2d", "origin_xz", "facing_xz", "hover_xz", "use_hover", "cand_pos_xz", "cand_radii", "cand_priorities", "cand_enabled"),
			&HFUiEngineService::arbitrate_focus_2d);
}

#endif // HF_LUISA_RENDERER_ENABLED
