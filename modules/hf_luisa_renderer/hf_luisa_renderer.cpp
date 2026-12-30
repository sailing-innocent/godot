#ifdef HF_LUISA_RENDERER_ENABLED

#include "hf_luisa_renderer.h"

#include "core/config/engine.h"
#include "core/error/error_macros.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/image.h"
#include "core/io/json.h"
#include "core/object/callable_mp.h"
#include "core/object/class_db.h"
#include "core/os/os.h"
#include "core/os/time.h"
#include "core/string/ustring.h"
#include "core/variant/array.h"
#include "servers/rendering/rendering_context_driver.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/rendering_server.h"

#ifdef VULKAN_ENABLED
#include "drivers/vulkan/rendering_context_driver_vulkan.h"
#endif

#include <luisa/backends/ext/native_resource_ext.hpp>

#include <array>
#include <cmath>
#include <cstring>

using namespace luisa::compute;

namespace {

static Command *hf_profiler_begin_cb(void *p_user, uint32_t p_slot, uint64_t p_dep_buf, size_t p_dep_buf_size, uint64_t p_dep_tex) {
	HFGpuProfiler *prof = static_cast<HFGpuProfiler *>(p_user);
	if (!prof || !prof->is_valid()) {
		return nullptr;
	}
	return prof->cmd_reset_and_begin(p_slot, p_dep_buf, p_dep_buf_size, p_dep_tex).release();
}

static Command *hf_profiler_mark_cb(void *p_user, uint32_t p_slot, uint32_t p_mark, uint64_t p_dep_buf, size_t p_dep_buf_size, uint64_t p_dep_tex) {
	HFGpuProfiler *prof = static_cast<HFGpuProfiler *>(p_user);
	if (!prof || !prof->is_valid()) {
		return nullptr;
	}
	return prof->cmd_write_mark(p_slot, static_cast<HFGpuProfiler::TimestampMark>(p_mark), p_dep_buf, p_dep_buf_size, p_dep_tex).release();
}

static Dictionary stat_summary_to_dict(const HFGpuProfiler::StatSummary &s) {
	Dictionary d;
	d["avg"] = s.avg;
	d["min"] = s.min_val;
	d["p50"] = s.p50;
	d["p95"] = s.p95;
	d["p99"] = s.p99;
	d["max"] = s.max_val;
	return d;
}

static uint32_t parse_brush_shape(const Variant &v) {
	if (v.get_type() == Variant::STRING || v.get_type() == Variant::STRING_NAME) {
		String s = String(v).to_lower();
		if (s == "capsule") {
			return hf::HF_VBRUSH_SHAPE_CAPSULE;
		}
		if (s == "cone") {
			return hf::HF_VBRUSH_SHAPE_CONE;
		}
		if (s == "noise_blob" || s == "noise" || s == "blob") {
			return hf::HF_VBRUSH_SHAPE_NOISE_BLOB;
		}
		return hf::HF_VBRUSH_SHAPE_SPHERE;
	}
	return static_cast<uint32_t>(CLAMP(int(v), 0, 3));
}

static uint32_t parse_brush_op(const Variant &v) {
	if (v.get_type() == Variant::STRING || v.get_type() == Variant::STRING_NAME) {
		String s = String(v).to_lower();
		if (s == "add") {
			return hf::HF_VBRUSH_OP_ADD;
		}
		if (s == "sub" || s == "carve") {
			return hf::HF_VBRUSH_OP_SUB;
		}
		if (s == "smin" || s == "mud") {
			return hf::HF_VBRUSH_OP_SMIN;
		}
		if (s == "paint" || s == "primer") {
			return hf::HF_VBRUSH_OP_PAINT;
		}
		if (s == "wet") {
			return hf::HF_VBRUSH_OP_WET;
		}
		if (s == "heat" || s == "fire") {
			return hf::HF_VBRUSH_OP_HEAT;
		}
		if (s == "freeze" || s == "snow") {
			return hf::HF_VBRUSH_OP_FREEZE;
		}
		if (s == "water") {
			return hf::HF_VBRUSH_OP_WATER;
		}
		if (s == "revert") {
			return hf::HF_VBRUSH_OP_REVERT;
		}
		return hf::HF_VBRUSH_OP_SMIN;
	}
	return static_cast<uint32_t>(CLAMP(int(v), 0, 8));
}

static constexpr float kDeg2Rad = 0.017453292519943295f;

static bool extract_vec3(const Variant &v, float out[3], float def_x = 0.0f, float def_y = 0.0f, float def_z = 0.0f) {
	out[0] = def_x;
	out[1] = def_y;
	out[2] = def_z;
	if (v.get_type() == Variant::VECTOR3) {
		Vector3 vec = v;
		out[0] = vec.x;
		out[1] = vec.y;
		out[2] = vec.z;
		return true;
	}
	if (v.get_type() == Variant::ARRAY) {
		Array arr = v;
		if (arr.size() >= 3) {
			out[0] = float(arr[0]);
			out[1] = float(arr[1]);
			out[2] = float(arr[2]);
			return true;
		}
	}
	if (v.get_type() == Variant::PACKED_FLOAT32_ARRAY) {
		PackedFloat32Array arr = v;
		if (arr.size() >= 3) {
			out[0] = arr[0];
			out[1] = arr[1];
			out[2] = arr[2];
			return true;
		}
	}
	if (v.get_type() == Variant::FLOAT || v.get_type() == Variant::INT) {
		float s = float(v);
		out[0] = s;
		out[1] = s;
		out[2] = s;
		return true;
	}
	return false;
}

static bool extract_color_linear(const Variant &v, float out[3]) {
	if (v.get_type() == Variant::COLOR) {
		Color c = v;
		out[0] = std::pow(CLAMP(c.r, 0.0f, 1.0f), 2.2f);
		out[1] = std::pow(CLAMP(c.g, 0.0f, 1.0f), 2.2f);
		out[2] = std::pow(CLAMP(c.b, 0.0f, 1.0f), 2.2f);
		return true;
	}
	if (v.get_type() == Variant::STRING || v.get_type() == Variant::STRING_NAME) {
		Color c = Color::html(String(v));
		out[0] = std::pow(CLAMP(c.r, 0.0f, 1.0f), 2.2f);
		out[1] = std::pow(CLAMP(c.g, 0.0f, 1.0f), 2.2f);
		out[2] = std::pow(CLAMP(c.b, 0.0f, 1.0f), 2.2f);
		return true;
	}
	return extract_vec3(v, out, out[0], out[1], out[2]);
}

static uint32_t parse_variant_mat_id(const Variant &v, uint32_t p_default) {
	if (v.get_type() == Variant::STRING || v.get_type() == Variant::STRING_NAME) {
		CharString utf8 = String(v).utf8();
		return hf::parse_asset_mat_id(std::string(utf8.get_data()));
	}
	if (v.get_type() == Variant::INT || v.get_type() == Variant::FLOAT) {
		return static_cast<uint32_t>(CLAMP(int(v), 0, int(hf::kMaxMaterials) - 1));
	}
	return p_default;
}

static uint32_t parse_variant_combine_op(const Variant &v) {
	if (v.get_type() == Variant::STRING || v.get_type() == Variant::STRING_NAME) {
		CharString utf8 = String(v).utf8();
		return hf::parse_sdf_combine_op(std::string(utf8.get_data()));
	}
	if (v.get_type() == Variant::INT || v.get_type() == Variant::FLOAT) {
		return static_cast<uint32_t>(CLAMP(int(v), 0, 15));
	}
	return hf::HF_CSG_UNION;
}

static uint32_t parse_phase_flags_variant(const Variant &v) {
	uint32_t flags = 0u;
	auto apply_str = [&](const String &s_in) {
		String s = s_in.to_lower().strip_edges();
		if (s == "glass" || s == "refract_glass" || s == "transparent_glass") flags |= hf::kPtPhaseFlagGlass;
		else if (s == "water" || s == "refract_water" || s == "transparent_water") flags |= hf::kPtPhaseFlagWater;
		else if (s == "ember" || s == "fire" || s == "heat") flags |= hf::kPtPhaseFlagEmber;
		else if (s == "lacquer" || s == "shell") flags |= hf::kPtPhaseFlagLacquer;
		else if (s == "kintsugi" || s == "gold") flags |= hf::kPtPhaseFlagKintsugi;
	};
	if (v.get_type() == Variant::ARRAY) {
		Array arr = v;
		for (int i = 0; i < arr.size(); ++i) {
			apply_str(String(arr[i]));
		}
	} else if (v.get_type() == Variant::STRING || v.get_type() == Variant::STRING_NAME) {
		apply_str(String(v));
	} else if (v.get_type() == Variant::INT) {
		flags = static_cast<uint32_t>(int(v)) & 0xFFu;
	}
	return flags;
}

using CraftTintResolverFn = uint32_t (*)(void *, const Dictionary &);

static bool parse_blueprint_dict(const String &p_id, const Dictionary &p_dict, hf::HFBlueprintPod &r_bp, String &r_err, CraftTintResolverFn p_tint_fn = nullptr, void *p_tint_ctx = nullptr) {
	r_bp = hf::HFBlueprintPod();
	String bp_id = p_id;
	if (bp_id.is_empty() && p_dict.has("blueprint_id")) {
		bp_id = String(p_dict["blueprint_id"]);
	}
	if (bp_id.is_empty()) {
		r_err = "blueprint_id is empty";
		return false;
	}
	r_bp.blueprint_id = std::string(bp_id.utf8().get_data());

	if (p_dict.has("category")) {
		r_bp.category = std::string(String(p_dict["category"]).utf8().get_data());
	}
	if (p_dict.has("bounds_local") && p_dict["bounds_local"].get_type() == Variant::ARRAY) {
		Array bl = p_dict["bounds_local"];
		if (bl.size() >= 6) {
			r_bp.bounds_min[0] = float(bl[0]);
			r_bp.bounds_min[1] = float(bl[1]);
			r_bp.bounds_min[2] = float(bl[2]);
			r_bp.bounds_max[0] = float(bl[3]);
			r_bp.bounds_max[1] = float(bl[4]);
			r_bp.bounds_max[2] = float(bl[5]);
		}
	}
	if (p_dict.has("bounds_min")) {
		extract_vec3(p_dict["bounds_min"], r_bp.bounds_min, -1.0f, -1.0f, -1.0f);
	}
	if (p_dict.has("bounds_max")) {
		extract_vec3(p_dict["bounds_max"], r_bp.bounds_max, 1.0f, 1.0f, 1.0f);
	}
	if (p_dict.has("rigid")) {
		r_bp.rigid = bool(p_dict["rigid"]);
	}
	if (p_dict.has("allow_brick_cache")) {
		r_bp.allow_brick_cache = bool(p_dict["allow_brick_cache"]);
	}
	if (p_dict.has("lipschitz_upper")) {
		r_bp.lip_bound = MAX(r_bp.lip_bound, float(p_dict["lipschitz_upper"]));
	} else if (p_dict.has("lip_bound")) {
		r_bp.lip_bound = MAX(r_bp.lip_bound, float(p_dict["lip_bound"]));
	}
	if (p_dict.has("default_mat")) {
		r_bp.default_mat_id = parse_variant_mat_id(p_dict["default_mat"], hf::HF_AMAT_LIVE_CLAY);
	} else if (p_dict.has("default_mat_id")) {
		r_bp.default_mat_id = parse_variant_mat_id(p_dict["default_mat_id"], hf::HF_AMAT_LIVE_CLAY);
	}

	// PhaseTree Blueprint Header ("sdf_backend": "phasetree" or "ir_version": 2 or "phases": [...])
	if (p_dict.has("sdf_backend")) {
		String sb = String(p_dict["sdf_backend"]).to_lower();
		if (sb == "phasetree" || sb == "phase_tree" || sb == "multiphase") {
			r_bp.is_phasetree = true;
		}
	}
	if (p_dict.has("ir_version") && int(p_dict["ir_version"]) >= 2) {
		r_bp.is_phasetree = true;
	}
	if (p_dict.has("phases") && p_dict["phases"].get_type() == Variant::ARRAY) {
		r_bp.is_phasetree = true;
		Array ph_arr = p_dict["phases"];
		for (int pi = 0; pi < MIN(ph_arr.size(), int(hf::kMaxPhaseSlots)); ++pi) {
			uint32_t mat_id = r_bp.default_mat_id;
			uint32_t tint_id = 0u;
			uint32_t pflags = 0u;
			if (ph_arr[pi].get_type() == Variant::DICTIONARY) {
				Dictionary pd = ph_arr[pi];
				if (pd.has("mat")) mat_id = parse_variant_mat_id(pd["mat"], r_bp.default_mat_id);
				else if (pd.has("mat_id")) mat_id = parse_variant_mat_id(pd["mat_id"], r_bp.default_mat_id);
				if (pd.has("tint_id")) {
					tint_id = static_cast<uint32_t>(CLAMP(int(pd["tint_id"]), 0, int(hf::kMaxCraftTints) - 1));
				} else if (p_tint_fn != nullptr && (pd.has("tint") || pd.has("rough_bias") || pd.has("emissive_boost") || pd.has("metallic_bias") || pd.has("clearcoat_bias"))) {
					tint_id = p_tint_fn(p_tint_ctx, pd);
				}
				if (pd.has("flags")) {
					pflags = parse_phase_flags_variant(pd["flags"]);
				}
				if (mat_id == hf::HF_AMAT_GLASS_CONDUIT) {
					pflags |= hf::kPtPhaseFlagGlass;
				}
				if (mat_id == hf::HF_AMAT_GLOWING_EMBERS_KILN) {
					pflags |= hf::kPtPhaseFlagEmber;
				}
				if (mat_id == hf::HF_AMAT_GLOSS_LACQUER) {
					pflags |= hf::kPtPhaseFlagLacquer;
				}
			} else {
				mat_id = parse_variant_mat_id(ph_arr[pi], r_bp.default_mat_id);
			}
			if ((pflags & (hf::kPtPhaseFlagGlass | hf::kPtPhaseFlagWater)) != 0u) {
				r_bp.has_transparent_phase = true;
			}
			r_bp.phase_palette[static_cast<size_t>(pi)] = (mat_id & 0xFFu) | ((tint_id & 0xFFu) << 8u) | ((pflags & 0xFFu) << 16u);
		}
	}

	// Parse named sockets (supports both Dictionary { name: { pos, rot_deg } } and Array [ { name, pos, rot_deg } ])
	if (p_dict.has("sockets")) {
		Variant sv = p_dict["sockets"];
		if (sv.get_type() == Variant::DICTIONARY) {
			Dictionary sd = sv;
			Array keys = sd.keys();
			for (int i = 0; i < keys.size(); ++i) {
				String sname = String(keys[i]);
				Variant sval = sd[keys[i]];
				hf::HFSocketPod sp;
				sp.name = std::string(sname.utf8().get_data());
				if (sval.get_type() == Variant::DICTIONARY) {
					Dictionary sinfo = sval;
					if (sinfo.has("pos")) {
						extract_vec3(sinfo["pos"], sp.pos);
					}
					if (sinfo.has("rot_deg")) {
						float rd[3];
						extract_vec3(sinfo["rot_deg"], rd);
						sp.rot_rad[0] = rd[0] * kDeg2Rad;
						sp.rot_rad[1] = rd[1] * kDeg2Rad;
						sp.rot_rad[2] = rd[2] * kDeg2Rad;
					}
				} else {
					extract_vec3(sval, sp.pos);
				}
				r_bp.sockets.push_back(sp);
			}
		} else if (sv.get_type() == Variant::ARRAY) {
			Array sarr = sv;
			for (int i = 0; i < sarr.size(); ++i) {
				if (sarr[i].get_type() != Variant::DICTIONARY) {
					continue;
				}
				Dictionary sinfo = sarr[i];
				hf::HFSocketPod sp;
				sp.name = std::string(String(sinfo.get("name", "")).utf8().get_data());
				if (sinfo.has("pos")) {
					extract_vec3(sinfo["pos"], sp.pos);
				}
				if (sinfo.has("rot_deg")) {
					float rd[3];
					extract_vec3(sinfo["rot_deg"], rd);
					sp.rot_rad[0] = rd[0] * kDeg2Rad;
					sp.rot_rad[1] = rd[1] * kDeg2Rad;
					sp.rot_rad[2] = rd[2] * kDeg2Rad;
				}
				r_bp.sockets.push_back(sp);
			}
		}
	}

	if (!p_dict.has("ops") || p_dict["ops"].get_type() != Variant::ARRAY) {
		r_err = "missing ops array";
		return false;
	}
	Array ops_arr = p_dict["ops"];
	r_bp.ops.reserve(static_cast<size_t>(ops_arr.size()));
	for (int i = 0; i < ops_arr.size(); ++i) {
		if (ops_arr[i].get_type() != Variant::DICTIONARY) {
			r_err = vformat("op[%d] is not a Dictionary", i);
			return false;
		}
		Dictionary od = ops_arr[i];
		hf::HFSdfOpPod op;
		op.mat_id = r_bp.default_mat_id;

		Variant ov = od.has("op") ? od["op"] : (od.has("type") ? od["type"] : Variant("SPHERE"));
		if (ov.get_type() == Variant::STRING || ov.get_type() == Variant::STRING_NAME) {
			CharString utf8 = String(ov).utf8();
			op.op_code = hf::parse_sdf_op_code(std::string(utf8.get_data()));
		} else {
			op.op_code = static_cast<uint32_t>(int(ov));
		}

		if (od.has("combine")) {
			op.combine_op = parse_variant_combine_op(od["combine"]);
		} else if (od.has("csg")) {
			op.combine_op = parse_variant_combine_op(od["csg"]);
		} else if (od.has("pt_op")) {
			op.combine_op = parse_variant_combine_op(od["pt_op"]);
		}
		if (od.has("mat")) {
			op.mat_id = parse_variant_mat_id(od["mat"], r_bp.default_mat_id);
		} else if (od.has("mat_id")) {
			op.mat_id = parse_variant_mat_id(od["mat_id"], r_bp.default_mat_id);
		}
		// Wave 1 Per-Op Craft Tint: pack 8-bit tint_id (1..255) into op.mat_id[8..15]
		if (od.has("tint_id")) {
			uint32_t tid = static_cast<uint32_t>(CLAMP(int(od["tint_id"]), 0, int(hf::kMaxCraftTints) - 1));
			op.mat_id = (op.mat_id & 0xFFu) | ((tid & 0xFFu) << 8u);
		} else if (p_tint_fn != nullptr && (od.has("tint") || od.has("rough_bias") || od.has("emissive_boost") || od.has("metallic_bias") || od.has("clearcoat_bias"))) {
			uint32_t tid = p_tint_fn(p_tint_ctx, od);
			if (tid > 0u) {
				op.mat_id = (op.mat_id & 0xFFu) | ((tid & 0xFFu) << 8u);
			}
		}

		// PhaseTree per-op phase slot encoding in op.aux (bits 0..3 = phase, bits 4..7 = phase2, bits 8..15 = extra param)
		// Also mirrors phase_palette[phase] into op.mat_id so Legacy Scalar Compat mode renders matching colors/materials!
		if (r_bp.is_phasetree) {
			uint32_t ph = 0u;
			uint32_t ph2 = 0u;
			bool has_ph = false;
			if (od.has("phase")) { ph = static_cast<uint32_t>(CLAMP(int(od["phase"]), 0, 7)); has_ph = true; }
			else if (od.has("target_phase")) { ph = static_cast<uint32_t>(CLAMP(int(od["target_phase"]), 0, 7)); has_ph = true; }
			else if (od.has("from_phase")) { ph = static_cast<uint32_t>(CLAMP(int(od["from_phase"]), 0, 7)); has_ph = true; }

			if (od.has("to_phase")) { ph2 = static_cast<uint32_t>(CLAMP(int(od["to_phase"]), 0, 7)); }
			else if (od.has("phase2")) { ph2 = static_cast<uint32_t>(CLAMP(int(od["phase2"]), 0, 7)); }
			else if (od.has("inner_phase")) {
				int iph = int(od["inner_phase"]);
				ph2 = (iph < 0) ? 8u : static_cast<uint32_t>(CLAMP(iph, 0, 7));
			}

			op.aux = (ph & 0xFu) | ((ph2 & 0xFu) << 4u);
			if (od.has("contact_c")) {
				uint32_t cq = static_cast<uint32_t>(CLAMP(int(std::round(float(od["contact_c"]) * 255.0f)), 1, 255));
				op.aux |= (cq << 8u);
			} else if (od.has("thickness") && op.combine_op == hf::HF_CSG_PT_THIN_SHELL) {
				uint32_t tq = static_cast<uint32_t>(CLAMP(int(std::round(float(od["thickness"]) / 0.002f)), 1, 255));
				op.aux |= (tq << 8u);
			}
			// Auto-fill op.mat_id from phase palette for seamless Legacy Scalar A/B compatibility!
			if (has_ph && !od.has("mat") && !od.has("mat_id")) {
				uint32_t pal_idx_use = (op.combine_op == hf::HF_CSG_PT_CHANGE) ? (ph2 & 7u) : (ph & 7u);
				op.mat_id = r_bp.phase_palette[pal_idx_use] & 0xFFFFu;
			}
		}

		// Optional raw p0/p1/p2 arrays (for direct IR serialization)
		auto read_raw4 = [&](const char *key, float dst[4]) {
			if (od.has(key) && od[key].get_type() == Variant::ARRAY) {
				Array a = od[key];
				for (int j = 0; j < MIN(a.size(), 4); ++j) {
					dst[j] = float(a[j]);
				}
			}
		};
		read_raw4("p0", op.p0);
		read_raw4("p1", op.p1);
		read_raw4("p2", op.p2);
		if (od.has("aux")) {
			op.aux = static_cast<uint32_t>(int(od["aux"]));
		}

		// Common smoothing / chamfer k
		if (od.has("k")) {
			op.p2[3] = float(od["k"]);
		} else if (od.has("smooth_k")) {
			op.p2[3] = float(od["smooth_k"]);
		} else if (od.has("bevel")) {
			op.p2[3] = float(od["bevel"]);
		}

		// Ergonomic per-opcode parameter extraction
		switch (op.op_code) {
			case hf::HF_OP_SPHERE: {
				if (od.has("pos")) extract_vec3(od["pos"], op.p0);
				if (od.has("r")) op.p0[3] = float(od["r"]);
				else if (od.has("radius")) op.p0[3] = float(od["radius"]);
			} break;
			case hf::HF_OP_ELLIPSOID: {
				if (od.has("pos")) extract_vec3(od["pos"], op.p0);
				if (od.has("radii")) extract_vec3(od["radii"], op.p1, 0.25f, 0.25f, 0.25f);
				else if (od.has("size")) extract_vec3(od["size"], op.p1, 0.25f, 0.25f, 0.25f);
			} break;
			case hf::HF_OP_CAPSULE: {
				if (od.has("a")) extract_vec3(od["a"], op.p0);
				else if (od.has("pos")) extract_vec3(od["pos"], op.p0);
				if (od.has("b")) extract_vec3(od["b"], op.p1);
				else if (od.has("pos_b")) extract_vec3(od["pos_b"], op.p1);
				if (od.has("r")) op.p0[3] = float(od["r"]);
				else if (od.has("radius")) op.p0[3] = float(od["radius"]);
			} break;
			case hf::HF_OP_ROUNDED_CONE: {
				if (od.has("pos")) extract_vec3(od["pos"], op.p0);
				if (od.has("h")) op.p0[3] = float(od["h"]);
				else if (od.has("half_height")) op.p0[3] = float(od["half_height"]);
				if (od.has("r1")) op.p1[0] = float(od["r1"]);
				else if (od.has("r_bottom")) op.p1[0] = float(od["r_bottom"]);
				if (od.has("r2")) op.p1[1] = float(od["r2"]);
				else if (od.has("r_top")) op.p1[1] = float(od["r_top"]);
				if (od.has("round")) op.p1[3] = float(od["round"]);
				else if (od.has("r_round")) op.p1[3] = float(od["r_round"]);
			} break;
			case hf::HF_OP_ROUNDED_BOX: {
				if (od.has("pos")) extract_vec3(od["pos"], op.p0);
				if (od.has("size")) extract_vec3(od["size"], op.p1, 0.25f, 0.25f, 0.25f);
				else if (od.has("half_extents")) extract_vec3(od["half_extents"], op.p1, 0.25f, 0.25f, 0.25f);
				if (od.has("round")) op.p1[3] = float(od["round"]);
				else if (od.has("r")) op.p1[3] = float(od["r"]);
			} break;
			case hf::HF_OP_TORUS: {
				if (od.has("pos")) extract_vec3(od["pos"], op.p0);
				if (od.has("major_r")) op.p0[3] = float(od["major_r"]);
				else if (od.has("R")) op.p0[3] = float(od["R"]);
				if (od.has("minor_r")) op.p1[0] = float(od["minor_r"]);
				else if (od.has("r")) op.p1[0] = float(od["r"]);
			} break;
			case hf::HF_OP_HEX_PRISM: {
				if (od.has("pos")) extract_vec3(od["pos"], op.p0);
				if (od.has("r")) op.p0[3] = float(od["r"]);
				else if (od.has("radius")) op.p0[3] = float(od["radius"]);
				if (od.has("h")) op.p1[0] = float(od["h"]);
				else if (od.has("half_height")) op.p1[0] = float(od["half_height"]);
				if (od.has("round")) op.p1[3] = float(od["round"]);
			} break;
			case hf::HF_OP_GEAR_WHEEL: {
				if (od.has("pos")) extract_vec3(od["pos"], op.p0);
				if (od.has("pitch_r")) op.p0[3] = float(od["pitch_r"]);
				else if (od.has("r")) op.p0[3] = float(od["r"]);
				if (od.has("half_thickness")) op.p1[0] = float(od["half_thickness"]);
				else if (od.has("h")) op.p1[0] = float(od["h"]);
				if (od.has("tooth_depth")) op.p1[1] = float(od["tooth_depth"]);
				if (od.has("bore_r")) op.p1[2] = float(od["bore_r"]);
				if (od.has("teeth")) op.p1[3] = float(od["teeth"]);
				else if (od.has("n_teeth")) op.p1[3] = float(od["n_teeth"]);
				if (od.has("trapezoidal") && bool(od["trapezoidal"])) {
					op.aux |= (1u << 16u);
				}
			} break;
			case hf::HF_OP_SPLINE_TUBE: {
				if (od.has("a")) extract_vec3(od["a"], op.p0);
				if (od.has("b")) extract_vec3(od["b"], op.p1);
				if (od.has("c")) extract_vec3(od["c"], op.p2);
				if (od.has("r0")) op.p0[3] = float(od["r0"]);
				else if (od.has("r")) op.p0[3] = float(od["r"]);
				if (od.has("r1")) op.p1[3] = float(od["r1"]);
			} break;
			case hf::HF_OP_SPLINE_RIBBON: {
				if (od.has("a")) extract_vec3(od["a"], op.p0);
				if (od.has("b")) extract_vec3(od["b"], op.p1);
				if (od.has("c")) extract_vec3(od["c"], op.p2);
				float w0 = od.has("w0") ? float(od["w0"]) : (od.has("width") ? float(od["width"]) : 0.045f);
				float t0 = od.has("t0") ? float(od["t0"]) : (od.has("thickness") ? float(od["thickness"]) : 0.012f);
				op.p0[3] = w0;
				op.p1[3] = t0;
				float w1 = od.has("w1") ? float(od["w1"]) : w0;
				float w1_ratio = CLAMP(w1 / MAX(w0, 0.002f), 0.05f, 2.0f);
				uint32_t w1_q = static_cast<uint32_t>(CLAMP(int(std::round(w1_ratio * 127.5f)), 1, 255));
				float twist_rad = 0.0f;
				if (od.has("twist_deg")) twist_rad = float(od["twist_deg"]) * kDeg2Rad;
				else if (od.has("twist_rad")) twist_rad = float(od["twist_rad"]);
				uint32_t tw_q = static_cast<uint32_t>(CLAMP(int(std::round((twist_rad / 6.2831853f + 0.5f) * 255.0f)), 1, 255));
				op.aux = (op.aux & 0xFFFFu) | (w1_q << 16u) | (tw_q << 24u);
			} break;
			case hf::HF_OP_ARCH_VAULT: {
				if (od.has("pos")) extract_vec3(od["pos"], op.p0);
				op.p0[3] = od.has("span_w") ? float(od["span_w"]) : 0.8f;
				op.p1[0] = od.has("wall_h") ? float(od["wall_h"]) : 1.2f;
				op.p1[1] = od.has("depth") ? float(od["depth"]) : 0.5f;
				op.p1[2] = od.has("arch_r") ? float(od["arch_r"]) : 0.45f;
				op.p1[3] = od.has("round") ? float(od["round"]) : 0.025f;
			} break;
			case hf::HF_OP_CYLINDER: {
				if (od.has("a")) extract_vec3(od["a"], op.p0);
				else if (od.has("pos")) extract_vec3(od["pos"], op.p0);
				if (od.has("b")) extract_vec3(od["b"], op.p1);
				if (od.has("r")) op.p0[3] = float(od["r"]);
				else if (od.has("radius")) op.p0[3] = float(od["radius"]);
				if (od.has("round")) op.p1[3] = float(od["round"]);
			} break;
			case hf::HF_OP_HOLLOW_BELL: {
				if (od.has("pos")) extract_vec3(od["pos"], op.p0);
				op.p0[3] = od.has("h") ? float(od["h"]) : (od.has("half_height") ? float(od["half_height"]) : 0.35f);
				op.p1[0] = od.has("r_bot") ? float(od["r_bot"]) : (od.has("r1") ? float(od["r1"]) : 0.30f);
				op.p1[1] = od.has("r_top") ? float(od["r_top"]) : (od.has("r2") ? float(od["r2"]) : 0.14f);
				op.p1[2] = od.has("wall_t") ? float(od["wall_t"]) : (od.has("thickness") ? float(od["thickness"]) : 0.0f);
				op.p1[3] = od.has("round") ? float(od["round"]) : 0.012f;
				op.p2[0] = od.has("flare_pow") ? float(od["flare_pow"]) : 1.75f;
				op.p2[1] = od.has("pleat_amp") ? float(od["pleat_amp"]) : 0.0f;
				op.p2[2] = od.has("pleat_freq") ? float(od["pleat_freq"]) : 5.0f;
				float ellip_z = od.has("ellip_z") ? CLAMP(float(od["ellip_z"]), 0.35f, 2.0f) : 1.0f;
				uint32_t ez_q = static_cast<uint32_t>(CLAMP(int(std::round(ellip_z * 127.5f)), 1, 255));
				float hem_wave = od.has("hem_wave") ? CLAMP(float(od["hem_wave"]), 0.0f, 0.25f) : 0.0f;
				uint32_t hw_q = static_cast<uint32_t>(CLAMP(int(std::round(hem_wave * 1000.0f)), 0, 255));
				op.aux = (op.aux & 0xFFFFu) | (ez_q << 16u) | (hw_q << 24u);
			} break;
			case hf::HF_OP_PT_LAYERED:
			case hf::HF_OP_PT_SMOOTH_LAYERED: {
				if (od.has("thickness")) op.p0[3] = float(od["thickness"]);
				else if (od.has("t")) op.p0[3] = float(od["t"]);
				if (od.has("r")) op.p2[3] = float(od["r"]);
				if (od.has("phase")) {
					uint32_t ph = static_cast<uint32_t>(CLAMP(int(od["phase"]), 0, 7));
					op.aux = ph;
					if (r_bp.is_phasetree) op.mat_id = r_bp.phase_palette[ph] & 0xFFFFu;
				}
			} break;
			case hf::HF_OP_PT_SHRINK: {
				if (od.has("r")) op.p0[3] = float(od["r"]);
				else if (od.has("radius")) op.p0[3] = float(od["radius"]);
			} break;
			case hf::HF_OP_PT_REMOVE: {
				if (od.has("phase")) op.aux = static_cast<uint32_t>(CLAMP(int(od["phase"]), 0, 7));
			} break;
			case hf::HF_OP_PT_INTERFACE: {
				op.p0[3] = od.has("eps") ? float(od["eps"]) : 0.012f;
				uint32_t pa = od.has("phase_a") ? static_cast<uint32_t>(CLAMP(int(od["phase_a"]), 0, 7)) : 0u;
				uint32_t pb = od.has("phase_b") ? static_cast<uint32_t>(CLAMP(int(od["phase_b"]), 0, 7)) : 1u;
				op.aux = pa | (pb << 4u);
			} break;
			case hf::HF_OP_PT_VORONOI_CHIP: {
				if (od.has("pos")) extract_vec3(od["pos"], op.p0);
				op.p0[3] = od.has("radius") ? float(od["radius"]) : (od.has("r") ? float(od["r"]) : 0.0f);
				op.p1[0] = od.has("scale") ? float(od["scale"]) : (od.has("chip_scale") ? float(od["chip_scale"]) : 4.5f);
				op.p1[1] = od.has("thresh") ? float(od["thresh"]) : (od.has("vein_width") ? float(od["vein_width"]) : 0.14f);
				op.p1[2] = od.has("seed") ? float(od["seed"]) : 1.0f;
				String m_str = od.has("mode") ? String(od["mode"]).to_lower() : String("");
				if (m_str == "flake_change" || m_str == "patina_flake") {
					op.p1[3] = 3.0f;
				} else if (m_str == "flake" || m_str == "glaze_flake" || m_str == "fbm_chip") {
					op.p1[3] = 2.0f;
				} else if (m_str == "veins" || (m_str.is_empty() && od.has("to_phase"))) {
					op.p1[3] = 1.0f;
				} else {
					op.p1[3] = 0.0f;
				}
				op.p2[0] = od.has("warp_amp") ? float(od["warp_amp"]) : 0.0f;
				op.p2[1] = od.has("warp_freq") ? float(od["warp_freq"]) : 2.3f;
				if (od.has("y_min") && od.has("y_max")) {
					op.p2[2] = float(od["y_min"]);
					op.p2[3] = float(od["y_max"]);
				} else {
					op.p2[2] = 0.0f;
					op.p2[3] = 0.0f;
				}
			} break;
			case hf::HF_OP_PT_DRIP_MASK: {
				if (od.has("pos")) extract_vec3(od["pos"], op.p0);
				op.p0[3] = od.has("y_base") ? float(od["y_base"]) : (od.has("drip_y") ? float(od["drip_y"]) : 0.45f);
				op.p1[0] = od.has("amp") ? float(od["amp"]) : (od.has("drip_amp") ? float(od["drip_amp"]) : 0.12f);
				op.p1[1] = od.has("freq") ? float(od["freq"]) : (od.has("drip_freq") ? float(od["drip_freq"]) : 5.0f);
				op.p1[2] = od.has("seed") ? float(od["seed"]) : 0.0f;
				op.p1[3] = (od.has("keep_above") && !bool(od["keep_above"])) ? -1.0f : 1.0f;
			} break;
			case hf::HF_OP_PT_BOUND_SKIP: {
				if (od.has("center")) extract_vec3(od["center"], op.p0);
				else if (od.has("pos")) extract_vec3(od["pos"], op.p0);
				op.p0[3] = od.has("r") ? float(od["r"]) : (od.has("radius") ? float(od["radius"]) : 0.5f);
				op.p1[0] = od.has("margin") ? float(od["margin"]) : (od.has("pad") ? float(od["pad"]) : 0.08f);
				op.aux = od.has("skip_count") ? static_cast<uint32_t>(MAX(int(od["skip_count"]), 0)) : 0u;
			} break;
			case hf::HF_OP_ASYM_WARP: {
				if (od.has("seed")) op.p0[3] = float(od["seed"]);
				if (od.has("amp")) {
					Variant av = od["amp"];
					if (av.get_type() == Variant::FLOAT || av.get_type() == Variant::INT) {
						float a = float(av);
						op.p1[0] = a;
						op.p1[1] = a * 0.65f;
						op.p1[2] = a * 0.40f;
					} else {
						extract_vec3(av, op.p1, 0.01f, 0.008f, 0.005f);
					}
				}
				if (od.has("freq")) op.p1[3] = float(od["freq"]);
				else if (op.p1[3] < 0.1f) op.p1[3] = 5.0f;
			} break;
			case hf::HF_OP_THUMB_INDENT: {
				if (od.has("pos")) extract_vec3(od["pos"], op.p0);
				if (od.has("r")) op.p0[3] = float(od["r"]);
				else if (od.has("radius")) op.p0[3] = float(od["radius"]);
				op.combine_op = hf::HF_CSG_SMAX;
			} break;
			case hf::HF_OP_CLAY_ROUND: {
				if (od.has("r")) op.p0[3] = float(od["r"]);
				else if (od.has("radius")) op.p0[3] = float(od["radius"]);
			} break;
			case hf::HF_OP_SHELL_OFFSET: {
				if (od.has("offset")) op.p0[3] = float(od["offset"]);
				if (od.has("thickness")) op.p1[3] = float(od["thickness"]);
				else if (od.has("wall")) op.p1[3] = float(od["wall"]);
			} break;
			case hf::HF_OP_SYMMETRY_MIRROR: {
				if (od.has("pivot")) extract_vec3(od["pivot"], op.p0);
				else if (od.has("pos")) extract_vec3(od["pos"], op.p0);
				if (od.has("axes")) {
					Variant ax = od["axes"];
					if (ax.get_type() == Variant::STRING || ax.get_type() == Variant::STRING_NAME) {
						String s = String(ax).to_lower();
						uint32_t m = 0u;
						if (s.contains("x")) m |= 1u;
						if (s.contains("y")) m |= 2u;
						if (s.contains("z")) m |= 4u;
						op.aux = m;
					} else {
						op.aux = static_cast<uint32_t>(int(ax));
					}
				} else if (od.has("mask")) {
					op.aux = static_cast<uint32_t>(int(od["mask"]));
				}
			} break;
			case hf::HF_OP_POLAR_REPEAT: {
				if (od.has("center")) extract_vec3(od["center"], op.p0);
				else if (od.has("pos")) extract_vec3(od["pos"], op.p0);
				if (od.has("count")) op.p1[3] = float(od["count"]);
				else if (od.has("n")) op.p1[3] = float(od["n"]);
				if (od.has("radius_offset")) op.p2[0] = float(od["radius_offset"]);
				if (od.has("phase_deg")) op.p2[1] = float(od["phase_deg"]) * kDeg2Rad;
				else if (od.has("phase")) op.p2[1] = float(od["phase"]);
			} break;
			case hf::HF_OP_LOCAL_XFORM: {
				bool active = true;
				if (od.has("reset") && bool(od["reset"])) active = false;
				if (od.has("active")) active = bool(od["active"]);
				op.aux = active ? 1u : 0u;
				if (od.has("pos")) extract_vec3(od["pos"], op.p0);
				if (od.has("rot_deg")) {
					float rd[3];
					extract_vec3(od["rot_deg"], rd);
					op.p1[0] = rd[0] * kDeg2Rad;
					op.p1[1] = rd[1] * kDeg2Rad;
					op.p1[2] = rd[2] * kDeg2Rad;
				}
				if (od.has("scale")) extract_vec3(od["scale"], op.p2, 1.0f, 1.0f, 1.0f);
				else {
					op.p2[0] = 1.0f;
					op.p2[1] = 1.0f;
					op.p2[2] = 1.0f;
				}
			} break;
			case hf::HF_OP_SCULPT_PRESS: {
				if (od.has("pos")) extract_vec3(od["pos"], op.p0);
				op.p0[3] = od.has("r") ? float(od["r"]) : (od.has("radius") ? float(od["radius"]) : 0.012f);
				float n[3] = { 0.0f, 1.0f, 0.0f };
				if (od.has("normal")) extract_vec3(od["normal"], n, 0.0f, 1.0f, 0.0f);
				float nl = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
				if (nl > 1.0e-6f) {
					op.p1[0] = n[0] / nl;
					op.p1[1] = n[1] / nl;
					op.p1[2] = n[2] / nl;
				} else {
					op.p1[0] = 0.0f;
					op.p1[1] = 1.0f;
					op.p1[2] = 0.0f;
				}
				op.p1[3] = MAX(od.has("depth") ? float(od["depth"]) : 0.001f, 0.0f);
				op.p2[0] = od.has("h_flat") ? float(od["h_flat"]) : 0.018f;
				op.p2[1] = od.has("h_fall") ? float(od["h_fall"]) : 0.012f;
				op.p2[2] = od.has("rim_bulge") ? float(od["rim_bulge"]) : 0.0f;
				op.p2[3] = od.has("aspect") ? float(od["aspect"]) : 1.0f;
			} break;
			case hf::HF_OP_SCULPT_REVOLVE_PROFILE: {
				if (!od.has("vertices") || od["vertices"].get_type() != Variant::ARRAY) {
					r_err = "SCULPT_REVOLVE_PROFILE missing vertices array";
					return false;
				}
				Array verts_arr = od["vertices"];
				int n_verts = verts_arr.size();
				if (n_verts < 3 || n_verts > 128) {
					r_err = "SCULPT_REVOLVE_PROFILE vertex count must be in [3, 128]";
					return false;
				}
				uint32_t rev_ph = od.has("phase") ? static_cast<uint32_t>(CLAMP(int(od["phase"]), 0, 7)) : 0u;
				uint32_t n_poly_ops = static_cast<uint32_t>((n_verts + 2) / 3);
				uint32_t total_data_ops = 2u + n_poly_ops;
				float lip_b = MAX(od.has("lip_bound") ? float(od["lip_bound"]) : 1.0f, 1.0f);
				r_bp.lip_bound = MAX(r_bp.lip_bound, lip_b);

				hf::HFSdfOpPod hdr0;
				hdr0.op_code = hf::HF_OP_SCULPT_REVOLVE_PROFILE;
				hdr0.combine_op = total_data_ops;
				hdr0.mat_id = (rev_ph & 7u) | ((static_cast<uint32_t>(n_verts) & 0xFFu) << 8u);
				hdr0.aux = (1u << 31u);
				hdr0.p0[0] = od.has("r_a2_m") ? float(od["r_a2_m"]) : 0.0f;
				hdr0.p0[1] = od.has("r_phi2_rad") ? float(od["r_phi2_rad"]) : 0.0f;
				hdr0.p0[2] = od.has("r_a3_m") ? float(od["r_a3_m"]) : 0.0f;
				hdr0.p0[3] = od.has("r_phi3_rad") ? float(od["r_phi3_rad"]) : 0.0f;
				hdr0.p1[0] = od.has("y_b2_m") ? float(od["y_b2_m"]) : 0.0f;
				hdr0.p1[1] = od.has("y_psi2_rad") ? float(od["y_psi2_rad"]) : 0.0f;
				hdr0.p1[2] = od.has("y_b3_m") ? float(od["y_b3_m"]) : 0.0f;
				hdr0.p1[3] = od.has("y_psi3_rad") ? float(od["y_psi3_rad"]) : 0.0f;
				hdr0.p2[0] = od.has("r_env_m") ? float(od["r_env_m"]) : 0.025f;
				hdr0.p2[1] = od.has("y_env_lo_m") ? float(od["y_env_lo_m"]) : 0.02f;
				hdr0.p2[2] = od.has("y_env_hi_m") ? float(od["y_env_hi_m"]) : 0.06f;
				hdr0.p2[3] = 1.0f / lip_b;
				r_bp.ops.push_back(hdr0);

				hf::HFSdfOpPod hdr1;
				hdr1.op_code = hf::HF_OP_SCULPT_REVOLVE_PROFILE;
				if (od.has("pos")) extract_vec3(od["pos"], hdr1.p0);
				hdr1.p0[3] = od.has("total_arc_length_m") ? float(od["total_arc_length_m"]) : 0.30f;
				hdr1.p1[0] = od.has("throw_spacing_m") ? float(od["throw_spacing_m"]) : 0.004f;
				hdr1.p1[1] = od.has("throw_amp_m") ? float(od["throw_amp_m"]) : 0.0f;
				hdr1.p1[2] = od.has("throw_s_lo") ? float(od["throw_s_lo"]) : 0.0f;
				hdr1.p1[3] = od.has("throw_s_hi") ? float(od["throw_s_hi"]) : 0.0f;
				hdr1.p2[0] = od.has("trim_spacing_m") ? float(od["trim_spacing_m"]) : 0.003f;
				hdr1.p2[1] = od.has("trim_amp_m") ? float(od["trim_amp_m"]) : 0.0f;
				hdr1.p2[2] = od.has("trim_s_lo") ? float(od["trim_s_lo"]) : 0.0f;
				hdr1.p2[3] = od.has("trim_s_hi") ? float(od["trim_s_hi"]) : 0.0f;
				r_bp.ops.push_back(hdr1);

				// Auto-compute tight outer bounding cylinder & inscribed open-top cavity cylinder for Spike 5A tight-envelope skip!
				float max_r_v = 0.0f;
				float min_y_v = 1e6f;
				float max_y_v = -1e6f;
				std::vector<std::pair<float, float>> poly_ry;
				poly_ry.reserve(n_verts);
				for (int vi = 0; vi < n_verts; ++vi) {
					if (verts_arr[vi].get_type() == Variant::ARRAY) {
						Array ptv = verts_arr[vi];
						if (ptv.size() >= 2) {
							float rv = float(ptv[0]);
							float yv = float(ptv[1]);
							poly_ry.push_back({ rv, yv });
							max_r_v = MAX(max_r_v, rv);
							min_y_v = MIN(min_y_v, yv);
							max_y_v = MAX(max_y_v, yv);
						}
					}
				}
				float dr_pad = std::fabs(hdr0.p0[0]) + std::fabs(hdr0.p0[2]) + 0.004f;
				float dy_pad = std::fabs(hdr0.p1[0]) + std::fabs(hdr0.p1[2]) + 0.004f;
				float r_bb = od.has("r_max_bb") ? float(od["r_max_bb"]) : (max_r_v + dr_pad);
				float y_lo_bb = od.has("y_min_bb") ? float(od["y_min_bb"]) : (min_y_v - dy_pad);
				float y_hi_bb = od.has("y_max_bb") ? float(od["y_max_bb"]) : (max_y_v + dy_pad);
				float rel_shell = od.has("relief_shell_m") ? float(od["relief_shell_m"]) : 0.0025f;

				// Compute largest safe inscribed open-top cavity cylinder: r < r_air_safe && y > y_air_safe
				// Only valid for open hollow vessels (no solid vertex at r <= 1e-4 near top y_max_v).
				float r_air_safe = 0.0f;
				float y_air_safe = y_hi_bb;
				if (poly_ry.size() >= 6 && max_y_v > min_y_v + 0.02f) {
					float best_vol = 0.0f;
					for (int ti = 1; ti <= 8; ++ti) {
						float y_cand = min_y_v + (max_y_v - min_y_v) * (0.20f + 0.08f * float(ti));
						float min_r_above = 1e6f;
						for (const auto &pv : poly_ry) {
							if (pv.second >= y_cand - dy_pad) {
								min_r_above = MIN(min_r_above, pv.first);
							}
						}
						float safe_r = min_r_above - dr_pad - rel_shell - 0.003f;
						if (safe_r > 0.012f) {
							float vol = safe_r * safe_r * MAX(max_y_v - y_cand, 0.0f);
							if (vol > best_vol) {
								best_vol = vol;
								r_air_safe = safe_r;
								y_air_safe = y_cand + dy_pad + rel_shell + 0.003f;
							}
						}
					}
				}

				hf::HFSdfOpPod hdr2;
				hdr2.op_code = hf::HF_OP_SCULPT_REVOLVE_PROFILE;
				hdr2.p0[0] = od.has("trim_chatter_freq") ? float(od["trim_chatter_freq"]) : 0.0f;
				hdr2.p0[1] = od.has("trim_chatter_amp") ? float(od["trim_chatter_amp"]) : 0.0f;
				hdr2.p0[2] = r_bb;
				hdr2.p0[3] = y_lo_bb;
				hdr2.p1[0] = y_hi_bb;
				hdr2.p1[1] = od.has("axis_fade_radius_m") ? float(od["axis_fade_radius_m"]) : hdr0.p2[0];
				hdr2.p1[2] = rel_shell;
				hdr2.p1[3] = 0.0f;
				hdr2.p2[0] = r_air_safe;
				hdr2.p2[1] = y_air_safe;
				hdr2.p2[2] = rel_shell + 0.0035f;
				hdr2.p2[3] = 0.0f;
				r_bp.ops.push_back(hdr2);

				for (uint32_t c = 0u; c < n_poly_ops; ++c) {
					hf::HFSdfOpPod dop;
					dop.op_code = hf::HF_OP_SCULPT_REVOLVE_PROFILE;
					for (uint32_t l = 0u; l < 3u; ++l) {
						int vi = static_cast<int>(c * 3u + l);
						if (vi >= n_verts) {
							break;
						}
						if (verts_arr[vi].get_type() != Variant::ARRAY) {
							continue;
						}
						Array ptv = verts_arr[vi];
						float *dst = (l == 0u) ? dop.p0 : ((l == 1u) ? dop.p1 : dop.p2);
						if (ptv.size() >= 1) dst[0] = float(ptv[0]);
						if (ptv.size() >= 2) dst[1] = float(ptv[1]);
						if (ptv.size() >= 3) dst[2] = float(ptv[2]);
						if (ptv.size() >= 4) dst[3] = float(ptv[3]);
					}
					r_bp.ops.push_back(dop);
				}
				continue;
			}
			default:
				break;
		}
		r_bp.ops.push_back(op);
	}
	return true;
}

} // namespace

