#include "hex_grid_map.h"

#include "core/core_string_names.h"
#include "core/math/math_funcs.h"
#include "core/string/ustring.h"
#include "core/templates/list.h"
#include "core/templates/pair.h"
#include "core/object/callable_mp.h"
#include "core/object/class_db.h"
#include "core/os/memory.h"
#include "scene/main/scene_tree.h"
#include "servers/rendering/rendering_server.h"
#include "servers/rendering/rendering_server_enums.h"

#ifndef PHYSICS_3D_DISABLED
#include "servers/physics_3d/physics_server_3d.h"
#endif

static const Vector2i HEX_NEIGHBORS_POINTY[6] = {
	Vector2i(1, 0),
	Vector2i(1, -1),
	Vector2i(0, -1),
	Vector2i(-1, 0),
	Vector2i(-1, 1),
	Vector2i(0, 1)
};

static const Vector2i HEX_NEIGHBORS_FLAT[6] = {
	Vector2i(1, 0),
	Vector2i(1, -1),
	Vector2i(0, -1),
	Vector2i(-1, 0),
	Vector2i(-1, 1),
	Vector2i(0, 1)
};

Vector2i HexGridMap::_cube_round(float p_q, float p_r) {
	float s = -p_q - p_r;
	int rq = (int)Math::round(p_q);
	int rr = (int)Math::round(p_r);
	int rs = (int)Math::round(s);

	float dq = Math::abs((float)rq - p_q);
	float dr = Math::abs((float)rr - p_r);
	float ds = Math::abs((float)rs - s);

	if (dq > dr && dq > ds) {
		rq = -rr - rs;
	} else if (dr > ds) {
		rr = -rq - rs;
	}
	return Vector2i(rq, rr);
}

void HexGridMap::_bind_methods() {
	ClassDB::bind_method(D_METHOD("set_grid_data", "grid_data"), &HexGridMap::set_grid_data);
	ClassDB::bind_method(D_METHOD("get_grid_data"), &HexGridMap::get_grid_data);

	ClassDB::bind_method(D_METHOD("set_terrain_library", "terrain_library"), &HexGridMap::set_terrain_library);
	ClassDB::bind_method(D_METHOD("get_terrain_library"), &HexGridMap::get_terrain_library);

	ClassDB::bind_method(D_METHOD("set_transition_library", "transition_library"), &HexGridMap::set_transition_library);
	ClassDB::bind_method(D_METHOD("get_transition_library"), &HexGridMap::get_transition_library);
	ClassDB::bind_method(D_METHOD("refresh_transitions"), &HexGridMap::refresh_transitions);
	ClassDB::bind_method(D_METHOD("get_transition_instances"), &HexGridMap::get_transition_instances);

	ClassDB::bind_method(D_METHOD("set_hex_size", "hex_size"), &HexGridMap::set_hex_size);
	ClassDB::bind_method(D_METHOD("get_hex_size"), &HexGridMap::get_hex_size);

	ClassDB::bind_method(D_METHOD("set_cell_height_step", "cell_height_step"), &HexGridMap::set_cell_height_step);
	ClassDB::bind_method(D_METHOD("get_cell_height_step"), &HexGridMap::get_cell_height_step);

	ClassDB::bind_method(D_METHOD("set_chunk_size", "chunk_size"), &HexGridMap::set_chunk_size);
	ClassDB::bind_method(D_METHOD("get_chunk_size"), &HexGridMap::get_chunk_size);

	ClassDB::bind_method(D_METHOD("set_orientation", "orientation"), &HexGridMap::set_orientation);
	ClassDB::bind_method(D_METHOD("get_orientation"), &HexGridMap::get_orientation);

	ClassDB::bind_method(D_METHOD("set_collision_layer", "collision_layer"), &HexGridMap::set_collision_layer);
	ClassDB::bind_method(D_METHOD("get_collision_layer"), &HexGridMap::get_collision_layer);

	ClassDB::bind_method(D_METHOD("set_collision_mask", "collision_mask"), &HexGridMap::set_collision_mask);
	ClassDB::bind_method(D_METHOD("get_collision_mask"), &HexGridMap::get_collision_mask);

	ClassDB::bind_method(D_METHOD("set_collision_priority", "collision_priority"), &HexGridMap::set_collision_priority);
	ClassDB::bind_method(D_METHOD("get_collision_priority"), &HexGridMap::get_collision_priority);

	ClassDB::bind_method(D_METHOD("set_center_grid", "center_grid"), &HexGridMap::set_center_grid);
	ClassDB::bind_method(D_METHOD("get_center_grid"), &HexGridMap::get_center_grid);

	ClassDB::bind_method(D_METHOD("set_cell", "coord", "terrain_id", "height", "flags"), &HexGridMap::set_cell, DEFVAL(0), DEFVAL(0));
	ClassDB::bind_method(D_METHOD("set_cell_data", "cell"), &HexGridMap::set_cell_data);
	ClassDB::bind_method(D_METHOD("erase_cell", "coord"), &HexGridMap::erase_cell);
	ClassDB::bind_method(D_METHOD("get_cell", "coord"), &HexGridMap::get_cell);
	ClassDB::bind_method(D_METHOD("has_cell", "coord"), &HexGridMap::has_cell);
	ClassDB::bind_method(D_METHOD("get_used_cells"), &HexGridMap::get_used_cells);
	ClassDB::bind_method(D_METHOD("clear"), &HexGridMap::clear);

	ClassDB::bind_method(D_METHOD("map_to_local", "coord", "height"), &HexGridMap::map_to_local, DEFVAL(0));
	ClassDB::bind_method(D_METHOD("local_to_map", "local_position"), &HexGridMap::local_to_map);
	ClassDB::bind_method(D_METHOD("get_neighbor", "coord", "direction"), &HexGridMap::get_neighbor);
	ClassDB::bind_method(D_METHOD("get_all_neighbors", "coord"), &HexGridMap::get_all_neighbors);
	ClassDB::bind_method(D_METHOD("get_cells_in_ring", "center", "radius"), &HexGridMap::get_cells_in_ring);
	ClassDB::bind_method(D_METHOD("get_cells_in_disk", "center", "radius"), &HexGridMap::get_cells_in_disk);
	ClassDB::bind_method(D_METHOD("get_cells_in_range", "center", "radius"), &HexGridMap::get_cells_in_range);
	ClassDB::bind_method(D_METHOD("get_reachable_cells", "origin", "range", "movement_flags"), &HexGridMap::get_reachable_cells, DEFVAL(0));
	ClassDB::bind_method(D_METHOD("get_cells_in_line", "from", "to"), &HexGridMap::get_cells_in_line);
	ClassDB::bind_method(D_METHOD("get_cells_in_cone", "origin", "direction", "range"), &HexGridMap::get_cells_in_cone);
	ClassDB::bind_method(D_METHOD("has_line_of_sight", "from", "to"), &HexGridMap::has_line_of_sight);
	ClassDB::bind_method(D_METHOD("get_movement_cost", "coord"), &HexGridMap::get_movement_cost);

	ClassDB::bind_method(D_METHOD("has_terrain", "coord"), &HexGridMap::has_terrain);
	ClassDB::bind_method(D_METHOD("get_cell_world_bounds", "coord"), &HexGridMap::get_cell_world_bounds);

	ClassDB::bind_method(D_METHOD("set_cells_bulk", "cells"), &HexGridMap::set_cells_bulk);
	ClassDB::bind_method(D_METHOD("erase_cells_bulk", "coords"), &HexGridMap::erase_cells_bulk);

	ClassDB::bind_method(D_METHOD("refresh_cell", "coord"), &HexGridMap::refresh_cell);
	ClassDB::bind_method(D_METHOD("refresh"), &HexGridMap::refresh);

	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "grid_data", PROPERTY_HINT_RESOURCE_TYPE, "HexGridMapData"), "set_grid_data", "get_grid_data");
	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "terrain_library", PROPERTY_HINT_RESOURCE_TYPE, "HexTerrainLibrary"), "set_terrain_library", "get_terrain_library");
	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "transition_library", PROPERTY_HINT_RESOURCE_TYPE, "HexTransitionLibrary"), "set_transition_library", "get_transition_library");

	ADD_GROUP("Hex", "hex_");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "hex_size"), "set_hex_size", "get_hex_size");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "cell_height_step"), "set_cell_height_step", "get_cell_height_step");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "chunk_size"), "set_chunk_size", "get_chunk_size");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "orientation", PROPERTY_HINT_ENUM, "Pointy Top,Flat Top"), "set_orientation", "get_orientation");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "center_grid"), "set_center_grid", "get_center_grid");

	ADD_GROUP("Collision", "collision_");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "collision_layer", PROPERTY_HINT_LAYERS_3D_PHYSICS), "set_collision_layer", "get_collision_layer");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "collision_mask", PROPERTY_HINT_LAYERS_3D_PHYSICS), "set_collision_mask", "get_collision_mask");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "collision_priority"), "set_collision_priority", "get_collision_priority");

	ADD_SIGNAL(MethodInfo("cell_changed", PropertyInfo(Variant::VECTOR2I, "coord")));

	BIND_ENUM_CONSTANT(ORIENTATION_POINTY_TOP);
	BIND_ENUM_CONSTANT(ORIENTATION_FLAT_TOP);
}

