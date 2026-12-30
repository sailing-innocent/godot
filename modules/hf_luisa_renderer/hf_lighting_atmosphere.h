#pragma once

#include "hf_lookdev_types.h"
#include "hf_voxel_types.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace luisa::compute {
class CommandList;
class Device;
class Stream;
template <typename T>
class Buffer;
template <typename T>
class Image;
template <typename T>
class Volume;
} // namespace luisa::compute

namespace hf {
struct HFWorldGpuView;
struct HFSceneGpuView;
struct HFDeformGpuView;
} // namespace hf

struct HFSpike2Uniforms;
struct HFGpuEnvVolume;
struct HFGpuEnvLightingUniforms;
struct HFGpuPhaseTreeUniforms;

// Render Spike 4 · Lighting, Half-Res Soft Shadow + Cone AO, 9-Material Deferred PBR,
// Unified Weather/Day-Night/Water-Fire Env Modifiers, Transparent Glass/Water & 6-Preset Atmosphere.
//
// Deliberately includes ZERO Godot headers and ZERO LuisaCompute DSL headers.
class HFLightingAtmosphere {
	struct Impl;
	std::unique_ptr<Impl> impl;

public:
	HFLightingAtmosphere();
	~HFLightingAtmosphere();

	HFLightingAtmosphere(const HFLightingAtmosphere &) = delete;
	HFLightingAtmosphere &operator=(const HFLightingAtmosphere &) = delete;

	bool initialize(luisa::compute::Device &p_device, double *r_compile_ms = nullptr);
	bool ensure_screen_targets(luisa::compute::Device &p_device, uint32_t p_width, uint32_t p_height);
	void release() noexcept;
	bool is_ready() const noexcept;

	// ---- Host Configuration API (thread-safe via internal mutex) ----
	void set_material_desc(uint32_t p_mat_id, const hf::HFMaterialDescPod &p_desc);
	void reset_materials();
	void set_craft_tint(uint32_t p_tint_id, const hf::HFCraftTintDescPod &p_desc);
	void reset_craft_tints();
	void set_vfx_arcs(const std::vector<hf::HFVfxArcPod> &p_arcs);
	void clear_vfx_arcs();
	void set_lights(const std::vector<hf::HFLightDescPod> &p_lights);
	void set_env_volumes(const std::vector<hf::HFLocalEnvVolumePod> &p_volumes);
	void set_auto_env_volumes(const std::vector<hf::HFLocalEnvVolumePod> &p_auto_volumes);
	bool has_fire_volume_near(float p_x, float p_y, float p_z, float p_radius) const;
	void set_global_env_state(const hf::HFGlobalEnvStatePod &p_env);
	void set_atmosphere_preset(uint32_t p_preset_id, float p_blend_sec = 0.0f);
	void set_atmosphere_params(const hf::HFAtmosphereParamsPod &p_atmo);
	void set_lookdev_overrides(const hf::HFLookDevOverridePod &p_ld);
	void set_weather_rt_texture(
			luisa::compute::Device &p_device,
			luisa::compute::Stream &p_stream,
			const std::vector<uint8_t> &p_rgba8,
			uint32_t p_w,
			uint32_t p_h,
			const hf::HFWeatherRtParamsPod &p_params);
	void clear_weather_rt_texture();
	void set_ceramic_ibl_textures(
			luisa::compute::Device &p_device,
			luisa::compute::Stream &p_stream,
			const std::vector<uint8_t> &p_env_rgba8, uint32_t p_env_w, uint32_t p_env_h,
			const std::vector<uint8_t> &p_brdf_rgba8, uint32_t p_brdf_w, uint32_t p_brdf_h,
			const std::vector<uint8_t> &p_aob_rgba8, uint32_t p_aob_w, uint32_t p_aob_h,
			const hf::HFCeramicIblParamsPod &p_params);
	void clear_ceramic_ibl_textures();

	// Query active post-process defaults blended alongside atmosphere presets
	hf::HFAtmosphereParamsPod get_resolved_atmosphere(float p_time_sec, uint32_t p_scene_variant, float *r_night_exposure = nullptr, hf::HFPostParamsPod *r_preset_post = nullptr);
	hf::HFGlobalEnvStatePod get_global_env_state() const;

	// ---- GPU Pass Recording (all into the caller's single CommandList!) ----

	// Pass 0.5B: Sync material/light/volume SSBOs and cull up to 64 local lights into 16x16 screen tiles.
	void sync_and_record_light_cull(
			luisa::compute::CommandList &p_cmd_list,
			const HFSpike2Uniforms &p_u,
			uint32_t p_width,
			uint32_t p_height,
			float p_time_sec,
			uint32_t p_scene_variant);