HFLuisaRenderer *HFLuisaRenderer::singleton = nullptr;

HFLuisaRenderer::HFLuisaRenderer() {
	singleton = this;
	output_texture.instantiate();
	_parse_cmdline_sdf_flags();
}

void HFLuisaRenderer::_parse_cmdline_sdf_flags() {
	OS *os = OS::get_singleton();
	if (!os) {
		return;
	}
	auto process_args = [&](const List<String> &args) {
		for (const String &raw : args) {
			if (raw.begins_with("--sdf-backend=")) {
				String v = raw.substr(14);
				spike2_params.sdf_backend = hf::parse_sdf_backend_mode(std::string(v.utf8().get_data()));
			} else if (raw.begins_with("--hf-sdf-backend=")) {
				String v = raw.substr(17);
				spike2_params.sdf_backend = hf::parse_sdf_backend_mode(std::string(v.utf8().get_data()));
			} else if (raw == "--legacy-sdf") {
				spike2_params.sdf_backend = hf::HF_SDF_BACKEND_LEGACY;
			} else if (raw == "--phasetree" || raw == "--phasetree-hybrid") {
				spike2_params.sdf_backend = hf::HF_SDF_BACKEND_PHASETREE_HYBRID;
			} else if (raw == "--phasetree-brick") {
				spike2_params.sdf_backend = hf::HF_SDF_BACKEND_PHASETREE_BRICK;
			} else if (raw.begins_with("--phasetree-refract=")) {
				String v = raw.substr(20).to_lower();
				if (v == "0" || v == "false" || v == "off") spike2_params.pt_flags &= ~hf::kPtOptRefract;
				else spike2_params.pt_flags |= hf::kPtOptRefract;
			} else if (raw.begins_with("--phasetree-cross-shade=")) {
				String v = raw.substr(24).to_lower();
				if (v == "0" || v == "false" || v == "off") spike2_params.pt_flags &= ~hf::kPtOptCrossPhaseShade;
				else spike2_params.pt_flags |= hf::kPtOptCrossPhaseShade;
			} else if (raw.begins_with("--phasetree-split=")) {
				spike2_params.compare_split_x = CLAMP(raw.substr(18).to_float(), 0.0f, 1.0f);
			}
		}
	};
	process_args(os->get_cmdline_args());
	process_args(os->get_cmdline_user_args());
}

HFLuisaRenderer::~HFLuisaRenderer() {
	shutdown();
	if (singleton == this) {
		singleton = nullptr;
	}
}

bool HFLuisaRenderer::_ensure_device_rt() {
	if (initialized) {
		return true;
	}

#ifndef VULKAN_ENABLED
	ERR_FAIL_V_MSG(false, "HFLuisaRenderer: requires a Vulkan-enabled Godot build.");
#else
	RenderingDevice *rd = RenderingDevice::get_singleton();
	ERR_FAIL_NULL_V_MSG(rd, false, "HFLuisaRenderer: RenderingDevice singleton is null (cannot run under --headless / dummy driver).");

	RenderingContextDriver *ctx = rd->get_context_driver();
	RenderingContextDriverVulkan *vk_ctx = dynamic_cast<RenderingContextDriverVulkan *>(ctx);
	ERR_FAIL_NULL_V_MSG(vk_ctx, false, "HFLuisaRenderer: active RenderingContextDriver is not Vulkan.");

	VkInstance vk_instance = (VkInstance)rd->get_driver_resource(RenderingDevice::DRIVER_RESOURCE_TOPMOST_OBJECT);
	VkPhysicalDevice vk_physical_device = (VkPhysicalDevice)rd->get_driver_resource(RenderingDevice::DRIVER_RESOURCE_PHYSICAL_DEVICE);
	VkDevice vk_device = (VkDevice)rd->get_driver_resource(RenderingDevice::DRIVER_RESOURCE_LOGICAL_DEVICE);

	ERR_FAIL_COND_V_MSG(vk_instance == VK_NULL_HANDLE, false, "HFLuisaRenderer: Godot VkInstance is null.");
	ERR_FAIL_COND_V_MSG(vk_physical_device == VK_NULL_HANDLE, false, "HFLuisaRenderer: Godot VkPhysicalDevice is null.");
	ERR_FAIL_COND_V_MSG(vk_device == VK_NULL_HANDLE, false, "HFLuisaRenderer: Godot VkDevice is null.");

	VkQueue vk_queue = (VkQueue)rd->get_driver_resource(RenderingDevice::DRIVER_RESOURCE_COMMAND_QUEUE, RID(), 0);
	uint32_t queue_family = (uint32_t)rd->get_driver_resource(RenderingDevice::DRIVER_RESOURCE_QUEUE_FAMILY);
	ERR_FAIL_COND_V_MSG(vk_queue == VK_NULL_HANDLE, false, "HFLuisaRenderer: Godot VkQueue is null.");

	negotiated_api_version = vk_ctx->application_api_version_get();
	if (negotiated_api_version < VK_API_VERSION_1_3) {
		ERR_FAIL_V_MSG(false, vformat("HFLuisaRenderer: Vulkan instance API version %d.%d.%d is below 1.3 (required by LuisaCompute).", VK_API_VERSION_MAJOR(negotiated_api_version), VK_API_VERSION_MINOR(negotiated_api_version), VK_API_VERSION_PATCH(negotiated_api_version)));
	}

	// Query real physical device Vulkan 1.2/1.3 features instead of hardcoding true (safe on non-NV GPUs/drivers).
	VkPhysicalDeviceVulkan13Features vk13_feats = {};
	vk13_feats.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
	VkPhysicalDeviceVulkan12Features vk12_feats = {};
	vk12_feats.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
	vk12_feats.pNext = &vk13_feats;
	VkPhysicalDeviceFeatures2 vk2_feats = {};
	vk2_feats.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
	vk2_feats.pNext = &vk12_feats;
	vkGetPhysicalDeviceFeatures2(vk_physical_device, &vk2_feats);

	ERR_FAIL_COND_V_MSG(vk13_feats.synchronization2 == VK_FALSE || vk12_feats.timelineSemaphore == VK_FALSE, false,
			"HFLuisaRenderer: GPU/driver lacks mandatory Vulkan 1.3 synchronization2 or timelineSemaphore features.");

	HFLuisaVulkanConfigExt::GodotVulkanHandles handles;
	handles.instance = vk_instance;
	handles.api_version = negotiated_api_version;
	handles.physical_device = vk_physical_device;
	handles.device = vk_device;
	handles.graphics_queue = vk_queue;
	handles.compute_queue = vk_queue;
	handles.copy_queue = vk_queue;
	handles.graphics_queue_family_index = queue_family;
	handles.compute_queue_family_index = queue_family;
	handles.copy_queue_family_index = queue_family;
	handles.synchronization2 = (vk13_feats.synchronization2 == VK_TRUE);
	handles.timeline_semaphore = (vk12_feats.timelineSemaphore == VK_TRUE);
	handles.shader_storage_image_read_without_format = (vk2_feats.features.shaderStorageImageReadWithoutFormat == VK_TRUE);
	handles.shader_storage_image_write_without_format = (vk2_feats.features.shaderStorageImageWriteWithoutFormat == VK_TRUE);

	// Keep runtime DLL search anchored at exe_dir, but route mutable Strict-XIR .cache/ to writable user data dir
	// so read-only install folders (e.g. Steam Program Files) never fail cache writes or cold-recompile every boot.
	String exe_dir_str = OS::get_singleton()->get_executable_path().get_base_dir();
	String cache_dir_str = OS::get_singleton()->get_user_data_dir().path_join("luisa_cache");
	if (DirAccess::make_dir_recursive_absolute(cache_dir_str) != OK || !DirAccess::dir_exists_absolute(cache_dir_str)) {
		cache_dir_str = OS::get_singleton()->get_cache_path().path_join("HatFactory").path_join("luisa_cache");
		DirAccess::make_dir_recursive_absolute(cache_dir_str);
	}
	CharString exe_dir = exe_dir_str.utf8();
	CharString cache_dir = cache_dir_str.utf8();
	if (DirAccess::dir_exists_absolute(cache_dir_str)) {
		luisa_context = new Context(luisa::string_view(exe_dir.get_data()), luisa::string_view(cache_dir.get_data()));
	} else {
		luisa_context = new Context(exe_dir.get_data());
	}

	HFLuisaVulkanConfigExt *ext = new HFLuisaVulkanConfigExt(handles, &shared_output_state);
	DeviceConfig config;
	config.extension = luisa::unique_ptr<DeviceConfigExt>(ext);
	config.headless = true;

	luisa_device = new Device(luisa_context->create_device("vk", &config));
	luisa_stream = new Stream(luisa_device->create_stream(StreamTag::COMPUTE));

	gpu_profiler.initialize(vk_physical_device, vk_device, queue_family);

	uint32_t init_scene_mode = 0u;
	{
		MutexLock lock(params_mtx);
		init_scene_mode = sparse_params.scene_mode;
	}
	shader_compile_ms = 0.0;
	initialized = true;

	if (!_ensure_active_pipeline_rt(init_scene_mode)) {
		initialized = false;
		ERR_FAIL_V_MSG(false, "HFLuisaRenderer: failed to initialize active Strict-XIR pipeline.");
	}

	print_line(vformat("HFLuisaRenderer: initialized single-VkDevice LuisaCompute Vulkan %d.%d.%d (GPU=%s, pipeline=%s, Strict-XIR compiled in %.1f ms).",
			VK_API_VERSION_MAJOR(negotiated_api_version),
			VK_API_VERSION_MINOR(negotiated_api_version),
			VK_API_VERSION_PATCH(negotiated_api_version),
			String::utf8(gpu_profiler.get_gpu_name().c_str()),
			spike2_active ? "Spike2-3Cascade-GBuffer (322M voxels)" : "Spike1-DualPath (151M voxels)",
			shader_compile_ms));
	return true;
#endif
}

bool HFLuisaRenderer::_ensure_active_pipeline_rt(uint32_t p_scene_mode) {
	if (!luisa_device || !luisa_stream) {
		return false;
	}
	const bool want_s2 = (p_scene_mode == 2u);
	if (want_s2) {
		if (sparse_pipeline.is_ready()) {
			luisa_stream->synchronize();
			sparse_pipeline.release();
		}
		if (!voxel_field.is_ready()) {
			double c1 = 0.0;
			if (!voxel_field.initialize(*luisa_device, *luisa_stream, &c1)) {
				return false;
			}
			shader_compile_ms += c1;
		}
		if (!scene_manager.is_ready()) {
			double c_sc = 0.0;
			if (!scene_manager.initialize(*luisa_device, &c_sc)) {
				return false;
			}
			shader_compile_ms += c_sc;
		}
		if (!gbuffer_pipeline.is_ready()) {
			double c2 = 0.0;
			if (!gbuffer_pipeline.initialize(*luisa_device, &c2)) {
				return false;
			}
			shader_compile_ms += c2;
		}
		if (output_width > 0u && output_height > 0u) {
			if (!gbuffer_pipeline.ensure_screen_targets(*luisa_device, output_width, output_height)) {
				return false;
			}
		}
		spike2_active = true;
		return true;
	}

	// Spike 1 legacy compatibility mode (scene_mode == 0 or 1)
	if (gbuffer_pipeline.is_ready() || scene_manager.is_ready() || voxel_field.is_ready()) {
		luisa_stream->synchronize();
		gbuffer_pipeline.release();
		scene_manager.release();
		voxel_field.release();
	}
	if (!sparse_pipeline.is_ready()) {
		double c1 = 0.0;
		if (!sparse_pipeline.initialize(*luisa_device, *luisa_stream, &c1)) {
			return false;
		}
		shader_compile_ms += c1;
	}
	if (!whitebox_pipeline.is_compiled()) {
		double c2 = 0.0;
		if (!whitebox_pipeline.compile(*luisa_device, &c2)) {
			return false;
		}
		shader_compile_ms += c2;
	}
	if (output_width > 0u && output_height > 0u) {
		if (!sparse_pipeline.ensure_screen_targets(*luisa_device, output_width, output_height)) {
			return false;
		}
	}
	spike2_active = false;
	return true;
}

void HFLuisaRenderer::_destroy_output_rt() {
	if (luisa_stream) {
		luisa_stream->synchronize();
	}
	shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
	shared_output_state.output_texture_handle.store(0u, std::memory_order_release);
	shared_output_state.output_initialized_for_godot.store(false, std::memory_order_release);

	if (output_image) {
		delete output_image;
		output_image = nullptr;
	}

	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (rd && output_rd_rid.is_valid()) {
		if (rd->texture_is_valid(output_rd_rid)) {
			rd->free_rid(output_rd_rid);
		}
		output_rd_rid = RID();
	}

	output_width = 0u;
	output_height = 0u;
}