void HexGridMap::_notification(int p_what) {
	switch (p_what) {
		case NOTIFICATION_ENTER_TREE: {
			_in_tree = true;
			last_transform = get_global_transform();
			for (KeyValue<Vector2i, Chunk *> &E : chunk_map) {
				_chunk_enter_world(E.key);
			}
			_queue_chunks_dirty();
		} break;

		case NOTIFICATION_EXIT_TREE: {
			_in_tree = false;
			for (KeyValue<Vector2i, Chunk *> &E : chunk_map) {
				_chunk_exit_world(E.key);
			}
		} break;

		case NOTIFICATION_TRANSFORM_CHANGED: {
			if (_in_tree) {
				Transform3D gt = get_global_transform();
				if (gt != last_transform) {
					for (KeyValue<Vector2i, Chunk *> &E : chunk_map) {
						_update_chunk_transform(E.key);
					}
					last_transform = gt;
				}
			}
		} break;
	}
}

void HexGridMap::_clear_internal() {
	LocalVector<Vector2i> keys;
	keys.reserve(chunk_map.size());
	for (const KeyValue<Vector2i, Chunk *> &E : chunk_map) {
		keys.push_back(E.key);
	}
	for (uint32_t i = 0; i < keys.size(); i++) {
		_cleanup_chunk(keys[i]);
	}
	chunk_map.clear();
	cell_map.clear();
	dirty_chunks.clear();
	awaiting_update = false;
}

void HexGridMap::_recreate_data() {
	_clear_internal();

	if (grid_data.is_valid()) {
		TypedArray<Vector2i> used = grid_data->get_used_cells();
		for (int i = 0; i < used.size(); i++) {
			Vector2i coord = used[i];
			Ref<HexCellData> cell = grid_data->get_cell(coord);
				if (cell.is_valid()) {
					cell_map[coord] = cell;
					_add_cell_to_chunk(coord);
				}
			}
		}

		if (center_grid && !cell_map.is_empty()) {
			Vector3 avg;
			for (const KeyValue<Vector2i, Ref<HexCellData>> &E : cell_map) {
				avg += _map_to_local_no_center(E.key, 0);
			}
			center_offset = avg / (float)cell_map.size();
		} else {
			center_offset = Vector3();
		}

		_queue_chunks_dirty();
	}

Vector2i HexGridMap::_cell_to_chunk(const Vector2i &p_cell) const {
	int q = (int)Math::floor((double)p_cell.x / (double)chunk_size);
	int r = (int)Math::floor((double)p_cell.y / (double)chunk_size);
	return Vector2i(q, r);
}

