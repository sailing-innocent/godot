#pragma once

#include "hf_deformation_types.h"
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
class Image;
} // namespace luisa::compute

struct HFSpike2Uniforms;

// Render Spike 4 · Cinematic Post-Processing Stack & Diagnostic Histogram Analyzer.
//   - 5-Level Energy-Conserving Karis-Weighted Bloom Pyramid (1/2..1/32)
//   - Depth-Aware Tilt-Shift Diorama Depth of Field
//   - AgX Soft-Shoulder Tone Mapping + Act Lift-Gamma-Gain Grading + Vignette
//   - Full Backward-Compatible Debug Views (0..12)
//   - GPU ROI Histogram & Entity Contrast Analyzer (for Spike 4 Automated Gates)
//
// Deliberately includes ZERO Godot headers and ZERO LuisaCompute DSL headers.
class HFPostProcess {
	struct Impl;
	std::unique_ptr<Impl> impl;

public:
	HFPostProcess();
	~HFPostProcess();

	HFPostProcess(const HFPostProcess &) = delete;
	HFPostProcess &operator=(const HFPostProcess &) = delete;

	bool initialize(luisa::compute::Device &p_device, double *r_compile_ms = nullptr);
	bool ensure_screen_targets(luisa::compute::Device &p_device, uint32_t p_width, uint32_t p_height);
	void release() noexcept;
	bool is_ready() const noexcept;

	// Host post-process configuration (if custom_override is set, overrides preset post defaults)
	void set_post_params(const hf::HFPostParamsPod &p_params, bool p_override_preset = true);
	void clear_post_override();
	hf::HFPostParamsPod get_post_params() const;

	// Record Bloom Pyramid + Tilt-Shift DoF + AgX Grading + Debug Overlay into caller's CommandList.
	void record_pass3_post_and_present(
			luisa::compute::CommandList &p_cmd_list,
			luisa::compute::Image<float> &p_in_lit_atmo,
			luisa::compute::Image<float> &p_gbuf0_depth,
			luisa::compute::Image<uint32_t> &p_gbuf0_entity,
			luisa::compute::Image<float> &p_gbuf1_normal_curv,
			luisa::compute::Image<float> &p_gbuf2_local_pos,
			luisa::compute::Image<uint32_t> &p_gbuf2_mat_id,
			luisa::compute::Image<float> &p_gbuf3a,
			luisa::compute::Image<float> &p_gbuf3b,
			luisa::compute::Image<float> &p_output,
			const HFSpike2Uniforms &p_u,
			const hf::HFPostParamsPod &p_preset_post,
			float p_night_exposure_mul,
			uint32_t p_width,
			uint32_t p_height);

	// Automated GPU Histogram, Clipping, ROI Peak Luma & Entity Contrast Analyzer
	hf::HFHistogramReportPod analyze_histogram(
			luisa::compute::Stream &p_stream,
			luisa::compute::Image<float> &p_output,
			luisa::compute::Image<uint32_t> &p_gbuf0_entity,
			float p_u0,
			float p_v0,
			float p_u1,
			float p_v1,
			uint32_t p_target_entity_id = 0u);

	// Spike 5 Automated 60fps Frame-to-Frame ROI Diff Analyzer (12fps Clay vs 120fps Gear/Rain Verification)
	std::vector<hf::HFRoiDiffResultPod> measure_roi_frame_diff(
			luisa::compute::Device &p_device,
			luisa::compute::Stream &p_stream,
			luisa::compute::Image<float> &p_output,
			luisa::compute::Image<uint32_t> &p_gbuf0_entity,
			const std::vector<hf::HFRoiDiffBoxPod> &p_boxes,
			const std::vector<uint32_t> &p_entity_filters,
			bool p_reset_reference);

	uint32_t get_vram_mb() const noexcept;
	double get_compile_ms() const noexcept;
};