bool HFLuisaRenderer::_create_or_resize_output_rt(uint32_t p_width, uint32_t p_height) {
	ERR_FAIL_COND_V(!initialized || !luisa_device, false);
	p_width = MAX(p_width, 64u);
	p_height = MAX(p_height, 64u);

	if (output_image && output_rd_rid.is_valid() && output_width == p_width && output_height == p_height) {
		return true;
	}

	if (luisa_stream) {
		luisa_stream->synchronize();
	}
	RID old_rd_rid = output_rd_rid;
	luisa::compute::Image<float> *old_image = output_image;

	RenderingDevice *rd = RenderingDevice::get_singleton();
	ERR_FAIL_NULL_V(rd, false);

	RenderingDevice::TextureFormat tf;
	tf.texture_type = RenderingDevice::TEXTURE_TYPE_2D;
	tf.format = RenderingDevice::DATA_FORMAT_R8G8B8A8_UNORM;
	tf.width = p_width;
	tf.height = p_height;
	tf.depth = 1;
	tf.array_layers = 1;
	tf.mipmaps = 1;
	tf.samples = RenderingDevice::TEXTURE_SAMPLES_1;
	tf.usage_bits =
			RenderingDevice::TEXTURE_USAGE_SAMPLING_BIT |
			RenderingDevice::TEXTURE_USAGE_STORAGE_BIT |
			RenderingDevice::TEXTURE_USAGE_CAN_COPY_FROM_BIT |
			RenderingDevice::TEXTURE_USAGE_CAN_COPY_TO_BIT;
	tf.shareable_formats.push_back(RenderingDevice::DATA_FORMAT_R8G8B8A8_UNORM);
	tf.shareable_formats.push_back(RenderingDevice::DATA_FORMAT_R8G8B8A8_SRGB);

	RenderingDevice::TextureView tv;
	RID new_rd_rid = rd->texture_create(tf, tv);
	if (!new_rd_rid.is_valid()) {
		ERR_FAIL_V_MSG(false, "HFLuisaRenderer: RenderingDevice::texture_create() failed.");
	}

	uint64_t native_vk_image = rd->get_driver_resource(RenderingDevice::DRIVER_RESOURCE_TEXTURE, new_rd_rid, 0);
	if (native_vk_image == 0u) {
		rd->free_rid(new_rd_rid);
		ERR_FAIL_V_MSG(false, "HFLuisaRenderer: DRIVER_RESOURCE_TEXTURE returned null VkImage.");
	}

	NativeResourceExt *native_ext = luisa_device->extension<NativeResourceExt>();
	if (!native_ext) {
		rd->free_rid(new_rd_rid);
		ERR_FAIL_V_MSG(false, "HFLuisaRenderer: LuisaCompute NativeResourceExt unavailable.");
	}

	luisa::compute::Image<float> *new_image = new luisa::compute::Image<float>(
			native_ext->create_native_image<float>(
					reinterpret_cast<void *>(native_vk_image),
					p_width,
					p_height,
					PixelStorage::BYTE4,
					1u,
					nullptr));
	if (!new_image || !(*new_image)) {
		delete new_image;
		rd->free_rid(new_rd_rid);
		ERR_FAIL_V_MSG(false, "HFLuisaRenderer: NativeResourceExt::create_native_image() failed.");
	}

	bool targets_ok = spike2_active
			? gbuffer_pipeline.ensure_screen_targets(*luisa_device, p_width, p_height)
			: sparse_pipeline.ensure_screen_targets(*luisa_device, p_width, p_height);
	if (!targets_ok) {
		delete new_image;
		rd->free_rid(new_rd_rid);
		ERR_FAIL_V_MSG(false, "HFLuisaRenderer: failed to allocate screen G-Buffer targets.");
	}

	output_image = new_image;
	output_rd_rid = new_rd_rid;
	output_width = p_width;
	output_height = p_height;

	shared_output_state.output_initialized_for_godot.store(false, std::memory_order_release);
	shared_output_state.output_texture_handle.store(output_image->handle(), std::memory_order_release);

	_dispatch_frame_rt(0.0f, true);

	if (!output_texture.is_valid()) {
		output_texture.instantiate();
	}
	output_texture->_set_texture_rd_rid(output_rd_rid);

	if (old_image) {
		delete old_image;
	}
	if (old_rd_rid.is_valid() && rd->texture_is_valid(old_rd_rid)) {
		rd->free_rid(old_rd_rid);
	}
	return true;
}

void HFLuisaRenderer::_dispatch_frame_rt(float p_time_sec, bool p_synchronize) {
	if (!initialized || !luisa_stream || !output_image || output_width == 0u || output_height == 0u) {
		return;
	}
	HFSparseVoxelParams s_snap;
	HFWhiteboxParams w_snap;
	hf::HFSpike2Params s2_snap;
	{
		MutexLock lock(params_mtx);
		sparse_params.time_sec = p_time_sec;
		whitebox_params.time_sec = p_time_sec;
		spike2_params.time_sec = p_time_sec;
		s_snap = sparse_params;
		w_snap = whitebox_params;
		s2_snap = spike2_params;
	}

	if (!_ensure_active_pipeline_rt(s_snap.scene_mode)) {
		return;
	}

	const uint64_t f_idx = frame_count.load(std::memory_order_relaxed);
	uint64_t t0 = Time::get_singleton()->get_ticks_usec();

	if (spike2_active) {
		// Ensure 3-cascade static world builds BEFORE enabling output_write_pass_active!
		shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
		voxel_field.ensure_world_ready(*luisa_stream, s2_snap);

		HFS2MarkerHooks markers = {};
		const HFS2MarkerHooks *marker_ptr = nullptr;
		if (gpu_profiler.is_valid()) {
			hf::HFWorldFieldStats ws = voxel_field.get_stats();
			HFGpuProfiler::FrameMetadata meta;
			meta.frame_index = f_idx;
			meta.width = output_width;
			meta.height = output_height;
			meta.render_mode = HF_RENDER_SPARSE_RAYMARCH;
			meta.scene_mode = 2u;
			meta.active_bricks = ws.active_bricks_total;
			meta.dirty_bricks = ws.dirty_bricks_last;
			meta.visible_bricks = ws.active_bricks_total;
			meta.vram_total_mb = ws.vram_total_mb + gbuffer_pipeline.get_vram_gbuffer_mb() + scene_manager.get_stats().vram_scene_mb;
			meta.expected_queries = 8u;
			markers.user = &gpu_profiler;
			markers.slot = gpu_profiler.begin_frame(meta);
			markers.begin_cmd = &hf_profiler_begin_cb;
			markers.mark_cmd = &hf_profiler_mark_cb;
			marker_ptr = &markers;
		}
		shared_output_state.output_write_pass_active.store(true, std::memory_order_release);
		gbuffer_pipeline.dispatch_frame(
				*luisa_stream,
				voxel_field,
				scene_manager,
				*output_image,
				output_width,
				output_height,
				s2_snap,
				f_idx,
				marker_ptr,
				p_synchronize,
				&shared_output_state.output_write_pass_active);
		shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
		if (p_synchronize && gpu_profiler.is_valid()) {
			gpu_profiler.harvest_ready(true);
		}
	} else if (s_snap.render_mode == HF_RENDER_WHITEBOX_FALLBACK) {
		shared_output_state.output_write_pass_active.store(true, std::memory_order_release);
		whitebox_pipeline.dispatch(*luisa_stream, *output_image, output_width, output_height, w_snap, p_synchronize);
		shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
	} else {
		shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
		sparse_pipeline.ensure_world_ready(*luisa_stream, s_snap);

		HFPassMarkerHooks markers = {};
		const HFPassMarkerHooks *marker_ptr = nullptr;
		if (gpu_profiler.is_valid()) {
			HFSparseVoxelStats vstats = sparse_pipeline.get_stats();
			HFGpuProfiler::FrameMetadata meta;
			meta.frame_index = f_idx;
			meta.width = output_width;
			meta.height = output_height;
			meta.render_mode = s_snap.render_mode;
			meta.scene_mode = s_snap.scene_mode;
			meta.active_bricks = vstats.active_bricks;
			meta.dirty_bricks = vstats.dirty_bricks_last;
			meta.visible_bricks = vstats.visible_bricks_last;
			meta.vram_total_mb = vstats.vram_total_mb;
			markers.user = &gpu_profiler;
			markers.slot = gpu_profiler.begin_frame(meta);
			markers.begin_cmd = &hf_profiler_begin_cb;
			markers.mark_cmd = &hf_profiler_mark_cb;
			marker_ptr = &markers;
		}
		shared_output_state.output_write_pass_active.store(true, std::memory_order_release);
		sparse_pipeline.dispatch_frame(
				*luisa_stream,
				*output_image,
				output_width,
				output_height,
				s_snap,
				f_idx,
				marker_ptr,
				p_synchronize);
		shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
		if (p_synchronize && gpu_profiler.is_valid()) {
			gpu_profiler.harvest_ready(true);
		}
	}

	uint64_t t1 = Time::get_singleton()->get_ticks_usec();
	last_dispatch_us.store(t1 - t0, std::memory_order_relaxed);
	frame_count.fetch_add(1u, std::memory_order_relaxed);
}

void HFLuisaRenderer::_rt_initialize(int p_width, int p_height) {
	bool ok = false;
	if (_ensure_device_rt()) {
		ok = _create_or_resize_output_rt(
				static_cast<uint32_t>(MAX(p_width, 64)),
				static_cast<uint32_t>(MAX(p_height, 64)));
	}
	last_op_ok.store(ok, std::memory_order_release);
}

void HFLuisaRenderer::_rt_render_frame(float p_time_sec) {
	render_pending.store(false, std::memory_order_release);
	_dispatch_frame_rt(p_time_sec, false);
}

void HFLuisaRenderer::_rt_step_frames(int p_count, float p_dt) {
	if (!initialized || !luisa_stream) {
		return;
	}
	float t = 0.0f;
	{
		MutexLock lock(params_mtx);
		t = spike2_active ? spike2_params.time_sec : sparse_params.time_sec;
	}
	int n = MAX(p_count, 1);
	for (int i = 0; i < n; ++i) {
		t += p_dt;
		_dispatch_frame_rt(t, false);
	}
	luisa_stream->synchronize();
	if (spike2_active) {
		voxel_field.refresh_gpu_counters(*luisa_stream);
		scene_manager.refresh_gpu_counters(*luisa_stream);
	} else {
		sparse_pipeline.refresh_gpu_counters(*luisa_stream);
	}
	gpu_profiler.harvest_ready(true);
}

void HFLuisaRenderer::_rt_resize(int p_width, int p_height) {
	bool ok = false;
	if (initialized) {
		ok = _create_or_resize_output_rt(
				static_cast<uint32_t>(MAX(p_width, 64)),
				static_cast<uint32_t>(MAX(p_height, 64)));
	}
	last_op_ok.store(ok, std::memory_order_release);
}

void HFLuisaRenderer::_rt_rebuild_world() {
	if (!initialized || !luisa_stream) {
		return;
	}
	HFSparseVoxelParams snap;
	hf::HFSpike2Params s2_snap;
	{
		MutexLock lock(params_mtx);
		snap = sparse_params;
		s2_snap = spike2_params;
	}
	if (!_ensure_active_pipeline_rt(snap.scene_mode)) {
		return;
	}
	shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
	if (spike2_active) {
		voxel_field.rebuild_world(*luisa_stream, s2_snap);
	} else {
		sparse_pipeline.rebuild_world(*luisa_stream, snap.scene_mode, snap);
	}
}

void HFLuisaRenderer::_rt_clear_brushes() {
	if (!initialized || !luisa_stream) {
		return;
	}
	if (spike2_active) {
		_rt_clear_dynamic_voxels();
		return;
	}
	sparse_pipeline.clear_persistent_brushes();
	HFSparseVoxelParams snap;
	{
		MutexLock lock(params_mtx);
		snap = sparse_params;
	}
	shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
	sparse_pipeline.rebuild_world(*luisa_stream, snap.scene_mode, snap);
}

void HFLuisaRenderer::_rt_clear_dynamic_voxels() {
	if (!initialized || !luisa_stream) {
		return;
	}
	hf::HFSpike2Params s2_snap;
	{
		MutexLock lock(params_mtx);
		s2_snap = spike2_params;
	}
	shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
	if (voxel_field.is_ready()) {
		voxel_field.clear_dynamic_voxels(*luisa_stream, s2_snap);
	}
}

void HFLuisaRenderer::_rt_reset_profiler() {
	if (luisa_stream) {
		luisa_stream->synchronize();
	}
	gpu_profiler.harvest_ready(true);
	gpu_profiler.clear_history();
}

void HFLuisaRenderer::_rt_harvest_profiler() {
	if (luisa_stream) {
		luisa_stream->synchronize();
		if (spike2_active && voxel_field.is_ready()) {
			voxel_field.refresh_gpu_counters(*luisa_stream);
			scene_manager.refresh_gpu_counters(*luisa_stream);
		} else if (sparse_pipeline.is_ready()) {
			sparse_pipeline.refresh_gpu_counters(*luisa_stream);
		}
	}
	gpu_profiler.harvest_ready(true);
}

void HFLuisaRenderer::_rt_export_json(const String &p_path) {
	_rt_harvest_profiler();
	HFGpuProfiler::ExportExtraInfo extra;
	if (spike2_active && voxel_field.is_ready()) {
		hf::HFWorldFieldStats ws = voxel_field.get_stats();
		hf::HFSceneManagerStats sc = scene_manager.get_stats();
		uint32_t gb_mb = gbuffer_pipeline.get_vram_gbuffer_mb();
		uint32_t svar = 0u;
		{
			MutexLock lock(params_mtx);
			svar = spike2_params.scene_variant;
		}
		if (svar == 6u) {
			extra.spike_id = "spike-06";
			extra.scene_id = "ts_06_playable_bridge_arena";
		} else if (svar == 5u) {
			extra.spike_id = "spike-05";
			extra.scene_id = "ts_05_semantic_deformation_theater";
		} else if (svar == 3u || svar == 4u) {
			extra.spike_id = "spike-04";
			extra.scene_id = "ts_04_lookdev_stage";
		} else if (svar == 1u || svar == 2u) {
			extra.spike_id = "spike-03";
			extra.scene_id = "ts_03_dsl_scene_workbench";
		} else {
			extra.spike_id = "spike-02";
			extra.scene_id = "ts_02_sparse_voxel_sandbox";
		}
		extra.logical_voxels = ws.logical_voxels;
		extra.logical_bricks = ws.logical_bricks;
		extra.pool_capacity = ws.pool_capacity;
		extra.active_bricks = ws.active_bricks_total;
		extra.active_bricks_c0 = ws.active_bricks_cascade[0];
		extra.active_bricks_c1 = ws.active_bricks_cascade[1];
		extra.active_bricks_c2 = ws.active_bricks_cascade[2];
		extra.free_bricks = ws.free_bricks;
		extra.deferred_dirty_bricks = ws.deferred_dirty_bricks;
		extra.reclaimed_bricks_total = ws.reclaimed_bricks_total;
		extra.vram_brick_pool_mb = ws.vram_sdf_atlas_mb + ws.vram_attr_atlas_mb + ws.vram_index_queues_mb;
		extra.vram_gbuffer_mb = gb_mb;
		extra.vram_splat_mb = sc.vram_scene_mb;
		extra.vram_total_mb = extra.vram_brick_pool_mb + gb_mb + sc.vram_scene_mb;
	} else {
		HFSparseVoxelStats vs = sparse_pipeline.get_stats();
		extra.spike_id = "spike-01";
		extra.logical_voxels = vs.logical_voxels;
		extra.logical_bricks = vs.logical_bricks;
		extra.pool_capacity = vs.pool_capacity;
		extra.active_bricks = vs.active_bricks;
		extra.vram_brick_pool_mb = vs.vram_brick_pool_mb;
		extra.vram_gbuffer_mb = vs.vram_gbuffer_mb;
		extra.vram_splat_mb = vs.vram_splat_mb;
		extra.vram_total_mb = vs.vram_total_mb;
	}
	CharString utf8 = p_path.utf8();
	bool ok = gpu_profiler.export_json(std::string(utf8.get_data()), extra);
	last_op_ok.store(ok, std::memory_order_release);
}

void HFLuisaRenderer::_rt_export_csv(const String &p_path) {
	if (luisa_stream) {
		luisa_stream->synchronize();
	}
	gpu_profiler.harvest_ready(true);
	CharString utf8 = p_path.utf8();
	bool ok = gpu_profiler.export_csv(std::string(utf8.get_data()));
	last_op_ok.store(ok, std::memory_order_release);
}

void HFLuisaRenderer::_rt_run_benchmark(int p_scene_mode, int p_render_mode, int p_width, int p_height, int p_warmup, int p_samples) {
	last_op_ok.store(false, std::memory_order_release);
	if (!initialized || !luisa_stream) {
		return;
	}
	uint32_t clamped_scene = static_cast<uint32_t>(CLAMP(p_scene_mode, 0, 2));
	{
		MutexLock lock(params_mtx);
		sparse_params.scene_mode = clamped_scene;
		sparse_params.render_mode = static_cast<uint32_t>(CLAMP(p_render_mode, 0, 3));
		if (clamped_scene == HF_SCENE_STRESS_150M) {
			sparse_params.camera_dist = 18.5f;
			sparse_params.camera_pitch_deg = 42.0f;
			sparse_params.camera_target_x = 0.0f;
			sparse_params.camera_target_y = 1.6f;
			sparse_params.camera_target_z = 0.0f;
		} else if (clamped_scene == HF_SCENE_HERO_GATE1C) {
			sparse_params.camera_dist = 4.8f;
			sparse_params.camera_pitch_deg = 55.0f;
			sparse_params.camera_target_x = 0.0f;
			sparse_params.camera_target_y = 0.75f;
			sparse_params.camera_target_z = 0.0f;
		}
	}

	if (!_ensure_active_pipeline_rt(clamped_scene)) {
		return;
	}

	uint32_t w = static_cast<uint32_t>(MAX(p_width, 64));
	uint32_t h = static_cast<uint32_t>(MAX(p_height, 64));
	if (!_create_or_resize_output_rt(w, h)) {
		return;
	}

	shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
	if (spike2_active) {
		hf::HFSpike2Params s2_snap;
		{
			MutexLock lock(params_mtx);
			s2_snap = spike2_params;
		}
		voxel_field.ensure_world_ready(*luisa_stream, s2_snap);
	} else {
		HFSparseVoxelParams snap;
		{
			MutexLock lock(params_mtx);
			snap = sparse_params;
		}
		sparse_pipeline.rebuild_world(*luisa_stream, snap.scene_mode, snap);
	}

	gpu_profiler.harvest_ready(true);
	gpu_profiler.clear_history();

	const int warmup = MAX(p_warmup, 4);
	const int samples = MAX(p_samples, 16);
	float t = 0.0f;
	for (int i = 0; i < warmup; ++i) {
		t += 0.016f;
		_dispatch_frame_rt(t, false);
	}
	luisa_stream->synchronize();
	gpu_profiler.harvest_ready(true);
	gpu_profiler.clear_history();

	for (int i = 0; i < samples; ++i) {
		t += 0.016f;
		_dispatch_frame_rt(t, false);
	}
	luisa_stream->synchronize();
	if (spike2_active) {
		voxel_field.refresh_gpu_counters(*luisa_stream);
		scene_manager.refresh_gpu_counters(*luisa_stream);
	} else {
		sparse_pipeline.refresh_gpu_counters(*luisa_stream);
	}
	gpu_profiler.harvest_ready(true);

	{
		MutexLock lock(params_mtx);
		benchmark_result_cache = _build_perf_dict_locked();
	}
	last_op_ok.store(true, std::memory_order_release);
}

void HFLuisaRenderer::_rt_save_screenshot(const String &p_path) {
	last_op_ok.store(false, std::memory_order_release);
	if (!initialized || !luisa_stream || !output_image || output_width == 0u || output_height == 0u) {
		return;
	}
	luisa_stream->synchronize();
	const size_t byte_count = size_t(output_width) * size_t(output_height) * 4u;
	Vector<uint8_t> buf;
	buf.resize(static_cast<int64_t>(byte_count));
	shared_output_state.output_write_pass_active.store(true, std::memory_order_release);
	*luisa_stream << output_image->copy_to(buf.ptrw()) << synchronize();
	shared_output_state.output_write_pass_active.store(false, std::memory_order_release);

	Ref<::Image> img = ::Image::create_from_data(int(output_width), int(output_height), false, ::Image::FORMAT_RGBA8, buf);
	if (img.is_valid()) {
		Error err = img->save_png(p_path);
		last_op_ok.store(err == OK, std::memory_order_release);
	}
}

void HFLuisaRenderer::_rt_pick_world_pos(float p_u, float p_v) {
	Dictionary out;
	out["hit"] = false;
	if (initialized && luisa_stream && spike2_active && gbuffer_pipeline.is_ready()) {
		hf::HFSpike2Params s2_snap;
		{
			MutexLock lock(params_mtx);
			s2_snap = spike2_params;
		}
		shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
		hf::HFPickResult r = gbuffer_pipeline.pick_screen_uv(*luisa_stream, p_u, p_v, s2_snap);
		out["hit"] = r.hit;
		out["depth"] = r.depth;
		out["pos"] = Vector3(r.px, r.py, r.pz);
		out["normal"] = Vector3(r.nx, r.ny, r.nz);
		out["cascade"] = static_cast<int>(r.cascade_id);
		out["mat_id"] = static_cast<int>(r.mat_id);
		out["entity_id"] = static_cast<int>(r.entity_id);
		out["part_id"] = static_cast<int>(r.part_id);
	}
	MutexLock lock(params_mtx);
	pick_result_cache = out;
}

void HFLuisaRenderer::_rt_probe_seam_continuity() {
	Dictionary out;
	if (initialized && luisa_stream && spike2_active && gbuffer_pipeline.is_ready()) {
		hf::HFSpike2Params s2_snap;
		{
			MutexLock lock(params_mtx);
			s2_snap = spike2_params;
		}
		shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
		hf::HFSeamContinuityReport rep = gbuffer_pipeline.probe_seam_continuity(*luisa_stream, s2_snap);
		out["brick_boundary_pairs"] = static_cast<int>(rep.brick_boundary_pairs);
		out["brick_seam_violations"] = static_cast<int>(rep.brick_seam_violations);
		out["brick_max_normal_angle_deg"] = rep.brick_max_normal_angle_deg;
		out["brick_p95_normal_angle_deg"] = rep.brick_p95_normal_angle_deg;
		out["cascade_boundary_pairs"] = static_cast<int>(rep.cascade_boundary_pairs);
		out["cascade_hole_count"] = static_cast<int>(rep.cascade_hole_count);
		out["cascade_max_normal_angle_deg"] = rep.cascade_max_normal_angle_deg;
		out["cascade_max_depth_jump_m"] = rep.cascade_max_depth_jump_m;
	}
	MutexLock lock(params_mtx);
	seam_result_cache = out;
}

void HFLuisaRenderer::_rt_stamp_blueprint_to_world() {
	Dictionary out;
	out["ok"] = false;
	out["stamp_ms"] = 0.0;
	if (initialized && luisa_stream) {
		hf::HFSpike2Params s2_snap;
		hf::HFWorldStampPod stamp_snap;
		{
			MutexLock lock(params_mtx);
			s2_snap = spike2_params;
			stamp_snap = pending_stamp_pod;
		}
		if (_ensure_active_pipeline_rt(2u) && voxel_field.is_ready() && scene_manager.is_ready()) {
			shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
			double ms = voxel_field.stamp_world_from_scene(*luisa_stream, scene_manager, stamp_snap, s2_snap);
			if (ms >= 0.0) {
				out["ok"] = true;
				out["stamp_ms"] = ms;
			}
		}
	}
	MutexLock lock(params_mtx);
	stamp_result_cache = out;
}

void HFLuisaRenderer::_rt_analyze_silhouette_metrics(int p_body_entity_id, int p_hat_entity_id) {
	Dictionary out;
	out["body_pixels"] = 0;
	out["hat_pixels"] = 0;
	out["total_pixels"] = 0;
	out["hat_area_ratio"] = 0.0;
	out["mask_64x64"] = PackedByteArray();
	if (initialized && luisa_stream && spike2_active && gbuffer_pipeline.is_ready()) {
		shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
		hf::HFSilhouetteAnalysisResult res = gbuffer_pipeline.analyze_silhouette_metrics(
				*luisa_stream,
				static_cast<uint32_t>(MAX(p_body_entity_id, 0)),
				static_cast<uint32_t>(MAX(p_hat_entity_id, 0)));
		out["body_pixels"] = static_cast<int>(res.body_pixels);
		out["hat_pixels"] = static_cast<int>(res.hat_pixels);
		out["total_pixels"] = static_cast<int>(res.total_pixels);
		out["hat_area_ratio"] = res.hat_area_ratio;
		out["bbox"] = Rect2i(
				int(res.bbox_min_x),
				int(res.bbox_min_y),
				(res.bbox_max_x >= res.bbox_min_x) ? int(res.bbox_max_x - res.bbox_min_x + 1u) : 0,
				(res.bbox_max_y >= res.bbox_min_y) ? int(res.bbox_max_y - res.bbox_min_y + 1u) : 0);
		PackedByteArray mask;
		mask.resize(4096);
		memcpy(mask.ptrw(), res.mask_64x64.data(), 4096);
		out["mask_64x64"] = mask;
	}
	MutexLock lock(params_mtx);
	silhouette_result_cache = out;
}

void HFLuisaRenderer::_rt_analyze_image_histogram(const Rect2 &p_roi_uv, int p_target_entity_id) {
	Dictionary out;
	out["pixel_count"] = 0;
	out["pure_white_pct"] = 0.0;
	out["crushed_black_pct"] = 0.0;
	out["mean_r"] = 0.0;
	out["mean_g"] = 0.0;
	out["mean_b"] = 0.0;
	out["mean_luma"] = 0.0;
	out["p95_luma"] = 0.0;
	out["p99_luma"] = 0.0;
	out["max_luma"] = 0.0;
	out["entity_fg_luma"] = 0.0;
	out["entity_bg_luma"] = 0.0;
	out["entity_contrast"] = 0.0;

	if (initialized && luisa_stream && output_image && spike2_active && gbuffer_pipeline.is_ready()) {
		float u0 = CLAMP(p_roi_uv.position.x, 0.0f, 1.0f);
		float v0 = CLAMP(p_roi_uv.position.y, 0.0f, 1.0f);
		float u1 = CLAMP(p_roi_uv.position.x + p_roi_uv.size.x, u0 + 0.001f, 1.0f);
		float v1 = CLAMP(p_roi_uv.position.y + p_roi_uv.size.y, v0 + 0.001f, 1.0f);

		shared_output_state.output_write_pass_active.store(true, std::memory_order_release);
		hf::HFHistogramReportPod rep = gbuffer_pipeline.analyze_image_histogram(
				*luisa_stream, *output_image, u0, v0, u1, v1, static_cast<uint32_t>(MAX(p_target_entity_id, 0)));
		shared_output_state.output_write_pass_active.store(false, std::memory_order_release);

		out["pixel_count"] = static_cast<int>(rep.pixel_count);
		out["pure_white_pct"] = rep.pure_white_pct;
		out["crushed_black_pct"] = rep.crushed_black_pct;
		out["mean_r"] = rep.mean_r;
		out["mean_g"] = rep.mean_g;
		out["mean_b"] = rep.mean_b;
		out["mean_luma"] = rep.mean_luma;
		out["p95_luma"] = rep.p95_luma;
		out["p99_luma"] = rep.p99_luma;
		out["max_luma"] = rep.max_luma;
		out["entity_fg_luma"] = rep.entity_fg_luma;
		out["entity_bg_luma"] = rep.entity_bg_luma;
		out["entity_contrast"] = rep.entity_contrast;
	}
	MutexLock lock(params_mtx);
	histogram_result_cache = out;
}

void HFLuisaRenderer::_rt_sample_surface_state(float p_u, float p_v) {
	Dictionary out;
	out["hit"] = false;
	out["depth"] = -1.0;
	out["world_pos"] = Vector3();
	out["local_pos"] = Vector3();
	out["normal"] = Vector3(0.0f, 1.0f, 0.0f);
	out["entity_id"] = 0;
	out["part_id"] = 0;
	out["mat_id"] = 0;
	out["porous"] = 0;
	out["eff_wetness"] = 0.0;
	out["eff_thermal"] = 0.5;
	out["eff_snow"] = 0.0;
	out["eff_scorch"] = 0.0;
	out["eff_shelter"] = 0.0;
	out["rgb"] = Color(0.0f, 0.0f, 0.0f, 1.0f);
	out["luma"] = 0.0;

	if (initialized && luisa_stream && output_image && spike2_active && gbuffer_pipeline.is_ready()) {
		hf::HFSpike2Params s2_snap;
		{
			MutexLock lock(params_mtx);
			s2_snap = spike2_params;
		}
		shared_output_state.output_write_pass_active.store(true, std::memory_order_release);
		hf::HFSurfaceSamplePod s = gbuffer_pipeline.sample_surface_state(
				*luisa_stream, scene_manager, *output_image, p_u, p_v, s2_snap);
		shared_output_state.output_write_pass_active.store(false, std::memory_order_release);

		out["hit"] = s.hit;
		out["depth"] = s.depth;
		out["world_pos"] = Vector3(s.world_pos[0], s.world_pos[1], s.world_pos[2]);
		out["local_pos"] = Vector3(s.local_pos[0], s.local_pos[1], s.local_pos[2]);
		out["normal"] = Vector3(s.normal[0], s.normal[1], s.normal[2]);
		out["entity_id"] = static_cast<int>(s.entity_id);
		out["part_id"] = static_cast<int>(s.part_id);
		out["mat_id"] = static_cast<int>(s.mat_id);
		out["porous"] = static_cast<int>(s.porous);
		out["eff_wetness"] = s.eff_wetness;
		out["eff_thermal"] = s.eff_thermal;
		out["eff_snow"] = s.eff_snow;
		out["eff_scorch"] = s.eff_scorch;
		out["eff_shelter"] = s.eff_shelter;
		out["rgb"] = Color(s.out_rgb[0], s.out_rgb[1], s.out_rgb[2], 1.0f);
		out["luma"] = 0.2126f * s.out_rgb[0] + 0.7152f * s.out_rgb[1] + 0.0722f * s.out_rgb[2];
	}
	MutexLock lock(params_mtx);
	surface_sample_cache = out;
}

void HFLuisaRenderer::_rt_get_entity_physical_state(int p_entity_id) {
	Dictionary out;
	out["valid"] = false;
	out["entity_id"] = p_entity_id;
	if (initialized && luisa_stream && spike2_active && gbuffer_pipeline.is_ready() && p_entity_id > 0) {
		shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
		hf::HFEntityPhysicalStatePod st = gbuffer_pipeline.readback_entity_physical_state(*luisa_stream, static_cast<uint32_t>(p_entity_id));
		out["valid"] = st.valid;
		out["entity_id"] = static_cast<int>(st.entity_id);
		out["wetness"] = st.wetness;
		out["thermal"] = st.thermal;
		out["snow_frost"] = st.snow_frost;
		out["dry_crack_scorch"] = st.dry_crack_scorch;
		out["shelter_factor"] = st.shelter_factor;
		out["slump_amount"] = st.slump_amount;
		out["slump_rate"] = st.slump_rate;
		out["freeze_ratio"] = st.freeze_ratio;
		out["freeze_locked"] = st.freeze_locked;
		out["shell_integrity"] = st.shell_integrity;
		out["intact_shell_chunks"] = static_cast<int>(st.intact_shell_chunks);
		out["split_offset"] = st.split_offset;
		out["kintsugi_glow"] = st.kintsugi_glow;
		out["growth_t"] = st.growth_t;
		out["t_pose"] = st.t_pose;
		out["fingerprint_phase"] = static_cast<int>(st.fingerprint_phase);
		out["anim_clock_mode"] = static_cast<int>(st.anim_clock_mode);
		out["crack_count"] = static_cast<int>(st.crack_count);
		out["hidden"] = st.hidden;
	}
	MutexLock lock(params_mtx);
	entity_phys_state_cache = out;
}