void HexGridMap::_ensure_chunk(const Vector2i &p_key) {
	if (chunk_map.has(p_key)) {
		return;
	}

	Chunk *chunk = memnew(Chunk);
	chunk->dirty = true;

#ifndef PHYSICS_3D_DISABLED
	chunk->static_body = PhysicsServer3D::get_singleton()->body_create();
	PhysicsServer3D::get_singleton()->body_set_mode(chunk->static_body, PhysicsServer3DEnums::BODY_MODE_STATIC);
	PhysicsServer3D::get_singleton()->body_attach_object_instance_id(chunk->static_body, get_instance_id());
#endif

	chunk_map[p_key] = chunk;

	if (_in_tree) {
		_chunk_enter_world(p_key);
	}

	_update_physics_bodies_collision_properties();
}

void HexGridMap::_cleanup_chunk(const Vector2i &p_key) {
	if (!chunk_map.has(p_key)) {
		return;
	}

	Chunk *chunk = chunk_map[p_key];

	if (_in_tree) {
		_chunk_exit_world(p_key);
	}

	for (int i = 0; i < chunk->multimesh_instances.size(); i++) {
		const Chunk::MultimeshInstance &mmi = chunk->multimesh_instances[i];
		if (mmi.instance.is_valid()) {
			RS::get_singleton()->free_rid(mmi.instance);
		}
		if (mmi.multimesh.is_valid()) {
			RS::get_singleton()->free_rid(mmi.multimesh);
		}
	}
	chunk->multimesh_instances.clear();

	for (int i = 0; i < chunk->transition_groups.size(); i++) {
		const Chunk::TransitionGroup &tg = chunk->transition_groups[i];
		if (tg.instance.is_valid()) {
			RS::get_singleton()->free_rid(tg.instance);
		}
		if (tg.multimesh.is_valid()) {
			RS::get_singleton()->free_rid(tg.multimesh);
		}
	}
	chunk->transition_groups.clear();

#ifndef PHYSICS_3D_DISABLED
	if (chunk->static_body.is_valid()) {
		PhysicsServer3D::get_singleton()->free_rid(chunk->static_body);
	}
#endif

	memdelete(chunk);
	chunk_map.erase(p_key);
}

void HexGridMap::_add_cell_to_chunk(const Vector2i &p_cell) {
	Vector2i ck = _cell_to_chunk(p_cell);
	_ensure_chunk(ck);
	Chunk *chunk = chunk_map[ck];
	chunk->cells.insert(p_cell);
}

void HexGridMap::_remove_cell_from_chunk(const Vector2i &p_cell) {
	Vector2i ck = _cell_to_chunk(p_cell);
	if (!chunk_map.has(ck)) {
		return;
	}
	Chunk *chunk = chunk_map[ck];
	chunk->cells.erase(p_cell);
	chunk->dirty = true;
}

void HexGridMap::_queue_chunk_dirty(const Vector2i &p_chunk_key) {
	if (chunk_map.has(p_chunk_key)) {
		chunk_map[p_chunk_key]->dirty = true;
	}
	dirty_chunks.insert(p_chunk_key);

	if (!awaiting_update) {
		callable_mp(this, &HexGridMap::_update_chunks_callback).call_deferred();
		awaiting_update = true;
	}
}

void HexGridMap::_queue_chunks_dirty() {
	for (KeyValue<Vector2i, Chunk *> &E : chunk_map) {
		E.value->dirty = true;
		dirty_chunks.insert(E.key);
	}
	if (!awaiting_update) {
		callable_mp(this, &HexGridMap::_update_chunks_callback).call_deferred();
		awaiting_update = true;
	}
}

void HexGridMap::_update_chunks_callback() {
	if (!awaiting_update) {
		return;
	}

	LocalVector<Vector2i> to_remove;
	for (KeyValue<Vector2i, Chunk *> &E : chunk_map) {
		if (E.value->dirty) {
			bool empty = _update_chunk(E.key);
			if (empty) {
				to_remove.push_back(E.key);
			}
		}
	}

	for (uint32_t i = 0; i < to_remove.size(); i++) {
		_cleanup_chunk(to_remove[i]);
	}

	dirty_chunks.clear();
	awaiting_update = false;
}

