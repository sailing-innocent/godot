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
	if (s == "ASYM_WARP" || s == "WARP") return HF_OP_ASYM_WARP;
	if (s == "THUMB_INDENT" || s == "INDENT") return HF_OP_THUMB_INDENT;
	if (s == "CLAY_ROUND" || s == "ROUND") return HF_OP_CLAY_ROUND;
	if (s == "SHELL_OFFSET" || s == "SHELL") return HF_OP_SHELL_OFFSET;
	if (s == "SYMMETRY_MIRROR" || s == "MIRROR") return HF_OP_SYMMETRY_MIRROR;
	if (s == "POLAR_REPEAT" || s == "POLAR") return HF_OP_POLAR_REPEAT;
	if (s == "LOCAL_XFORM" || s == "XFORM" || s == "TRANSFORM") return HF_OP_LOCAL_XFORM;
	return HF_OP_SPHERE;
}

uint32_t parse_sdf_combine_op(const std::string &p_name) {
	std::string s = to_upper_ascii(p_name);
	if (s == "UNION" || s == "ADD") return HF_CSG_UNION;
	if (s == "SUBTRACT" || s == "SUB") return HF_CSG_SUBTRACT;
	if (s == "INTERSECT") return HF_CSG_INTERSECT;
	if (s == "SMIN" || s == "SMOOTH_UNION") return HF_CSG_SMIN;
	if (s == "SMAX" || s == "SMOOTH_SUBTRACT" || s == "SSUB") return HF_CSG_SMAX;
	if (s == "CHAMFER_UNION" || s == "CHAMFER") return HF_CSG_CHAMFER_UNION;
	if (s == "SINTERSECT" || s == "SMOOTH_INTERSECT") return HF_CSG_SINTERSECT;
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
	return HF_AMAT_LIVE_CLAY;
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
	if (p_bp.ops.size() > 128u) {
		r_error = "blueprint '" + p_bp.blueprint_id + "' exceeds max 128 ops";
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