void HFLuisaRenderer::_rt_refresh_deform_stats() {
	Dictionary out;
	if (initialized && luisa_stream && spike2_active && gbuffer_pipeline.is_ready()) {
		shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
		gbuffer_pipeline.refresh_deform_counters(*luisa_stream);
		hf::HFDeformationStatsPod s = gbuffer_pipeline.get_deformation_stats();
		out["tracked_entities"] = static_cast<int>(s.tracked_entities);
		out["stepped_12fps_entities"] = static_cast<int>(s.stepped_12fps_entities);
		out["continuous_entities"] = static_cast<int>(s.continuous_entities);
		out["auto_shelter_volumes"] = static_cast<int>(s.auto_shelter_volumes);
		out["debris_pool_capacity"] = static_cast<int>(s.debris_pool_capacity);
		out["active_debris_count"] = static_cast<int>(s.active_debris_count);
		out["spawned_debris_total"] = static_cast<int>(s.spawned_debris_total);
		out["reclaimed_debris_total"] = static_cast<int>(s.reclaimed_debris_total);
		out["camera_shake"] = Vector2(s.camera_shake_x, s.camera_shake_y);
		out["vram_deform_mb"] = static_cast<int>(s.vram_deform_mb);
	}
	MutexLock lock(params_mtx);
	deform_stats_cache = out;
}

void HFLuisaRenderer::_rt_measure_roi_frame_diff(const Array &p_roi_rects, const Array &p_entity_filters, bool p_reset_reference) {
	Array out;
	if (initialized && luisa_device && luisa_stream && output_image && spike2_active && gbuffer_pipeline.is_ready()) {
		std::vector<hf::HFRoiDiffBoxPod> boxes;
		std::vector<uint32_t> efilters;
		int n = MIN(p_roi_rects.size(), static_cast<int>(hf::kMaxRoiDiffBoxes));
		boxes.reserve(n);
		efilters.reserve(n);
		for (int i = 0; i < n; ++i) {
			Rect2 r = p_roi_rects[i];
			hf::HFRoiDiffBoxPod b;
			b.u0 = CLAMP(r.position.x, 0.0f, 1.0f);
			b.v0 = CLAMP(r.position.y, 0.0f, 1.0f);
			b.u1 = CLAMP(r.position.x + r.size.x, b.u0 + 0.001f, 1.0f);
			b.v1 = CLAMP(r.position.y + r.size.y, b.v0 + 0.001f, 1.0f);
			boxes.push_back(b);
			uint32_t ef = (i < p_entity_filters.size()) ? static_cast<uint32_t>(MAX(int(p_entity_filters[i]), 0)) : 0u;
			efilters.push_back(ef);
		}
		shared_output_state.output_write_pass_active.store(true, std::memory_order_release);
		std::vector<hf::HFRoiDiffResultPod> res = gbuffer_pipeline.measure_roi_frame_diff(
				*luisa_device, *luisa_stream, *output_image, boxes, efilters, p_reset_reference);
		shared_output_state.output_write_pass_active.store(false, std::memory_order_release);
		for (const hf::HFRoiDiffResultPod &r : res) {
			Dictionary d;
			d["total_pixels"] = static_cast<int>(r.total_pixels);
			d["changed_pixels"] = static_cast<int>(r.changed_pixels);
			d["changed_ratio"] = r.changed_ratio;
			d["mean_abs_diff"] = r.mean_abs_diff;
			d["max_abs_diff"] = r.max_abs_diff;
			out.push_back(d);
		}
	}
	MutexLock lock(params_mtx);
	roi_diff_result_cache = out;
}

void HFLuisaRenderer::_rt_run_self_test() {
	last_op_ok.store(false, std::memory_order_release);
	_dispatch_frame_rt(0.5f, true);
	if (!output_image || !output_rd_rid.is_valid()) {
		ERR_PRINT("HFLuisaRenderer self-test: output image or RD RID invalid.");
		return;
	}
	if (spike2_active) {
		voxel_field.refresh_gpu_counters(*luisa_stream);
	} else {
		sparse_pipeline.refresh_gpu_counters(*luisa_stream);
	}

	luisa::vector<std::array<uint8_t, 4u>> host_pixels(static_cast<size_t>(output_width) * static_cast<size_t>(output_height));
	shared_output_state.output_write_pass_active.store(true, std::memory_order_release);
	*luisa_stream << output_image->copy_to(luisa::span{ host_pixels }) << synchronize();
	shared_output_state.output_write_pass_active.store(false, std::memory_order_release);

	uint8_t min_luma = 255u;
	uint8_t max_luma = 0u;
	uint64_t sum_alpha = 0u;
	for (const auto &px : host_pixels) {
		uint8_t luma = static_cast<uint8_t>((uint32_t(px[0]) * 77u + uint32_t(px[1]) * 150u + uint32_t(px[2]) * 29u) >> 8u);
		min_luma = MIN(min_luma, luma);
		max_luma = MAX(max_luma, luma);
		sum_alpha += px[3];
	}

	const uint64_t expected_alpha = uint64_t(host_pixels.size()) * 255ull;
	if (sum_alpha != expected_alpha) {
		ERR_PRINT(vformat("HFLuisaRenderer self-test: unexpected alpha sum (%d != %d).", sum_alpha, expected_alpha));
		return;
	}
	if (int(max_luma) - int(min_luma) < 35) {
		ERR_PRINT(vformat("HFLuisaRenderer self-test: insufficient image contrast (min=%d, max=%d).", int(min_luma), int(max_luma)));
		return;
	}

	uint32_t active_b = 0u;
	uint32_t pool_cap = 0u;
	uint64_t log_vox = 0u;
	uint32_t vram_mb = 0u;
	if (spike2_active) {
		hf::HFWorldFieldStats ws = voxel_field.get_stats();
		active_b = ws.active_bricks_total;
		pool_cap = ws.pool_capacity;
		log_vox = ws.logical_voxels;
		vram_mb = ws.vram_total_mb + gbuffer_pipeline.get_vram_gbuffer_mb();
	} else {
		HFSparseVoxelStats vs = sparse_pipeline.get_stats();
		active_b = vs.active_bricks;
		pool_cap = vs.pool_capacity;
		log_vox = vs.logical_voxels;
		vram_mb = vs.vram_total_mb;
	}

	const size_t center_idx = (size_t(output_height) / 2u) * size_t(output_width) + (size_t(output_width) / 2u);
	const auto &c = host_pixels[center_idx];
	print_line(vformat("HFLuisaRenderer self-test PASS: %dx%d Vulkan %d.%d.%d, active_bricks=%d/%d (logical=%dM voxels, vram=%dMB), luma=[%d..%d], centerRGBA=(%d,%d,%d,%d), compile=%.1fms.",
			int(output_width), int(output_height),
			VK_API_VERSION_MAJOR(negotiated_api_version),
			VK_API_VERSION_MINOR(negotiated_api_version),
			VK_API_VERSION_PATCH(negotiated_api_version),
			int(active_b), int(pool_cap),
			int(log_vox / 1000000ull),
			int(vram_mb),
			int(min_luma), int(max_luma),
			int(c[0]), int(c[1]), int(c[2]), int(c[3]),
			shader_compile_ms));
	last_op_ok.store(true, std::memory_order_release);
}

Dictionary HFLuisaRenderer::_build_perf_dict_locked() const {
	HFGpuProfiler::AggregatedReport r = gpu_profiler.build_report();
	Dictionary d;
	d["gpu_name"] = String::utf8(r.gpu_name.c_str());
	d["width"] = static_cast<int>(output_width);
	d["height"] = static_cast<int>(output_height);
	d["render_mode"] = static_cast<int>(sparse_params.render_mode);
	d["scene_mode"] = static_cast<int>(sparse_params.scene_mode);
	d["frames_sampled"] = static_cast<int>(r.frames_sampled);

	if (spike2_active && voxel_field.is_ready()) {
		hf::HFWorldFieldStats ws = voxel_field.get_stats();
		uint32_t gb_mb = gbuffer_pipeline.get_vram_gbuffer_mb();
		uint32_t pool_mb = ws.vram_sdf_atlas_mb + ws.vram_attr_atlas_mb + ws.vram_index_queues_mb;
		double sparse_ratio = (ws.logical_bricks > 0u) ? (double(ws.active_bricks_total) / double(ws.logical_bricks)) : 0.0;

		d["logical_voxels"] = static_cast<int64_t>(ws.logical_voxels);
		d["logical_bricks"] = static_cast<int>(ws.logical_bricks);
		d["pool_capacity"] = static_cast<int>(ws.pool_capacity);
		d["active_bricks"] = static_cast<int>(ws.active_bricks_total);
		d["active_bricks_c0"] = static_cast<int>(ws.active_bricks_cascade[0]);
		d["active_bricks_c1"] = static_cast<int>(ws.active_bricks_cascade[1]);
		d["active_bricks_c2"] = static_cast<int>(ws.active_bricks_cascade[2]);
		d["free_bricks"] = static_cast<int>(ws.free_bricks);
		d["sparse_ratio"] = sparse_ratio;
		d["dirty_bricks_last"] = static_cast<int>(ws.dirty_bricks_last);
		d["deferred_dirty_bricks"] = static_cast<int>(ws.deferred_dirty_bricks);
		d["reclaimed_bricks_total"] = static_cast<int>(ws.reclaimed_bricks_total);
		d["allocated_bricks_total"] = static_cast<int>(ws.allocated_bricks_total);
		d["visible_bricks_last"] = static_cast<int>(ws.active_bricks_total);
		d["vram_sdf_atlas_mb"] = static_cast<int>(ws.vram_sdf_atlas_mb);
		d["vram_attr_atlas_mb"] = static_cast<int>(ws.vram_attr_atlas_mb);
		d["vram_brick_pool_mb"] = static_cast<int>(pool_mb);
		d["vram_gbuffer_mb"] = static_cast<int>(gb_mb);
		hf::HFSceneManagerStats sc = scene_manager.get_stats();
		d["vram_scene_mb"] = static_cast<int>(sc.vram_scene_mb);
		d["vram_splat_mb"] = 0;
		d["vram_total_mb"] = static_cast<int>(pool_mb + gb_mb + sc.vram_scene_mb);
		d["active_instances"] = static_cast<int>(sc.active_instances);
		d["visible_instances_last"] = static_cast<int>(sc.visible_instances_last);
		d["blueprint_count"] = static_cast<int>(sc.blueprint_count);
		d["baked_local_bricks"] = static_cast<int>(sc.baked_local_bricks);
		d["sdf_backend"] = String::utf8(hf::sdf_backend_mode_name(spike2_params.sdf_backend));
		d["pt_blueprint_count"] = static_cast<int>(sc.pt_blueprint_count);
		d["pt_baked_blueprints"] = static_cast<int>(sc.pt_baked_blueprints);
		d["pt_pool_used_bricks"] = static_cast<int>(sc.pt_pool_used_bricks);
		d["pt_pool_capacity"] = static_cast<int>(sc.pt_pool_capacity);
		d["pt_logical_bricks"] = static_cast<int>(sc.pt_logical_bricks);
		d["pt_vram_mb"] = static_cast<int>(sc.pt_vram_mb);
		d["pt_last_bake_ms"] = sc.pt_last_bake_ms;
		d["last_cpu_sync_ms"] = sc.last_cpu_sync_ms;
		d["last_reload_ms"] = sc.last_reload_ms;
	} else {
		HFSparseVoxelStats vs = sparse_pipeline.get_stats();
		d["logical_voxels"] = static_cast<int64_t>(vs.logical_voxels);
		d["logical_bricks"] = static_cast<int>(vs.logical_bricks);
		d["pool_capacity"] = static_cast<int>(vs.pool_capacity);
		d["active_bricks"] = static_cast<int>(vs.active_bricks);
		d["dirty_bricks_last"] = static_cast<int>(vs.dirty_bricks_last);
		d["visible_bricks_last"] = static_cast<int>(vs.visible_bricks_last);
		d["vram_brick_pool_mb"] = static_cast<int>(vs.vram_brick_pool_mb);
		d["vram_gbuffer_mb"] = static_cast<int>(vs.vram_gbuffer_mb);
		d["vram_splat_mb"] = static_cast<int>(vs.vram_splat_mb);
		d["vram_total_mb"] = static_cast<int>(vs.vram_total_mb);
	}

	d["frame_ms"] = stat_summary_to_dict(r.total_gpu_ms);
	d["dirty_brick_rebuild_ms"] = stat_summary_to_dict(r.dirty_brick_rebuild_ms);
	d["primary_prep_ms"] = stat_summary_to_dict(r.primary_prep_ms);
	d["primary_core_ms"] = stat_summary_to_dict(r.primary_core_ms);
	d["primary_resolve_ms"] = stat_summary_to_dict(r.primary_resolve_ms);
	d["primary_visibility_ms"] = stat_summary_to_dict(r.primary_visibility_ms);
	d["base_shading_ms"] = stat_summary_to_dict(r.base_shading_ms);
	d["debug_present_ms"] = stat_summary_to_dict(r.debug_present_ms);
	d["shading_present_ms"] = stat_summary_to_dict(r.shading_present_ms);
	d["spatial_query_ms"] = stat_summary_to_dict(r.spatial_query_ms);
	d["latest_gpu_ms"] = r.latest.total_gpu_ms;
	d["latest_dirty_ms"] = r.latest.dirty_brick_rebuild_ms;
	d["latest_primary_ms"] = r.latest.primary_visibility_ms;
	d["latest_base_shading_ms"] = r.latest.base_shading_ms;
	d["latest_present_ms"] = r.latest.debug_present_ms;
	d["latest_shading_ms"] = r.latest.shading_present_ms;
	d["latest_query_ms"] = r.latest.spatial_query_ms;
	d["rtx3060_1080p_est_ms"] = r.total_gpu_ms.p95 * 1.35;
	return d;
}

bool HFLuisaRenderer::initialize(int p_width, int p_height) {
	RenderingServer *rs = RenderingServer::get_singleton();
	ERR_FAIL_NULL_V(rs, false);

	last_op_ok.store(false, std::memory_order_release);
	if (rs->is_on_render_thread()) {
		_rt_initialize(p_width, p_height);
	} else {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_initialize).bind(p_width, p_height));
		rs->sync();
	}
	return last_op_ok.load(std::memory_order_acquire);
}

bool HFLuisaRenderer::resize(int p_width, int p_height) {
	if (!initialized) {
		return initialize(p_width, p_height);
	}
	int clamped_w = MAX(p_width, 64);
	int clamped_h = MAX(p_height, 64);
	if (static_cast<uint32_t>(clamped_w) == output_width && static_cast<uint32_t>(clamped_h) == output_height) {
		return true;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	ERR_FAIL_NULL_V(rs, false);

	last_op_ok.store(false, std::memory_order_release);
	if (rs->is_on_render_thread()) {
		_rt_resize(clamped_w, clamped_h);
	} else {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_resize).bind(clamped_w, clamped_h));
		rs->sync();
	}
	return last_op_ok.load(std::memory_order_acquire);
}

void HFLuisaRenderer::render_frame(float p_time_sec) {
	if (!initialized) {
		return;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (!rs) {
		return;
	}
	if (rs->is_on_render_thread()) {
		_dispatch_frame_rt(p_time_sec, false);
		return;
	}
	bool expected = false;
	if (!render_pending.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
		return;
	}
	rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_render_frame).bind(p_time_sec));
}

void HFLuisaRenderer::step_frames(int p_count, float p_dt) {
	if (!initialized) {
		return;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (!rs) {
		return;
	}
	if (rs->is_on_render_thread()) {
		_rt_step_frames(p_count, p_dt);
	} else {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_step_frames).bind(p_count, p_dt));
		rs->sync();
	}
}

void HFLuisaRenderer::shutdown() {
	if (!initialized && !output_image && !luisa_device && !luisa_context) {
		return;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs && !rs->is_on_render_thread()) {
		rs->sync();
	}
	render_pending.store(false, std::memory_order_release);

	if (output_texture.is_valid()) {
		output_texture->set_texture_rd_rid(RID());
		if (rs && !rs->is_on_render_thread()) {
			rs->sync();
		}
	}

	if (luisa_stream) {
		luisa_stream->synchronize();
	}
	gpu_profiler.destroy();
	_destroy_output_rt();
	gbuffer_pipeline.release();
	scene_manager.release();
	voxel_field.release();
	sparse_pipeline.release();
	whitebox_pipeline.release();

	if (luisa_stream) {
		luisa_stream->synchronize();
		delete luisa_stream;
		luisa_stream = nullptr;
	}
	if (luisa_device) {
		delete luisa_device;
		luisa_device = nullptr;
	}
	if (luisa_context) {
		delete luisa_context;
		luisa_context = nullptr;
	}

	initialized = false;
	spike2_active = false;
	negotiated_api_version = 0u;
	frame_count.store(0u, std::memory_order_relaxed);
	last_dispatch_us.store(0u, std::memory_order_relaxed);
}

void HFLuisaRenderer::set_camera(float p_yaw, float p_pitch_deg, float p_dist) {
	MutexLock lock(params_mtx);
	whitebox_params.camera_yaw = p_yaw;
	whitebox_params.camera_pitch_deg = CLAMP(p_pitch_deg, 10.0f, 82.0f);
	whitebox_params.camera_dist = CLAMP(p_dist, 1.8f, 14.0f);

	sparse_params.camera_yaw = p_yaw;
	sparse_params.camera_pitch_deg = CLAMP(p_pitch_deg, 10.0f, 82.0f);
	sparse_params.camera_dist = CLAMP(p_dist, 1.8f, 45.0f);

	spike2_params.camera_yaw = p_yaw;
	spike2_params.camera_pitch_deg = CLAMP(p_pitch_deg, 6.0f, 84.0f);
	spike2_params.camera_dist = CLAMP(p_dist, 0.25f, 135.0f);
}

void HFLuisaRenderer::set_camera_target(float p_x, float p_y, float p_z) {
	MutexLock lock(params_mtx);
	sparse_params.camera_target_x = p_x;
	sparse_params.camera_target_y = p_y;
	sparse_params.camera_target_z = p_z;

	spike2_params.camera_target_x = p_x;
	spike2_params.camera_target_y = p_y;
	spike2_params.camera_target_z = p_z;
}

void HFLuisaRenderer::set_camera_fov(float p_fov_deg) {
	MutexLock lock(params_mtx);
	spike2_params.camera_fov_deg = (p_fov_deg <= 0.0f) ? 0.0f : CLAMP(p_fov_deg, 12.0f, 85.0f);
}

void HFLuisaRenderer::set_whitebox_params(float p_wetness, float p_hat_tilt_deg, bool p_stop_motion_12fps, bool p_show_normals) {
	MutexLock lock(params_mtx);
	whitebox_params.wetness = CLAMP(p_wetness, 0.0f, 1.0f);
	whitebox_params.hat_tilt_deg = CLAMP(p_hat_tilt_deg, -45.0f, 45.0f);
	whitebox_params.stop_motion_12fps = p_stop_motion_12fps ? 1.0f : 0.0f;
	whitebox_params.show_normals = p_show_normals ? 1.0f : 0.0f;

	sparse_params.wetness = CLAMP(p_wetness, 0.0f, 1.0f);
	sparse_params.hat_tilt_deg = CLAMP(p_hat_tilt_deg, -45.0f, 45.0f);
	sparse_params.stop_motion_12fps = p_stop_motion_12fps ? 1u : 0u;
	sparse_params.debug_view = p_show_normals ? HF_DEBUG_NORMALS : HF_DEBUG_LIT_AGX;
}

void HFLuisaRenderer::set_render_mode(int p_mode) {
	MutexLock lock(params_mtx);
	sparse_params.render_mode = static_cast<uint32_t>(CLAMP(p_mode, 0, 3));
}

void HFLuisaRenderer::set_scene_mode(int p_scene_mode) {
	MutexLock lock(params_mtx);
	sparse_params.scene_mode = static_cast<uint32_t>(CLAMP(p_scene_mode, 0, 2));
}

void HFLuisaRenderer::set_clay_params(float p_wetness, float p_dry_crack, float p_hat_tilt_deg, int p_hat_type, int p_faction_material, bool p_stop_motion_12fps) {
	MutexLock lock(params_mtx);
	sparse_params.wetness = CLAMP(p_wetness, 0.0f, 1.0f);
	sparse_params.dry_crack = CLAMP(p_dry_crack, 0.0f, 1.0f);
	sparse_params.hat_tilt_deg = CLAMP(p_hat_tilt_deg, -45.0f, 45.0f);
	sparse_params.hat_type = static_cast<uint32_t>(CLAMP(p_hat_type, 0, 1));
	sparse_params.faction_material = static_cast<uint32_t>(CLAMP(p_faction_material, 0, 3));
	sparse_params.stop_motion_12fps = p_stop_motion_12fps ? 1u : 0u;
}

void HFLuisaRenderer::set_debug_view(int p_view_mode) {
	set_debug_view_mode(p_view_mode);
}

void HFLuisaRenderer::set_debug_view_mode(int p_view_mode) {
	MutexLock lock(params_mtx);
	sparse_params.debug_view = static_cast<uint32_t>(CLAMP(p_view_mode, 0, 4));
	spike2_params.debug_view = static_cast<uint32_t>(CLAMP(p_view_mode, 0, 14));
}

void HFLuisaRenderer::set_sdf_backend(const Variant &p_mode) {
	MutexLock lock(params_mtx);
	if (p_mode.get_type() == Variant::STRING || p_mode.get_type() == Variant::STRING_NAME) {
		CharString utf8 = String(p_mode).utf8();
		spike2_params.sdf_backend = hf::parse_sdf_backend_mode(std::string(utf8.get_data()));
	} else {
		spike2_params.sdf_backend = static_cast<uint32_t>(CLAMP(int(p_mode), 0, 3));
	}
}

String HFLuisaRenderer::get_sdf_backend() const {
	MutexLock lock(params_mtx);
	return String::utf8(hf::sdf_backend_mode_name(spike2_params.sdf_backend));
}

void HFLuisaRenderer::set_phasetree_options(const Dictionary &p_opts) {
	MutexLock lock(params_mtx);
	if (p_opts.has("sdf_backend")) {
		Variant v = p_opts["sdf_backend"];
		if (v.get_type() == Variant::STRING || v.get_type() == Variant::STRING_NAME) {
			spike2_params.sdf_backend = hf::parse_sdf_backend_mode(std::string(String(v).utf8().get_data()));
		} else {
			spike2_params.sdf_backend = static_cast<uint32_t>(CLAMP(int(v), 0, 3));
		}
	}
	if (p_opts.has("refract_enabled")) {
		if (bool(p_opts["refract_enabled"])) spike2_params.pt_flags |= hf::kPtOptRefract;
		else spike2_params.pt_flags &= ~hf::kPtOptRefract;
	}
	if (p_opts.has("cross_phase_shading")) {
		if (bool(p_opts["cross_phase_shading"])) spike2_params.pt_flags |= hf::kPtOptCrossPhaseShade;
		else spike2_params.pt_flags &= ~hf::kPtOptCrossPhaseShade;
	}
	if (p_opts.has("skip_normal")) {
		if (bool(p_opts["skip_normal"])) spike2_params.pt_flags |= hf::kPtOptSkipNormal;
		else spike2_params.pt_flags &= ~hf::kPtOptSkipNormal;
	}
	if (p_opts.has("tight_envelope")) {
		if (bool(p_opts["tight_envelope"])) spike2_params.pt_flags |= hf::kPtOptTightEnv;
		else spike2_params.pt_flags &= ~hf::kPtOptTightEnv;
	}
	if (p_opts.has("vis_counters")) {
		if (bool(p_opts["vis_counters"])) spike2_params.pt_flags |= hf::kPtOptVisCounters;
		else spike2_params.pt_flags &= ~hf::kPtOptVisCounters;
	}
	if (p_opts.has("compare_split_x")) {
		spike2_params.compare_split_x = CLAMP(float(p_opts["compare_split_x"]), 0.0f, 1.0f);
	}
}

Dictionary HFLuisaRenderer::get_phasetree_options() const {
	MutexLock lock(params_mtx);
	Dictionary d;
	d["sdf_backend"] = String::utf8(hf::sdf_backend_mode_name(spike2_params.sdf_backend));
	d["sdf_backend_id"] = static_cast<int>(spike2_params.sdf_backend);
	d["refract_enabled"] = (spike2_params.pt_flags & hf::kPtOptRefract) != 0u;
	d["cross_phase_shading"] = (spike2_params.pt_flags & hf::kPtOptCrossPhaseShade) != 0u;
	d["skip_normal"] = (spike2_params.pt_flags & hf::kPtOptSkipNormal) != 0u;
	d["tight_envelope"] = (spike2_params.pt_flags & hf::kPtOptTightEnv) != 0u;
	d["vis_counters"] = (spike2_params.pt_flags & hf::kPtOptVisCounters) != 0u;
	d["compare_split_x"] = spike2_params.compare_split_x;
	return d;
}

void HFLuisaRenderer::_rt_flush_phasetree_bakes() {
	if (!initialized || !luisa_stream || !scene_manager.is_ready()) {
		pt_bake_ms_cache = 0.0;
		return;
	}
	pt_bake_ms_cache = scene_manager.flush_phasetree_bakes_sync(*luisa_stream);
}

void HFLuisaRenderer::_rt_refresh_pt_counters() {
	if (!initialized || !luisa_stream || !scene_manager.is_ready()) {
		return;
	}
	scene_manager.refresh_gpu_counters(*luisa_stream);
}

double HFLuisaRenderer::flush_phasetree_bakes() {
	if (!initialized) {
		return 0.0;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs && !rs->is_on_render_thread()) {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_flush_phasetree_bakes));
		rs->sync();
	} else {
		_rt_flush_phasetree_bakes();
	}
	return pt_bake_ms_cache;
}

Dictionary HFLuisaRenderer::get_phasetree_stats() {
	if (initialized) {
		RenderingServer *rs = RenderingServer::get_singleton();
		if (rs && !rs->is_on_render_thread()) {
			rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_refresh_pt_counters));
			rs->sync();
		} else {
			_rt_refresh_pt_counters();
		}
	}
	hf::HFSceneManagerStats sc = scene_manager.get_stats();
	Dictionary d = get_phasetree_options();
	d["pt_blueprint_count"] = static_cast<int>(sc.pt_blueprint_count);
	d["pt_baked_blueprints"] = static_cast<int>(sc.pt_baked_blueprints);
	d["pt_pool_used_bricks"] = static_cast<int>(sc.pt_pool_used_bricks);
	d["pt_pool_capacity"] = static_cast<int>(sc.pt_pool_capacity);
	d["pt_logical_bricks"] = static_cast<int>(sc.pt_logical_bricks);
	double sparse_r = (sc.pt_logical_bricks > 0u) ? (double(sc.pt_pool_used_bricks) / double(sc.pt_logical_bricks)) : 0.0;
	d["pt_sparse_ratio"] = sparse_r;
	d["pt_compression_ratio"] = (sparse_r > 1e-6) ? (1.0 / sparse_r) : 0.0;
	d["pt_vram_mb"] = static_cast<int>(sc.pt_vram_mb);
	d["pt_last_bake_ms"] = sc.pt_last_bake_ms;
	return d;
}

void HFLuisaRenderer::set_stress_brushes_enabled(bool p_enabled) {
	MutexLock lock(params_mtx);
	sparse_params.stress_brushes_enabled = p_enabled ? 1u : 0u;
	spike2_params.stress_brushes_enabled = p_enabled ? 1u : 0u;
}

void HFLuisaRenderer::set_dirty_brick_budget(int p_max_bricks_per_frame) {
	MutexLock lock(params_mtx);
	spike2_params.dirty_budget_per_frame = static_cast<uint32_t>(CLAMP(p_max_bricks_per_frame, 64, int(hf::kPoolCapacity)));
}

void HFLuisaRenderer::submit_clay_brush(const Vector3 &p_pos, float p_radius, int p_op_type, float p_smooth_k, float p_wetness, float p_dry_crack) {
	HFBrushPod b;
	b.px = p_pos.x;
	b.py = p_pos.y;
	b.pz = p_pos.z;
	b.radius = CLAMP(p_radius, 0.05f, 4.0f);
	b.op_type = static_cast<uint32_t>(CLAMP(p_op_type, 0, 2));
	b.smooth_k = CLAMP(p_smooth_k, 0.02f, 1.5f);
	b.wetness = CLAMP(p_wetness, 0.0f, 1.0f);
	b.dry_crack = CLAMP(p_dry_crack, 0.0f, 1.0f);
	sparse_pipeline.add_persistent_brush(b);
}

void HFLuisaRenderer::submit_voxel_brush(const Dictionary &p_brush_dict) {
	hf::HFVoxelBrushPod b;
	if (p_brush_dict.has("pos")) {
		Vector3 p = p_brush_dict["pos"];
		b.px = p.x;
		b.py = p.y;
		b.pz = p.z;
	}
	if (p_brush_dict.has("pos_b")) {
		Vector3 pb = p_brush_dict["pos_b"];
		b.bx = pb.x;
		b.by = pb.y;
		b.bz = pb.z;
	} else {
		b.bx = b.px;
		b.by = b.py + 0.8f;
		b.bz = b.pz;
	}
	if (p_brush_dict.has("radius")) {
		b.radius = float(p_brush_dict["radius"]);
	}
	if (p_brush_dict.has("smooth_k")) {
		b.smooth_k = float(p_brush_dict["smooth_k"]);
	}
	if (p_brush_dict.has("shape")) {
		b.shape = parse_brush_shape(p_brush_dict["shape"]);
	}
	if (p_brush_dict.has("op")) {
		b.op = parse_brush_op(p_brush_dict["op"]);
	}
	if (p_brush_dict.has("strength")) {
		b.strength = float(p_brush_dict["strength"]);
	}
	if (p_brush_dict.has("mat_id")) {
		b.mat_id = int32_t(p_brush_dict["mat_id"]);
	}
	if (p_brush_dict.has("paint_palette_idx")) {
		b.paint_palette_idx = uint32_t(MAX(int(p_brush_dict["paint_palette_idx"]), 0));
	}
	voxel_field.submit_brush(b);
}

void HFLuisaRenderer::clear_clay_brushes() {
	if (!initialized) {
		sparse_pipeline.clear_persistent_brushes();
		return;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs && !rs->is_on_render_thread()) {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_clear_brushes));
		rs->sync();
	} else {
		_rt_clear_brushes();
	}
}

void HFLuisaRenderer::clear_dynamic_voxels() {
	if (!initialized) {
		return;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs && !rs->is_on_render_thread()) {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_clear_dynamic_voxels));
		rs->sync();
	} else {
		_rt_clear_dynamic_voxels();
	}
}

void HFLuisaRenderer::rebuild_world() {
	if (!initialized) {
		return;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs && !rs->is_on_render_thread()) {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_rebuild_world));
		rs->sync();
	} else {
		_rt_rebuild_world();
	}
}

Dictionary HFLuisaRenderer::pick_world_pos(const Vector2 &p_screen_uv) {
	if (!initialized) {
		Dictionary d;
		d["hit"] = false;
		return d;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs && !rs->is_on_render_thread()) {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_pick_world_pos).bind(p_screen_uv.x, p_screen_uv.y));
		rs->sync();
	} else {
		_rt_pick_world_pos(p_screen_uv.x, p_screen_uv.y);
	}
	MutexLock lock(params_mtx);
	return pick_result_cache;
}

Dictionary HFLuisaRenderer::probe_seam_continuity() {
	if (!initialized) {
		return Dictionary();
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs && !rs->is_on_render_thread()) {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_probe_seam_continuity));
		rs->sync();
	} else {
		_rt_probe_seam_continuity();
	}
	MutexLock lock(params_mtx);
	return seam_result_cache;
}

void HFLuisaRenderer::set_world_variant(int p_variant) {
	MutexLock lock(params_mtx);
	spike2_params.scene_variant = static_cast<uint32_t>(CLAMP(p_variant, 0, 6));
}