bool HexGridMap::_update_chunk(const Vector2i &p_key) {
	if (!chunk_map.has(p_key)) {
		return false;
	}

	Chunk *chunk = chunk_map[p_key];
	if (!chunk->dirty) {
		return false;
	}

#ifndef PHYSICS_3D_DISABLED
	PhysicsServer3D::get_singleton()->body_clear_shapes(chunk->static_body);
#endif

	for (int i = 0; i < chunk->multimesh_instances.size(); i++) {
		const Chunk::MultimeshInstance &mmi = chunk->multimesh_instances[i];
		if (mmi.instance.is_valid()) {
			RS::get_singleton()->free_rid(mmi.instance);
		}
		if (mmi.multimesh.is_valid()) {
			RS::get_singleton()->free_rid(mmi.multimesh);
		}
	}
	chunk->multimesh_instances.clear();

	for (int i = 0; i < chunk->transition_groups.size(); i++) {
		const Chunk::TransitionGroup &tg = chunk->transition_groups[i];
		if (tg.instance.is_valid()) {
			RS::get_singleton()->free_rid(tg.instance);
		}
		if (tg.multimesh.is_valid()) {
			RS::get_singleton()->free_rid(tg.multimesh);
		}
	}
	chunk->transition_groups.clear();

	if (chunk->cells.is_empty()) {
		chunk->dirty = false;
		return true;
	}

	HashMap<StringName, LocalVector<Transform3D>> groups;

	for (const Vector2i &cell_coord : chunk->cells) {
		ERR_CONTINUE(!cell_map.has(cell_coord));
		Ref<HexCellData> cell = cell_map[cell_coord];
		StringName terrain_id = cell->get_terrain_id();

		if (terrain_library.is_null() || !terrain_library->has_terrain(terrain_id)) {
			continue;
		}

		Ref<HexTerrainDef> def = terrain_library->get_terrain(terrain_id);
		if (def.is_null()) {
			continue;
		}

		const int height = cell->get_height();
		const int variant = cell->get_variant();

		// Optional stacked-height fill layers.
		if (height > 0 && def->get_fill_mesh().is_valid()) {
			const int fill_step = MAX(def->get_fill_step(), 1);
			const StringName fill_key = StringName(String("__fill__") + terrain_id);
			for (int l = 0; l < height; l += fill_step) {
				Transform3D fxform(Basis(), map_to_local(cell_coord, l));
				if (!groups.has(fill_key)) {
					groups[fill_key] = LocalVector<Transform3D>();
				}
				groups[fill_key].push_back(fxform);
			}
		}

		// Top cap mesh with variant resolution.
		Ref<Mesh> top_mesh = def->get_mesh();
		if (variant >= 0 && variant < (int)def->get_variant_meshes().size()) {
			Ref<Mesh> vm = def->get_variant_meshes()[variant];
			if (vm.is_valid()) {
				top_mesh = vm;
			}
		}
		if (top_mesh.is_null()) {
			continue;
		}

		const StringName top_key = StringName(String(terrain_id) + ":" + String::num_int64(variant));
		Transform3D xform(Basis(), map_to_local(cell_coord, height));
		if (!groups.has(top_key)) {
			groups[top_key] = LocalVector<Transform3D>();
		}
		groups[top_key].push_back(xform);

#ifndef PHYSICS_3D_DISABLED
		if (def->get_physics_shape().is_valid()) {
			PhysicsServer3D::get_singleton()->body_add_shape(chunk->static_body, def->get_physics_shape()->get_rid(), xform);
		}
#endif
	}

	RID scenario;
	if (_in_tree && is_inside_world()) {
		scenario = get_world_3d()->get_scenario();
	}

	for (KeyValue<StringName, LocalVector<Transform3D>> &E : groups) {
		const String key_str = E.key;
		const bool is_fill = key_str.begins_with("__fill__");

		StringName terrain_id = E.key;
		int variant = 0;
		Ref<Mesh> mesh;
		Ref<Material> material;
		bool cast_shadows = true;

		if (is_fill) {
			terrain_id = StringName(key_str.substr(8));
			Ref<HexTerrainDef> def = terrain_library->get_terrain(terrain_id);
			if (def.is_null()) {
				continue;
			}
			mesh = def->get_fill_mesh();
			material = def->get_fill_material();
			cast_shadows = def->get_cast_shadows();
		} else {
			int sep = key_str.find(":");
			if (sep >= 0) {
				terrain_id = StringName(key_str.substr(0, sep));
				variant = key_str.substr(sep + 1).to_int();
			}
			Ref<HexTerrainDef> def = terrain_library->get_terrain(terrain_id);
			if (def.is_null()) {
				continue;
			}
			mesh = def->get_mesh();
			material = def->get_material();
			if (variant >= 0 && variant < (int)def->get_variant_meshes().size()) {
				Ref<Mesh> vm = def->get_variant_meshes()[variant];
				if (vm.is_valid()) {
					mesh = vm;
				}
			}
			if (variant >= 0 && variant < (int)def->get_variant_materials().size()) {
				Ref<Material> vmat = def->get_variant_materials()[variant];
				if (vmat.is_valid()) {
					material = vmat;
				}
			}
			cast_shadows = def->get_cast_shadows();
		}

		if (mesh.is_null()) {
			continue;
		}

		int instance_count = E.value.size();
		if (instance_count == 0) {
			continue;
		}

		RID mm = RS::get_singleton()->multimesh_create();
		RS::get_singleton()->multimesh_allocate_data(mm, instance_count, RSE::MULTIMESH_TRANSFORM_3D);
		RS::get_singleton()->multimesh_set_mesh(mm, mesh->get_rid());

		for (int i = 0; i < instance_count; i++) {
			RS::get_singleton()->multimesh_instance_set_transform(mm, i, E.value[i]);
		}

		RID inst = RS::get_singleton()->instance_create();
		RS::get_singleton()->instance_set_base(inst, mm);

		if (scenario.is_valid()) {
			RS::get_singleton()->instance_set_scenario(inst, scenario);
			RS::get_singleton()->instance_set_transform(inst, get_global_transform());
		}

		if (material.is_valid()) {
			RS::get_singleton()->instance_geometry_set_material_override(inst, material->get_rid());
		}

		RSE::ShadowCastingSetting shadow = cast_shadows ? RSE::SHADOW_CASTING_SETTING_ON : RSE::SHADOW_CASTING_SETTING_OFF;
		RS::get_singleton()->instance_geometry_set_cast_shadows_setting(inst, shadow);

		Chunk::MultimeshInstance mmi;
		mmi.instance = inst;
		mmi.multimesh = mm;
		mmi.terrain_id = terrain_id;
		mmi.variant = variant;
		mmi.fill = is_fill;
		chunk->multimesh_instances.push_back(mmi);
	}

	_update_chunk_transitions(p_key, scenario);

	chunk->dirty = false;
	return false;
}

void HexGridMap::_update_chunk_transitions(const Vector2i &p_key, RID p_scenario) {
	if (!chunk_map.has(p_key)) {
		return;
	}
	Chunk *chunk = chunk_map[p_key];

	if (transition_library.is_null() || transition_generator.is_null()) {
		return;
	}

	HashMap<StringName, LocalVector<Transform3D>> groups;
	HashMap<StringName, Ref<HexTransitionProfile>> profiles;

	for (const Vector2i &cell_coord : chunk->cells) {
		TypedArray<HexTransitionInstanceData> instances = transition_generator->generate_for_coord(cell_coord);
		for (int i = 0; i < instances.size(); i++) {
			Ref<HexTransitionInstanceData> inst = instances[i];
			if (inst.is_null() || inst->get_profile().is_null()) {
				continue;
			}
			Ref<HexTransitionProfile> profile = inst->get_profile();
			if (profile->get_mesh().is_null()) {
				continue;
			}
			StringName pid = profile->get_profile_id();
			if (!groups.has(pid)) {
				groups[pid] = LocalVector<Transform3D>();
				profiles[pid] = profile;
			}
			groups[pid].push_back(inst->get_transform());
		}
	}

	for (KeyValue<StringName, LocalVector<Transform3D>> &E : groups) {
		Ref<HexTransitionProfile> profile = profiles[E.key];
		if (profile.is_null() || profile->get_mesh().is_null()) {
			continue;
		}

		int instance_count = E.value.size();
		if (instance_count == 0) {
			continue;
		}

		RID mm = RS::get_singleton()->multimesh_create();
		RS::get_singleton()->multimesh_allocate_data(mm, instance_count, RSE::MULTIMESH_TRANSFORM_3D);
		RS::get_singleton()->multimesh_set_mesh(mm, profile->get_mesh()->get_rid());

		for (int i = 0; i < instance_count; i++) {
			RS::get_singleton()->multimesh_instance_set_transform(mm, i, E.value[i]);
		}

		RID inst = RS::get_singleton()->instance_create();
		RS::get_singleton()->instance_set_base(inst, mm);

		if (p_scenario.is_valid()) {
			RS::get_singleton()->instance_set_scenario(inst, p_scenario);
			RS::get_singleton()->instance_set_transform(inst, get_global_transform());
		}

		if (profile->get_material().is_valid()) {
			RS::get_singleton()->instance_geometry_set_material_override(inst, profile->get_material()->get_rid());
		}

		RSE::ShadowCastingSetting shadow = profile->get_cast_shadows() ? RSE::SHADOW_CASTING_SETTING_ON : RSE::SHADOW_CASTING_SETTING_OFF;
		RS::get_singleton()->instance_geometry_set_cast_shadows_setting(inst, shadow);

		Chunk::TransitionGroup tg;
		tg.instance = inst;
		tg.multimesh = mm;
		tg.profile_id = E.key;
		chunk->transition_groups.push_back(tg);
	}
}

