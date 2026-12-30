#include "hf_sdf_ir.h"

#include <algorithm>
#include <cctype>
#include <cmath>

namespace hf {

namespace {

static std::string to_upper_ascii(const std::string &s) {
	std::string out = s;
	for (char &c : out) {
		c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
	}
	return out;
}

} // namespace

uint32_t parse_sdf_op_code(const std::string &p_name) {
	std::string s = to_upper_ascii(p_name);
	if (s == "SPHERE") return HF_OP_SPHERE;
	if (s == "ELLIPSOID") return HF_OP_ELLIPSOID;
	if (s == "CAPSULE") return HF_OP_CAPSULE;
	if (s == "ROUNDED_CONE" || s == "CONE" || s == "CAPPED_CONE") return HF_OP_ROUNDED_CONE;
	if (s == "ROUNDED_BOX" || s == "BOX") return HF_OP_ROUNDED_BOX;
	if (s == "TORUS") return HF_OP_TORUS;
	if (s == "HEX_PRISM" || s == "HEX") return HF_OP_HEX_PRISM;
	if (s == "GEAR_WHEEL" || s == "GEAR") return HF_OP_GEAR_WHEEL;
	if (s == "SPLINE_TUBE" || s == "SPLINE" || s == "TUBE") return HF_OP_SPLINE_TUBE;
	if (s == "SPLINE_RIBBON" || s == "RIBBON") return HF_OP_SPLINE_RIBBON;
	if (s == "ARCH_VAULT" || s == "ARCH" || s == "VAULT") return HF_OP_ARCH_VAULT;
	if (s == "CYLINDER" || s == "CYL") return HF_OP_CYLINDER;
	if (s == "HOLLOW_BELL" || s == "BELL_SKIRT" || s == "ROBE_BELL" || s == "BELL") return HF_OP_HOLLOW_BELL;
	if (s == "ASYM_WARP" || s == "WARP") return HF_OP_ASYM_WARP;
	if (s == "THUMB_INDENT" || s == "INDENT") return HF_OP_THUMB_INDENT;
	if (s == "CLAY_ROUND" || s == "ROUND") return HF_OP_CLAY_ROUND;
	if (s == "SHELL_OFFSET" || s == "SHELL") return HF_OP_SHELL_OFFSET;
	if (s == "SYMMETRY_MIRROR" || s == "MIRROR") return HF_OP_SYMMETRY_MIRROR;
	if (s == "POLAR_REPEAT" || s == "POLAR") return HF_OP_POLAR_REPEAT;
	if (s == "LOCAL_XFORM" || s == "XFORM" || s == "TRANSFORM") return HF_OP_LOCAL_XFORM;
	if (s == "SCULPT_PRESS" || s == "PRESS") return HF_OP_SCULPT_PRESS;
	if (s == "SCULPT_REVOLVE_PROFILE" || s == "REVOLVE_PROFILE") return HF_OP_SCULPT_REVOLVE_PROFILE;
	if (s == "PT_LAYERED" || s == "LAYERED") return HF_OP_PT_LAYERED;
	if (s == "PT_SMOOTH_LAYERED" || s == "SMOOTH_LAYERED") return HF_OP_PT_SMOOTH_LAYERED;
	if (s == "PT_SHRINK" || s == "SHRINK") return HF_OP_PT_SHRINK;
	if (s == "PT_REMOVE" || s == "REMOVE_PHASE") return HF_OP_PT_REMOVE;
	if (s == "PT_INTERFACE" || s == "INTERFACE") return HF_OP_PT_INTERFACE;
	if (s == "PT_PUSH" || s == "PUSH_PHASE") return HF_OP_PT_PUSH;
	if (s == "PT_POP_OVER" || s == "POP_OVER") return HF_OP_PT_POP_OVER;
	if (s == "PT_POP_UNDER" || s == "POP_UNDER") return HF_OP_PT_POP_UNDER;
	if (s == "PT_VORONOI_CHIP" || s == "VORONOI_CHIP" || s == "PT_KINTSUGI_VEINS" || s == "PT_GLAZE_FLAKE") return HF_OP_PT_VORONOI_CHIP;
	if (s == "PT_DRIP_MASK" || s == "DRIP_MASK") return HF_OP_PT_DRIP_MASK;
	if (s == "PT_BOUND_SKIP" || s == "BOUND_SKIP") return HF_OP_PT_BOUND_SKIP;
	return HF_OP_SPHERE;
}

uint32_t parse_sdf_combine_op(const std::string &p_name) {
	std::string s = to_upper_ascii(p_name);
	if (s == "UNION" || s == "ADD") return HF_CSG_UNION;
	if (s == "SUBTRACT" || s == "SUB" || s == "PT_SUBTRACT" || s == "PT_DIFF") return HF_CSG_SUBTRACT;
	if (s == "INTERSECT" || s == "PT_INTERSECT") return HF_CSG_INTERSECT;
	if (s == "SMIN" || s == "SMOOTH_UNION") return HF_CSG_SMIN;
	if (s == "SMAX" || s == "SMOOTH_SUBTRACT" || s == "SSUB") return HF_CSG_SMAX;
	if (s == "CHAMFER_UNION" || s == "CHAMFER") return HF_CSG_CHAMFER_UNION;
	if (s == "SINTERSECT" || s == "SMOOTH_INTERSECT") return HF_CSG_SINTERSECT;
	if (s == "PT_OVER" || s == "OVER") return HF_CSG_PT_OVER;
	if (s == "PT_UNDER" || s == "UNDER") return HF_CSG_PT_UNDER;
	if (s == "PT_PHASE_SMOOTH_OVER" || s == "PHASE_SMOOTH_OVER" || s == "SMOOTH_OVER") return HF_CSG_PT_PHASE_SMOOTH_OVER;
	if (s == "PT_CONTACT_SMOOTH" || s == "CONTACT_SMOOTH") return HF_CSG_PT_CONTACT_SMOOTH;
	if (s == "PT_PHASE_DIFF" || s == "PHASE_DIFF" || s == "PHASE_DIFFERENCE") return HF_CSG_PT_PHASE_DIFF;
	if (s == "PT_CHANGE" || s == "CHANGE") return HF_CSG_PT_CHANGE;
	if (s == "PT_PHASE_INTERSECT" || s == "PHASE_INTERSECT") return HF_CSG_PT_PHASE_INTERSECT;
	if (s == "PT_THIN_SHELL" || s == "THIN_SHELL") return HF_CSG_PT_THIN_SHELL;
	return HF_CSG_UNION;
}

uint32_t parse_asset_mat_id(const std::string &p_name) {
	std::string s = to_upper_ascii(p_name);
	if (s == "MAT_WASTELAND_EARTH" || s == "EARTH" || s == "MAT_MUD_SLUDGE") return HF_AMAT_WASTELAND_EARTH;
	if (s == "MAT_LIVE_CLAY" || s == "LIVE_CLAY" || s == "CLAY") return HF_AMAT_LIVE_CLAY;
	if (s == "MAT_FIRED_PORCELAIN" || s == "PORCELAIN" || s == "MAT_PORCELAIN") return HF_AMAT_PORCELAIN;
	if (s == "MAT_KILN_BRICK" || s == "BRICK" || s == "MAT_INDUSTRIAL_BRICK_BRASS") return HF_AMAT_KILN_BRICK;
	if (s == "MAT_IRON_BRASS" || s == "IRON" || s == "BRASS" || s == "METAL") return HF_AMAT_IRON_BRASS;
	if (s == "MAT_FACTORY_STONE" || s == "STONE") return HF_AMAT_FACTORY_STONE;
	if (s == "MAT_KINTSUGI_CLAY" || s == "KINTSUGI") return HF_AMAT_KINTSUGI_CLAY;
	if (s == "MAT_GLOSS_LACQUER" || s == "LACQUER") return HF_AMAT_GLOSS_LACQUER;
	if (s == "MAT_BOTANICAL_GLAZE" || s == "BOTANICAL" || s == "PLANT") return HF_AMAT_BOTANICAL_GLAZE;
	if (s == "MAT_PRIMER_WHITE" || s == "PRIMER" || s == "WHITE") return HF_AMAT_PRIMER_WHITE;
	if (s == "MAT_WOOD_STRAW" || s == "WOOD" || s == "STRAW") return HF_AMAT_WOOD_STRAW;
	if (s == "MAT_EMISSIVE_LAMP" || s == "LAMP" || s == "EMISSIVE") return HF_AMAT_EMISSIVE_LAMP;
	if (s == "MAT_GLASS_FLUID_CONDUIT" || s == "MAT_GLASS_CONDUIT" || s == "GLASS" || s == "CONDUIT") return HF_AMAT_GLASS_CONDUIT;
	if (s == "MAT_TAR_BLACK" || s == "TAR_BLACK" || s == "TAR" || s == "MAT_PRIMER_WHITE_AND_TAR_BLACK") return HF_AMAT_TAR_BLACK;
	if (s == "MAT_CELADON_GLAZE" || s == "CELADON_GLAZE" || s == "CELADON") return HF_AMAT_CELADON_GLAZE;
	if (s == "MAT_GLOWING_EMBERS_KILN" || s == "GLOWING_EMBERS" || s == "KILN_EMBERS" || s == "EMBERS") return HF_AMAT_GLOWING_EMBERS_KILN;
	if (s == "MAT_TERRACOTTA_PAVING" || s == "TERRACOTTA_PAVING" || s == "PAVING") return HF_AMAT_TERRACOTTA_PAVING;
	if (s == "MAT_WOVEN_CRAFT" || s == "WOVEN_CRAFT" || s == "WOVEN") return HF_AMAT_WOVEN_CRAFT;
	if (s == "MAT_STONEWARE_BISQUE" || s == "STONEWARE_BISQUE" || s == "STONEWARE" || s == "BISQUE") return HF_AMAT_STONEWARE_BISQUE;
	if (s == "MAT_CRACKLED_GLAZE" || s == "CRACKLED_GLAZE" || s == "STONEWARE_GLAZE" || s == "SATIN_GLAZE") return HF_AMAT_CRACKLED_GLAZE;
	if (s == "MAT_HAMMERED_BRONZE" || s == "HAMMERED_BRONZE" || s == "BRONZE") return HF_AMAT_HAMMERED_BRONZE;
	return HF_AMAT_LIVE_CLAY;
}

uint32_t parse_sdf_backend_mode(const std::string &p_name) {
	std::string s = to_upper_ascii(p_name);
	if (s == "LEGACY" || s == "SCALAR" || s == "V1" || s == "0") return HF_SDF_BACKEND_LEGACY;
	if (s == "PHASETREE_ANALYTIC" || s == "PHASETREE-ANALYTIC" || s == "ANALYTIC" || s == "PT_ANALYTIC" || s == "1") return HF_SDF_BACKEND_PHASETREE_ANALYTIC;
	if (s == "PHASETREE_BRICK" || s == "PHASETREE-BRICK" || s == "PHASEBRICK" || s == "BRICK" || s == "PT_BRICK" || s == "2") return HF_SDF_BACKEND_PHASETREE_BRICK;
	if (s == "PHASETREE_HYBRID" || s == "PHASETREE-HYBRID" || s == "PHASETREE" || s == "HYBRID" || s == "PT_HYBRID" || s == "3") return HF_SDF_BACKEND_PHASETREE_HYBRID;
	return HF_SDF_BACKEND_PHASETREE_HYBRID;
}

const char *sdf_backend_mode_name(uint32_t p_mode) {
	switch (p_mode) {
		case HF_SDF_BACKEND_LEGACY:
			return "legacy";
		case HF_SDF_BACKEND_PHASETREE_ANALYTIC:
			return "phasetree_analytic";
		case HF_SDF_BACKEND_PHASETREE_BRICK:
			return "phasetree_brick";
		case HF_SDF_BACKEND_PHASETREE_HYBRID:
		default:
			return "phasetree_hybrid";
	}
}

bool validate_blueprint_pod(const HFBlueprintPod &p_bp, std::string &r_error) {
	if (p_bp.blueprint_id.empty()) {
		r_error = "blueprint_id must not be empty";
		return false;
	}
	if (p_bp.ops.empty()) {
		r_error = "blueprint '" + p_bp.blueprint_id + "' has 0 SDF ops";
		return false;
	}
	if (p_bp.ops.size() > kMaxOpsPerBlueprint) {
		r_error = "blueprint '" + p_bp.blueprint_id + "' exceeds max " + std::to_string(kMaxOpsPerBlueprint) + " ops";
		return false;
	}
	for (int i = 0; i < 3; ++i) {
		if (!(p_bp.bounds_max[i] > p_bp.bounds_min[i])) {
			r_error = "blueprint '" + p_bp.blueprint_id + "' has invalid bounds_local";
			return false;
		}
	}
	return true;
}

} // namespace hf