uint32_t HFLuisaRenderer::_intern_craft_tint(const Dictionary &p_op_dict) {
	hf::HFCraftTintDescPod desc;
	bool has_color = false;
	if (p_op_dict.has("tint")) {
		has_color = extract_color_linear(p_op_dict["tint"], desc.albedo);
		desc.replace_mix = 0.85f;
	}
	if (p_op_dict.has("tint_mix")) {
		desc.replace_mix = CLAMP(float(p_op_dict["tint_mix"]), 0.0f, 1.0f);
	} else if (p_op_dict.has("replace_mix")) {
		desc.replace_mix = CLAMP(float(p_op_dict["replace_mix"]), 0.0f, 1.0f);
	} else if (!has_color) {
		desc.replace_mix = 0.0f;
	}
	if (p_op_dict.has("rough_bias")) {
		desc.rough_delta = CLAMP(float(p_op_dict["rough_bias"]), -0.6f, 0.6f);
	} else if (p_op_dict.has("rough_delta")) {
		desc.rough_delta = CLAMP(float(p_op_dict["rough_delta"]), -0.6f, 0.6f);
	}
	if (p_op_dict.has("emissive_boost")) {
		desc.emissive_boost = MAX(float(p_op_dict["emissive_boost"]), 0.0f);
	}
	if (p_op_dict.has("metallic_bias")) {
		desc.metallic_bias = CLAMP(float(p_op_dict["metallic_bias"]), -1.0f, 1.0f);
	}
	if (p_op_dict.has("clearcoat_bias")) {
		desc.clearcoat_bias = CLAMP(float(p_op_dict["clearcoat_bias"]), -1.0f, 1.0f);
	}

	String key = vformat("%.2f,%.2f,%.2f|%.2f|%.2f|%.2f|%.2f|%.2f",
			desc.albedo[0], desc.albedo[1], desc.albedo[2],
			desc.replace_mix, desc.rough_delta, desc.emissive_boost,
			desc.metallic_bias, desc.clearcoat_bias);
	MutexLock lock(params_mtx);
	if (craft_tint_key_to_id.has(key)) {
		return static_cast<uint32_t>(int(craft_tint_key_to_id[key]));
	}
	if (next_craft_tint_slot >= hf::kMaxCraftTints) {
		WARN_PRINT_ONCE("HFLuisaRenderer: craft tint palette full (255 slots); reusing slot 255.");
		return hf::kMaxCraftTints - 1u;
	}
	uint32_t slot = next_craft_tint_slot++;
	craft_tint_key_to_id[key] = static_cast<int>(slot);
	gbuffer_pipeline.set_craft_tint(slot, desc);
	return slot;
}

bool HFLuisaRenderer::register_blueprint(const String &p_id, const Dictionary &p_ir_dict) {
	hf::HFBlueprintPod bp;
	String parse_err;
	auto tint_cb = [](void *p_ctx, const Dictionary &p_od) -> uint32_t {
		return static_cast<HFLuisaRenderer *>(p_ctx)->_intern_craft_tint(p_od);
	};
	if (!parse_blueprint_dict(p_id, p_ir_dict, bp, parse_err, tint_cb, this)) {
		ERR_PRINT(vformat("HFLuisaRenderer::register_blueprint('%s') parse error: %s", p_id, parse_err));
		return false;
	}
	std::string reg_err;
	if (!scene_manager.register_blueprint(bp, &reg_err)) {
		ERR_PRINT(vformat("HFLuisaRenderer::register_blueprint('%s') failed: %s", p_id, String::utf8(reg_err.c_str())));
		return false;
	}
	String resolved_id = String::utf8(bp.blueprint_id.c_str());
	blueprint_ir_cache[resolved_id] = p_ir_dict.duplicate(true);
	return true;
}

Dictionary HFLuisaRenderer::reload_blueprint(const String &p_id, const Dictionary &p_ir_dict) {
	uint64_t t0 = Time::get_singleton() ? Time::get_singleton()->get_ticks_usec() : 0u;
	Dictionary out;
	out["ok"] = false;
	out["affected_instances"] = 0;
	out["reload_ms"] = 0.0;
	out["static_restamp_ms"] = 0.0;
	out["total_hot_reload_ms"] = 0.0;
	out["blueprint_id"] = p_id;
	out["error"] = "";

	hf::HFBlueprintPod bp;
	String parse_err;
	auto tint_cb = [](void *p_ctx, const Dictionary &p_od) -> uint32_t {
		return static_cast<HFLuisaRenderer *>(p_ctx)->_intern_craft_tint(p_od);
	};
	if (!parse_blueprint_dict(p_id, p_ir_dict, bp, parse_err, tint_cb, this)) {
		out["error"] = parse_err;
		ERR_PRINT(vformat("HFLuisaRenderer::reload_blueprint('%s') parse error: %s", p_id, parse_err));
		return out;
	}
	String resolved_id = String::utf8(bp.blueprint_id.c_str());
	out["blueprint_id"] = resolved_id;

	uint32_t affected = 0u;
	double ms = 0.0;
	std::string reg_err;
	bool ok = scene_manager.reload_blueprint(bp, &affected, &ms, &reg_err);
	out["ok"] = ok;
	out["affected_instances"] = static_cast<int>(affected);
	out["reload_ms"] = ms;
	if (!ok) {
		out["error"] = String::utf8(reg_err.c_str());
		return out;
	}

	blueprint_ir_cache[resolved_id] = p_ir_dict.duplicate(true);
	double static_ms = _restamp_affected_static(resolved_id);
	out["static_restamp_ms"] = static_ms;
	if (Time::get_singleton()) {
		out["total_hot_reload_ms"] = double(Time::get_singleton()->get_ticks_usec() - t0) / 1000.0;
	} else {
		out["total_hot_reload_ms"] = ms + static_ms;
	}
	last_reload_summary = out.duplicate(true);
	return out;
}

void HFLuisaRenderer::_collect_hf_json_recursive(const String &p_dir_path, Vector<String> &r_paths) const {
	Ref<DirAccess> dir = DirAccess::open(p_dir_path);
	if (dir.is_null()) {
		return;
	}
	dir->list_dir_begin();
	String fname = dir->get_next();
	while (!fname.is_empty()) {
		if (!fname.begins_with(".")) {
			String full = p_dir_path.path_join(fname);
			if (dir->current_is_dir()) {
				_collect_hf_json_recursive(full, r_paths);
			} else if (fname.ends_with(".hf.json")) {
				r_paths.push_back(full);
			}
		}
		fname = dir->get_next();
	}
	dir->list_dir_end();
}

Dictionary HFLuisaRenderer::_load_blueprint_json_file(const String &p_res_path, String &r_err) const {
	if (!FileAccess::exists(p_res_path)) {
		r_err = vformat("file not found: %s", p_res_path);
		return Dictionary();
	}
	Error err = OK;
	String txt = FileAccess::get_file_as_string(p_res_path, &err);
	if (err != OK) {
		r_err = vformat("failed to read %s (err=%d)", p_res_path, int(err));
		return Dictionary();
	}
	Ref<JSON> json;
	json.instantiate();
	if (json->parse(txt) != OK) {
		r_err = vformat("JSON parse error in %s line %d: %s", p_res_path, json->get_error_line(), json->get_error_message());
		return Dictionary();
	}
	Variant parsed = json->get_data();
	if (parsed.get_type() != Variant::DICTIONARY) {
		r_err = vformat("root JSON value is not a Dictionary in %s", p_res_path);
		return Dictionary();
	}
	Dictionary d = parsed;
	if (d.has("bounds_local") && d["bounds_local"].get_type() == Variant::ARRAY) {
		Array bl = d["bounds_local"];
		if (bl.size() >= 6) {
			Array bmin;
			bmin.push_back(float(bl[0]));
			bmin.push_back(float(bl[1]));
			bmin.push_back(float(bl[2]));
			Array bmax;
			bmax.push_back(float(bl[3]));
			bmax.push_back(float(bl[4]));
			bmax.push_back(float(bl[5]));
			d["bounds_min"] = bmin;
			d["bounds_max"] = bmax;
		}
	}
	return d;
}

Dictionary HFLuisaRenderer::load_blueprint_file(const String &p_res_path, bool p_is_reload) {
	Dictionary out;
	out["ok"] = false;
	out["path"] = p_res_path;
	out["blueprint_id"] = "";
	out["error"] = "";

	String err;
	Dictionary bp = _load_blueprint_json_file(p_res_path, err);
	if (bp.is_empty()) {
		out["error"] = err;
		ERR_PRINT(vformat("HFLuisaRenderer::load_blueprint_file('%s'): %s", p_res_path, err));
		return out;
	}
	String bp_id = String(bp.get("blueprint_id", ""));
	if (bp_id.is_empty()) {
		out["error"] = "missing blueprint_id";
		ERR_PRINT(vformat("HFLuisaRenderer::load_blueprint_file('%s'): missing blueprint_id", p_res_path));
		return out;
	}

	uint64_t mtime = FileAccess::get_modified_time(p_res_path);
	blueprint_file_mtimes[p_res_path] = static_cast<int64_t>(mtime);
	blueprint_path_to_id[p_res_path] = bp_id;
	blueprint_id_to_path[bp_id] = p_res_path;

	if (p_is_reload) {
		Dictionary res = reload_blueprint(bp_id, bp);
		res["path"] = p_res_path;
		return res;
	}
	bool ok = register_blueprint(bp_id, bp);
	out["ok"] = ok;
	out["blueprint_id"] = bp_id;
	return out;
}

Dictionary HFLuisaRenderer::load_blueprints_dir(const String &p_dir_path) {
	Dictionary out;
	Array ids;
	int loaded = 0;
	int failed = 0;

	Ref<DirAccess> dir = DirAccess::open(p_dir_path);
	if (dir.is_null()) {
		ERR_PRINT(vformat("HFLuisaRenderer::load_blueprints_dir: cannot open %s", p_dir_path));
		out["loaded"] = 0;
		out["failed"] = 1;
		out["ids"] = ids;
		return out;
	}

	Vector<String> paths;
	_collect_hf_json_recursive(p_dir_path, paths);
	paths.sort();

	for (int i = 0; i < paths.size(); ++i) {
		Dictionary r = load_blueprint_file(paths[i], false);
		if (bool(r.get("ok", false))) {
			loaded++;
			ids.push_back(String(r.get("blueprint_id", "")));
		} else {
			failed++;
		}
	}
	out["loaded"] = loaded;
	out["failed"] = failed;
	out["ids"] = ids;
	return out;
}

Array HFLuisaRenderer::poll_blueprint_hot_reload() {
	Array reloaded;
	Array keys = blueprint_file_mtimes.keys();
	for (int i = 0; i < keys.size(); ++i) {
		String path = String(keys[i]);
		if (!FileAccess::exists(path)) {
			continue;
		}
		int64_t cur_mtime = static_cast<int64_t>(FileAccess::get_modified_time(path));
		if (cur_mtime != int64_t(blueprint_file_mtimes[path])) {
			Dictionary r = load_blueprint_file(path, true);
			if (bool(r.get("ok", false))) {
				reloaded.push_back(r);
			}
		}
	}
	return reloaded;
}

Dictionary HFLuisaRenderer::reload_all_blueprints() {
	uint64_t t0 = Time::get_singleton() ? Time::get_singleton()->get_ticks_usec() : 0u;
	int count = 0;
	Array keys = blueprint_file_mtimes.keys();
	for (int i = 0; i < keys.size(); ++i) {
		String path = String(keys[i]);
		if (FileAccess::exists(path)) {
			Dictionary r = load_blueprint_file(path, true);
			if (bool(r.get("ok", false))) {
				count++;
			}
		}
	}
	Dictionary out;
	out["reloaded_count"] = count;
	out["total_ms"] = Time::get_singleton() ? (double(Time::get_singleton()->get_ticks_usec() - t0) / 1000.0) : 0.0;
	return out;
}

bool HFLuisaRenderer::has_blueprint(const String &p_id) const {
	return scene_manager.has_blueprint(std::string(p_id.utf8().get_data()));
}

Array HFLuisaRenderer::list_blueprint_ids() const {
	Array ids = blueprint_ir_cache.keys();
	ids.sort();
	return ids;
}

Dictionary HFLuisaRenderer::get_blueprint_dict(const String &p_id) const {
	if (blueprint_ir_cache.has(p_id)) {
		Dictionary d = blueprint_ir_cache[p_id];
		return d.duplicate(true);
	}
	return Dictionary();
}

Dictionary HFLuisaRenderer::get_last_reload_summary() const {
	return last_reload_summary.duplicate(true);
}

void HFLuisaRenderer::clear_static_stamps() {
	static_stamp_records.clear();
	scene_manager.record_static_stamp_count(0, true);
}

double HFLuisaRenderer::_restamp_affected_static(const String &p_blueprint_id) {
	if (!initialized || static_stamp_records.is_empty()) {
		return 0.0;
	}
	Vector<StaticStampRecord> affected;
	for (int i = 0; i < static_stamp_records.size(); ++i) {
		if (static_stamp_records[i].blueprint_id == p_blueprint_id) {
			affected.push_back(static_stamp_records[i]);
		}
	}
	if (affected.is_empty()) {
		return 0.0;
	}
	double total_ms = 0.0;
	// Pass 1: revert affected footprints back to clean base terrain
	for (int i = 0; i < affected.size(); ++i) {
		const StaticStampRecord &s = affected[i];
		Dictionary r1 = _stamp_blueprint_to_world_internal(s.blueprint_id, s.pos, s.rot_deg, s.scale, s.combine_op, s.smooth_k, s.mat_override, true, false);
		total_ms += double(r1.get("stamp_ms", 0.0));
	}
	// Pass 2: re-stamp updated blueprint IR into those footprints
	for (int i = 0; i < affected.size(); ++i) {
		const StaticStampRecord &s = affected[i];
		Dictionary r2 = _stamp_blueprint_to_world_internal(s.blueprint_id, s.pos, s.rot_deg, s.scale, s.combine_op, s.smooth_k, s.mat_override, false, false);
		total_ms += double(r2.get("stamp_ms", 0.0));
	}
	return total_ms;
}

int HFLuisaRenderer::spawn_instance(const String &p_blueprint_id, const Vector3 &p_pos, const Vector3 &p_rot_deg, float p_scale, int p_parent_id, const String &p_socket_name, int p_mat_override, int p_part_id, float p_smin_world_k) {
	hf::HFInstanceDescPod desc;
	desc.blueprint_id = std::string(p_blueprint_id.utf8().get_data());
	desc.pos[0] = p_pos.x;
	desc.pos[1] = p_pos.y;
	desc.pos[2] = p_pos.z;
	desc.rot_rad[0] = p_rot_deg.x * kDeg2Rad;
	desc.rot_rad[1] = p_rot_deg.y * kDeg2Rad;
	desc.rot_rad[2] = p_rot_deg.z * kDeg2Rad;
	desc.scale = MAX(p_scale, 0.01f);
	desc.parent_id = static_cast<uint32_t>(MAX(p_parent_id, 0));
	desc.socket_name = std::string(p_socket_name.utf8().get_data());
	desc.material_override = p_mat_override;
	desc.part_id = static_cast<uint32_t>(MAX(p_part_id, 0));
	desc.smin_world_k = MAX(p_smin_world_k, 0.0f);
	desc.flags = 2u; // visible
	return static_cast<int>(scene_manager.spawn_instance(desc));
}

bool HFLuisaRenderer::remove_instance(int p_instance_id) {
	if (p_instance_id <= 0) {
		return false;
	}
	return scene_manager.remove_instance(static_cast<uint32_t>(p_instance_id));
}

void HFLuisaRenderer::clear_instances() {
	scene_manager.clear_instances();
	gbuffer_pipeline.clear_deformation_and_semantics();
}

bool HFLuisaRenderer::update_instance_transform(int p_instance_id, const Vector3 &p_pos, const Vector3 &p_rot_deg, float p_scale) {
	if (p_instance_id <= 0) {
		return false;
	}
	float pos[3] = { p_pos.x, p_pos.y, p_pos.z };
	float rot[3] = { p_rot_deg.x * kDeg2Rad, p_rot_deg.y * kDeg2Rad, p_rot_deg.z * kDeg2Rad };
	return scene_manager.update_instance_transform(static_cast<uint32_t>(p_instance_id), pos, rot, MAX(p_scale, 0.01f));
}

bool HFLuisaRenderer::attach_to_socket(int p_instance_id, int p_parent_id, const String &p_socket_name, const Vector3 &p_local_pos, const Vector3 &p_local_rot_deg, float p_scale) {
	if (p_instance_id <= 0) {
		return false;
	}
	float pos[3] = { p_local_pos.x, p_local_pos.y, p_local_pos.z };
	float rot[3] = { p_local_rot_deg.x * kDeg2Rad, p_local_rot_deg.y * kDeg2Rad, p_local_rot_deg.z * kDeg2Rad };
	return scene_manager.attach_to_socket(
			static_cast<uint32_t>(p_instance_id),
			static_cast<uint32_t>(MAX(p_parent_id, 0)),
			std::string(p_socket_name.utf8().get_data()),
			pos,
			rot,
			MAX(p_scale, 0.01f));
}

Dictionary HFLuisaRenderer::_stamp_blueprint_to_world_internal(const String &p_blueprint_id, const Vector3 &p_pos, const Vector3 &p_rot_deg, float p_scale, const String &p_combine_op, float p_smooth_k, int p_mat_override, bool p_revert_only, bool p_record_stamp) {
	if (!initialized) {
		Dictionary d;
		d["ok"] = false;
		d["stamp_ms"] = 0.0;
		return d;
	}
	{
		MutexLock lock(params_mtx);
		hf::HFWorldStampPod st;
		st.blueprint_id = std::string(p_blueprint_id.utf8().get_data());
		st.pos[0] = p_pos.x;
		st.pos[1] = p_pos.y;
		st.pos[2] = p_pos.z;
		st.rot_rad[0] = p_rot_deg.x * kDeg2Rad;
		st.rot_rad[1] = p_rot_deg.y * kDeg2Rad;
		st.rot_rad[2] = p_rot_deg.z * kDeg2Rad;
		st.scale = MAX(p_scale, 0.01f);
		st.combine_op = hf::parse_sdf_combine_op(std::string(p_combine_op.utf8().get_data()));
		st.smooth_k = MAX(p_smooth_k, 0.01f);
		st.mat_override = p_mat_override;
		st.revert_only = p_revert_only;
		pending_stamp_pod = st;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs && !rs->is_on_render_thread()) {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_stamp_blueprint_to_world));
		rs->sync();
	} else {
		_rt_stamp_blueprint_to_world();
	}
	Dictionary res;
	{
		MutexLock lock(params_mtx);
		res = stamp_result_cache.duplicate(true);
	}
	if (p_record_stamp && !p_revert_only && bool(res.get("ok", false))) {
		StaticStampRecord rec;
		rec.blueprint_id = p_blueprint_id;
		rec.pos = p_pos;
		rec.rot_deg = p_rot_deg;
		rec.scale = p_scale;
		rec.combine_op = p_combine_op;
		rec.smooth_k = p_smooth_k;
		rec.mat_override = p_mat_override;
		static_stamp_records.push_back(rec);
	}
	return res;
}

Dictionary HFLuisaRenderer::stamp_blueprint_to_world(const String &p_blueprint_id, const Vector3 &p_pos, const Vector3 &p_rot_deg, float p_scale, const String &p_combine_op, float p_smooth_k, int p_mat_override, bool p_revert_only) {
	return _stamp_blueprint_to_world_internal(p_blueprint_id, p_pos, p_rot_deg, p_scale, p_combine_op, p_smooth_k, p_mat_override, p_revert_only, !p_revert_only);
}

Dictionary HFLuisaRenderer::analyze_silhouette_metrics(int p_body_entity_id, int p_hat_entity_id) {
	if (!initialized) {
		Dictionary d;
		d["body_pixels"] = 0;
		d["hat_pixels"] = 0;
		d["total_pixels"] = 0;
		d["hat_area_ratio"] = 0.0;
		d["mask_64x64"] = PackedByteArray();
		return d;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs && !rs->is_on_render_thread()) {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_analyze_silhouette_metrics).bind(p_body_entity_id, p_hat_entity_id));
		rs->sync();
	} else {
		_rt_analyze_silhouette_metrics(p_body_entity_id, p_hat_entity_id);
	}
	MutexLock lock(params_mtx);
	return silhouette_result_cache;
}

Dictionary HFLuisaRenderer::get_scene_stats() const {
	hf::HFSceneManagerStats sc = scene_manager.get_stats();
	Dictionary d;
	d["blueprint_count"] = static_cast<int>(sc.blueprint_count);
	d["total_op_count"] = static_cast<int>(sc.total_ir_ops);
	d["baked_local_bricks"] = static_cast<int>(sc.baked_local_bricks);
	d["active_instances"] = static_cast<int>(sc.active_instances);
	d["visible_instances_last"] = static_cast<int>(sc.visible_instances_last);
	d["static_stamp_count"] = static_cast<int>(sc.static_stamp_count);
	d["last_cpu_sync_ms"] = sc.last_cpu_sync_ms;
	d["last_reload_ms"] = sc.last_reload_ms;
	d["vram_scene_mb"] = static_cast<int>(sc.vram_scene_mb);
	d["pt_blueprint_count"] = static_cast<int>(sc.pt_blueprint_count);
	d["pt_baked_blueprints"] = static_cast<int>(sc.pt_baked_blueprints);
	d["pt_pool_used_bricks"] = static_cast<int>(sc.pt_pool_used_bricks);
	d["pt_pool_capacity"] = static_cast<int>(sc.pt_pool_capacity);
	d["pt_vram_mb"] = static_cast<int>(sc.pt_vram_mb);
	d["pt_last_bake_ms"] = sc.pt_last_bake_ms;
	d["compile_ms"] = scene_manager.get_compile_ms();
	return d;
}

void HFLuisaRenderer::set_material_desc(int p_mat_id, const Dictionary &p_desc) {
	if (p_mat_id < 0 || p_mat_id >= int(hf::kMaxMaterials)) {
		return;
	}
	auto defaults = hf::make_default_material_library();
	hf::HFMaterialDescPod m = defaults[static_cast<uint32_t>(p_mat_id)];
	if (p_desc.has("albedo")) {
		extract_color_linear(p_desc["albedo"], m.albedo);
	}
	if (p_desc.has("accent_color")) {
		extract_color_linear(p_desc["accent_color"], m.accent_color);
	}
	if (p_desc.has("sss_color")) {
		extract_color_linear(p_desc["sss_color"], m.sss_color);
	}
	if (p_desc.has("roughness")) {
		m.roughness = float(p_desc["roughness"]);
	}
	if (p_desc.has("metallic")) {
		m.metallic = float(p_desc["metallic"]);
	}
	if (p_desc.has("clearcoat")) {
		m.clearcoat = float(p_desc["clearcoat"]);
	}
	if (p_desc.has("clearcoat_roughness")) {
		m.clearcoat_roughness = float(p_desc["clearcoat_roughness"]);
	}
	if (p_desc.has("porosity")) {
		m.porosity = float(p_desc["porosity"]);
	}
	if (p_desc.has("sss_strength")) {
		m.sss_strength = float(p_desc["sss_strength"]);
	}
	if (p_desc.has("detail_scale")) {
		m.detail_scale = float(p_desc["detail_scale"]);
	}
	if (p_desc.has("detail_strength")) {
		m.detail_strength = float(p_desc["detail_strength"]);
	}
	if (p_desc.has("emissive_strength")) {
		m.emissive_strength = float(p_desc["emissive_strength"]);
	}
	if (p_desc.has("wet_albedo_scale")) {
		m.wet_albedo_scale = float(p_desc["wet_albedo_scale"]);
	}
	gbuffer_pipeline.set_material_desc(static_cast<uint32_t>(p_mat_id), m);
}

void HFLuisaRenderer::reset_materials() {
	gbuffer_pipeline.reset_materials();
}

void HFLuisaRenderer::set_craft_tint(int p_tint_id, const Dictionary &p_desc) {
	if (p_tint_id <= 0 || p_tint_id >= int(hf::kMaxCraftTints)) {
		return;
	}
	hf::HFCraftTintDescPod d;
	if (p_desc.has("albedo")) {
		extract_color_linear(p_desc["albedo"], d.albedo);
		d.replace_mix = 0.85f;
	} else if (p_desc.has("tint")) {
		extract_color_linear(p_desc["tint"], d.albedo);
		d.replace_mix = 0.85f;
	}
	if (p_desc.has("replace_mix")) {
		d.replace_mix = CLAMP(float(p_desc["replace_mix"]), 0.0f, 1.0f);
	} else if (p_desc.has("tint_mix")) {
		d.replace_mix = CLAMP(float(p_desc["tint_mix"]), 0.0f, 1.0f);
	}
	if (p_desc.has("rough_delta")) {
		d.rough_delta = CLAMP(float(p_desc["rough_delta"]), -0.6f, 0.6f);
	} else if (p_desc.has("rough_bias")) {
		d.rough_delta = CLAMP(float(p_desc["rough_bias"]), -0.6f, 0.6f);
	}
	if (p_desc.has("emissive_boost")) {
		d.emissive_boost = MAX(float(p_desc["emissive_boost"]), 0.0f);
	}
	if (p_desc.has("metallic_bias")) {
		d.metallic_bias = CLAMP(float(p_desc["metallic_bias"]), -1.0f, 1.0f);
	}
	if (p_desc.has("clearcoat_bias")) {
		d.clearcoat_bias = CLAMP(float(p_desc["clearcoat_bias"]), -1.0f, 1.0f);
	}
	gbuffer_pipeline.set_craft_tint(static_cast<uint32_t>(p_tint_id), d);
}

void HFLuisaRenderer::reset_craft_tints() {
	{
		MutexLock lock(params_mtx);
		craft_tint_key_to_id.clear();
		next_craft_tint_slot = 1u;
	}
	gbuffer_pipeline.reset_craft_tints();
}

void HFLuisaRenderer::set_vfx_arcs(const Array &p_arcs) {
	std::vector<hf::HFVfxArcPod> arcs;
	arcs.reserve(MIN(p_arcs.size(), int(hf::kMaxVfxArcs)));
	for (int i = 0; i < p_arcs.size() && arcs.size() < hf::kMaxVfxArcs; ++i) {
		if (p_arcs[i].get_type() != Variant::DICTIONARY) {
			continue;
		}
		Dictionary ad = p_arcs[i];
		hf::HFVfxArcPod a;
		if (ad.has("p0")) {
			extract_vec3(ad["p0"], a.p0);
		}
		if (ad.has("p1")) {
			extract_vec3(ad["p1"], a.p1);
		}
		if (ad.has("sag_height")) {
			a.sag_height = float(ad["sag_height"]);
		} else if (ad.has("sag")) {
			a.sag_height = float(ad["sag"]);
		}
		if (ad.has("radius")) {
			a.radius = MAX(float(ad["radius"]), 0.008f);
		}
		if (ad.has("core_color")) {
			extract_color_linear(ad["core_color"], a.core_color);
		}
		if (ad.has("halo_color")) {
			extract_color_linear(ad["halo_color"], a.halo_color);
		}
		if (ad.has("intensity")) {
			a.intensity = MAX(float(ad["intensity"]), 0.0f);
		}
		if (ad.has("flow_speed")) {
			a.flow_speed = float(ad["flow_speed"]);
		}
		if (ad.has("ground_light_strength")) {
			a.ground_light_strength = MAX(float(ad["ground_light_strength"]), 0.0f);
		}
		if (ad.has("fiery") && bool(ad["fiery"])) {
			a.flags |= 1u;
		}
		if (ad.has("flags")) {
			a.flags |= static_cast<uint32_t>(int(ad["flags"]));
		}
		arcs.push_back(a);
	}
	gbuffer_pipeline.set_vfx_arcs(arcs);
}

void HFLuisaRenderer::clear_vfx_arcs() {
	gbuffer_pipeline.clear_vfx_arcs();
}

void HFLuisaRenderer::set_lights(const Array &p_lights) {
	std::vector<hf::HFLightDescPod> lights;
	lights.reserve(MIN(p_lights.size(), int(hf::kMaxLocalLights)));
	for (int i = 0; i < p_lights.size() && lights.size() < hf::kMaxLocalLights; ++i) {
		if (p_lights[i].get_type() != Variant::DICTIONARY) {
			continue;
		}
		Dictionary ld = p_lights[i];
		hf::HFLightDescPod l;
		if (ld.has("pos")) {
			extract_vec3(ld["pos"], l.pos);
		}
		if (ld.has("radius")) {
			l.radius = float(ld["radius"]);
		}
		if (ld.has("color")) {
			extract_color_linear(ld["color"], l.color);
		}
		if (ld.has("intensity")) {
			l.intensity = float(ld["intensity"]);
		}
		if (ld.has("dir")) {
			extract_vec3(ld["dir"], l.dir, 0.0f, -1.0f, 0.0f);
		}
		if (ld.has("type")) {
			Variant tv = ld["type"];
			if (tv.get_type() == Variant::STRING || tv.get_type() == Variant::STRING_NAME) {
				String s = String(tv).to_lower();
				if (s == "spot" || s == "spotlight") {
					l.type = hf::HF_LIGHT_SPOT;
				} else if (s == "kiln" || s == "area" || s == "kiln_area") {
					l.type = hf::HF_LIGHT_KILN_AREA;
				} else {
					l.type = hf::HF_LIGHT_POINT;
				}
			} else {
				l.type = static_cast<uint32_t>(CLAMP(int(tv), 0, 2));
			}
		}
		if (ld.has("spot_angle_deg")) {
			float outer_r = CLAMP(float(ld["spot_angle_deg"]), 5.0f, 88.0f) * kDeg2Rad;
			l.spot_cos_outer = std::cos(outer_r);
			l.spot_cos_inner = std::cos(outer_r * 0.65f);
		}
		if (ld.has("spot_inner_deg")) {
			l.spot_cos_inner = std::cos(CLAMP(float(ld["spot_inner_deg"]), 2.0f, 85.0f) * kDeg2Rad);
		}
		if (ld.has("flicker_amp")) {
			l.flicker_amp = float(ld["flicker_amp"]);
		}
		if (ld.has("flicker_freq")) {
			l.flicker_freq = float(ld["flicker_freq"]);
		}
		lights.push_back(l);
	}
	gbuffer_pipeline.set_lights(lights);
}

