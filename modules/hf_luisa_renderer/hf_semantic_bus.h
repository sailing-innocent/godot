#pragma once

#include "hf_deformation_types.h"
#include "hf_lookdev_types.h"
#include "hf_voxel_types.h"

#include <cstdint>
#include <memory>
#include <vector>

class HFSceneManager;
class HFDeformationSystem;
class HFSparseVoxelField;
class HFLightingAtmosphere;

// Render Spike 5 · Unified Data-Driven Semantic Action & Skill Event Bus (HFSemanticBus).
//
// Translates high-level gameplay/art semantic commands (EQUIP_HAT, KNOCK_HAT,
// APPLY_WEATHER_IMPULSE, TIME_OF_DAY_TRANSITION, WATER_SOAK_SPLASH, HEAT_BAKE_PULSE,
// SHATTER_CRUST_OR_SHELL, PAINT_SPLAT, KINTSUGI_REPAIR, GEAR_CONTROL, PLANT_BLOOM)
// into coordinated multi-track visual feedback timelines (<= 1 frame latency) with
// ZERO gameplay rules hardcoded in C++. All curves/timings are data-driven via
// load_presets() from GDScript JSON config.
//
// Deliberately includes ZERO Godot and ZERO LuisaCompute DSL headers.
class HFSemanticBus {
	struct Impl;
	std::unique_ptr<Impl> impl;

public:
	HFSemanticBus();
	~HFSemanticBus();

	HFSemanticBus(const HFSemanticBus &) = delete;
	HFSemanticBus &operator=(const HFSemanticBus &) = delete;

	// Load / hot-reload data-driven semantic preset curves from GDScript JSON
	void set_presets(const hf::HFSemanticPresetConfigPod &p_cfg);
	hf::HFSemanticPresetConfigPod get_presets() const;

	// Enqueue a semantic event from GDScript (processed on the very next frame -> <= 1 frame latency!)
	void emit_event(const hf::HFSemanticEventPod &p_event);

	// Clear all active timelines, temporary heat/steam volumes, and detached physics props
	void clear_all();

	// Advance event queue & active timelines immediately before Pass 0 / Pass 0B!
	// Emits dynamic temporary EnvVolumes (heat pulses, steam bursts) into r_bus_env_volumes.
	void step_frame(
			float p_dt,
			float p_time_sec,
			uint64_t p_frame_index,
			HFSceneManager &p_scene,
			HFDeformationSystem &p_deform,
			HFSparseVoxelField &p_voxel_field,
			HFLightingAtmosphere &p_lighting,
			std::vector<hf::HFLocalEnvVolumePod> &r_bus_env_volumes);

	hf::HFSemanticBusStatsPod get_stats() const noexcept;
};