void HexGridMap::_chunk_enter_world(const Vector2i &p_key) {
	if (!chunk_map.has(p_key)) {
		return;
	}
	Chunk *chunk = chunk_map[p_key];
	RID scenario = get_world_3d()->get_scenario();
	Transform3D gt = get_global_transform();

	for (int i = 0; i < chunk->multimesh_instances.size(); i++) {
		const Chunk::MultimeshInstance &mmi = chunk->multimesh_instances[i];
		RS::get_singleton()->instance_set_scenario(mmi.instance, scenario);
		RS::get_singleton()->instance_set_transform(mmi.instance, gt);
	}

	for (int i = 0; i < chunk->transition_groups.size(); i++) {
		const Chunk::TransitionGroup &tg = chunk->transition_groups[i];
		RS::get_singleton()->instance_set_scenario(tg.instance, scenario);
		RS::get_singleton()->instance_set_transform(tg.instance, gt);
	}

#ifndef PHYSICS_3D_DISABLED
	PhysicsServer3D::get_singleton()->body_set_state(chunk->static_body, PhysicsServer3DEnums::BODY_STATE_TRANSFORM, gt);
	PhysicsServer3D::get_singleton()->body_set_space(chunk->static_body, get_world_3d()->get_space());
#endif
}

void HexGridMap::_chunk_exit_world(const Vector2i &p_key) {
	if (!chunk_map.has(p_key)) {
		return;
	}
	Chunk *chunk = chunk_map[p_key];

	for (int i = 0; i < chunk->multimesh_instances.size(); i++) {
		const Chunk::MultimeshInstance &mmi = chunk->multimesh_instances[i];
		RS::get_singleton()->instance_set_scenario(mmi.instance, RID());
	}

	for (int i = 0; i < chunk->transition_groups.size(); i++) {
		const Chunk::TransitionGroup &tg = chunk->transition_groups[i];
		RS::get_singleton()->instance_set_scenario(tg.instance, RID());
	}

#ifndef PHYSICS_3D_DISABLED
	PhysicsServer3D::get_singleton()->body_set_space(chunk->static_body, RID());
#endif
}

void HexGridMap::_update_chunk_transform(const Vector2i &p_key) {
	if (!chunk_map.has(p_key)) {
		return;
	}
	Chunk *chunk = chunk_map[p_key];
	Transform3D gt = get_global_transform();

	for (int i = 0; i < chunk->multimesh_instances.size(); i++) {
		const Chunk::MultimeshInstance &mmi = chunk->multimesh_instances[i];
		RS::get_singleton()->instance_set_transform(mmi.instance, gt);
	}

	for (int i = 0; i < chunk->transition_groups.size(); i++) {
		const Chunk::TransitionGroup &tg = chunk->transition_groups[i];
		RS::get_singleton()->instance_set_transform(tg.instance, gt);
	}

#ifndef PHYSICS_3D_DISABLED
	PhysicsServer3D::get_singleton()->body_set_state(chunk->static_body, PhysicsServer3DEnums::BODY_STATE_TRANSFORM, gt);
	if (_in_tree) {
		PhysicsServer3D::get_singleton()->body_set_space(chunk->static_body, get_world_3d()->get_space());
	}
#endif
}

void HexGridMap::_grid_data_changed() {
	_recreate_data();
	emit_signal(CoreStringName(changed));
}

void HexGridMap::_terrain_library_changed() {
	_queue_chunks_dirty();
	emit_signal(CoreStringName(changed));
}

void HexGridMap::_transition_library_changed() {
	_queue_chunks_dirty();
	emit_signal(CoreStringName(changed));
}

void HexGridMap::_update_physics_bodies_collision_properties() {
#ifndef PHYSICS_3D_DISABLED
	for (KeyValue<Vector2i, Chunk *> &E : chunk_map) {
		PhysicsServer3D::get_singleton()->body_set_collision_layer(E.value->static_body, collision_layer);
		PhysicsServer3D::get_singleton()->body_set_collision_mask(E.value->static_body, collision_mask);
		PhysicsServer3D::get_singleton()->body_set_collision_priority(E.value->static_body, collision_priority);
	}
#endif
}

void HexGridMap::set_grid_data(const Ref<HexGridMapData> &p_data) {
	if (grid_data == p_data) {
		return;
	}
	if (grid_data.is_valid()) {
		grid_data->disconnect_changed(callable_mp(this, &HexGridMap::_grid_data_changed));
	}
	grid_data = p_data;
	if (grid_data.is_valid()) {
		grid_data->connect_changed(callable_mp(this, &HexGridMap::_grid_data_changed));
	}
	_recreate_data();
	emit_signal(CoreStringName(changed));
}

Ref<HexGridMapData> HexGridMap::get_grid_data() const {
	return grid_data;
}