void HFLuisaRenderer::set_env_volumes(const Array &p_volumes) {
	std::vector<hf::HFLocalEnvVolumePod> vols;
	vols.reserve(MIN(p_volumes.size(), int(hf::kMaxLocalEnvVolumes)));
	for (int i = 0; i < p_volumes.size() && vols.size() < hf::kMaxLocalEnvVolumes; ++i) {
		if (p_volumes[i].get_type() != Variant::DICTIONARY) {
			continue;
		}
		Dictionary vd = p_volumes[i];
		hf::HFLocalEnvVolumePod v;
		if (vd.has("type")) {
			Variant tv = vd["type"];
			if (tv.get_type() == Variant::STRING || tv.get_type() == Variant::STRING_NAME) {
				String s = String(tv).to_lower();
				if (s == "water" || s == "water_volume") {
					v.type = hf::HF_ENV_VOL_WATER;
				} else if (s == "fire" || s == "fire_heat" || s == "fire_heat_volume") {
					v.type = hf::HF_ENV_VOL_FIRE_HEAT;
				} else if (s == "paint" || s == "paint_spray") {
					v.type = hf::HF_ENV_VOL_PAINT_SPRAY;
				} else if (s == "glass" || s == "glass_conduit" || s == "conduit" || s == "pod") {
					v.type = hf::HF_ENV_VOL_GLASS_CONDUIT;
				} else {
					v.type = hf::HF_ENV_VOL_SHELTER;
				}
			} else {
				v.type = static_cast<uint32_t>(CLAMP(int(tv), 0, 4));
			}
		}
		if (vd.has("pos")) {
			extract_vec3(vd["pos"], v.pos);
		}
		if (vd.has("extents")) {
			extract_vec3(vd["extents"], v.extents, 1.0f, 1.0f, 1.0f);
		} else if (vd.has("pos_b")) {
			extract_vec3(vd["pos_b"], v.extents, 0.0f, 2.0f, 0.0f);
		} else if (vd.has("radius")) {
			v.extents[0] = float(vd["radius"]);
			v.extents[1] = vd.has("core_radius") ? float(vd["core_radius"]) : (v.extents[0] * 0.42f);
			v.extents[2] = v.extents[0];
		}
		if (vd.has("param0")) {
			v.param0 = float(vd["param0"]);
		} else if (vd.has("outer_radius")) {
			v.param0 = float(vd["outer_radius"]);
		} else if (vd.has("intensity")) {
			v.param0 = float(vd["intensity"]);
		} else if (vd.has("turbidity")) {
			v.param0 = float(vd["turbidity"]);
		} else if (vd.has("softness")) {
			v.param0 = float(vd["softness"]);
		}
		if (vd.has("param1")) {
			v.param1 = float(vd["param1"]);
		} else if (vd.has("inner_radius")) {
			v.param1 = float(vd["inner_radius"]);
		} else if (vd.has("ripple_amp")) {
			v.param1 = float(vd["ripple_amp"]);
		} else if (vd.has("steam_boost")) {
			v.param1 = float(vd["steam_boost"]);
		} else if (vd.has("palette")) {
			v.param1 = float(vd["palette"]);
		}
		if (vd.has("param2")) {
			v.param2 = float(vd["param2"]);
		} else if (vd.has("fluid_mode")) {
			v.param2 = float(vd["fluid_mode"]);
		}
		if (vd.has("param3")) {
			v.param3 = float(vd["param3"]);
		} else if (vd.has("flow_speed")) {
			v.param3 = float(vd["flow_speed"]);
		}
		if (vd.has("color")) {
			extract_color_linear(vd["color"], v.aux_color);
		}
		vols.push_back(v);
	}
	gbuffer_pipeline.set_env_volumes(vols);
}

void HFLuisaRenderer::set_global_env_state(const Dictionary &p_env_dict) {
	hf::HFGlobalEnvStatePod e;
	if (p_env_dict.has("time_of_day_hours")) {
		e.time_of_day_hours = float(p_env_dict["time_of_day_hours"]);
		e.use_time_of_day = true;
	}
	if (p_env_dict.has("use_time_of_day")) {
		e.use_time_of_day = bool(p_env_dict["use_time_of_day"]);
	}
	if (p_env_dict.has("sun_intensity")) {
		e.sun_intensity = float(p_env_dict["sun_intensity"]);
	}
	if (p_env_dict.has("rain")) {
		e.rain_intensity = CLAMP(float(p_env_dict["rain"]), 0.0f, 1.0f);
	} else if (p_env_dict.has("rain_intensity")) {
		e.rain_intensity = CLAMP(float(p_env_dict["rain_intensity"]), 0.0f, 1.0f);
	}
	if (p_env_dict.has("snow")) {
		e.snow_intensity = CLAMP(float(p_env_dict["snow"]), 0.0f, 1.0f);
	} else if (p_env_dict.has("snow_intensity")) {
		e.snow_intensity = CLAMP(float(p_env_dict["snow_intensity"]), 0.0f, 1.0f);
	}
	if (p_env_dict.has("ambient_temp")) {
		e.ambient_temp = CLAMP(float(p_env_dict["ambient_temp"]), 0.0f, 1.0f);
	}
	if (p_env_dict.has("wind")) {
		extract_vec3(p_env_dict["wind"], e.wind, 0.35f, 0.0f, 0.15f);
	}
	if (p_env_dict.has("moon_star_intensity")) {
		e.moon_star_intensity = CLAMP(float(p_env_dict["moon_star_intensity"]), 0.0f, 1.5f);
	}
	gbuffer_pipeline.set_global_env_state(e);
}

void HFLuisaRenderer::set_atmosphere_preset(const String &p_preset_name, float p_blend_sec) {
	CharString utf8 = p_preset_name.utf8();
	uint32_t pid = hf::parse_atmosphere_preset_id(std::string(utf8.get_data()));
	gbuffer_pipeline.set_atmosphere_preset(pid, MAX(p_blend_sec, 0.0f));
}

void HFLuisaRenderer::set_atmosphere_params(const Dictionary &p_atmo_dict) {
	uint32_t base_id = hf::HF_ATMO_ACT1_SUNSET;
	if (p_atmo_dict.has("preset")) {
		CharString utf8 = String(p_atmo_dict["preset"]).utf8();
		base_id = hf::parse_atmosphere_preset_id(std::string(utf8.get_data()));
	}
	hf::HFAtmosphereParamsPod a = hf::make_atmosphere_preset(base_id);
	if (p_atmo_dict.has("key_dir")) {
		extract_vec3(p_atmo_dict["key_dir"], a.key_dir, a.key_dir[0], a.key_dir[1], a.key_dir[2]);
	}
	if (p_atmo_dict.has("key_intensity")) {
		a.key_intensity = float(p_atmo_dict["key_intensity"]);
	}
	if (p_atmo_dict.has("key_color")) {
		extract_color_linear(p_atmo_dict["key_color"], a.key_color);
	}
	if (p_atmo_dict.has("sky_zenith")) {
		extract_color_linear(p_atmo_dict["sky_zenith"], a.sky_zenith);
	}
	if (p_atmo_dict.has("sky_horizon")) {
		extract_color_linear(p_atmo_dict["sky_horizon"], a.sky_horizon);
	}
	if (p_atmo_dict.has("fog_color")) {
		extract_color_linear(p_atmo_dict["fog_color"], a.fog_color);
	}
	if (p_atmo_dict.has("fog_density")) {
		a.fog_density = float(p_atmo_dict["fog_density"]);
	}
	if (p_atmo_dict.has("fog_start_dist")) {
		a.fog_start_dist = MAX(float(p_atmo_dict["fog_start_dist"]), 0.0f);
	}
	if (p_atmo_dict.has("godray_strength")) {
		a.godray_strength = float(p_atmo_dict["godray_strength"]);
	}
	if (p_atmo_dict.has("starsea_intensity")) {
		a.starsea_intensity = float(p_atmo_dict["starsea_intensity"]);
	}
	if (p_atmo_dict.has("ambient_intensity")) {
		a.ambient_intensity = float(p_atmo_dict["ambient_intensity"]);
	}
	if (p_atmo_dict.has("ao_strength")) {
		a.ao_strength = float(p_atmo_dict["ao_strength"]);
	}
	if (p_atmo_dict.has("shadow_softness")) {
		a.shadow_softness = float(p_atmo_dict["shadow_softness"]);
	}
	gbuffer_pipeline.set_atmosphere_params(a);
}

void HFLuisaRenderer::set_post_params(const Dictionary &p_post_dict) {
	hf::HFPostParamsPod pp;
	if (p_post_dict.has("exposure")) pp.exposure = float(p_post_dict["exposure"]);
	if (p_post_dict.has("bloom_strength")) pp.bloom_strength = float(p_post_dict["bloom_strength"]);
	if (p_post_dict.has("bloom_threshold")) pp.bloom_threshold = float(p_post_dict["bloom_threshold"]);
	if (p_post_dict.has("bloom_knee")) pp.bloom_knee = float(p_post_dict["bloom_knee"]);
	if (p_post_dict.has("dof_strength")) pp.dof_strength = float(p_post_dict["dof_strength"]);
	if (p_post_dict.has("dof_focus_y")) pp.dof_focus_y = float(p_post_dict["dof_focus_y"]);
	if (p_post_dict.has("dof_band_width")) pp.dof_band_width = float(p_post_dict["dof_band_width"]);
	if (p_post_dict.has("dof_max_radius")) pp.dof_max_radius = float(p_post_dict["dof_max_radius"]);
	if (p_post_dict.has("saturation")) pp.saturation = float(p_post_dict["saturation"]);
	if (p_post_dict.has("contrast")) pp.contrast = float(p_post_dict["contrast"]);
	if (p_post_dict.has("vignette")) pp.vignette = float(p_post_dict["vignette"]);
	if (p_post_dict.has("agx_shoulder")) pp.agx_shoulder = float(p_post_dict["agx_shoulder"]);
	if (p_post_dict.has("grade_lift")) extract_vec3(p_post_dict["grade_lift"], pp.grade_lift, 0.0f, 0.0f, 0.0f);
	if (p_post_dict.has("grade_gamma")) extract_vec3(p_post_dict["grade_gamma"], pp.grade_gamma, 1.0f, 1.0f, 1.0f);
	if (p_post_dict.has("grade_gain")) extract_vec3(p_post_dict["grade_gain"], pp.grade_gain, 1.0f, 1.0f, 1.0f);
	bool override_p = p_post_dict.has("override_preset") ? bool(p_post_dict["override_preset"]) : true;
	gbuffer_pipeline.set_post_params(pp, override_p);
}

void HFLuisaRenderer::clear_post_override() {
	gbuffer_pipeline.clear_post_override();
}

void HFLuisaRenderer::set_lookdev_overrides(const Dictionary &p_ld_dict) {
	hf::HFLookDevOverridePod ld;
	ld.enabled = p_ld_dict.has("enabled") ? bool(p_ld_dict["enabled"]) : true;
	if (p_ld_dict.has("wetness")) ld.wetness_bias = CLAMP(float(p_ld_dict["wetness"]), 0.0f, 1.0f);
	if (p_ld_dict.has("dry_crack")) ld.dry_crack_bias = CLAMP(float(p_ld_dict["dry_crack"]), 0.0f, 1.0f);
	if (p_ld_dict.has("shell_integrity")) ld.shell_integrity = CLAMP(float(p_ld_dict["shell_integrity"]), 0.0f, 1.0f);
	if (p_ld_dict.has("kintsugi_glow")) ld.kintsugi_glow = CLAMP(float(p_ld_dict["kintsugi_glow"]), 0.0f, 3.0f);
	if (p_ld_dict.has("paint_cover")) ld.paint_cover_bias = CLAMP(float(p_ld_dict["paint_cover"]), 0.0f, 1.0f);
	if (p_ld_dict.has("paint_palette")) ld.paint_palette = static_cast<uint32_t>(CLAMP(int(p_ld_dict["paint_palette"]), 0, 4));
	if (p_ld_dict.has("stop_motion_12fps")) ld.stop_motion_12fps = bool(p_ld_dict["stop_motion_12fps"]);
	if (p_ld_dict.has("key_override_active")) ld.key_override_active = bool(p_ld_dict["key_override_active"]);
	if (p_ld_dict.has("key_yaw_deg")) {
		ld.key_yaw_deg = float(p_ld_dict["key_yaw_deg"]);
		if (!p_ld_dict.has("key_override_active")) {
			ld.key_override_active = true;
		}
	}
	if (p_ld_dict.has("key_pitch_deg")) {
		ld.key_pitch_deg = float(p_ld_dict["key_pitch_deg"]);
		if (!p_ld_dict.has("key_override_active")) {
			ld.key_override_active = true;
		}
	}
	gbuffer_pipeline.set_lookdev_overrides(ld);
}

void HFLuisaRenderer::_rt_apply_weather_rt_texture() {
	if (!initialized || !luisa_device || !luisa_stream || !gbuffer_pipeline.is_ready()) {
		last_op_ok.store(false, std::memory_order_release);
		return;
	}
	std::vector<uint8_t> rgba8;
	uint32_t w = 0u, h = 0u;
	hf::HFWeatherRtParamsPod params;
	{
		MutexLock lock(params_mtx);
		rgba8 = pending_weather_rt_rgba8;
		w = pending_weather_rt_w;
		h = pending_weather_rt_h;
		params = pending_weather_rt_params;
	}
	if (w == 0u || h == 0u || rgba8.size() < size_t(w) * size_t(h) * 4u) {
		last_op_ok.store(false, std::memory_order_release);
		return;
	}
	gbuffer_pipeline.set_weather_rt_texture(*luisa_device, *luisa_stream, rgba8, w, h, params);
	last_op_ok.store(true, std::memory_order_release);
}

void HFLuisaRenderer::_rt_clear_weather_rt_texture() {
	if (gbuffer_pipeline.is_ready()) {
		gbuffer_pipeline.clear_weather_rt_texture();
	}
}

bool HFLuisaRenderer::set_weather_rt_texture(const String &p_png_path, const Dictionary &p_params) {
	if (!initialized || p_png_path.is_empty()) {
		return false;
	}
	Ref<FileAccess> fa = FileAccess::open(p_png_path, FileAccess::READ);
	if (fa.is_null()) {
		ERR_PRINT(vformat("HFLuisaRenderer::set_weather_rt_texture: failed to open '%s'", p_png_path));
		return false;
	}
	PackedByteArray png_bytes = fa->get_buffer(fa->get_length());
	Ref<::Image> img;
	img.instantiate();
	Error err = img->load_png_from_buffer(png_bytes);
	if (err != OK || img->is_empty()) {
		ERR_PRINT(vformat("HFLuisaRenderer::set_weather_rt_texture: failed to decode PNG '%s' (err=%d)", p_png_path, int(err)));
		return false;
	}
	if (img->get_format() != ::Image::FORMAT_RGBA8) {
		img->convert(::Image::FORMAT_RGBA8);
	}
	PackedByteArray raw = img->get_data();
	uint32_t w = static_cast<uint32_t>(img->get_width());
	uint32_t h = static_cast<uint32_t>(img->get_height());
	if (w == 0u || h == 0u || size_t(raw.size()) < size_t(w) * size_t(h) * 4u) {
		return false;
	}

	hf::HFWeatherRtParamsPod wp;
	wp.enabled = p_params.has("enabled") ? bool(p_params["enabled"]) : true;
	if (p_params.has("target_mat")) {
		wp.target_mat_id = parse_variant_mat_id(p_params["target_mat"], 0xFFu);
	} else if (p_params.has("target_mat_id")) {
		int tid = int(p_params["target_mat_id"]);
		wp.target_mat_id = (tid < 0) ? 0xFFu : static_cast<uint32_t>(CLAMP(tid, 0, 255));
	}
	if (p_params.has("stain_color")) extract_color_linear(p_params["stain_color"], wp.stain_color);
	if (p_params.has("rub_color")) extract_color_linear(p_params["rub_color"], wp.rub_color);
	if (p_params.has("coat_tint")) extract_color_linear(p_params["coat_tint"], wp.coat_tint);
	if (p_params.has("groove_tau_rgb")) extract_vec3(p_params["groove_tau_rgb"], wp.groove_tau_rgb, wp.groove_tau_rgb[0], wp.groove_tau_rgb[1], wp.groove_tau_rgb[2]);
	if (p_params.has("groove_ref_m")) wp.groove_ref_m = MAX(float(p_params["groove_ref_m"]), 1.0e-4f);
	if (p_params.has("exposure_strength")) wp.exposure_strength = float(p_params["exposure_strength"]);
	if (p_params.has("grip_strength")) wp.grip_strength = float(p_params["grip_strength"]);
	if (p_params.has("stain_strength")) wp.stain_strength = float(p_params["stain_strength"]);
	if (p_params.has("rub_strength")) wp.rub_strength = float(p_params["rub_strength"]);
	if (p_params.has("mottle_strength")) wp.mottle_strength = float(p_params["mottle_strength"]);
	if (p_params.has("groove_strength")) wp.groove_strength = float(p_params["groove_strength"]);

	{
		MutexLock lock(params_mtx);
		pending_weather_rt_rgba8.assign(raw.ptr(), raw.ptr() + size_t(w) * size_t(h) * 4u);
		pending_weather_rt_w = w;
		pending_weather_rt_h = h;
		pending_weather_rt_params = wp;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	ERR_FAIL_NULL_V(rs, false);
	last_op_ok.store(false, std::memory_order_release);
	if (rs->is_on_render_thread()) {
		_rt_apply_weather_rt_texture();
	} else {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_apply_weather_rt_texture));
		rs->sync();
	}
	return last_op_ok.load(std::memory_order_acquire);
}

void HFLuisaRenderer::clear_weather_rt_texture() {
	if (!initialized) {
		return;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs && !rs->is_on_render_thread()) {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_clear_weather_rt_texture));
		rs->sync();
	} else {
		_rt_clear_weather_rt_texture();
	}
}

static bool hf_load_rgba8_png_file(const String &p_path, std::vector<uint8_t> &r_out, uint32_t &r_w, uint32_t &r_h) {
	r_out.clear();
	r_w = 0u;
	r_h = 0u;
	if (p_path.is_empty()) {
		return false;
	}
	Ref<FileAccess> fa = FileAccess::open(p_path, FileAccess::READ);
	if (fa.is_null()) {
		return false;
	}
	PackedByteArray png_bytes = fa->get_buffer(fa->get_length());
	Ref<::Image> img;
	img.instantiate();
	if (img->load_png_from_buffer(png_bytes) != OK || img->is_empty()) {
		return false;
	}
	if (img->get_format() != ::Image::FORMAT_RGBA8) {
		img->convert(::Image::FORMAT_RGBA8);
	}
	PackedByteArray raw = img->get_data();
	uint32_t w = static_cast<uint32_t>(img->get_width());
	uint32_t h = static_cast<uint32_t>(img->get_height());
	if (w == 0u || h == 0u || size_t(raw.size()) < size_t(w) * size_t(h) * 4u) {
		return false;
	}
	r_out.assign(raw.ptr(), raw.ptr() + size_t(w) * size_t(h) * 4u);
	r_w = w;
	r_h = h;
	return true;
}

void HFLuisaRenderer::_rt_apply_ceramic_ibl_textures() {
	if (!initialized || !luisa_device || !luisa_stream || !gbuffer_pipeline.is_ready()) {
		last_op_ok.store(false, std::memory_order_release);
		return;
	}
	std::vector<uint8_t> env_b, brdf_b, aob_b;
	uint32_t ew = 0u, eh = 0u, bw = 0u, bh = 0u, aw = 0u, ah = 0u;
	hf::HFCeramicIblParamsPod params;
	{
		MutexLock lock(params_mtx);
		env_b = pending_cibl_env_rgba8; ew = pending_cibl_env_w; eh = pending_cibl_env_h;
		brdf_b = pending_cibl_brdf_rgba8; bw = pending_cibl_brdf_w; bh = pending_cibl_brdf_h;
		aob_b = pending_cibl_aob_rgba8; aw = pending_cibl_aob_w; ah = pending_cibl_aob_h;
		params = pending_cibl_params;
	}
	gbuffer_pipeline.set_ceramic_ibl_textures(
			*luisa_device, *luisa_stream,
			env_b, ew, eh,
			brdf_b, bw, bh,
			aob_b, aw, ah,
			params);
	last_op_ok.store(true, std::memory_order_release);
}

void HFLuisaRenderer::_rt_clear_ceramic_ibl_textures() {
	if (gbuffer_pipeline.is_ready()) {
		gbuffer_pipeline.clear_ceramic_ibl_textures();
	}
}

void HFLuisaRenderer::_rt_read_vis_anatomy_stats() {
	Dictionary d;
	if (initialized && luisa_stream && gbuffer_pipeline.is_ready()) {
		hf::HFVisAnatomyStatsPod s = gbuffer_pipeline.get_vis_anatomy_stats(*luisa_stream);
		d["fg_hit_px"] = static_cast<int64_t>(s.fg_hit_px);
		d["fg_ray_steps"] = static_cast<int64_t>(s.fg_ray_steps);
		d["fg_analytic_evals"] = static_cast<int64_t>(s.fg_analytic_evals);
		d["fg_brick_evals"] = static_cast<int64_t>(s.fg_brick_evals);
		d["aabb_miss_px"] = static_cast<int64_t>(s.aabb_miss_px);
		d["aabb_miss_steps"] = static_cast<int64_t>(s.aabb_miss_steps);
		d["aabb_miss_evals"] = static_cast<int64_t>(s.aabb_miss_evals);
		d["max_ray_steps"] = static_cast<int64_t>(s.max_ray_steps);
		d["normal_evals"] = static_cast<int64_t>(s.normal_evals);
		d["tight_env_skips"] = static_cast<int64_t>(s.tight_env_skips);
		double inv_fg = (s.fg_hit_px > 0u) ? (1.0 / double(s.fg_hit_px)) : 0.0;
		double inv_miss = (s.aabb_miss_px > 0u) ? (1.0 / double(s.aabb_miss_px)) : 0.0;
		d["avg_fg_steps"] = double(s.fg_ray_steps) * inv_fg;
		d["avg_fg_analytic_evals"] = double(s.fg_analytic_evals) * inv_fg;
		d["avg_fg_brick_evals"] = double(s.fg_brick_evals) * inv_fg;
		d["avg_miss_steps"] = double(s.aabb_miss_steps) * inv_miss;
	}
	MutexLock lock(params_mtx);
	vis_anatomy_cache = d;
}

bool HFLuisaRenderer::set_ceramic_ibl_textures(const String &p_env_png, const String &p_brdf_png, const String &p_aob_png, const Dictionary &p_params) {
	if (!initialized) {
		return false;
	}
	std::vector<uint8_t> env_b, brdf_b, aob_b;
	uint32_t ew = 0u, eh = 0u, bw = 0u, bh = 0u, aw = 0u, ah = 0u;
	if (!p_env_png.is_empty()) hf_load_rgba8_png_file(p_env_png, env_b, ew, eh);
	if (!p_brdf_png.is_empty()) hf_load_rgba8_png_file(p_brdf_png, brdf_b, bw, bh);
	if (!p_aob_png.is_empty()) hf_load_rgba8_png_file(p_aob_png, aob_b, aw, ah);

	hf::HFCeramicIblParamsPod cp;
	cp.enabled = p_params.has("enabled") ? bool(p_params["enabled"]) : true;
	cp.stage_mask = p_params.has("stage_mask") ? static_cast<uint32_t>(int(p_params["stage_mask"])) : 0x1Fu;
	if (p_params.has("env_max_radiance")) cp.env_max_radiance = MAX(float(p_params["env_max_radiance"]), 1.0f);
	if (p_params.has("ibl_diffuse_scale")) cp.ibl_diffuse_scale = float(p_params["ibl_diffuse_scale"]);
	if (p_params.has("ibl_spec_scale")) cp.ibl_spec_scale = float(p_params["ibl_spec_scale"]);
	if (p_params.has("coat_ibl_scale")) cp.coat_ibl_scale = float(p_params["coat_ibl_scale"]);
	if (p_params.has("bent_normal_strength")) cp.bent_normal_strength = float(p_params["bent_normal_strength"]);
	if (p_params.has("baked_ao_strength")) cp.baked_ao_strength = float(p_params["baked_ao_strength"]);
	if (p_params.has("interior_bounce_strength")) cp.interior_bounce_strength = float(p_params["interior_bounce_strength"]);
	if (p_params.has("micro_rough_var")) cp.micro_rough_var = float(p_params["micro_rough_var"]);
	if (p_params.has("studio_floor_albedo")) extract_color_linear(p_params["studio_floor_albedo"], cp.studio_floor_albedo);
	if (p_params.has("dome_bg_rgb")) extract_color_linear(p_params["dome_bg_rgb"], cp.dome_bg_rgb);
	cp.has_baked_ao_bent = p_params.has("has_baked_ao_bent") ? bool(p_params["has_baked_ao_bent"]) : (aw > 0u);
	if (p_params.has("env_mip_count")) cp.env_mip_count = static_cast<uint32_t>(CLAMP(int(p_params["env_mip_count"]), 2, 16));

	{
		MutexLock lock(params_mtx);
		pending_cibl_env_rgba8 = std::move(env_b); pending_cibl_env_w = ew; pending_cibl_env_h = eh;
		pending_cibl_brdf_rgba8 = std::move(brdf_b); pending_cibl_brdf_w = bw; pending_cibl_brdf_h = bh;
		pending_cibl_aob_rgba8 = std::move(aob_b); pending_cibl_aob_w = aw; pending_cibl_aob_h = ah;
		pending_cibl_params = cp;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	ERR_FAIL_NULL_V(rs, false);
	last_op_ok.store(false, std::memory_order_release);
	if (rs->is_on_render_thread()) {
		_rt_apply_ceramic_ibl_textures();
	} else {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_apply_ceramic_ibl_textures));
		rs->sync();
	}
	return last_op_ok.load(std::memory_order_acquire);
}

void HFLuisaRenderer::clear_ceramic_ibl_textures() {
	if (!initialized) {
		return;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs && !rs->is_on_render_thread()) {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_clear_ceramic_ibl_textures));
		rs->sync();
	} else {
		_rt_clear_ceramic_ibl_textures();
	}
}

Dictionary HFLuisaRenderer::get_vis_anatomy_stats() {
	if (!initialized) {
		return Dictionary();
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs && !rs->is_on_render_thread()) {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_read_vis_anatomy_stats));
		rs->sync();
	} else {
		_rt_read_vis_anatomy_stats();
	}
	MutexLock lock(params_mtx);
	return vis_anatomy_cache.duplicate(true);
}

bool HFLuisaRenderer::capture_screenshot_png(const String &p_path) {
	return save_screenshot_png(p_path);
}

Dictionary HFLuisaRenderer::analyze_image_histogram(const Rect2 &p_roi_uv, int p_target_entity_id) {
	if (!initialized) {
		return Dictionary();
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs && !rs->is_on_render_thread()) {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_analyze_image_histogram).bind(p_roi_uv, p_target_entity_id));
		rs->sync();
	} else {
		_rt_analyze_image_histogram(p_roi_uv, p_target_entity_id);
	}
	MutexLock lock(params_mtx);
	return histogram_result_cache;
}

Dictionary HFLuisaRenderer::sample_surface_state(const Vector2 &p_screen_uv) {
	if (!initialized) {
		return Dictionary();
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs && !rs->is_on_render_thread()) {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_sample_surface_state).bind(p_screen_uv.x, p_screen_uv.y));
		rs->sync();
	} else {
		_rt_sample_surface_state(p_screen_uv.x, p_screen_uv.y);
	}
	MutexLock lock(params_mtx);
	return surface_sample_cache;
}

void HFLuisaRenderer::set_entity_pose_params(int p_entity_id, const Dictionary &p_pose_dict) {
	if (p_entity_id <= 0) {
		return;
	}
	hf::HFEntityPoseParamsPod p;
	if (p_pose_dict.has("anim_clock_mode")) {
		p.has_clock_mode = true;
		Variant v = p_pose_dict["anim_clock_mode"];
		if (v.get_type() == Variant::STRING || v.get_type() == Variant::STRING_NAME) {
			String s = String(v).to_lower();
			p.anim_clock_mode = (s.contains("12") || s.contains("step")) ? hf::HF_CLOCK_STEPPED_12FPS : hf::HF_CLOCK_CONTINUOUS_NATIVE;
		} else {
			p.anim_clock_mode = (int(v) != 0) ? hf::HF_CLOCK_STEPPED_12FPS : hf::HF_CLOCK_CONTINUOUS_NATIVE;
		}
	}
	if (p_pose_dict.has("phase_offset")) {
		p.has_phase_offset = true;
		p.phase_offset = float(p_pose_dict["phase_offset"]);
	}
	if (p_pose_dict.has("hitstop_freeze_sec")) {
		p.has_hitstop = true;
		p.hitstop_freeze_sec = float(p_pose_dict["hitstop_freeze_sec"]);
	}
	if (p_pose_dict.has("move_vel")) {
		p.has_move_vel = true;
		extract_vec3(p_pose_dict["move_vel"], p.move_vel);
	}
	if (p_pose_dict.has("squash_y")) {
		p.has_squash_y = true;
		p.squash_y = float(p_pose_dict["squash_y"]);
	}
	if (p_pose_dict.has("squash_impulse")) {
		p.has_squash_impulse = true;
		p.squash_impulse = float(p_pose_dict["squash_impulse"]);
	}
	if (p_pose_dict.has("arm_action_pose")) {
		p.has_arm_pose = true;
		Variant v = p_pose_dict["arm_action_pose"];
		if (v.get_type() == Variant::STRING || v.get_type() == Variant::STRING_NAME) {
			String s = String(v).to_lower();
			if (s.contains("raise")) p.arm_action_pose = hf::HF_POSE_RAISE_HAT;
			else if (s.contains("throw")) p.arm_action_pose = hf::HF_POSE_THROW;
			else if (s.contains("repair")) p.arm_action_pose = hf::HF_POSE_REPAIR;
			else if (s.contains("hit") || s.contains("shake")) p.arm_action_pose = hf::HF_POSE_HIT_SHAKE;
			else if (s.contains("shiver")) p.arm_action_pose = hf::HF_POSE_SHIVER;
			else p.arm_action_pose = hf::HF_POSE_IDLE;
		} else {
			p.arm_action_pose = static_cast<uint32_t>(MAX(int(v), 0));
		}
		if (p_pose_dict.has("arm_action_phase")) {
			p.arm_action_phase = float(p_pose_dict["arm_action_phase"]);
		}
	}
	if (p_pose_dict.has("hat_spring_impulse")) {
		p.has_hat_spring_impulse = true;
		extract_vec3(p_pose_dict["hat_spring_impulse"], p.hat_spring_impulse);
	}
	if (p_pose_dict.has("hat_tilt_deg")) {
		p.has_hat_tilt = true;
		float deg[3] = { 0.0f, 0.0f, 0.0f };
		extract_vec3(p_pose_dict["hat_tilt_deg"], deg);
		p.hat_tilt_rad[0] = deg[0] * kDeg2Rad;
		p.hat_tilt_rad[1] = deg[1] * kDeg2Rad;
		p.hat_tilt_rad[2] = deg[2] * kDeg2Rad;
	}
	if (p_pose_dict.has("breathe_amp")) {
		p.has_breathe_amp = true;
		p.breathe_amp = float(p_pose_dict["breathe_amp"]);
	}
	if (p_pose_dict.has("slump_enabled")) {
		p.has_slump_enabled = true;
		p.slump_enabled = bool(p_pose_dict["slump_enabled"]);
	}
	if (p_pose_dict.has("slump_amount")) {
		p.has_slump_amount = true;
		p.slump_amount = float(p_pose_dict["slump_amount"]);
	}
	if (p_pose_dict.has("shiver_amp")) {
		p.has_shiver_amp = true;
		p.shiver_amp = float(p_pose_dict["shiver_amp"]);
	}
	if (p_pose_dict.has("shell_voronoi_enabled")) {
		p.has_shell_voronoi = true;
		p.shell_voronoi_enabled = bool(p_pose_dict["shell_voronoi_enabled"]);
	}
	if (p_pose_dict.has("shell_chunk_bitmask")) {
		p.has_shell_mask = true;
		p.shell_chunk_bitmask = static_cast<uint64_t>(int64_t(p_pose_dict["shell_chunk_bitmask"]));
	}
	if (p_pose_dict.has("hollow_shell")) {
		p.has_hollow_shell = true;
		p.hollow_shell = bool(p_pose_dict["hollow_shell"]);
	}
	if (p_pose_dict.has("split_offset")) {
		p.has_split_offset = true;
		p.split_offset = float(p_pose_dict["split_offset"]);
	}
	if (p_pose_dict.has("kintsugi_glow")) {
		p.has_kintsugi_glow = true;
		p.kintsugi_glow = float(p_pose_dict["kintsugi_glow"]);
	}
	if (p_pose_dict.has("kintsugi_wave_y")) {
		p.has_kintsugi_wave_y = true;
		p.kintsugi_wave_y = float(p_pose_dict["kintsugi_wave_y"]);
	}
	if (p_pose_dict.has("growth_t")) {
		p.has_growth_t = true;
		p.growth_t = float(p_pose_dict["growth_t"]);
	}
	if (p_pose_dict.has("shelter_brim_radius")) {
		p.has_shelter_brim = true;
		p.shelter_brim_radius = float(p_pose_dict["shelter_brim_radius"]);
		if (p_pose_dict.has("shelter_brim_height")) p.shelter_brim_height = float(p_pose_dict["shelter_brim_height"]);
		if (p_pose_dict.has("shelter_y_offset")) p.shelter_y_offset = float(p_pose_dict["shelter_y_offset"]);
	}
	if (p_pose_dict.has("init_wetness") || p_pose_dict.has("init_thermal") || p_pose_dict.has("init_snow_frost") || p_pose_dict.has("init_dry_crack")) {
		p.has_env_override = true;
		if (p_pose_dict.has("init_wetness")) p.init_wetness = float(p_pose_dict["init_wetness"]);
		if (p_pose_dict.has("init_thermal")) p.init_thermal = float(p_pose_dict["init_thermal"]);
		if (p_pose_dict.has("init_snow_frost")) p.init_snow_frost = float(p_pose_dict["init_snow_frost"]);
		if (p_pose_dict.has("init_dry_crack")) p.init_dry_crack = float(p_pose_dict["init_dry_crack"]);
	}
	if (p_pose_dict.has("paint_cover")) {
		p.has_paint_override = true;
		p.paint_cover = float(p_pose_dict["paint_cover"]);
		if (p_pose_dict.has("paint_palette")) p.paint_palette = static_cast<uint32_t>(MAX(int(p_pose_dict["paint_palette"]), 0));
	}
	if (p_pose_dict.has("hidden")) {
		p.has_hidden = true;
		p.hidden = bool(p_pose_dict["hidden"]);
	}
	if (p_pose_dict.has("porosity")) {
		p.has_porosity = true;
		p.porosity = float(p_pose_dict["porosity"]);
	}
	if (p_pose_dict.has("canopy_peek_radius") || p_pose_dict.has("canopy_peek_focus")) {
		p.has_canopy_peek = true;
		if (p_pose_dict.has("canopy_peek_focus")) {
			extract_vec3(p_pose_dict["canopy_peek_focus"], p.canopy_peek_focus);
		}
		if (p_pose_dict.has("canopy_peek_radius")) {
			p.canopy_peek_radius = float(p_pose_dict["canopy_peek_radius"]);
		}
	}
	gbuffer_pipeline.set_entity_pose_params(static_cast<uint32_t>(p_entity_id), p);
}

