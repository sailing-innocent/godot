#pragma once

#include <cstdint>
#include <memory>

namespace luisa::compute {
class Device;
class Stream;
template <typename T>
class Image;
} // namespace luisa::compute

// Pure POD parameters passed from Godot/GDScript into the LuisaCompute whitebox SDF kernel.
struct HFWhiteboxParams {
	float time_sec = 0.0f;
	float camera_yaw = 0.55f;
	float camera_pitch_deg = 55.0f;
	float camera_dist = 4.6f;
	float wetness = 0.25f;
	float hat_tilt_deg = 12.0f;
	float stop_motion_12fps = 0.0f;
	float show_normals = 0.0f;
};

// Pure LuisaCompute C++ Embedded DSL / Strict-XIR whitebox SDF rendering pipeline.
// Deliberately includes ZERO Godot headers to prevent macro/type collisions with <luisa/dsl/sugar.h>.
class HFWhiteboxSDFPipeline {
	struct Impl;
	std::unique_ptr<Impl> impl;

public:
	HFWhiteboxSDFPipeline();
	~HFWhiteboxSDFPipeline();

	HFWhiteboxSDFPipeline(const HFWhiteboxSDFPipeline &) = delete;
	HFWhiteboxSDFPipeline &operator=(const HFWhiteboxSDFPipeline &) = delete;

	// Compile the Strict-XIR -> native SPIR-V whitebox SDF raymarching shader.
	// Returns compile duration in milliseconds via r_compile_ms (if non-null).
	bool compile(luisa::compute::Device &p_device, double *r_compile_ms = nullptr);

	// Dispatch the whitebox SDF kernel into p_output (PixelStorage::BYTE4 / R8G8B8A8_UNORM).
	// When p_synchronize is false, submits asynchronously via commit() on the shared VkQueue
	// (no CPU stall); when true, waits via synchronize().
	void dispatch(
			luisa::compute::Stream &p_stream,
			luisa::compute::Image<float> &p_output,
			uint32_t p_width,
			uint32_t p_height,
			const HFWhiteboxParams &p_params,
			bool p_synchronize = false);

	bool is_compiled() const noexcept;
	void release() noexcept;
};