void HexGridMap::set_terrain_library(const Ref<HexTerrainLibrary> &p_lib) {
	if (terrain_library == p_lib) {
		return;
	}
	if (terrain_library.is_valid()) {
		terrain_library->disconnect_changed(callable_mp(this, &HexGridMap::_terrain_library_changed));
	}
	terrain_library = p_lib;
	if (terrain_library.is_valid()) {
		terrain_library->connect_changed(callable_mp(this, &HexGridMap::_terrain_library_changed));
	}
	_queue_chunks_dirty();
	emit_signal(CoreStringName(changed));
}

Ref<HexTerrainLibrary> HexGridMap::get_terrain_library() const {
	return terrain_library;
}

void HexGridMap::set_transition_library(const Ref<HexTransitionLibrary> &p_lib) {
	if (transition_library == p_lib) {
		return;
	}
	if (transition_library.is_valid()) {
		transition_library->disconnect_changed(callable_mp(this, &HexGridMap::_transition_library_changed));
	}
	transition_library = p_lib;
	if (transition_library.is_valid()) {
		transition_library->connect_changed(callable_mp(this, &HexGridMap::_transition_library_changed));
	}
	if (transition_generator.is_null()) {
		transition_generator.instantiate();
	}
	transition_generator->setup(this, transition_library);
	_queue_chunks_dirty();
	emit_signal(CoreStringName(changed));
}

Ref<HexTransitionLibrary> HexGridMap::get_transition_library() const {
	return transition_library;
}

void HexGridMap::refresh_transitions() {
	_queue_chunks_dirty();
}

TypedArray<HexTransitionInstanceData> HexGridMap::get_transition_instances() const {
	if (transition_generator.is_null()) {
		return TypedArray<HexTransitionInstanceData>();
	}
	return transition_generator->generate_all();
}

void HexGridMap::set_hex_size(float p_size) {
	if (p_size < 0.001f) {
		p_size = 0.001f;
	}
	if (hex_size == p_size) {
		return;
	}
	hex_size = p_size;
	_recreate_data();
	emit_signal(CoreStringName(changed));
}

float HexGridMap::get_hex_size() const {
	return hex_size;
}

void HexGridMap::set_cell_height_step(float p_step) {
	if (cell_height_step == p_step) {
		return;
	}
	cell_height_step = p_step;
	_recreate_data();
	emit_signal(CoreStringName(changed));
}

float HexGridMap::get_cell_height_step() const {
	return cell_height_step;
}

void HexGridMap::set_chunk_size(int p_size) {
	if (p_size < 1) {
		p_size = 1;
	}
	if (chunk_size == p_size) {
		return;
	}
	chunk_size = p_size;
	_recreate_data();
	emit_signal(CoreStringName(changed));
}

int HexGridMap::get_chunk_size() const {
	return chunk_size;
}

void HexGridMap::set_orientation(Orientation p_orientation) {
	if (orientation == p_orientation) {
		return;
	}
	orientation = p_orientation;
	_recreate_data();
	emit_signal(CoreStringName(changed));
}

HexGridMap::Orientation HexGridMap::get_orientation() const {
	return orientation;
}

void HexGridMap::set_collision_layer(uint32_t p_layer) {
	if (collision_layer == p_layer) {
		return;
	}
	collision_layer = p_layer;
	_update_physics_bodies_collision_properties();
	emit_signal(CoreStringName(changed));
}

uint32_t HexGridMap::get_collision_layer() const {
	return collision_layer;
}

void HexGridMap::set_collision_mask(uint32_t p_mask) {
	if (collision_mask == p_mask) {
		return;
	}
	collision_mask = p_mask;
	_update_physics_bodies_collision_properties();
	emit_signal(CoreStringName(changed));
}

uint32_t HexGridMap::get_collision_mask() const {
	return collision_mask;
}

void HexGridMap::set_collision_priority(real_t p_priority) {
	if (collision_priority == p_priority) {
		return;
	}
	collision_priority = p_priority;
	_update_physics_bodies_collision_properties();
	emit_signal(CoreStringName(changed));
}

real_t HexGridMap::get_collision_priority() const {
	return collision_priority;
}

void HexGridMap::set_center_grid(bool p_center) {
	if (center_grid == p_center) {
		return;
	}
	center_grid = p_center;
	_recreate_data();
	emit_signal(CoreStringName(changed));
}

bool HexGridMap::get_center_grid() const {
	return center_grid;
}

void HexGridMap::set_cell(const Vector2i &p_coord, const StringName &p_terrain_id, int p_height, uint32_t p_flags) {
	Ref<HexCellData> cell;
	if (cell_map.has(p_coord)) {
		cell = cell_map[p_coord];
	} else {
		cell.instantiate();
		cell->set_coord(p_coord);
	}
	cell->set_terrain_id(p_terrain_id);
	cell->set_height(p_height);
	cell->set_flags(p_flags);
	set_cell_data(cell);
}

void HexGridMap::set_cell_data(const Ref<HexCellData> &p_cell) {
	ERR_FAIL_COND(p_cell.is_null());
	Vector2i coord = p_cell->get_coord();

	if (cell_map.has(coord)) {
		_remove_cell_from_chunk(coord);
	}
	cell_map[coord] = p_cell;
	_add_cell_to_chunk(coord);

	Vector2i ck = _cell_to_chunk(coord);
	_queue_chunk_dirty(ck);
	emit_signal(SNAME("cell_changed"), coord);
}

void HexGridMap::erase_cell(const Vector2i &p_coord) {
	if (!cell_map.has(p_coord)) {
		return;
	}
	_remove_cell_from_chunk(p_coord);
	cell_map.erase(p_coord);

	Vector2i ck = _cell_to_chunk(p_coord);
	_queue_chunk_dirty(ck);
	emit_signal(SNAME("cell_changed"), p_coord);
}

Ref<HexCellData> HexGridMap::get_cell(const Vector2i &p_coord) const {
	if (!cell_map.has(p_coord)) {
		return Ref<HexCellData>();
	}
	return cell_map[p_coord];
}

bool HexGridMap::has_cell(const Vector2i &p_coord) const {
	return cell_map.has(p_coord);
}