void HFLuisaRenderer::emit_semantic_event(const String &p_event_name, const Dictionary &p_payload) {
	hf::HFSemanticEventPod ev;
	ev.name = p_event_name.utf8().get_data();
	if (p_payload.has("entity_id")) ev.entity_id = static_cast<uint32_t>(MAX(int(p_payload["entity_id"]), 0));
	if (p_payload.has("target_id") && ev.entity_id == 0u) ev.entity_id = static_cast<uint32_t>(MAX(int(p_payload["target_id"]), 0));
	if (p_payload.has("gear_rig_id") && ev.entity_id == 0u) ev.entity_id = static_cast<uint32_t>(MAX(int(p_payload["gear_rig_id"]), 0));

	if (p_payload.has("secondary_id")) ev.secondary_id = static_cast<uint32_t>(MAX(int(p_payload["secondary_id"]), 0));
	if (p_payload.has("hat_instance_id") && ev.secondary_id == 0u) ev.secondary_id = static_cast<uint32_t>(MAX(int(p_payload["hat_instance_id"]), 0));
	if (p_payload.has("core_entity_id") && ev.secondary_id == 0u) ev.secondary_id = static_cast<uint32_t>(MAX(int(p_payload["core_entity_id"]), 0));
	if (p_payload.has("detach_hat_entity_id") && ev.secondary_id == 0u) ev.secondary_id = static_cast<uint32_t>(MAX(int(p_payload["detach_hat_entity_id"]), 0));
	if (p_payload.has("tertiary_id")) ev.tertiary_id = static_cast<uint32_t>(MAX(int(p_payload["tertiary_id"]), 0));

	if (p_payload.has("gear_ids")) {
		Array arr = p_payload["gear_ids"];
		for (int i = 0; i < arr.size(); ++i) {
			ev.entity_ids.push_back(static_cast<uint32_t>(MAX(int(arr[i]), 0)));
		}
	}

	if (p_payload.has("hat_blueprint_id")) ev.string_param0 = String(p_payload["hat_blueprint_id"]).utf8().get_data();
	else if (p_payload.has("debris_style")) ev.string_param0 = String(p_payload["debris_style"]).utf8().get_data();
	else if (p_payload.has("paint_type")) ev.string_param0 = String(p_payload["paint_type"]).utf8().get_data();
	else if (p_payload.has("style")) ev.string_param0 = String(p_payload["style"]).utf8().get_data();

	if (p_payload.has("stage")) ev.string_param1 = String(p_payload["stage"]).utf8().get_data();
	else if (p_payload.has("socket_name")) ev.string_param1 = String(p_payload["socket_name"]).utf8().get_data();

	if (p_payload.has("world_pos")) {
		ev.has_vec3_a = true;
		extract_vec3(p_payload["world_pos"], ev.vec3_a);
	} else if (p_payload.has("hit_pos")) {
		ev.has_vec3_a = true;
		extract_vec3(p_payload["hit_pos"], ev.vec3_a);
	} else if (p_payload.has("impulse_vec3")) {
		ev.has_vec3_a = true;
		extract_vec3(p_payload["impulse_vec3"], ev.vec3_a);
	} else if (p_payload.has("wind_dir")) {
		ev.has_vec3_a = true;
		extract_vec3(p_payload["wind_dir"], ev.vec3_a);
	} else if (p_payload.has("vent_pos")) {
		ev.has_vec3_a = true;
		extract_vec3(p_payload["vent_pos"], ev.vec3_a);
	}

	if (p_payload.has("speeds")) {
		ev.has_vec3_b = true;
		extract_vec3(p_payload["speeds"], ev.vec3_b);
	}

	if (p_payload.has("radius")) ev.radius = float(p_payload["radius"]);
	if (p_payload.has("intensity")) ev.intensity = float(p_payload["intensity"]);
	if (p_payload.has("duration")) ev.duration = float(p_payload["duration"]);

	if (p_payload.has("rain")) { ev.has_scalar0 = true; ev.scalar0 = float(p_payload["rain"]); }
	else if (p_payload.has("target_hour")) { ev.has_scalar0 = true; ev.scalar0 = float(p_payload["target_hour"]); }
	else if (p_payload.has("progress_target")) { ev.has_scalar0 = true; ev.scalar0 = float(p_payload["progress_target"]); }
	else if (p_payload.has("shelter_radius")) { ev.has_scalar0 = true; ev.scalar0 = float(p_payload["shelter_radius"]); }
	else if (p_payload.has("split_offset")) { ev.has_scalar0 = true; ev.scalar0 = float(p_payload["split_offset"]); }

	if (p_payload.has("sun")) { ev.has_scalar1 = true; ev.scalar1 = float(p_payload["sun"]); }
	else if (p_payload.has("progress_start")) { ev.has_scalar1 = true; ev.scalar1 = float(p_payload["progress_start"]); }
	if (p_payload.has("snow")) { ev.has_scalar2 = true; ev.scalar2 = float(p_payload["snow"]); }
	if (p_payload.has("ambient_temp")) { ev.has_scalar3 = true; ev.scalar3 = float(p_payload["ambient_temp"]); }

	if (p_payload.has("count")) ev.int_param0 = int(p_payload["count"]);
	else if (p_payload.has("chunks")) ev.int_param0 = int(p_payload["chunks"]);
	else if (p_payload.has("palette")) ev.int_param0 = int(p_payload["palette"]);

	if (p_payload.has("detach_bool")) ev.bool_param0 = bool(p_payload["detach_bool"]);
	else if (p_payload.has("detach")) ev.bool_param0 = bool(p_payload["detach"]);
	else if (p_payload.has("jam_trigger")) ev.bool_param0 = bool(p_payload["jam_trigger"]);
	else if (p_payload.has("instant")) ev.bool_param0 = bool(p_payload["instant"]);
	else if (p_payload.has("force_steam")) ev.bool_param0 = bool(p_payload["force_steam"]);

	gbuffer_pipeline.emit_semantic_event(ev);
}

void HFLuisaRenderer::load_semantic_presets(const Dictionary &p_presets_dict) {
	hf::HFSemanticPresetConfigPod cfg;
	if (p_presets_dict.has("equip_squash_impulse")) cfg.equip_squash_impulse = float(p_presets_dict["equip_squash_impulse"]);
	if (p_presets_dict.has("equip_pop_height")) cfg.equip_pop_height = float(p_presets_dict["equip_pop_height"]);
	if (p_presets_dict.has("equip_duration")) cfg.equip_duration = float(p_presets_dict["equip_duration"]);
	if (p_presets_dict.has("knock_tilt_scale")) cfg.knock_tilt_scale = float(p_presets_dict["knock_tilt_scale"]);
	if (p_presets_dict.has("knock_detach_gravity")) cfg.knock_detach_gravity = float(p_presets_dict["knock_detach_gravity"]);
	if (p_presets_dict.has("knock_detach_bounce")) cfg.knock_detach_bounce = float(p_presets_dict["knock_detach_bounce"]);
	if (p_presets_dict.has("shatter_hitstop_sec")) cfg.shatter_hitstop_sec = float(p_presets_dict["shatter_hitstop_sec"]);
	if (p_presets_dict.has("shatter_shake_amp")) cfg.shatter_shake_amp = float(p_presets_dict["shatter_shake_amp"]);
	if (p_presets_dict.has("peel_chunks_per_hit")) cfg.peel_chunks_per_hit = static_cast<uint32_t>(CLAMP(int(p_presets_dict["peel_chunks_per_hit"]), 1, 64));
	if (p_presets_dict.has("lacquer_debris_count")) cfg.lacquer_debris_count = static_cast<uint32_t>(CLAMP(int(p_presets_dict["lacquer_debris_count"]), 1, 128));
	if (p_presets_dict.has("crust_debris_count")) cfg.crust_debris_count = static_cast<uint32_t>(CLAMP(int(p_presets_dict["crust_debris_count"]), 1, 128));
	if (p_presets_dict.has("porcelain_debris_count")) cfg.porcelain_debris_count = static_cast<uint32_t>(CLAMP(int(p_presets_dict["porcelain_debris_count"]), 1, 128));
	if (p_presets_dict.has("debris_lifetime_sec")) cfg.debris_lifetime_sec = float(p_presets_dict["debris_lifetime_sec"]);
	if (p_presets_dict.has("bake_default_duration")) cfg.bake_default_duration = float(p_presets_dict["bake_default_duration"]);
	if (p_presets_dict.has("bake_fire_volume_linger")) cfg.bake_fire_volume_linger = float(p_presets_dict["bake_fire_volume_linger"]);
	if (p_presets_dict.has("splash_steam_boost")) cfg.splash_steam_boost = float(p_presets_dict["splash_steam_boost"]);
	if (p_presets_dict.has("splash_droplet_count")) cfg.splash_droplet_count = static_cast<uint32_t>(CLAMP(int(p_presets_dict["splash_droplet_count"]), 1, 64));
	if (p_presets_dict.has("kintsugi_default_duration")) cfg.kintsugi_default_duration = float(p_presets_dict["kintsugi_default_duration"]);
	if (p_presets_dict.has("kintsugi_peak_glow")) cfg.kintsugi_peak_glow = float(p_presets_dict["kintsugi_peak_glow"]);
	if (p_presets_dict.has("kintsugi_wakeup_squash")) cfg.kintsugi_wakeup_squash = float(p_presets_dict["kintsugi_wakeup_squash"]);
	if (p_presets_dict.has("gear_jam_shake_sec")) cfg.gear_jam_shake_sec = float(p_presets_dict["gear_jam_shake_sec"]);
	if (p_presets_dict.has("gear_jam_shake_amp")) cfg.gear_jam_shake_amp = float(p_presets_dict["gear_jam_shake_amp"]);
	if (p_presets_dict.has("gear_jam_spark_count")) cfg.gear_jam_spark_count = static_cast<uint32_t>(CLAMP(int(p_presets_dict["gear_jam_spark_count"]), 1, 128));
	if (p_presets_dict.has("plant_default_duration")) cfg.plant_default_duration = float(p_presets_dict["plant_default_duration"]);
	gbuffer_pipeline.set_semantic_presets(cfg);
	semantic_presets_cache = p_presets_dict.duplicate(true);
}

Dictionary HFLuisaRenderer::load_semantic_presets_file(const String &p_res_path) {
	if (!FileAccess::exists(p_res_path)) {
		ERR_PRINT(vformat("HFLuisaRenderer::load_semantic_presets_file: missing %s", p_res_path));
		return Dictionary();
	}
	Error err = OK;
	String txt = FileAccess::get_file_as_string(p_res_path, &err);
	if (err != OK) {
		ERR_PRINT(vformat("HFLuisaRenderer::load_semantic_presets_file: read error %d for %s", int(err), p_res_path));
		return Dictionary();
	}
	Ref<JSON> json;
	json.instantiate();
	if (json->parse(txt) != OK || json->get_data().get_type() != Variant::DICTIONARY) {
		ERR_PRINT(vformat("HFLuisaRenderer::load_semantic_presets_file: invalid JSON dictionary in %s", p_res_path));
		return Dictionary();
	}
	semantic_presets_path = p_res_path;
	semantic_presets_mtime = FileAccess::get_modified_time(p_res_path);
	Dictionary parsed = json->get_data();
	load_semantic_presets(parsed);
	return semantic_presets_cache.duplicate(true);
}

bool HFLuisaRenderer::poll_semantic_presets_hot_reload() {
	if (semantic_presets_path.is_empty() || !FileAccess::exists(semantic_presets_path)) {
		return false;
	}
	uint64_t mtime = FileAccess::get_modified_time(semantic_presets_path);
	if (mtime != semantic_presets_mtime) {
		return !load_semantic_presets_file(semantic_presets_path).is_empty();
	}
	return false;
}

Dictionary HFLuisaRenderer::get_semantic_presets() const {
	return semantic_presets_cache.duplicate(true);
}

int HFLuisaRenderer::spawn_debris_burst(const Dictionary &p_req_dict) {
	hf::HFDebrisSpawnRequestPod r;
	if (p_req_dict.has("origin")) extract_vec3(p_req_dict["origin"], r.origin);
	if (p_req_dict.has("dir_bias")) extract_vec3(p_req_dict["dir_bias"], r.dir_bias);
	if (p_req_dict.has("spread_radius")) r.spread_radius = float(p_req_dict["spread_radius"]);
	if (p_req_dict.has("speed_min")) r.speed_min = float(p_req_dict["speed_min"]);
	if (p_req_dict.has("speed_max")) r.speed_max = float(p_req_dict["speed_max"]);
	if (p_req_dict.has("size_min")) r.size_min = float(p_req_dict["size_min"]);
	if (p_req_dict.has("size_max")) r.size_max = float(p_req_dict["size_max"]);
	if (p_req_dict.has("lifetime_sec")) r.lifetime_sec = float(p_req_dict["lifetime_sec"]);
	if (p_req_dict.has("count")) r.count = static_cast<uint32_t>(CLAMP(int(p_req_dict["count"]), 1, 512));
	if (p_req_dict.has("style")) r.style = static_cast<uint32_t>(CLAMP(int(p_req_dict["style"]), 0, 4));
	if (p_req_dict.has("mat_id")) r.mat_id = static_cast<uint32_t>(CLAMP(int(p_req_dict["mat_id"]), 0, 15));
	if (p_req_dict.has("palette_idx")) r.palette_idx = static_cast<uint32_t>(CLAMP(int(p_req_dict["palette_idx"]), 0, 4));
	if (p_req_dict.has("seed")) r.seed = static_cast<uint32_t>(int(p_req_dict["seed"]));
	return static_cast<int>(gbuffer_pipeline.spawn_debris_burst(r));
}

void HFLuisaRenderer::clear_debris() {
	gbuffer_pipeline.clear_debris();
}

void HFLuisaRenderer::clear_semantics_and_deform() {
	gbuffer_pipeline.clear_deformation_and_semantics();
}

Dictionary HFLuisaRenderer::get_entity_physical_state(int p_entity_id) {
	if (!initialized || p_entity_id <= 0) {
		return Dictionary();
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs && !rs->is_on_render_thread()) {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_get_entity_physical_state).bind(p_entity_id));
		rs->sync();
	} else {
		_rt_get_entity_physical_state(p_entity_id);
	}
	MutexLock lock(params_mtx);
	return entity_phys_state_cache;
}

Dictionary HFLuisaRenderer::get_deformation_stats() {
	if (!initialized) {
		return Dictionary();
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs && !rs->is_on_render_thread()) {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_refresh_deform_stats));
		rs->sync();
	} else {
		_rt_refresh_deform_stats();
	}
	MutexLock lock(params_mtx);
	return deform_stats_cache;
}

Dictionary HFLuisaRenderer::get_semantic_bus_stats() const {
	hf::HFSemanticBusStatsPod s = gbuffer_pipeline.get_semantic_bus_stats();
	Dictionary d;
	d["queued_events"] = static_cast<int>(s.queued_events);
	d["active_timelines"] = static_cast<int>(s.active_timelines);
	d["total_events_processed"] = static_cast<int64_t>(s.total_events_processed);
	d["last_event_frame"] = static_cast<int64_t>(s.last_event_frame);
	d["presets_revision"] = static_cast<int>(s.presets_revision);
	return d;
}

Array HFLuisaRenderer::measure_roi_frame_diff(const Array &p_roi_rects, const Array &p_entity_filters, bool p_reset_reference) {
	if (!initialized) {
		return Array();
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs && !rs->is_on_render_thread()) {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_measure_roi_frame_diff).bind(p_roi_rects, p_entity_filters, p_reset_reference));
		rs->sync();
	} else {
		_rt_measure_roi_frame_diff(p_roi_rects, p_entity_filters, p_reset_reference);
	}
	MutexLock lock(params_mtx);
	return roi_diff_result_cache;
}

// ---- Spike 6 · Bidirectional Spatial Queries, Zero-Stall Ring & Universal sim_time_scale ----

void HFLuisaRenderer::request_screen_pick(const Array &p_coords, bool p_normalized_uv) {
	std::vector<hf::HFScreenPickReqPod> reqs;
	const int n = MIN(p_coords.size(), int(hf::kMaxScreenPicks));
	reqs.reserve(static_cast<size_t>(n));
	for (int i = 0; i < n; ++i) {
		hf::HFScreenPickReqPod r;
		r.normalized_uv = p_normalized_uv;
		Variant v = p_coords[i];
		if (v.get_type() == Variant::VECTOR2 || v.get_type() == Variant::VECTOR2I) {
			Vector2 pt = v;
			r.x = pt.x;
			r.y = pt.y;
		} else if (v.get_type() == Variant::DICTIONARY) {
			Dictionary d = v;
			if (d.has("pos")) {
				Vector2 pt = d["pos"];
				r.x = pt.x;
				r.y = pt.y;
			} else if (d.has("uv")) {
				Vector2 pt = d["uv"];
				r.x = pt.x;
				r.y = pt.y;
				r.normalized_uv = true;
			} else {
				r.x = float(d.get("x", 0.0f));
				r.y = float(d.get("y", 0.0f));
			}
			if (d.has("normalized_uv")) {
				r.normalized_uv = bool(d["normalized_uv"]);
			}
		} else if (v.get_type() == Variant::ARRAY) {
			Array a = v;
			if (a.size() >= 2) {
				r.x = float(a[0]);
				r.y = float(a[1]);
			}
		}
		reqs.push_back(r);
	}
	gbuffer_pipeline.request_screen_picks(reqs);
}

Array HFLuisaRenderer::consume_screen_pick_results() {
	uint64_t seq = 0u;
	std::vector<hf::HFScreenPickOutPod> res = gbuffer_pipeline.consume_screen_pick_results(&seq);
	Array arr;
	arr.resize(static_cast<int>(res.size()));
	for (size_t i = 0; i < res.size(); ++i) {
		const hf::HFScreenPickOutPod &r = res[i];
		Dictionary d;
		d["hit"] = r.hit;
		d["depth"] = r.depth;
		d["world_pos"] = Vector3(r.world_pos[0], r.world_pos[1], r.world_pos[2]);
		d["normal"] = Vector3(r.normal[0], r.normal[1], r.normal[2]);
		d["entity_id"] = static_cast<int>(r.entity_id);
		d["part_id"] = static_cast<int>(r.part_id);
		d["mat_id"] = static_cast<int>(r.mat_id);
		d["wetness"] = r.wetness;
		d["thermal"] = r.thermal;
		d["snow_frost"] = r.snow_frost;
		d["paint_cover"] = r.paint_cover;
		d["shelter_factor"] = r.shelter_factor;
		d["seq"] = static_cast<int64_t>(seq);
		arr[static_cast<int>(i)] = d;
	}
	return arr;
}

void HFLuisaRenderer::request_raycasts(const Array &p_rays) {
	std::vector<hf::HFRaycastReqPod> reqs;
	const int n = MIN(p_rays.size(), int(hf::kMaxRaycasts));
	reqs.reserve(static_cast<size_t>(n));
	for (int i = 0; i < n; ++i) {
		if (p_rays[i].get_type() != Variant::DICTIONARY) {
			continue;
		}
		Dictionary d = p_rays[i];
		hf::HFRaycastReqPod r;
		if (d.has("origin")) extract_vec3(d["origin"], r.origin, 0.0f, 1.0f, 0.0f);
		if (d.has("dir")) extract_vec3(d["dir"], r.dir, 0.0f, -1.0f, 0.0f);
		if (d.has("max_dist")) r.max_dist = MAX(float(d["max_dist"]), 0.05f);
		if (d.has("ignore_entity_id")) r.ignore_entity_id = static_cast<uint32_t>(MAX(int(d["ignore_entity_id"]), 0));
		if (d.has("layer_mask")) r.layer_mask = static_cast<uint32_t>(MAX(int(d["layer_mask"]), 0));
		reqs.push_back(r);
	}
	gbuffer_pipeline.request_raycasts(reqs);
}

Array HFLuisaRenderer::consume_raycast_results() {
	uint64_t seq = 0u;
	std::vector<hf::HFRaycastOutPod> res = gbuffer_pipeline.consume_raycast_results(&seq);
	Array arr;
	arr.resize(static_cast<int>(res.size()));
	for (size_t i = 0; i < res.size(); ++i) {
		const hf::HFRaycastOutPod &r = res[i];
		Dictionary d;
		d["hit"] = r.hit;
		d["t"] = r.t;
		d["world_pos"] = Vector3(r.world_pos[0], r.world_pos[1], r.world_pos[2]);
		d["normal"] = Vector3(r.normal[0], r.normal[1], r.normal[2]);
		d["entity_id"] = static_cast<int>(r.entity_id);
		d["part_id"] = static_cast<int>(r.part_id);
		d["mat_id"] = static_cast<int>(r.mat_id);
		d["seq"] = static_cast<int64_t>(seq);
		arr[static_cast<int>(i)] = d;
	}
	return arr;
}

void HFLuisaRenderer::request_surface_probes(const Array &p_probes) {
	std::vector<hf::HFSurfaceProbeReqPod> reqs;
	const int n = MIN(p_probes.size(), int(hf::kMaxSurfaceProbes));
	reqs.reserve(static_cast<size_t>(n));
	for (int i = 0; i < n; ++i) {
		hf::HFSurfaceProbeReqPod r;
		Variant v = p_probes[i];
		if (v.get_type() == Variant::DICTIONARY) {
			Dictionary d = v;
			if (d.has("world_pos")) extract_vec3(d["world_pos"], r.world_pos);
			else if (d.has("pos")) extract_vec3(d["pos"], r.world_pos);
			if (d.has("ignore_entity_id")) r.ignore_entity_id = static_cast<uint32_t>(MAX(int(d["ignore_entity_id"]), 0));
			if (d.has("layer_mask")) r.layer_mask = static_cast<uint32_t>(MAX(int(d["layer_mask"]), 0));
		} else {
			extract_vec3(v, r.world_pos);
		}
		reqs.push_back(r);
	}
	gbuffer_pipeline.request_surface_probes(reqs);
}

Array HFLuisaRenderer::consume_surface_probe_results() {
	uint64_t seq = 0u;
	std::vector<hf::HFSurfaceProbeOutPod> res = gbuffer_pipeline.consume_surface_probe_results(&seq);
	Array arr;
	arr.resize(static_cast<int>(res.size()));
	for (size_t i = 0; i < res.size(); ++i) {
		const hf::HFSurfaceProbeOutPod &r = res[i];
		Dictionary d;
		d["sdf_dist"] = r.sdf_dist;
		d["grad_normal"] = Vector3(r.grad_normal[0], r.grad_normal[1], r.grad_normal[2]);
		d["mat_id"] = static_cast<int>(r.mat_id);
		d["wetness"] = r.wetness;
		d["thermal"] = r.thermal;
		d["snow_frost"] = r.snow_frost;
		d["dry_crack_scorch"] = r.dry_crack_scorch;
		d["paint_cover"] = r.paint_cover;
		d["water_depth"] = r.water_depth;
		d["shelter_factor"] = r.shelter_factor;
		d["nearest_entity_id"] = static_cast<int>(r.nearest_entity_id);
		d["part_id"] = static_cast<int>(r.part_id);
		d["seq"] = static_cast<int64_t>(seq);
		arr[static_cast<int>(i)] = d;
	}
	return arr;
}

void HFLuisaRenderer::request_capsule_moves(const Array &p_capsules) {
	std::vector<hf::HFCapsuleMoveReqPod> reqs;
	const int n = MIN(p_capsules.size(), int(hf::kMaxCapsuleMoves));
	reqs.reserve(static_cast<size_t>(n));
	for (int i = 0; i < n; ++i) {
		if (p_capsules[i].get_type() != Variant::DICTIONARY) {
			continue;
		}
		Dictionary d = p_capsules[i];
		hf::HFCapsuleMoveReqPod r;
		if (d.has("pos")) extract_vec3(d["pos"], r.pos);
		if (d.has("delta_move")) extract_vec3(d["delta_move"], r.delta_move);
		if (d.has("radius")) r.radius = float(d["radius"]);
		if (d.has("height")) r.height = float(d["height"]);
		if (d.has("max_slope_deg")) r.max_slope_deg = float(d["max_slope_deg"]);
		if (d.has("ignore_entity_id")) r.ignore_entity_id = static_cast<uint32_t>(MAX(int(d["ignore_entity_id"]), 0));
		if (d.has("prev_standing_entity_id")) r.prev_standing_entity_id = static_cast<uint32_t>(MAX(int(d["prev_standing_entity_id"]), 0));
		if (d.has("layer_mask")) r.layer_mask = static_cast<uint32_t>(MAX(int(d["layer_mask"]), 0));
		if (d.has("req_tag")) r.req_tag = static_cast<uint32_t>(MAX(int(d["req_tag"]), 0));
		reqs.push_back(r);
	}
	gbuffer_pipeline.request_capsule_moves(reqs);
}

Array HFLuisaRenderer::consume_capsule_move_results() {
	uint64_t seq = 0u;
	std::vector<hf::HFCapsuleMoveOutPod> res = gbuffer_pipeline.consume_capsule_move_results(&seq);
	Array arr;
	arr.resize(static_cast<int>(res.size()));
	for (size_t i = 0; i < res.size(); ++i) {
		const hf::HFCapsuleMoveOutPod &r = res[i];
		Dictionary d;
		d["resolved_pos"] = Vector3(r.resolved_pos[0], r.resolved_pos[1], r.resolved_pos[2]);
		d["velocity_out"] = Vector3(r.velocity_out[0], r.velocity_out[1], r.velocity_out[2]);
		d["grounded"] = r.grounded;
		d["ground_normal"] = Vector3(r.ground_normal[0], r.ground_normal[1], r.ground_normal[2]);
		d["standing_entity_id"] = static_cast<int>(r.standing_entity_id);
		d["platform_delta_pos"] = Vector3(r.platform_delta_pos[0], r.platform_delta_pos[1], r.platform_delta_pos[2]);
		d["platform_delta_yaw"] = r.platform_delta_yaw;
		d["foot_mat_id"] = static_cast<int>(r.foot_mat_id);
		d["foot_wetness"] = r.foot_wetness;
		d["foot_thermal"] = r.foot_thermal;
		d["foot_snow_frost"] = r.foot_snow_frost;
		d["water_depth"] = r.water_depth;
		d["foot_paint_cover"] = r.foot_paint_cover;
		d["head_shelter_factor"] = r.head_shelter_factor;
		d["req_tag"] = static_cast<int>(r.req_tag);
		d["seq"] = static_cast<int64_t>(seq);
		arr[static_cast<int>(i)] = d;
	}
	return arr;
}

void HFLuisaRenderer::request_area_coverage(const Array &p_regions) {
	std::vector<hf::HFAreaCoverageReqPod> reqs;
	const int n = MIN(p_regions.size(), int(hf::kMaxAreaRegions));
	reqs.reserve(static_cast<size_t>(n));
	for (int i = 0; i < n; ++i) {
		if (p_regions[i].get_type() != Variant::DICTIONARY) {
			continue;
		}
		Dictionary d = p_regions[i];
		hf::HFAreaCoverageReqPod r;
		if (d.has("center")) extract_vec3(d["center"], r.center);
		if (d.has("radius")) r.radius_or_half_x = float(d["radius"]);
		else if (d.has("half_x")) r.radius_or_half_x = float(d["half_x"]);
		if (d.has("half_z")) r.half_z = float(d["half_z"]);
		else r.half_z = r.radius_or_half_x;
		if (d.has("step_m")) r.step_m = float(d["step_m"]);
		if (d.has("y_band_half")) r.y_band_half = float(d["y_band_half"]);
		if (d.has("shape")) {
			Variant sv = d["shape"];
			if (sv.get_type() == Variant::STRING || sv.get_type() == Variant::STRING_NAME) {
				String s = String(sv).to_lower();
				r.shape = (s == "aabb" || s == "box" || s == "rect") ? hf::HF_AREA_SHAPE_AABB : hf::HF_AREA_SHAPE_CIRCLE;
			} else {
				r.shape = static_cast<uint32_t>(CLAMP(int(sv), 0, 1));
			}
		}
		reqs.push_back(r);
	}
	gbuffer_pipeline.request_area_coverage(reqs);
}

Array HFLuisaRenderer::consume_area_coverage_results() {
	uint64_t seq = 0u;
	std::vector<hf::HFAreaCoverageOutPod> res = gbuffer_pipeline.consume_area_coverage_results(&seq);
	Array arr;
	arr.resize(static_cast<int>(res.size()));
	for (size_t i = 0; i < res.size(); ++i) {
		const hf::HFAreaCoverageOutPod &r = res[i];
		Dictionary d;
		d["sample_count"] = static_cast<int>(r.sample_count);
		d["paint_cover_ratio"] = r.paint_cover_ratio;
		d["scorch_crust_ratio"] = r.scorch_crust_ratio;
		d["mean_wetness"] = r.mean_wetness;
		d["mean_thermal"] = r.mean_thermal;
		d["mean_snow_frost"] = r.mean_snow_frost;
		Dictionary mr;
		mr["wasteland_earth"] = r.mat_ratios[0];
		mr["live_clay"] = r.mat_ratios[1];
		mr["porcelain"] = r.mat_ratios[2];
		mr["kiln_brick"] = r.mat_ratios[3];
		mr["iron_brass"] = r.mat_ratios[4];
		mr["other"] = r.mat_ratios[5];
		d["mat_ratios"] = mr;
		d["seq"] = static_cast<int64_t>(seq);
		arr[static_cast<int>(i)] = d;
	}
	return arr;
}

