#pragma once

#ifdef HF_LUISA_RENDERER_ENABLED

#include "hf_perf_trace.h"

#include "core/math/rect2.h"
#include "core/math/vector2.h"
#include "core/math/vector3.h"
#include "core/object/object.h"
#include "core/os/mutex.h"
#include "core/variant/dictionary.h"
#include "core/variant/typed_array.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

// Generic, 100% gameplay-agnostic C++ UI & Profiling Engine Service.
//
// Responsibilities:
//   1. Day-1 zero-allocation ring-buffer CPU zone profiler with Tracy-ready macros
//      and Chrome Trace / Perfetto JSON export (usable across GDScript UI & C++ passes).
//   2. Per-frame UI telemetry counters (redraws, layout rebuilds, projected points,
//      active panel count, modal depth, draw-call estimates).
//   3. Hot-path UI math helpers accelerated in C++:
//      - project_world_points_batch() : single-call 3D->2D camera projection
//      - resolve_rect_overlaps_2d()   : iterative anti-overlap solver for world UI bubbles/labels
//      - arbitrate_focus_2d()         : deterministic spatial focus scorer
class HFUiEngineService : public Object {
	GDCLASS(HFUiEngineService, Object)

public:
	static constexpr uint32_t MAX_ZONES = 32u;
	static constexpr uint32_t RING_CAP = 180u;
	static constexpr size_t MAX_TRACE_EVENTS = 8192u;

private:
	struct ZoneRing {
		std::string name;
		std::array<double, RING_CAP> samples{};
		uint32_t cursor = 0u;
		uint32_t count = 0u;
		uint64_t total_calls = 0u;
		int64_t active_start_ns = 0;
		bool active = false;
	};

	struct TraceEvent {
		std::string name;
		double ts_us = 0.0;
		double dur_us = 0.0;
		uint32_t zone_id = 0u;
	};

	struct CounterSlot {
		double current = 0.0;
		double frame_accum = 0.0;
		double last_frame = 0.0;
		double peak = 0.0;
	};

	static HFUiEngineService *singleton;

	mutable Mutex prof_mtx;
	std::array<ZoneRing, MAX_ZONES> zones;
	std::unordered_map<std::string, int> named_zone_ids;
	int next_dynamic_zone_id = 16;

	std::unordered_map<std::string, CounterSlot> counters;
	std::vector<TraceEvent> trace_events;
	bool trace_capture_enabled = false;

	std::chrono::steady_clock::time_point origin_tp;
	uint64_t frame_index = 0u;
	double last_frame_dt_ms = 0.0;

	int64_t _now_ns() const;
	void _record_zone_locked(uint32_t p_zone_id, double p_us, double p_start_us);
	Dictionary _build_zone_stats_locked(uint32_t p_zone_id) const;

protected:
	static void _bind_methods();

public:
	static HFUiEngineService *get_singleton() { return singleton; }

	HFUiEngineService();
	~HFUiEngineService();

	// --- Profiling & Tracy Bridge API ---
	bool is_tracy_enabled() const;
	void register_zone(int p_zone_id, const String &p_name);
	void begin_zone(int p_zone_id);
	double end_zone(int p_zone_id);
	int begin_named_zone(const String &p_name);
	double end_named_zone(const String &p_name);
	void record_zone_us(int p_zone_id, double p_us);

	void plot_counter(const String &p_name, double p_value);
	void add_counter(const String &p_name, double p_delta);
	void mark_frame(double p_dt_sec);

	void set_trace_capture_enabled(bool p_enabled);
	bool is_trace_capture_enabled() const;
	void clear_trace_events();
	bool export_chrome_trace_json(const String &p_abs_path) const;

	Dictionary get_zone_stats(int p_zone_id) const;
	Dictionary get_all_profile_stats() const;
	void reset_profiler();

	// --- Generic C++ UI & Spatial Math Primitives ---
	PackedVector2Array project_world_points_batch(
			const PackedVector3Array &p_world_pts,
			const Vector3 &p_cam_ro,
			const Vector3 &p_cam_uu,
			const Vector3 &p_cam_vv,
			const Vector3 &p_cam_ww,
			float p_focal,
			const Vector2 &p_screen_size) const;

	PackedVector2Array resolve_rect_overlaps_2d(
			const PackedVector2Array &p_centers,
			const PackedVector2Array &p_sizes,
			const Rect2 &p_viewport_bounds,
			float p_padding = 6.0f,
			int p_iterations = 4) const;

	Dictionary arbitrate_focus_2d(
			const Vector2 &p_origin_xz,
			const Vector2 &p_facing_xz,
			const Vector2 &p_hover_xz,
			bool p_use_hover,
			const PackedVector2Array &p_cand_pos_xz,
			const PackedFloat32Array &p_cand_radii,
			const PackedFloat32Array &p_cand_priorities,
			const PackedInt32Array &p_cand_enabled) const;
};

#endif // HF_LUISA_RENDERER_ENABLED