TypedArray<Vector2i> HexGridMap::get_used_cells() const {
	TypedArray<Vector2i> used;
	for (KeyValue<Vector2i, Ref<HexCellData>> E : cell_map) {
		used.push_back(E.key);
	}
	return used;
}

void HexGridMap::clear() {
	_clear_internal();
	emit_signal(CoreStringName(changed));
}

Vector3 HexGridMap::_map_to_local_no_center(const Vector2i &p_coord, int p_height) const {
	float x = 0.0f;
	float z = 0.0f;
	float s = hex_size;
	float sqrt3 = Math::sqrt(3.0);

	if (orientation == ORIENTATION_POINTY_TOP) {
		x = s * (sqrt3 * p_coord.x + sqrt3 * 0.5f * p_coord.y);
		z = s * (1.5f * p_coord.y);
	} else {
		x = s * (1.5f * p_coord.x);
		z = s * (sqrt3 * 0.5f * p_coord.x + sqrt3 * p_coord.y);
	}

	float y = (float)p_height * cell_height_step;
	return Vector3(x, y, z);
}

Vector3 HexGridMap::map_to_local(const Vector2i &p_coord, int p_height) const {
	return _map_to_local_no_center(p_coord, p_height) - center_offset;
}

Vector3 HexGridMap::_local_to_world_no_center(const Vector3 &p_local) const {
	return p_local + center_offset;
}

Vector2i HexGridMap::local_to_map(const Vector3 &p_local) const {
	Vector3 world = _local_to_world_no_center(p_local);
	float x = world.x / hex_size;
	float z = world.z / hex_size;
	float q = 0.0f;
	float r = 0.0f;
	float sqrt3 = Math::sqrt(3.0);

	if (orientation == ORIENTATION_POINTY_TOP) {
		q = (sqrt3 / 3.0f * x - 1.0f / 3.0f * z);
		r = (2.0f / 3.0f * z);
	} else {
		q = (2.0f / 3.0f * x);
		r = (-1.0f / 3.0f * x + sqrt3 / 3.0f * z);
	}

	return _cube_round(q, r);
}

Vector2i HexGridMap::get_neighbor(const Vector2i &p_coord, int p_direction) const {
	p_direction = Math::posmod(p_direction, 6);
	if (orientation == ORIENTATION_POINTY_TOP) {
		return p_coord + HEX_NEIGHBORS_POINTY[p_direction];
	} else {
		return p_coord + HEX_NEIGHBORS_FLAT[p_direction];
	}
}

TypedArray<Vector2i> HexGridMap::get_cells_in_range(const Vector2i &p_center, int p_radius) const {
	TypedArray<Vector2i> result;
	for (int q = -p_radius; q <= p_radius; q++) {
		int r1 = (-p_radius > -q - p_radius) ? -p_radius : -q - p_radius;
		int r2 = (p_radius < -q + p_radius) ? p_radius : -q + p_radius;
		for (int r = r1; r <= r2; r++) {
			result.push_back(p_center + Vector2i(q, r));
		}
	}
	return result;
}

TypedArray<Vector2i> HexGridMap::get_reachable_cells(const Vector2i &p_origin, int p_range, uint32_t p_movement_flags) const {
	TypedArray<Vector2i> result;
	HashSet<Vector2i> visited;
	List<Pair<Vector2i, int>> queue;
	queue.push_back(Pair<Vector2i, int>(p_origin, 0));
	visited.insert(p_origin);
	while (queue.size() > 0) {
		Pair<Vector2i, int> current = queue.front()->get();
		Vector2i coord = current.first;
		int dist = current.second;
		queue.pop_front();
		if (dist > 0) {
			result.push_back(coord);
		}
		if (dist >= p_range) {
			continue;
		}
		TypedArray<Vector2i> neighbors = get_all_neighbors(coord);
		for (int i = 0; i < neighbors.size(); i++) {
			Vector2i n = neighbors[i];
			if (visited.has(n)) {
				continue;
			}
			int cost = get_movement_cost(n);
			if (cost < 0) {
				continue; // impassable
			}
			visited.insert(n);
			queue.push_back(Pair<Vector2i, int>(n, dist + cost));
		}
	}
	return result;
}

TypedArray<Vector2i> HexGridMap::get_cells_in_line(const Vector2i &p_from, const Vector2i &p_to) const {
	TypedArray<Vector2i> result;
	// Axial line interpolation with cube coordinates.
	int x1 = p_from.x;
	int z1 = p_from.y;
	int y1 = -x1 - z1;
	int x2 = p_to.x;
	int z2 = p_to.y;
	int y2 = -x2 - z2;
	int dist = (Math::abs(x1 - x2) + Math::abs(y1 - y2) + Math::abs(z1 - z2)) / 2;
	if (dist == 0) {
		result.push_back(p_from);
		return result;
	}
	for (int i = 0; i <= dist; i++) {
		float t = dist == 0 ? 0.0f : (float)i / (float)dist;
		float x = x1 + (x2 - x1) * t;
		float y = y1 + (y2 - y1) * t;
		float z = z1 + (z2 - z1) * t;
		int rx = (int)Math::round(x);
		int ry = (int)Math::round(y);
		int rz = (int)Math::round(z);
		result.push_back(Vector2i(rx, rz));
	}
	return result;
}

TypedArray<Vector2i> HexGridMap::get_cells_in_cone(const Vector2i &p_origin, int p_direction, int p_range) const {
	TypedArray<Vector2i> result;
	TypedArray<Vector2i> disk = get_cells_in_disk(p_origin, p_range);
	for (int i = 0; i < disk.size(); i++) {
		Vector2i c = disk[i];
		// Cone covers 60 degrees centered on the primary neighbor direction.
		// Accept if the angle from origin to c is within +/- 30 degrees of direction.
		// Simplified: accept cells whose neighbor-from-origin direction matches p_direction.
		Vector2i diff = c - p_origin;
		if (diff == Vector2i()) {
			continue;
		}
		for (int d = 0; d < 6; d++) {
			Vector2i n = get_neighbor(p_origin, d);
			if (n == c) {
				int dd = Math::abs(d - p_direction);
				if (dd <= 1 || dd >= 5) {
					result.push_back(c);
				}
				break;
			}
		}
	}
	return result;
}