void HFLuisaRenderer::submit_gameplay_brush(const Dictionary &p_brush_dict) {
	Dictionary mapped = p_brush_dict.duplicate();
	if (mapped.has("type") && !mapped.has("op")) {
		String t = String(mapped["type"]).to_lower();
		if (t == "primer" || t == "paint" || t == "white_primer") {
			mapped["op"] = "paint";
			if (!mapped.has("paint_palette_idx")) mapped["paint_palette_idx"] = 0;
		} else if (t == "dig" || t == "carve" || t == "sub") {
			mapped["op"] = "sub";
		} else if (t == "pile" || t == "mud" || t == "add" || t == "smin") {
			mapped["op"] = "smin";
		} else if (t == "heat" || t == "bake" || t == "fire") {
			mapped["op"] = "heat";
		} else if (t == "water" || t == "wet") {
			mapped["op"] = "water";
		} else if (t == "freeze" || t == "snow") {
			mapped["op"] = "freeze";
		} else if (t == "revert") {
			mapped["op"] = "revert";
		}
	}
	submit_voxel_brush(mapped);
}

void HFLuisaRenderer::set_sim_time_scale(float p_scale) {
	gbuffer_pipeline.set_sim_time_scale(p_scale);
}

float HFLuisaRenderer::get_sim_time_scale() const {
	return gbuffer_pipeline.get_sim_time_scale();
}

void HFLuisaRenderer::clear_spatial_queries() {
	gbuffer_pipeline.clear_spatial_queries();
}

Dictionary HFLuisaRenderer::get_spatial_query_stats() const {
	hf::HFSpatialQueryStatsPod s = gbuffer_pipeline.get_spatial_query_stats();
	Dictionary d;
	d["submitted_seq"] = static_cast<int64_t>(s.submitted_seq);
	d["completed_seq"] = static_cast<int64_t>(s.completed_seq);
	d["last_pick_count"] = static_cast<int>(s.last_pick_count);
	d["last_ray_count"] = static_cast<int>(s.last_ray_count);
	d["last_probe_count"] = static_cast<int>(s.last_probe_count);
	d["last_capsule_count"] = static_cast<int>(s.last_capsule_count);
	d["last_area_count"] = static_cast<int>(s.last_area_count);
	d["last_cpu_consume_wait_ms"] = s.last_cpu_consume_wait_ms;
	d["vram_query_mb"] = static_cast<int>(s.vram_query_mb);
	d["compile_ms"] = s.compile_ms;
	return d;
}

Dictionary HFLuisaRenderer::project_world_to_screen_camera(const Vector3 &p_world_pos, const Vector3 &p_cam_target, float p_cam_yaw, float p_cam_pitch_deg, float p_cam_dist, const Vector2 &p_screen_size, float p_fov_deg) const {
	const float pitch_rad = CLAMP(p_cam_pitch_deg, 6.0f, 84.0f) * kDeg2Rad;
	const float dist = CLAMP(p_cam_dist, 2.0f, 135.0f);
	const float cp = std::cos(pitch_rad);
	const float sp = std::sin(pitch_rad);
	const float sy = std::sin(p_cam_yaw);
	const float cy = std::cos(p_cam_yaw);

	const Vector3 ro(
			p_cam_target.x + sy * cp * dist,
			p_cam_target.y + sp * dist,
			p_cam_target.z + cy * cp * dist);
	const Vector3 ww = (p_cam_target - ro).normalized();
	Vector3 uu(-ww.z, 0.0f, ww.x);
	if (uu.length_squared() < 1e-6f) {
		uu = Vector3(1.0f, 0.0f, 0.0f);
	} else {
		uu.normalize();
	}
	const Vector3 vv = uu.cross(ww);
	const Vector3 rel = p_world_pos - ro;
	const float rz = rel.dot(ww);

	Dictionary out;
	if (rz <= 0.1f) {
		out["visible"] = false;
		out["pos"] = Vector2(-1000.0f, -1000.0f);
		out["depth"] = rz;
		return out;
	}
	const float sw = MAX(p_screen_size.x, 1.0f);
	const float sh = MAX(p_screen_size.y, 1.0f);
	const float aspect = sw / sh;
	const float focal = (p_fov_deg > 5.0f) ? (1.0f / std::tan(CLAMP(p_fov_deg, 18.0f, 85.0f) * 0.5f * kDeg2Rad)) : 1.85f;
	const float ndc_x = (rel.dot(uu) * (focal / rz)) / aspect;
	const float ndc_y = rel.dot(vv) * (focal / rz);
	const float sx = (ndc_x * 0.5f + 0.5f) * sw;
	const float sy_px = (0.5f - ndc_y * 0.5f) * sh;
	out["visible"] = (sx >= -80.0f && sx <= sw + 80.0f && sy_px >= -80.0f && sy_px <= sh + 80.0f);
	out["pos"] = Vector2(sx, sy_px);
	out["depth"] = rz;
	return out;
}

Dictionary HFLuisaRenderer::project_world_to_screen(const Vector3 &p_world_pos, const Vector2 &p_screen_size) const {
	Vector3 cam_target;
	float cam_yaw = 0.0f;
	float cam_pitch_deg = 55.0f;
	float cam_dist = 18.0f;
	float cam_fov_deg = 0.0f;
	Vector2 scr = p_screen_size;
	{
		MutexLock lock(params_mtx);
		cam_target = Vector3(spike2_params.camera_target_x, spike2_params.camera_target_y, spike2_params.camera_target_z);
		cam_yaw = spike2_params.camera_yaw;
		cam_pitch_deg = spike2_params.camera_pitch_deg;
		cam_dist = spike2_params.camera_dist;
		cam_fov_deg = spike2_params.camera_fov_deg;
		if (scr.x <= 0.0f || scr.y <= 0.0f) {
			scr = Vector2(float(MAX(output_width, 1u)), float(MAX(output_height, 1u)));
		}
	}
	return project_world_to_screen_camera(p_world_pos, cam_target, cam_yaw, cam_pitch_deg, cam_dist, scr, cam_fov_deg);
}

void HFLuisaRenderer::reset_profiler() {
	if (!initialized) {
		return;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs && !rs->is_on_render_thread()) {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_reset_profiler));
		rs->sync();
	} else {
		_rt_reset_profiler();
	}
}

Dictionary HFLuisaRenderer::get_stats() const {
	Dictionary d;
	d["initialized"] = initialized;
	d["backend"] = "luisa-vk-xir";
	d["pipeline"] = spike2_active ? "spike2-3cascade-gbuffer" : "spike1-dualpath";
	{
		MutexLock lock(params_mtx);
		d["sdf_backend"] = String::utf8(hf::sdf_backend_mode_name(spike2_params.sdf_backend));
		d["compare_split_x"] = spike2_params.compare_split_x;
	}
	d["gpu_name"] = String::utf8(gpu_profiler.get_gpu_name().c_str());
	d["api_version"] = vformat("%d.%d.%d",
			VK_API_VERSION_MAJOR(negotiated_api_version),
			VK_API_VERSION_MINOR(negotiated_api_version),
			VK_API_VERSION_PATCH(negotiated_api_version));
	d["width"] = static_cast<int>(output_width);
	d["height"] = static_cast<int>(output_height);
	d["frame_count"] = static_cast<int64_t>(frame_count.load(std::memory_order_relaxed));
	d["shader_compile_ms"] = shader_compile_ms;
	d["last_dispatch_us"] = static_cast<int64_t>(last_dispatch_us.load(std::memory_order_relaxed));

	if (spike2_active && voxel_field.is_ready()) {
		hf::HFWorldFieldStats ws = voxel_field.get_stats();
		uint32_t gb_mb = gbuffer_pipeline.get_vram_gbuffer_mb();
		d["logical_voxels"] = static_cast<int64_t>(ws.logical_voxels);
		d["logical_bricks"] = static_cast<int>(ws.logical_bricks);
		d["active_bricks"] = static_cast<int>(ws.active_bricks_total);
		d["active_bricks_c0"] = static_cast<int>(ws.active_bricks_cascade[0]);
		d["active_bricks_c1"] = static_cast<int>(ws.active_bricks_cascade[1]);
		d["active_bricks_c2"] = static_cast<int>(ws.active_bricks_cascade[2]);
		d["free_bricks"] = static_cast<int>(ws.free_bricks);
		d["pool_capacity"] = static_cast<int>(ws.pool_capacity);
		d["dirty_bricks_last"] = static_cast<int>(ws.dirty_bricks_last);
		d["deferred_dirty_bricks"] = static_cast<int>(ws.deferred_dirty_bricks);
		d["reclaimed_bricks_total"] = static_cast<int>(ws.reclaimed_bricks_total);
		d["sparse_ratio"] = (ws.logical_bricks > 0u) ? (double(ws.active_bricks_total) / double(ws.logical_bricks)) : 0.0;
		d["vram_total_mb"] = static_cast<int>(ws.vram_total_mb + gb_mb);
	} else {
		HFSparseVoxelStats vs = sparse_pipeline.get_stats();
		d["logical_voxels"] = static_cast<int64_t>(vs.logical_voxels);
		d["logical_bricks"] = static_cast<int>(vs.logical_bricks);
		d["active_bricks"] = static_cast<int>(vs.active_bricks);
		d["pool_capacity"] = static_cast<int>(vs.pool_capacity);
		d["dirty_bricks_last"] = static_cast<int>(vs.dirty_bricks_last);
		d["vram_total_mb"] = static_cast<int>(vs.vram_total_mb);
	}

	HFGpuProfiler::AggregatedReport r = gpu_profiler.build_report();
	d["gpu_frame_ms"] = r.latest.total_gpu_ms;
	d["gpu_dirty_ms"] = r.latest.dirty_brick_rebuild_ms;
	d["gpu_prep_ms"] = r.latest.primary_prep_ms;
	d["gpu_primary_ms"] = r.latest.primary_visibility_ms;
	d["gpu_base_shading_ms"] = r.latest.base_shading_ms;
	d["gpu_present_ms"] = r.latest.debug_present_ms;
	d["gpu_shading_ms"] = r.latest.shading_present_ms;
	d["gpu_query_ms"] = r.latest.spatial_query_ms;
	d["gpu_query_p99_ms"] = r.spatial_query_ms.p99;
	d["gpu_frame_avg_ms"] = r.total_gpu_ms.avg;
	d["gpu_frame_p95_ms"] = r.total_gpu_ms.p95;
	d["gpu_frame_p99_ms"] = r.total_gpu_ms.p99;
	return d;
}

Dictionary HFLuisaRenderer::get_perf_report() {
	if (initialized) {
		RenderingServer *rs = RenderingServer::get_singleton();
		if (rs && !rs->is_on_render_thread()) {
			rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_harvest_profiler));
			rs->sync();
		} else {
			_rt_harvest_profiler();
		}
	}
	MutexLock lock(params_mtx);
	return _build_perf_dict_locked();
}

bool HFLuisaRenderer::export_perf_json(const String &p_path) {
	ERR_FAIL_COND_V(!initialized, false);
	RenderingServer *rs = RenderingServer::get_singleton();
	ERR_FAIL_NULL_V(rs, false);
	last_op_ok.store(false, std::memory_order_release);
	if (rs->is_on_render_thread()) {
		_rt_export_json(p_path);
	} else {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_export_json).bind(p_path));
		rs->sync();
	}
	return last_op_ok.load(std::memory_order_acquire);
}

bool HFLuisaRenderer::export_perf_csv(const String &p_path) {
	ERR_FAIL_COND_V(!initialized, false);
	RenderingServer *rs = RenderingServer::get_singleton();
	ERR_FAIL_NULL_V(rs, false);
	last_op_ok.store(false, std::memory_order_release);
	if (rs->is_on_render_thread()) {
		_rt_export_csv(p_path);
	} else {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_export_csv).bind(p_path));
		rs->sync();
	}
	return last_op_ok.load(std::memory_order_acquire);
}

Dictionary HFLuisaRenderer::run_benchmark(int p_scene_mode, int p_render_mode, int p_width, int p_height, int p_warmup, int p_samples) {
	ERR_FAIL_COND_V(!initialized, Dictionary());
	RenderingServer *rs = RenderingServer::get_singleton();
	ERR_FAIL_NULL_V(rs, Dictionary());
	last_op_ok.store(false, std::memory_order_release);
	if (rs->is_on_render_thread()) {
		_rt_run_benchmark(p_scene_mode, p_render_mode, p_width, p_height, p_warmup, p_samples);
	} else {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_run_benchmark).bind(p_scene_mode, p_render_mode, p_width, p_height, p_warmup, p_samples));
		rs->sync();
	}
	MutexLock lock(params_mtx);
	return benchmark_result_cache;
}

bool HFLuisaRenderer::save_screenshot_png(const String &p_path) {
	ERR_FAIL_COND_V(!initialized, false);
	RenderingServer *rs = RenderingServer::get_singleton();
	ERR_FAIL_NULL_V(rs, false);
	last_op_ok.store(false, std::memory_order_release);
	if (rs->is_on_render_thread()) {
		_rt_save_screenshot(p_path);
	} else {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_save_screenshot).bind(p_path));
		rs->sync();
	}
	return last_op_ok.load(std::memory_order_acquire);
}

bool HFLuisaRenderer::run_self_test(int p_width, int p_height) {
	if (!initialize(p_width, p_height)) {
		ERR_PRINT("HFLuisaRenderer self-test: initialize() failed.");
		return false;
	}

	RenderingServer *rs = RenderingServer::get_singleton();
	ERR_FAIL_NULL_V(rs, false);

	last_op_ok.store(false, std::memory_order_release);
	if (rs->is_on_render_thread()) {
		_rt_run_self_test();
	} else {
		rs->call_on_render_thread(callable_mp(this, &HFLuisaRenderer::_rt_run_self_test));
		rs->sync();
	}
	return last_op_ok.load(std::memory_order_acquire);
}

void HFLuisaRenderer::_bind_methods() {
	ClassDB::bind_method(D_METHOD("initialize", "width", "height"), &HFLuisaRenderer::initialize, DEFVAL(1280), DEFVAL(720));
	ClassDB::bind_method(D_METHOD("resize", "width", "height"), &HFLuisaRenderer::resize);
	ClassDB::bind_method(D_METHOD("render_frame", "time_sec"), &HFLuisaRenderer::render_frame);
	ClassDB::bind_method(D_METHOD("step_frames", "count", "dt"), &HFLuisaRenderer::step_frames, DEFVAL(0.016f));
	ClassDB::bind_method(D_METHOD("shutdown"), &HFLuisaRenderer::shutdown);
	ClassDB::bind_method(D_METHOD("is_initialized"), &HFLuisaRenderer::is_initialized);
	ClassDB::bind_method(D_METHOD("get_output_texture"), &HFLuisaRenderer::get_output_texture);
	ClassDB::bind_method(D_METHOD("get_output_rd_rid"), &HFLuisaRenderer::get_output_rd_rid);

	ClassDB::bind_method(D_METHOD("set_camera", "yaw", "pitch_deg", "dist"), &HFLuisaRenderer::set_camera);
	ClassDB::bind_method(D_METHOD("set_camera_target", "x", "y", "z"), &HFLuisaRenderer::set_camera_target);
	ClassDB::bind_method(D_METHOD("set_camera_fov", "fov_deg"), &HFLuisaRenderer::set_camera_fov);
	ClassDB::bind_method(D_METHOD("set_whitebox_params", "wetness", "hat_tilt_deg", "stop_motion_12fps", "show_normals"), &HFLuisaRenderer::set_whitebox_params);

	ClassDB::bind_method(D_METHOD("set_render_mode", "mode"), &HFLuisaRenderer::set_render_mode);
	ClassDB::bind_method(D_METHOD("set_scene_mode", "scene_mode"), &HFLuisaRenderer::set_scene_mode);
	ClassDB::bind_method(D_METHOD("set_clay_params", "wetness", "dry_crack", "hat_tilt_deg", "hat_type", "faction_material", "stop_motion_12fps"), &HFLuisaRenderer::set_clay_params);
	ClassDB::bind_method(D_METHOD("set_debug_view", "view_mode"), &HFLuisaRenderer::set_debug_view);
	ClassDB::bind_method(D_METHOD("set_debug_view_mode", "view_mode"), &HFLuisaRenderer::set_debug_view_mode);
	ClassDB::bind_method(D_METHOD("set_stress_brushes_enabled", "enabled"), &HFLuisaRenderer::set_stress_brushes_enabled);
	ClassDB::bind_method(D_METHOD("set_dirty_brick_budget", "max_bricks_per_frame"), &HFLuisaRenderer::set_dirty_brick_budget);

	ClassDB::bind_method(D_METHOD("set_sdf_backend", "mode"), &HFLuisaRenderer::set_sdf_backend);
	ClassDB::bind_method(D_METHOD("get_sdf_backend"), &HFLuisaRenderer::get_sdf_backend);
	ClassDB::bind_method(D_METHOD("set_phasetree_options", "opts"), &HFLuisaRenderer::set_phasetree_options);
	ClassDB::bind_method(D_METHOD("get_phasetree_options"), &HFLuisaRenderer::get_phasetree_options);
	ClassDB::bind_method(D_METHOD("get_phasetree_stats"), &HFLuisaRenderer::get_phasetree_stats);
	ClassDB::bind_method(D_METHOD("flush_phasetree_bakes"), &HFLuisaRenderer::flush_phasetree_bakes);

	ClassDB::bind_method(D_METHOD("submit_clay_brush", "pos", "radius", "op_type", "smooth_k", "wetness", "dry_crack"), &HFLuisaRenderer::submit_clay_brush, DEFVAL(0), DEFVAL(0.14f), DEFVAL(0.85f), DEFVAL(0.0f));
	ClassDB::bind_method(D_METHOD("clear_clay_brushes"), &HFLuisaRenderer::clear_clay_brushes);
	ClassDB::bind_method(D_METHOD("rebuild_world"), &HFLuisaRenderer::rebuild_world);

	ClassDB::bind_method(D_METHOD("submit_voxel_brush", "brush_dict"), &HFLuisaRenderer::submit_voxel_brush);
	ClassDB::bind_method(D_METHOD("clear_dynamic_voxels"), &HFLuisaRenderer::clear_dynamic_voxels);
	ClassDB::bind_method(D_METHOD("pick_world_pos", "screen_uv"), &HFLuisaRenderer::pick_world_pos);
	ClassDB::bind_method(D_METHOD("probe_seam_continuity"), &HFLuisaRenderer::probe_seam_continuity);

	ClassDB::bind_method(D_METHOD("set_world_variant", "variant"), &HFLuisaRenderer::set_world_variant);
	ClassDB::bind_method(D_METHOD("register_blueprint", "id", "ir_dict"), &HFLuisaRenderer::register_blueprint);
	ClassDB::bind_method(D_METHOD("reload_blueprint", "id", "ir_dict"), &HFLuisaRenderer::reload_blueprint);
	ClassDB::bind_method(D_METHOD("load_blueprint_file", "res_path", "is_reload"), &HFLuisaRenderer::load_blueprint_file, DEFVAL(false));
	ClassDB::bind_method(D_METHOD("load_blueprints_dir", "dir_path"), &HFLuisaRenderer::load_blueprints_dir, DEFVAL(String("res://assets/dsl")));
	ClassDB::bind_method(D_METHOD("poll_blueprint_hot_reload"), &HFLuisaRenderer::poll_blueprint_hot_reload);
	ClassDB::bind_method(D_METHOD("reload_all_blueprints"), &HFLuisaRenderer::reload_all_blueprints);
	ClassDB::bind_method(D_METHOD("has_blueprint", "id"), &HFLuisaRenderer::has_blueprint);
	ClassDB::bind_method(D_METHOD("list_blueprint_ids"), &HFLuisaRenderer::list_blueprint_ids);
	ClassDB::bind_method(D_METHOD("get_blueprint_dict", "id"), &HFLuisaRenderer::get_blueprint_dict);
	ClassDB::bind_method(D_METHOD("get_last_reload_summary"), &HFLuisaRenderer::get_last_reload_summary);
	ClassDB::bind_method(D_METHOD("clear_static_stamps"), &HFLuisaRenderer::clear_static_stamps);
	ClassDB::bind_method(D_METHOD("spawn_instance", "blueprint_id", "pos", "rot_deg", "scale", "parent_id", "socket_name", "mat_override", "part_id", "smin_world_k"), &HFLuisaRenderer::spawn_instance, DEFVAL(Vector3()), DEFVAL(1.0f), DEFVAL(0), DEFVAL(String()), DEFVAL(-1), DEFVAL(0), DEFVAL(0.0f));
	ClassDB::bind_method(D_METHOD("remove_instance", "instance_id"), &HFLuisaRenderer::remove_instance);
	ClassDB::bind_method(D_METHOD("clear_instances"), &HFLuisaRenderer::clear_instances);
	ClassDB::bind_method(D_METHOD("update_instance_transform", "instance_id", "pos", "rot_deg", "scale"), &HFLuisaRenderer::update_instance_transform, DEFVAL(1.0f));
	ClassDB::bind_method(D_METHOD("attach_to_socket", "instance_id", "parent_id", "socket_name", "local_pos", "local_rot_deg", "scale"), &HFLuisaRenderer::attach_to_socket, DEFVAL(Vector3()), DEFVAL(Vector3()), DEFVAL(1.0f));
	ClassDB::bind_method(D_METHOD("stamp_blueprint_to_world", "blueprint_id", "pos", "rot_deg", "scale", "combine_op", "smooth_k", "mat_override", "revert_only"), &HFLuisaRenderer::stamp_blueprint_to_world, DEFVAL(Vector3()), DEFVAL(1.0f), DEFVAL(String("smin")), DEFVAL(0.14f), DEFVAL(-1), DEFVAL(false));
	ClassDB::bind_method(D_METHOD("analyze_silhouette_metrics", "body_entity_id", "hat_entity_id"), &HFLuisaRenderer::analyze_silhouette_metrics, DEFVAL(0), DEFVAL(0));
	ClassDB::bind_method(D_METHOD("get_scene_stats"), &HFLuisaRenderer::get_scene_stats);

	ClassDB::bind_method(D_METHOD("set_material_desc", "mat_id", "desc"), &HFLuisaRenderer::set_material_desc);
	ClassDB::bind_method(D_METHOD("reset_materials"), &HFLuisaRenderer::reset_materials);
	ClassDB::bind_method(D_METHOD("set_craft_tint", "tint_id", "desc"), &HFLuisaRenderer::set_craft_tint);
	ClassDB::bind_method(D_METHOD("reset_craft_tints"), &HFLuisaRenderer::reset_craft_tints);
	ClassDB::bind_method(D_METHOD("set_vfx_arcs", "arcs"), &HFLuisaRenderer::set_vfx_arcs);
	ClassDB::bind_method(D_METHOD("clear_vfx_arcs"), &HFLuisaRenderer::clear_vfx_arcs);
	ClassDB::bind_method(D_METHOD("set_lights", "lights"), &HFLuisaRenderer::set_lights);
	ClassDB::bind_method(D_METHOD("set_env_volumes", "volumes"), &HFLuisaRenderer::set_env_volumes);
	ClassDB::bind_method(D_METHOD("set_global_env_state", "env_dict"), &HFLuisaRenderer::set_global_env_state);
	ClassDB::bind_method(D_METHOD("set_atmosphere_preset", "preset_name", "blend_sec"), &HFLuisaRenderer::set_atmosphere_preset, DEFVAL(0.0f));
	ClassDB::bind_method(D_METHOD("set_atmosphere_params", "atmo_dict"), &HFLuisaRenderer::set_atmosphere_params);
	ClassDB::bind_method(D_METHOD("set_post_params", "post_dict"), &HFLuisaRenderer::set_post_params);
	ClassDB::bind_method(D_METHOD("clear_post_override"), &HFLuisaRenderer::clear_post_override);
	ClassDB::bind_method(D_METHOD("set_lookdev_overrides", "ld_dict"), &HFLuisaRenderer::set_lookdev_overrides);
	ClassDB::bind_method(D_METHOD("set_weather_rt_texture", "png_path", "params"), &HFLuisaRenderer::set_weather_rt_texture, DEFVAL(Dictionary()));
	ClassDB::bind_method(D_METHOD("clear_weather_rt_texture"), &HFLuisaRenderer::clear_weather_rt_texture);
	ClassDB::bind_method(D_METHOD("set_ceramic_ibl_textures", "env_png", "brdf_png", "aob_png", "params"), &HFLuisaRenderer::set_ceramic_ibl_textures, DEFVAL(Dictionary()));
	ClassDB::bind_method(D_METHOD("clear_ceramic_ibl_textures"), &HFLuisaRenderer::clear_ceramic_ibl_textures);
	ClassDB::bind_method(D_METHOD("get_vis_anatomy_stats"), &HFLuisaRenderer::get_vis_anatomy_stats);
	ClassDB::bind_method(D_METHOD("capture_screenshot_png", "path"), &HFLuisaRenderer::capture_screenshot_png);
	ClassDB::bind_method(D_METHOD("analyze_image_histogram", "roi_uv", "target_entity_id"), &HFLuisaRenderer::analyze_image_histogram, DEFVAL(Rect2(0.0f, 0.0f, 1.0f, 1.0f)), DEFVAL(0));
	ClassDB::bind_method(D_METHOD("sample_surface_state", "screen_uv"), &HFLuisaRenderer::sample_surface_state);

	ClassDB::bind_method(D_METHOD("set_entity_pose_params", "entity_id", "pose_dict"), &HFLuisaRenderer::set_entity_pose_params);
	ClassDB::bind_method(D_METHOD("emit_semantic_event", "event_name", "payload"), &HFLuisaRenderer::emit_semantic_event, DEFVAL(Dictionary()));
	ClassDB::bind_method(D_METHOD("load_semantic_presets", "presets_dict"), &HFLuisaRenderer::load_semantic_presets);
	ClassDB::bind_method(D_METHOD("load_semantic_presets_file", "res_path"), &HFLuisaRenderer::load_semantic_presets_file, DEFVAL(String("res://src/dsl/semantics/semantic_presets.json")));
	ClassDB::bind_method(D_METHOD("poll_semantic_presets_hot_reload"), &HFLuisaRenderer::poll_semantic_presets_hot_reload);
	ClassDB::bind_method(D_METHOD("get_semantic_presets"), &HFLuisaRenderer::get_semantic_presets);
	ClassDB::bind_method(D_METHOD("spawn_debris_burst", "req_dict"), &HFLuisaRenderer::spawn_debris_burst);
	ClassDB::bind_method(D_METHOD("clear_debris"), &HFLuisaRenderer::clear_debris);
	ClassDB::bind_method(D_METHOD("clear_semantics_and_deform"), &HFLuisaRenderer::clear_semantics_and_deform);
	ClassDB::bind_method(D_METHOD("get_entity_physical_state", "entity_id"), &HFLuisaRenderer::get_entity_physical_state);
	ClassDB::bind_method(D_METHOD("get_deformation_stats"), &HFLuisaRenderer::get_deformation_stats);
	ClassDB::bind_method(D_METHOD("get_semantic_bus_stats"), &HFLuisaRenderer::get_semantic_bus_stats);
	ClassDB::bind_method(D_METHOD("measure_roi_frame_diff", "roi_rects", "entity_filters", "reset_reference"), &HFLuisaRenderer::measure_roi_frame_diff, DEFVAL(Array()), DEFVAL(false));

	ClassDB::bind_method(D_METHOD("request_screen_pick", "coords", "normalized_uv"), &HFLuisaRenderer::request_screen_pick, DEFVAL(false));
	ClassDB::bind_method(D_METHOD("consume_screen_pick_results"), &HFLuisaRenderer::consume_screen_pick_results);
	ClassDB::bind_method(D_METHOD("request_raycasts", "rays"), &HFLuisaRenderer::request_raycasts);
	ClassDB::bind_method(D_METHOD("consume_raycast_results"), &HFLuisaRenderer::consume_raycast_results);
	ClassDB::bind_method(D_METHOD("request_surface_probes", "probes"), &HFLuisaRenderer::request_surface_probes);
	ClassDB::bind_method(D_METHOD("consume_surface_probe_results"), &HFLuisaRenderer::consume_surface_probe_results);
	ClassDB::bind_method(D_METHOD("request_capsule_moves", "capsules"), &HFLuisaRenderer::request_capsule_moves);
	ClassDB::bind_method(D_METHOD("consume_capsule_move_results"), &HFLuisaRenderer::consume_capsule_move_results);
	ClassDB::bind_method(D_METHOD("request_area_coverage", "regions"), &HFLuisaRenderer::request_area_coverage);
	ClassDB::bind_method(D_METHOD("consume_area_coverage_results"), &HFLuisaRenderer::consume_area_coverage_results);
	ClassDB::bind_method(D_METHOD("submit_gameplay_brush", "brush_dict"), &HFLuisaRenderer::submit_gameplay_brush);
	ClassDB::bind_method(D_METHOD("set_sim_time_scale", "scale"), &HFLuisaRenderer::set_sim_time_scale);
	ClassDB::bind_method(D_METHOD("get_sim_time_scale"), &HFLuisaRenderer::get_sim_time_scale);
	ClassDB::bind_method(D_METHOD("clear_spatial_queries"), &HFLuisaRenderer::clear_spatial_queries);
	ClassDB::bind_method(D_METHOD("get_spatial_query_stats"), &HFLuisaRenderer::get_spatial_query_stats);
	ClassDB::bind_method(D_METHOD("project_world_to_screen", "world_pos", "screen_size"), &HFLuisaRenderer::project_world_to_screen, DEFVAL(Vector2()));
	ClassDB::bind_method(D_METHOD("project_world_to_screen_camera", "world_pos", "cam_target", "cam_yaw", "cam_pitch_deg", "cam_dist", "screen_size", "fov_deg"), &HFLuisaRenderer::project_world_to_screen_camera, DEFVAL(0.0f));

	ClassDB::bind_method(D_METHOD("reset_profiler"), &HFLuisaRenderer::reset_profiler);
	ClassDB::bind_method(D_METHOD("get_stats"), &HFLuisaRenderer::get_stats);
	ClassDB::bind_method(D_METHOD("get_perf_report"), &HFLuisaRenderer::get_perf_report);
	ClassDB::bind_method(D_METHOD("export_perf_json", "path"), &HFLuisaRenderer::export_perf_json);
	ClassDB::bind_method(D_METHOD("export_perf_csv", "path"), &HFLuisaRenderer::export_perf_csv);
	ClassDB::bind_method(D_METHOD("run_benchmark", "scene_mode", "render_mode", "width", "height", "warmup", "samples"), &HFLuisaRenderer::run_benchmark, DEFVAL(16), DEFVAL(90));
	ClassDB::bind_method(D_METHOD("save_screenshot_png", "path"), &HFLuisaRenderer::save_screenshot_png);
	ClassDB::bind_method(D_METHOD("run_self_test", "width", "height"), &HFLuisaRenderer::run_self_test, DEFVAL(256), DEFVAL(256));
}

#endif // HF_LUISA_RENDERER_ENABLED