	// Pass 2A: Half-resolution (W/2 x H/2) Multi-Cascade + Tiled Dynamic Soft Shadow + 2-Scale 5-Step Cone AO.
	void record_pass2a_half_shadow_ao(
			luisa::compute::CommandList &p_cmd_list,
			const hf::HFWorldGpuView &p_wv,
			const hf::HFSceneGpuView &p_sv,
			luisa::compute::Image<float> &p_gbuf0_depth,
			luisa::compute::Image<float> &p_gbuf1_normal_curv,
			luisa::compute::Image<uint32_t> &p_gbuf2_mat_id,
			const HFSpike2Uniforms &p_u,
			const HFGpuPhaseTreeUniforms &p_ptu,
			uint32_t p_width,
			uint32_t p_height);

	// Pass 2B: Full-resolution 3x3 Joint Bilateral Upsample + 9-Material PBR + Unified Env Modifier + Tiled Lights -> out_lit_hdr.
	void record_pass2b_deferred_pbr(
			luisa::compute::CommandList &p_cmd_list,
			const hf::HFWorldGpuView &p_wv,
			const hf::HFSceneGpuView &p_sv,
			const hf::HFDeformGpuView &p_dv,
			luisa::compute::Image<float> &p_gbuf0_depth,
			luisa::compute::Image<uint32_t> &p_gbuf0_entity,
			luisa::compute::Image<float> &p_gbuf1_normal_curv,
			luisa::compute::Image<float> &p_gbuf2_local_pos,
			luisa::compute::Image<uint32_t> &p_gbuf2_mat_id,
			luisa::compute::Image<float> &p_gbuf3a,
			luisa::compute::Image<float> &p_gbuf3b,
			luisa::compute::Image<float> &p_gbuf_surf_uv,
			luisa::compute::Image<float> &p_out_lit_hdr,
			const HFSpike2Uniforms &p_u,
			uint32_t p_width,
			uint32_t p_height);

	// Pass 2C: Quarter-res Volumetrics + Full-res Transparent Glass/Water + PhaseTree Overlay + 24h Sky/Starsea/Fog/Rain/Snow -> out_lit_atmo.
	void record_pass2c_transparent_and_atmo(
			luisa::compute::CommandList &p_cmd_list,
			const hf::HFWorldGpuView &p_wv,
			luisa::compute::Image<float> &p_gbuf0_depth,
			luisa::compute::Image<float> &p_gbuf1_normal_curv,
			luisa::compute::Image<uint32_t> &p_gbuf2_mat_id,
			luisa::compute::Image<float> &p_gbuf3a,
			luisa::compute::Image<float> &p_gbuf3b,
			luisa::compute::Image<float> &p_gbuf_pt_overlay,
			luisa::compute::Image<float> &p_in_lit_hdr,
			luisa::compute::Image<float> &p_out_lit_atmo,
			const HFSpike2Uniforms &p_u,
			const HFGpuPhaseTreeUniforms &p_ptu,
			uint32_t p_width,
			uint32_t p_height);

	// Diagnostic 1-pixel readback of G-Buffer + resolved env modifier + output RGB (for Spike 4/5 automated gates).
	hf::HFSurfaceSamplePod sample_surface_uv(
			luisa::compute::Stream &p_stream,
			const hf::HFSceneGpuView &p_sv,
			const hf::HFDeformGpuView &p_dv,
			luisa::compute::Image<float> &p_gbuf0_depth,
			luisa::compute::Image<uint32_t> &p_gbuf0_entity,
			luisa::compute::Image<float> &p_gbuf1_normal_curv,
			luisa::compute::Image<float> &p_gbuf2_local_pos,
			luisa::compute::Image<uint32_t> &p_gbuf2_mat_id,
			luisa::compute::Image<float> &p_gbuf3a,
			luisa::compute::Image<float> &p_gbuf3b,
			luisa::compute::Image<float> &p_final_output,
			float p_u,
			float p_v,
			const HFSpike2Uniforms &p_uni);

	luisa::compute::Buffer<HFGpuEnvVolume> *get_env_vols_buffer() noexcept;
	const HFGpuEnvLightingUniforms &get_cached_env_uniforms() const noexcept;
	luisa::compute::Image<float> *get_half_shadow_ao_image() noexcept;
	uint64_t get_half_shadow_ao_handle() const noexcept;
	uint32_t get_vram_mb() const noexcept;
	double get_compile_ms() const noexcept;
};