bool HexGridMap::has_line_of_sight(const Vector2i &p_from, const Vector2i &p_to) const {
	TypedArray<Vector2i> line = get_cells_in_line(p_from, p_to);
	for (int i = 0; i < line.size(); i++) {
		Vector2i c = line[i];
		if (c == p_from || c == p_to) {
			continue;
		}
		int cost = get_movement_cost(c);
		if (cost < 0) {
			return false;
		}
	}
	return true;
}

int HexGridMap::get_movement_cost(const Vector2i &p_coord) const {
	Ref<HexCellData> cell = get_cell(p_coord);
	if (cell.is_null()) {
		return -1;
	}
	if (terrain_library.is_null()) {
		return 1;
	}
	Ref<HexTerrainDef> def = terrain_library->get_terrain(cell->get_terrain_id());
	if (def.is_null()) {
		return 1;
	}
	uint32_t flags = def->get_flags();
	if (flags & 1) { // BLOCK_MOVEMENT
		return -1;
	}
	return 1;
}

TypedArray<Vector2i> HexGridMap::get_all_neighbors(const Vector2i &p_coord) const {
	TypedArray<Vector2i> result;
	for (int i = 0; i < 6; i++) {
		result.push_back(get_neighbor(p_coord, i));
	}
	return result;
}

TypedArray<Vector2i> HexGridMap::get_cells_in_ring(const Vector2i &p_center, int p_radius) const {
	TypedArray<Vector2i> result;
	if (p_radius <= 0) {
		result.push_back(p_center);
		return result;
	}

	Vector2i coord = p_center + get_neighbor(Vector2i(), 4) * p_radius;
	for (int i = 0; i < 6; i++) {
		for (int j = 0; j < p_radius; j++) {
			result.push_back(coord);
			coord = get_neighbor(coord, i);
		}
	}
	return result;
}

TypedArray<Vector2i> HexGridMap::get_cells_in_disk(const Vector2i &p_center, int p_radius) const {
	return get_cells_in_range(p_center, p_radius);
}

bool HexGridMap::has_terrain(const Vector2i &p_coord) const {
	if (!cell_map.has(p_coord)) {
		return false;
	}
	if (terrain_library.is_null()) {
		return false;
	}
	Ref<HexCellData> cell = cell_map[p_coord];
	return terrain_library->has_terrain(cell->get_terrain_id());
}

AABB HexGridMap::get_cell_world_bounds(const Vector2i &p_coord) const {
	Ref<HexCellData> cell = get_cell(p_coord);
	int height = cell.is_valid() ? cell->get_height() : 0;

	Vector3 center = map_to_local(p_coord, height);
	float half_w;
	float half_d;
	if (orientation == ORIENTATION_POINTY_TOP) {
		half_w = hex_size * Math::sqrt(3.0f) * 0.5f;
		half_d = hex_size;
	} else {
		half_w = hex_size;
		half_d = hex_size * Math::sqrt(3.0f) * 0.5f;
	}
	float half_h = cell_height_step * 0.5f;
	if (half_h < 0.05f) {
		half_h = 0.05f;
	}

	Vector3 global_center = get_global_transform().xform(center);
	Vector3 size(half_w * 2.0f, half_h * 2.0f, half_d * 2.0f);
	return AABB(global_center - size * 0.5f, size);
}

void HexGridMap::set_cells_bulk(const TypedArray<HexCellData> &p_cells) {
	HashSet<Vector2i> dirty_chunk_keys;
	for (int i = 0; i < p_cells.size(); i++) {
		Ref<HexCellData> cell = p_cells[i];
		if (cell.is_null()) {
			continue;
		}
		Vector2i coord = cell->get_coord();
		if (cell_map.has(coord)) {
			_remove_cell_from_chunk(coord);
		}
		cell_map[coord] = cell;
		_add_cell_to_chunk(coord);
		dirty_chunk_keys.insert(_cell_to_chunk(coord));
	}

	for (const Vector2i &ck : dirty_chunk_keys) {
		_queue_chunk_dirty(ck);
	}

	for (int i = 0; i < p_cells.size(); i++) {
		Ref<HexCellData> cell = p_cells[i];
		if (cell.is_null()) {
			continue;
		}
		emit_signal(SNAME("cell_changed"), cell->get_coord());
	}
}

void HexGridMap::erase_cells_bulk(const TypedArray<Vector2i> &p_coords) {
	HashSet<Vector2i> dirty_chunk_keys;
	for (int i = 0; i < p_coords.size(); i++) {
		Vector2i coord = p_coords[i];
		if (!cell_map.has(coord)) {
			continue;
		}
		_remove_cell_from_chunk(coord);
		cell_map.erase(coord);
		dirty_chunk_keys.insert(_cell_to_chunk(coord));
	}

	for (const Vector2i &ck : dirty_chunk_keys) {
		_queue_chunk_dirty(ck);
	}

	for (int i = 0; i < p_coords.size(); i++) {
		Vector2i coord = p_coords[i];
		emit_signal(SNAME("cell_changed"), coord);
	}
}

void HexGridMap::refresh_cell(const Vector2i &p_coord) {
	if (grid_data.is_valid() && grid_data->has_cell(p_coord)) {
		Ref<HexCellData> data_cell = grid_data->get_cell(p_coord);
		if (data_cell.is_valid()) {
			if (cell_map.has(p_coord)) {
				_remove_cell_from_chunk(p_coord);
			}
			cell_map[p_coord] = data_cell;
			_add_cell_to_chunk(p_coord);
			_queue_chunk_dirty(_cell_to_chunk(p_coord));
			emit_signal(SNAME("cell_changed"), p_coord);
			return;
		}
	}

	if (cell_map.has(p_coord)) {
		erase_cell(p_coord);
	}
}

void HexGridMap::refresh() {
	_queue_chunks_dirty();
}

HexGridMap::HexGridMap() {
	set_notify_transform(true);
	transition_generator.instantiate();
	transition_generator->setup(this, transition_library);
}

HexGridMap::~HexGridMap() {
	_clear_internal();
}
