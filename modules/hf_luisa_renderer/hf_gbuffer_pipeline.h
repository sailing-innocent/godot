#pragma once

#include "hf_scene_manager.h"
#include "hf_sdf_ir.h"
#include "hf_sparse_voxel_field.h"
#include "hf_voxel_types.h"

#include <cstdint>
#include <memory>

namespace luisa::compute {
class Device;
class Stream;
template <typename T>
class Image;
} // namespace luisa::compute

// Render Spike 2 & 3 Unified G-Buffer & 4-Pass Strict-XIR Pipeline (HFGBufferPipeline).
//
// Pass Architecture (Spike 2 Section II.3 + Spike 3 Section II.3):
//   Pass 0 · DirtyBrickUpdate      (delegated to HFSparseVoxelField)
//   Pass 0.5 · TileInstanceCull    (delegated to HFSceneManager -> 16x16 screen tile lists, timed in primary_prep_ms)
//   Pass 1 · SparseVoxelVisibility (3-Cascade WorldBrickField + 16x16 Tiled Dynamic SDF/LocalBrick -> Unified G-Buffer)
//   Pass 2 · BaseShadingAndShadow  (Multi-cascade + Tiled Dynamic Soft Shadow + 5-step Cone AO + 12-Mat Shading -> lit_hdr)
//   Pass 3 · DebugOverlayAndPresent(Lit/Normals/BrickHeatmap/RaySteps/CascadeLOD/EnvChannels/CurvAO/Silhouette/EntityID/Sil64)
//
// Unified G-Buffer Contract (locked for Spikes 2..7):
//   GBuf0 : Depth (R32F) + Entity/PartID (R32U)
//   GBuf1 : Normal & Curvature (RGBA16F)
//   GBuf2 : LocalPos & Steps (RGBA16F) + MatID/Porosity/Cascade/Palette (R32U)
//   GBuf3A: EnvMoistureThermal (RGBA8_UNORM: wetness, thermal, snow_frost, dry_crack_scorch)
//   GBuf3B: CoatingShelter     (RGBA8_UNORM: paint_cover, shell_integrity, shelter_factor, emissive_accent)
//
// Deliberately includes ZERO Godot headers.
class HFGBufferPipeline {
	struct Impl;
	std::unique_ptr<Impl> impl;

public:
	HFGBufferPipeline();
	~HFGBufferPipeline();

	HFGBufferPipeline(const HFGBufferPipeline &) = delete;
	HFGBufferPipeline &operator=(const HFGBufferPipeline &) = delete;

	bool initialize(luisa::compute::Device &p_device, double *r_compile_ms = nullptr);
	bool ensure_screen_targets(luisa::compute::Device &p_device, uint32_t p_width, uint32_t p_height);
	void release() noexcept;
	bool is_ready() const noexcept;

	// Dispatch all passes (Pass 0 -> TileCull -> Pass 1 -> Pass 2 -> Pass 3) into a single async CommandList,
	// inserting Vulkan GPU Timestamp markers between every pass when p_markers is non-null.
	void dispatch_frame(
			luisa::compute::Stream &p_stream,
			HFSparseVoxelField &p_field,
			HFSceneManager &p_scene,
			luisa::compute::Image<float> &p_output,
			uint32_t p_width,
			uint32_t p_height,
			const hf::HFSpike2Params &p_params,
			uint64_t p_frame_index,
			const HFS2MarkerHooks *p_markers = nullptr,
			bool p_synchronize = false);

	// 1-pixel G-Buffer readback for interactive mouse sculpting & picking (only call on click/drag).
	hf::HFPickResult pick_screen_uv(
			luisa::compute::Stream &p_stream,
			float p_u,
			float p_v,
			const hf::HFSpike2Params &p_params);

	// Automated GPU G-Buffer seam continuity probe across Brick & Cascade 0->1 boundaries.
	hf::HFSeamContinuityReport probe_seam_continuity(
			luisa::compute::Stream &p_stream,
			const hf::HFSpike2Params &p_params);

	// Spike 3 ART-BENCH-02 GPU Silhouette Analyzer:
	// Counts exact body/hat pixels from current gbuf0_entity and rasterizes normalized 64x64 mask.
	hf::HFSilhouetteAnalysisResult analyze_silhouette_metrics(
			luisa::compute::Stream &p_stream,
			uint32_t p_body_entity_id,
			uint32_t p_hat_entity_id);

	uint32_t get_vram_gbuffer_mb() const noexcept;
	double get_compile_ms() const noexcept;
};
