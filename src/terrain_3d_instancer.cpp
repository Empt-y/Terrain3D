// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#include "terrain_3d_instancer.h"
#include "constants.h"
#include "godot_compat.h"
#include "logger.h"
#include "terrain_3d_instance_lods.h"
#include "terrain_3d_region.h"
#include "terrain_3d_util.h"

///////////////////////////
// Private Functions
///////////////////////////

namespace {

// Returns the instances as stored in a MultiMesh with colors
PackedFloat32Array _make_buffer(const TypedArray<Transform3D> &p_xforms, const PackedColorArray &p_colors, const AABB &p_mesh_aabb, AABB &r_aabb) {
	const int count = p_xforms.size();
	PackedFloat32Array buffer;
	buffer.resize(count * 16);
	float *w = buffer.ptrw();
	for (int i = 0; i < count; i++) {
		const Transform3D t = p_xforms[i];
		const AABB xaabb = t.xform(p_mesh_aabb);
		r_aabb = (i == 0) ? xaabb : r_aabb.merge(xaabb);
		const Color c = (i < p_colors.size()) ? p_colors[i] : Color(1.f, 1.f, 1.f, 1.f);
		float *d = w + i * 16;
		for (int row = 0; row < 3; row++) {
			d[row * 4] = t.basis.rows[row][0];
			d[row * 4 + 1] = t.basis.rows[row][1];
			d[row * 4 + 2] = t.basis.rows[row][2];
			d[row * 4 + 3] = t.origin[row];
		}
		d[12] = c.r;
		d[13] = c.g;
		d[14] = c.b;
		d[15] = c.a;
	}
	return buffer;
}

} // namespace

// Creates MMIs based on Multimesh data stored in Terrain3DRegions
void Terrain3DInstancer::_process_updates() {
	if (_queued_updates.is_empty()) {
		if (RS->is_connected("frame_pre_draw", callable_mp(this, &Terrain3DInstancer::_process_updates))) {
			LOG(DEBUG, "Disconnect from RS::frame_pre_draw signal");
			RS->disconnect("frame_pre_draw", callable_mp(this, &Terrain3DInstancer::_process_updates));
		}
		return;
	}
	IS_DATA_INIT(VOID);
	if (!_terrain->is_inside_tree()) {
		return;
	}
	const Terrain3DData *data = _terrain->get_data();
	TypedArray<Vector2i> region_locations = data->get_region_locations();
	int mesh_count = _terrain->get_assets()->get_mesh_count();

	// Process all regions/mesh_ids sentinel and exit
	bool update_all = false;
	if (_queued_updates.has(Pair<Vector2i, int>(V2I_MAX, -2))) {
		destroy();
		update_all = true;
	} else if (_queued_updates.has(Pair<Vector2i, int>(V2I_MAX, -1))) {
		update_all = true;
	}

	if (update_all) {
		LOG(DEBUG, "Updating all regions, all mesh_ids");
		for (const Vector2i &region_loc : region_locations) {
			const Terrain3DRegion *region = data->get_region_ptr(region_loc);
			if (!region) {
				LOG(WARN, "Errant null region found at: ", region_loc);
				continue;
			}
			for (int mesh_id = 0; mesh_id < mesh_count; mesh_id++) {
				if (region->get_instances().has(mesh_id)) {
					_update_mmi_by_region(region, mesh_id);
				}
			}
		}
		_queued_updates.clear();
		_terrain->get_assets()->load_pending_meshes();
		return;
	}

	// Identify pairs to process in a de-duplicating Set
	V2IIntPair to_process;

	// Process queued pairs with at least one specific element
	for (const Pair<Vector2i, int> &update : _queued_updates) {
		const Vector2i &queued_loc = update.first;
		int queued_mesh = update.second;
		if ((queued_loc == V2I_MAX && queued_mesh < 0) || queued_mesh >= mesh_count) {
			continue; // Skip sentinels handled above
		}
		// If all regions for specific mesh_id
		if (queued_loc == V2I_MAX && queued_mesh >= 0) {
			for (const Vector2i &region_loc : region_locations) {
				auto pair = Pair<Vector2i, int>(region_loc, queued_mesh);
				to_process.insert(pair);
			}
		} else {
			// Else one specific region
			if (queued_mesh == -1) {
				// All mesh_ids for this region
				for (int mesh_id = 0; mesh_id < mesh_count; mesh_id++) {
					auto pair = Pair<Vector2i, int>(queued_loc, mesh_id);
					to_process.insert(pair);
				}
			} else {
				// Specific region + mesh - most common case
				auto pair = Pair<Vector2i, int>(queued_loc, queued_mesh);
				to_process.insert(pair);
			}
		}
	}
	LOG(DEBUG, "Processing ", (int)to_process.size(), " queued updates");
	for (const Pair<Vector2i, int> &update : to_process) {
		const Vector2i &region_loc = update.first;
		int mesh_id = update.second;
		const Terrain3DRegion *region = data->get_region_ptr(region_loc);
		if (!region) {
			LOG(WARN, "Errant null region found at: ", region_loc);
			continue;
		}
		if (!region->get_instances().has(mesh_id)) {
			continue;
		}
		_update_mmi_by_region(region, mesh_id);
	}
	_queued_updates.clear();
	_terrain->get_assets()->load_pending_meshes();
}

void Terrain3DInstancer::_update_mmi_by_region(const Terrain3DRegion *p_region, const int p_mesh_id) {
	if (!p_region) {
		LOG(ERROR, "p_region is null");
		return;
	}
	if (p_mesh_id < 0 || p_mesh_id >= Terrain3DAssets::MAX_MESHES) {
		LOG(ERROR, "p_mesh_id is out of bounds");
		return;
	}
	Vector2i region_loc = p_region->get_location();
	Dictionary mesh_inst_dict = p_region->get_instances();

	// Verify mesh id is valid, enabled, and has MeshInstance3Ds
	Ref<Terrain3DMeshAsset> ma = _terrain->get_assets()->get_mesh_asset(p_mesh_id);
	if (!ma.is_valid()) {
		LOG(WARN, "MeshAsset ", p_mesh_id, " is null, destroying MMIs");
		_destroy_mmi_by_location(region_loc, p_mesh_id); // Clean up if orphaned
		return;
	}
	if (!ma->is_enabled()) {
		LOG(DEBUG, "Disabling mesh ", p_mesh_id, " in region ", region_loc, ": destroying MMIs");
		_destroy_mmi_by_location(region_loc, p_mesh_id);
		return;
	}
	if (ma->get_lod_count() == 0) {
		LOG(WARN, "MeshAsset ", p_mesh_id, " valid but has no meshes, destroying MMIs");
		_destroy_mmi_by_location(region_loc, p_mesh_id);
		return;
	}

	if (_uses_gpu) {
		_update_batches(p_region, p_mesh_id, ma);
		return;
	}

	// Process cells
	Dictionary cell_inst_dict = mesh_inst_dict[p_mesh_id];
	Array cell_locations = cell_inst_dict.keys();

	for (const Vector2i &cell : cell_locations) {
		Array triple = cell_inst_dict[cell];
		if (triple.size() < 3) {
			LOG(WARN, "Triple is empty for region, ", region_loc, ", cell ", cell);
			continue;
		}
		TypedArray<Transform3D> xforms = triple[0];
		PackedColorArray colors = triple[1];
		bool modified = triple[2];

		// Clean MMIs if xforms have been removed
		if (xforms.size() == 0) {
			LOG(EXTREME, "Empty cell in region ", region_loc, " mesh ", p_mesh_id, " cell ", cell, ": destroying MMIs");
			_destroy_mmi_by_cell(region_loc, p_mesh_id, cell);
			continue;
		}
		// Clean MMIs f/ LODs not used
		for (int lod = 0; lod < Terrain3DMeshAsset::MAX_LOD_COUNT; lod++) {
			if (lod > ma->get_last_lod() || (ma->get_cast_shadows() == SHADOWS_ONLY && (lod > ma->get_last_shadow_lod() || lod < ma->get_shadow_impostor()))) {
				_destroy_mmi_by_cell(region_loc, p_mesh_id, cell, lod);
				LOG(EXTREME, "Destroyed old MMIs mesh ", p_mesh_id, " cell ", cell, ", LOD ", lod);
			}
		}

		// Clean Shadow MMIs
		bool shadow_lod_disabled = (ma->get_shadow_impostor() == 0 ||
				ma->get_cast_shadows() == SHADOWS_OFF);
		if (shadow_lod_disabled) {
			_destroy_mmi_by_cell(region_loc, p_mesh_id, cell, Terrain3DMeshAsset::SHADOW_LOD_ID);
			LOG(EXTREME, "Destroyed stale shadow MMI mesh ", p_mesh_id, " for disabled impostor in cell ", cell);
		}

		// Setup MMIs for each LOD + shadows

		// Get or create mesh dict (defined here as cleanup above might invalidate it)
		MeshMMIDict &mesh_mmi_dict = _mmi_rids[region_loc];
		RID shadow_impostor_source_mm;

		for (int lod = ma->get_last_lod(); lod >= Terrain3DMeshAsset::SHADOW_LOD_ID; lod--) {
			// Don't create shadow MMI if not needed
			if (lod == Terrain3DMeshAsset::SHADOW_LOD_ID && shadow_lod_disabled) {
				continue;
			}
			// Don't create MMIs for certain lods in Shadows only
			if (ma->get_cast_shadows() == SHADOWS_ONLY &&
					lod >= 0 && (lod > ma->get_last_shadow_lod() || lod < ma->get_shadow_impostor())) {
				continue;
			}

			// Get or create MMI - [] creates key if missing
			Vector2i mesh_key(p_mesh_id, lod);
			CellMMIDict &cell_mmi_dict = mesh_mmi_dict[mesh_key];
			RID &mmi = cell_mmi_dict[cell].first; // null if missing
			if (!mmi.is_valid()) {
				mmi = RS->instance_create();
				RS->instance_set_scenario(mmi, _terrain->get_world_3d()->get_scenario());
				modified = true; // New MMI needs full update
			}

			// Always update MMI propertiess
			_set_mmi_materials(mmi, ma);
			RS->instance_geometry_set_cast_shadows_setting(mmi, ma->get_lod_cast_shadows(lod));
			RS->instance_set_layer_mask(mmi, ma->get_visibility_layers());
			_set_mmi_lod_ranges(mmi, ma, lod);

			// Reposition MMI to region location
			Transform3D t = Transform3D();
			int region_size = p_region->get_region_size();
			real_t vertex_spacing = _terrain->get_vertex_spacing();
			t.origin.x += region_loc.x * region_size * vertex_spacing;
			t.origin.z += region_loc.y * region_size * vertex_spacing;
			RS->instance_set_transform(mmi, t);

			RID &mm = cell_mmi_dict[cell].second;
			// Only recreate MultiMesh if modified/no existing (with override for shadow)
			// Always update shadow MMI (source may have changed)
			if (modified || !mm.is_valid() || lod == Terrain3DMeshAsset::SHADOW_LOD_ID) {
				// Subtract previous instance count for this cell
				int instance_count_mod = 0;
				if (mm.is_valid() && lod == _get_master_lod(ma)) {
					instance_count_mod = -_get_mm_instance_count(mm);
				}
				if (lod == Terrain3DMeshAsset::SHADOW_LOD_ID) {
					// Reuse impostor LOD MM as shadow impostor
					mm = shadow_impostor_source_mm;
					if (!mm.is_valid()) {
						LOG(ERROR, "Shadow MM is null for cell ", cell, " lod ", lod, " xforms: ", xforms.size());
						continue;
					}
				} else {
					if (mm.is_valid()) {
						_free_multimesh(mm);
					}
					mm = _create_multimesh(p_mesh_id, lod, xforms, colors);
				}
				if (!mm.is_valid()) {
					LOG(ERROR, "Null MM for cell ", cell, " lod ", lod, " xforms: ", xforms.size());
					continue;
				}
				RS->instance_set_base(mmi, mm);

				// Add current instance count for this cell
				if (lod == _get_master_lod(ma)) {
					ma->update_instance_count(instance_count_mod + _get_mm_instance_count(mm));
				}

				// Clear modified only for visible LODs
				if (lod != Terrain3DMeshAsset::SHADOW_LOD_ID) {
					triple[2] = false;
				}
			} else {
				// Needed to update generated mesh changes
				Ref<Mesh> mesh = ma->get_mesh(lod);
				if (!mesh.is_valid()) {
					LOG(ERROR, "Mesh is null for LOD ", lod);
					if (lod == _get_master_lod(ma)) {
						ma->update_instance_count(-_get_mm_instance_count(mm));
					}
					RS->free_rid(mmi);
					_free_multimesh(mm);
					cell_mmi_dict.erase(cell); // Remove freed RIDs; invalidates mmi and mm
					continue;
				}
				_set_multimesh_mesh(mm, mesh, xforms);
			}
			// Capture source MM from shadow impostor LOD
			if (lod == ma->get_shadow_impostor()) {
				shadow_impostor_source_mm = mm;
			}
		} // End for LOD loop

		// Set all LOD mmi AABB to match LOD0 to ensure no gaps between transitions.
		AABB mm_custom_aabb;
		for (int lod = 0; lod <= ma->get_last_lod(); lod++) {
			Vector2i mesh_key(p_mesh_id, lod);
			CellMMIDict &cell_mmi_dict = mesh_mmi_dict[mesh_key];
			RID &mmi = cell_mmi_dict[cell].first;
			RID &mm = cell_mmi_dict[cell].second;
			if (mm.is_valid() && mmi.is_valid()) {
				if (lod == _get_master_lod(ma)) {
					mm_custom_aabb = _get_mm_aabb(mm);
				} else {
					RS->multimesh_set_custom_aabb(mm, mm_custom_aabb);
				}
				RS->instance_set_custom_aabb(mmi, mm_custom_aabb);
			}
		}
		if (ma->get_shadow_impostor() > 0) {
			Vector2i mesh_key(p_mesh_id, Terrain3DMeshAsset::SHADOW_LOD_ID);
			CellMMIDict &cell_mmi_dict = mesh_mmi_dict[mesh_key];
			RID &mmi = cell_mmi_dict[cell].first;
			if (mmi.is_valid()) {
				RS->instance_set_custom_aabb(mmi, mm_custom_aabb);
			}
		}
	}
}

void Terrain3DInstancer::_set_mmi_materials(const RID &p_mmi, const Ref<Terrain3DMeshAsset> &p_ma) const {
	if (p_ma->is_highlighted()) {
		RS->instance_geometry_set_material_override(p_mmi, p_ma->get_highlight_material().is_valid() ? p_ma->get_highlight_material()->get_rid() : RID());
		RS->instance_geometry_set_material_overlay(p_mmi, RID());
	} else {
		RS->instance_geometry_set_material_override(p_mmi, p_ma->get_material_override().is_valid() ? p_ma->get_material_override()->get_rid() : RID());
		RS->instance_geometry_set_material_overlay(p_mmi, p_ma->get_material_overlay().is_valid() ? p_ma->get_material_overlay()->get_rid() : RID());
	}
}

void Terrain3DInstancer::_set_mmi_lod_ranges(RID p_mmi, const Ref<Terrain3DMeshAsset> &p_ma, const int p_lod) {
	if (!p_mmi.is_valid() || p_ma.is_null()) {
		return;
	}
	int source_lod = p_lod;
	real_t lod_begin = p_ma->get_lod_range_begin(source_lod);
	real_t lod_end = p_ma->get_lod_range_end(source_lod);
	if (source_lod == Terrain3DMeshAsset::SHADOW_LOD_ID) {
		source_lod = p_ma->get_shadow_impostor();
		lod_begin = 0.f;
		lod_end = p_ma->get_lod_range_begin(source_lod);
	}
	real_t margin = p_ma->get_fade_margin();
	if (margin > 0.f) {
		lod_begin = MAX(lod_begin < 0.001f ? 0.f : lod_begin - margin, 0.f);
		lod_end = MAX(lod_end < 0.001f ? 0.f : lod_end + margin, 0.f);
		real_t begin_margin = lod_begin < 0.001f ? 0.f : margin;
		real_t end_margin = lod_end < 0.001f ? 0.f : margin;
		RS->instance_geometry_set_visibility_range(p_mmi, lod_begin, lod_end, begin_margin, end_margin, RenderingServer::VISIBILITY_RANGE_FADE_SELF);
	} else {
		RS->instance_geometry_set_visibility_range(p_mmi, lod_begin, lod_end, 0.f, 0.f, RenderingServer::VISIBILITY_RANGE_FADE_DISABLED);
	}
}

void Terrain3DInstancer::_update_vertex_spacing(const real_t p_vertex_spacing) {
	IS_DATA_INIT(VOID);
	TypedArray<Vector2i> region_locations = _terrain->get_data()->get_region_locations();
	for (int r = 0; r < region_locations.size(); r++) {
		Vector2i region_loc = region_locations[r];
		Terrain3DRegion *region = _terrain->get_data()->get_region_ptr(region_loc);
		if (!region) {
			LOG(WARN, "Errant null region found at: ", region_loc);
			continue;
		}
		real_t old_spacing = region->get_vertex_spacing();
		if (old_spacing == p_vertex_spacing) {
			LOG(DEBUG, "region vertex spacing == vertex spacing, skipping update transform spacing for region at: ", region_loc);
			continue;
		}

		// For all mesh_ids in region
		Dictionary mesh_inst_dict = region->get_instances();
		LOG(DEBUG, "Updating MMIs from: ", region_loc);
		Array mesh_types = mesh_inst_dict.keys();
		for (int m = 0; m < mesh_types.size(); m++) {
			int mesh_id = mesh_types[m];
			Dictionary cell_inst_dict = mesh_inst_dict[mesh_id];
			Array cell_locations = cell_inst_dict.keys();
			for (int c = 0; c < cell_locations.size(); c++) {
				// Get instances
				Vector2i cell = cell_locations[c];
				Array triple = cell_inst_dict[cell];
				TypedArray<Transform3D> xforms = triple[0];
				// Descale, then Scale to the new value
				for (int i = 0; i < xforms.size(); i++) {
					Transform3D t = xforms[i];
					t.origin.x /= old_spacing;
					t.origin.x *= p_vertex_spacing;
					t.origin.z /= old_spacing;
					t.origin.z *= p_vertex_spacing;
					xforms[i] = t;
				}
				triple[0] = xforms;
				triple[2] = true;
				cell_inst_dict[cell] = triple;
			}
		}
		// After all transforms are updated, set the new region vertex spacing value
		region->set_vertex_spacing(p_vertex_spacing);
		region->set_modified(true);
	}
	update_mmis(-1, V2I_MAX, true);
}

void Terrain3DInstancer::_destroy_mmi_by_mesh(const int p_mesh_id) {
	LOG(DEBUG, "Deleting all MMIs in all regions with mesh_id: ", p_mesh_id);
	TypedArray<Vector2i> region_locations = _terrain->get_data()->get_region_locations();
	for (const Vector2i &region_loc : region_locations) {
		Ref<Terrain3DMeshAsset> ma = _terrain->get_assets()->get_mesh_asset(p_mesh_id);
		ma.is_valid() ? ma->set_instance_count(0) : void(); // Reset count for this mesh
		_destroy_mmi_by_location(region_loc, p_mesh_id);
	}
}

void Terrain3DInstancer::_destroy_mmi_by_location(const Vector2i &p_region_loc, const int p_mesh_id) {
	LOG(DEBUG, "Deleting all MMIs in region: ", p_region_loc, " for mesh_id: ", p_mesh_id);
	_destroy_batches(p_region_loc, p_mesh_id);
	// Identify cells with matching mesh_id
	HashSet<Vector2i> cells;
	if (_mmi_rids.has(p_region_loc)) {
		MeshMMIDict &mesh_mmi_dict = _mmi_rids[p_region_loc];
		for (const KeyValue<Vector2i, CellMMIDict> &mesh_entry : mesh_mmi_dict) {
			const Vector2i &mesh_key = mesh_entry.key;
			if (mesh_key.x != p_mesh_id) {
				continue;
			}
			const CellMMIDict &cell_mmi_dict = mesh_entry.value;
			for (const KeyValue<Vector2i, Pair<RID, RID>> &cell_entry : cell_mmi_dict) {
				cells.insert(cell_entry.key);
			}
		}
	}
	// Iterate over unique matching cells; each _destroy_mmi_by_cell will handle all LODs
	for (const Vector2i &cell : cells) {
		_destroy_mmi_by_cell(p_region_loc, p_mesh_id, cell);
	}
	// After all cells are destroyed, if the region is now empty, erase it
	if (_mmi_rids.has(p_region_loc) && _mmi_rids[p_region_loc].is_empty()) {
		_mmi_rids.erase(p_region_loc);
	}
}

void Terrain3DInstancer::_destroy_mmi_by_cell(const Vector2i &p_region_loc, const int p_mesh_id, const Vector2i p_cell, const int p_lod) {
	if (!_mmi_rids.has(p_region_loc)) {
		return;
	}
	MeshMMIDict &mesh_mmi_dict = _mmi_rids[p_region_loc];
	Ref<Terrain3DMeshAsset> ma = _terrain->get_assets()->get_mesh_asset(p_mesh_id);

	for (int lod = Terrain3DMeshAsset::SHADOW_LOD_ID; lod < Terrain3DMeshAsset::MAX_LOD_COUNT; lod++) {
		// Skip if not all lods, or not matching lod
		if (p_lod != INT32_MAX && lod != p_lod) {
			continue;
		}
		Vector2i mesh_key(p_mesh_id, lod);
		if (!mesh_mmi_dict.has(mesh_key)) {
			continue;
		}
		CellMMIDict &cell_mmi_dict = mesh_mmi_dict[mesh_key];
		if (!cell_mmi_dict.has(p_cell)) {
			continue;
		}

		RID &mmi = cell_mmi_dict[p_cell].first;
		RID &mm = cell_mmi_dict[p_cell].second;
		if (ma.is_valid() && mm.is_valid()) {
			if (lod == _get_master_lod(ma)) {
				ma->update_instance_count(-_get_mm_instance_count(mm));
			}
		}
		LOG(EXTREME, "Freeing mmi:", mmi, ", mm:", mm, " and erasing mmi cell ", p_cell);
		if (mmi.is_valid()) {
			RS->free_rid(mmi);
		}
		// Unlike the Shadow MMI, the Shadow MM is a copy of another lod, not a unique RID to be freed
		if (lod != Terrain3DMeshAsset::SHADOW_LOD_ID) {
			if (mm.is_valid()) {
				_free_multimesh(mm);
			}
		}
		cell_mmi_dict.erase(p_cell);

		// If the cell is empty of all MMIs, remove it
		if (cell_mmi_dict.is_empty()) {
			LOG(EXTREME, "Removing mesh ", mesh_key, " from cell MMI dictionary");
			mesh_mmi_dict.erase(mesh_key); // invalidates cell_mmi_dict
		}
	}

	// Clean up region if we've removed the last MMI and cell
	if (mesh_mmi_dict.is_empty()) {
		LOG(EXTREME, "Removing region ", p_region_loc, " from mesh MMI dictionary");
		// This invalidates mesh_mmi_dict here and for calling functions
		_mmi_rids.erase(p_region_loc);
	}
}

void Terrain3DInstancer::_track_nodes() {
	SceneTree *tree = _terrain->get_tree();
	if (_tracks_nodes || !tree) {
		return;
	}
	_tracks_nodes = true;
	_lights.clear();
	_probes.clear();
	tree->connect("node_added", callable_mp(this, &Terrain3DInstancer::_on_node_added));
	tree->connect("node_removed", callable_mp(this, &Terrain3DInstancer::_on_node_removed));
	for (const char *type : { "Light3D", "ReflectionProbe" }) {
		const TypedArray<Node> nodes = cast_to<Node>(tree->get_root())->find_children("*", type, true, false);
		for (int i = 0; i < nodes.size(); i++) {
			_on_node_added(cast_to<Node>(nodes[i]));
		}
	}
}

void Terrain3DInstancer::_on_node_added(Node *p_node) {
	if (cast_to<Light3D>(p_node)) {
		_lights.insert(p_node->get_instance_id());
	} else if (cast_to<ReflectionProbe>(p_node)) {
		_probes[p_node->get_instance_id()] = ProbeState();
	}
}

void Terrain3DInstancer::_on_node_removed(Node *p_node) {
	if (cast_to<Light3D>(p_node)) {
		_lights.erase(p_node->get_instance_id());
	} else if (cast_to<ReflectionProbe>(p_node)) {
		_probes.erase(p_node->get_instance_id());
	}
}

void Terrain3DInstancer::_set_uses_gpu(const bool p_enabled) {
	if (_uses_gpu == p_enabled) {
		return;
	}
	_uses_gpu = p_enabled;
	const Callable update = callable_mp(this, &Terrain3DInstancer::_update_batch_lods);
	if (_uses_gpu) {
		Terrain3DInstanceLods::acquire();
		RS->connect("frame_pre_draw", update);
	} else {
		RS->disconnect("frame_pre_draw", update);
		_free_mesh_levels(false);
		Terrain3DInstanceLods::release();
	}
}

// Groups the cells of a mesh in a region into tiles, and updates the batch of each
void Terrain3DInstancer::_update_batches(const Terrain3DRegion *p_region, const int p_mesh_id, const Ref<Terrain3DMeshAsset> &p_ma) {
	const Vector2i region_loc = p_region->get_location();
	_batch_plans[p_mesh_id].changed = true;
	_batches_changed = true;
	HashMap<int, LocalVector<Vector2i>> tiles;
	const Dictionary cell_inst_dict = p_region->get_instances()[p_mesh_id];
	const Array cell_locations = cell_inst_dict.keys();
	for (const Vector2i cell : cell_locations) {
		const Array triple = cell_inst_dict[cell];
		if (triple.size() < 3) {
			LOG(WARN, "Triple is empty for region, ", region_loc, ", cell ", cell);
			continue;
		}
		if (!TypedArray<Transform3D>(triple[0]).is_empty()) {
			tiles[cell.x / _batch_cells + cell.y / _batch_cells * 256].push_back(cell);
		}
	}
	LocalVector<Vector4i> unused;
	for (const KeyValue<Vector4i, Batch> &entry : _batches) {
		const Vector4i &key = entry.key;
		if (key.x == region_loc.x && key.y == region_loc.y && key.z == p_mesh_id && !tiles.has(key.w)) {
			unused.push_back(key);
		}
	}
	for (const Vector4i &key : unused) {
		_destroy_batch(key);
	}
	for (const KeyValue<int, LocalVector<Vector2i>> &entry : tiles) {
		_update_batch(p_region, p_mesh_id, p_ma, entry.key, entry.value);
	}
}

void Terrain3DInstancer::_update_batch(const Terrain3DRegion *p_region, const int p_mesh_id, const Ref<Terrain3DMeshAsset> &p_ma, const int p_tile, const LocalVector<Vector2i> &p_cells) {
	const Vector2i region_loc = p_region->get_location();
	const Vector4i key(region_loc.x, region_loc.y, p_mesh_id, p_tile);
	const int master_lod = _get_master_lod(p_ma);
	const Ref<Mesh> master_mesh = p_ma->get_mesh(master_lod);
	if (master_mesh.is_null()) {
		LOG(ERROR, "Mesh is null for LOD ", master_lod);
		_destroy_batch(key);
		return;
	}
	Batch &batch = _batches[key];
	_batches_changed = true;
	const AABB mesh_aabb = master_mesh->get_aabb();
	bool changed = batch.mesh_aabb != mesh_aabb;
	if (changed) {
		batch.cells.clear();
		batch.mesh_aabb = mesh_aabb;
	}

	// Convert only the cells that changed
	Dictionary cell_inst_dict = p_region->get_instances()[p_mesh_id];
	LocalVector<Vector2i> removed;
	for (const KeyValue<Vector2i, BatchCell> &entry : batch.cells) {
		if (p_cells.find(entry.key) < 0) {
			removed.push_back(entry.key);
		}
	}
	for (const Vector2i &cell : p_cells) {
		Array triple = cell_inst_dict[cell];
		if (bool(triple[2]) || !batch.cells.has(cell)) {
			BatchCell &data = batch.cells[cell];
			data.buffer = _make_buffer(triple[0], triple[1], mesh_aabb, data.aabb);
			triple[2] = false;
			changed = true;
		}
	}
	for (const Vector2i &cell : removed) {
		changed = batch.cells.erase(cell) || changed;
	}

	// Join the cells
	if (changed) {
		int64_t size = 0;
		for (const KeyValue<Vector2i, BatchCell> &entry : batch.cells) {
			size += entry.value.buffer.size();
		}
		PackedFloat32Array buffer;
		buffer.resize(size);
		float *w = buffer.ptrw();
		bool is_first = true;
		for (const KeyValue<Vector2i, BatchCell> &entry : batch.cells) {
			memcpy(w, entry.value.buffer.ptr(), entry.value.buffer.size() * sizeof(float));
			w += entry.value.buffer.size();
			batch.aabb = is_first ? entry.value.aabb : batch.aabb.merge(entry.value.aabb);
			is_first = false;
		}
		const int count = int(size / 16);
		p_ma->update_instance_count(count - batch.count);
		batch.count = count;
		if (batch.source.is_valid()) {
			RS->free_rid(batch.source);
		}
		batch.source = RS->multimesh_create();
		RS->multimesh_allocate_data(batch.source, count, RenderingServer::MULTIMESH_TRANSFORM_3D, true, false, false);
		RS->multimesh_set_buffer(batch.source, buffer);
	}

	const real_t region_width = p_region->get_region_size() * _terrain->get_vertex_spacing();
	const Vector3 origin(region_loc.x * region_width, 0.f, region_loc.y * region_width);
	if (origin != batch.origin) {
		batch.origin = origin;
		for (const BatchDraw &draw : batch.draws) {
			if (draw.mmi.is_valid()) {
				RS->instance_set_transform(draw.mmi, Transform3D(Basis(), origin));
			}
		}
	}
	batch.needs_bounds = true;
}

void Terrain3DInstancer::_free_batch_draw(BatchDraw &p_draw) {
	if (p_draw.mmi.is_valid()) {
		RS->free_rid(p_draw.mmi);
		Terrain3DInstanceLods::free_multimesh(p_draw.mm);
		p_draw.mmi = RID();
		p_draw.mm = RID();
		p_draw.capacity = 0;
	}
}

void Terrain3DInstancer::_free_mesh_levels(const bool p_unused_only) {
	LocalVector<RID> keys;
	for (const KeyValue<RID, MeshLevels> &entry : _mesh_levels) {
		if (!p_unused_only || entry.value.mesh->get_reference_count() == 1) {
			keys.push_back(entry.key);
			for (const Terrain3DInstanceLods::MeshLevel &level : entry.value.levels) {
				RS->free_rid(level.mesh);
			}
		}
	}
	for (const RID &key : keys) {
		_mesh_levels.erase(key);
	}
}

// Finds all cameras and reflection probes that can see the terrain, and what Godot needs to pick automatic LODs for them
LocalVector<Terrain3DInstancer::Viewer> Terrain3DInstancer::_get_viewers(PackedVector2Array &r_lod_scales) {
	LocalVector<Viewer> viewers;
	const Ref<World3D> world = _terrain->get_world_3d();
	auto add_camera = [&](const Camera3D *p_camera, Viewport *p_viewport) {
		Viewer viewer;
		const Transform3D xform = p_camera->get_camera_transform();
		viewer.position = xform.origin;
		viewer.layers = p_camera->get_cull_mask();
		// Godot's order is near, far, left, top, right, bottom
		const TypedArray<Plane> frustum = p_camera->get_frustum();
		viewer.has_planes = frustum.size() == 6 && !p_viewport->is_using_xr(); // Each eye has its own
		for (int i = 0; i < 4 && viewer.has_planes; i++) {
			viewer.planes[0][i] = frustum[i + 2];
		}
		viewers.push_back(viewer);
		const Ref<ViewportTexture> texture = p_viewport->get_texture();
		const real_t width = texture.is_valid() ? MAX(real_t(texture->get_width()), 1.f) : 1.f;
		const real_t pixels = p_viewport->get_debug_draw() == Viewport::DEBUG_DRAW_DISABLE_LOD ? 0.f : real_t(p_viewport->get_mesh_lod_threshold());
		// The screen's width at a distance of 1, and thus the size there of what is small enough
		r_lod_scales.push_back(Vector2(2.f / p_camera->get_camera_projection().columns[0][0] * pixels / width, p_camera->get_projection() == Camera3D::PROJECTION_ORTHOGONAL ? 1.f : 0.f));
	};
	const TypedArray<Node> nodes = _terrain->get_tree()->get_nodes_in_group("_viewports"); // All of them, added by Godot
	for (int i = 0; i < nodes.size(); i++) {
		Viewport *viewport = cast_to<Viewport>(nodes[i]);
		if (!viewport || viewport->is_3d_disabled()) {
			continue;
		}
		if (const SubViewport *sub_viewport = cast_to<SubViewport>(viewport)) {
			const SubViewportContainer *container = cast_to<SubViewportContainer>(sub_viewport->get_parent());
			if (sub_viewport->get_update_mode() == SubViewport::UPDATE_DISABLED || (container && !container->is_visible_in_tree() && sub_viewport->get_update_mode() != SubViewport::UPDATE_ALWAYS)) {
				continue;
			}
		}
		const Window *window = cast_to<Window>(viewport);
		if (window && !window->is_visible()) {
			continue;
		}
		const Camera3D *camera = viewport->get_camera_3d();
		if (camera && camera->is_inside_tree() && viewport->find_world_3d() == world) {
			add_camera(camera, viewport);
		}
	}
	const Camera3D *camera = _terrain->get_camera();
	if (viewers.is_empty() && camera && camera->is_inside_tree()) {
		add_camera(camera, camera->get_viewport());
	}

	// Godot draws probes when they are first seen. Those that update once are done one after another, a side per frame
	const uint32_t camera_count = viewers.size();
	constexpr int FRAMES_PER_PROBE = 16;
	LocalVector<Viewer> once;
	for (KeyValue<uint64_t, ProbeState> &entry : _probes) {
		const ReflectionProbe *probe = cast_to<ReflectionProbe>(ObjectDB::get_instance(entry.key));
		if (!probe || !probe->is_inside_tree() || !probe->is_visible_in_tree() || probe->get_world_3d() != world) {
			entry.value.settings.clear();
			continue;
		}
		const Transform3D xform = probe->get_global_transform();
		const AABB box = xform.xform(AABB(probe->get_size() * -0.5f, probe->get_size()));
		const Vector3 half = box.size * 0.5f;
		bool on_screen = false;
		for (uint32_t i = 0; i < camera_count && !on_screen; i++) {
			on_screen = true;
			for (const Plane &plane : viewers[i].planes[0]) {
				on_screen = on_screen && plane.distance_to(box.position + half) <= half.dot(plane.normal.abs());
			}
		}
		Viewer viewer;
		viewer.position = xform.xform(probe->get_origin_offset());
		viewer.layers = probe->get_cull_mask();
		const bool is_once = probe->get_update_mode() == ReflectionProbe::UPDATE_ONCE;
		const Array settings = Array::make(xform, probe->get_size(), probe->get_origin_offset(), probe->get_cull_mask(), is_once, probe->get_max_distance(), probe->are_shadows_enabled());
		if (settings != entry.value.settings) {
			entry.value.settings = settings;
			entry.value.is_seen = false;
		}
		if (!is_once) {
			if (on_screen) {
				viewers.push_back(viewer);
			}
			continue;
		}
		if (on_screen && !entry.value.is_seen) {
			entry.value.is_seen = true;
			_probe_frames += FRAMES_PER_PROBE;
		}
		if (entry.value.is_seen) {
			once.push_back(viewer);
		}
	}
	if (_probe_frames > 0) {
		_probe_frames--;
		for (const Viewer &viewer : once) {
			viewers.push_back(viewer);
		}
	}
	if (viewers.size() > Terrain3DInstanceLods::MAX_VIEWERS) {
		viewers.resize(Terrain3DInstanceLods::MAX_VIEWERS);
		for (Viewer &viewer : viewers) { // At least don't leave out what the others see
			viewer.has_planes = false;
			viewer.layers = UINT32_MAX;
			for (Plane &plane : viewer.planes[0]) {
				plane = Plane();
			}
		}
	}
	return viewers;
}

// Returns how far away an automatic LOD of a mesh is used by Godot, or infinity. With many cameras, the most detailed wins
real_t Terrain3DInstancer::_get_level_distance(const real_t p_edge_length) const {
	real_t distance = 0.f;
	for (const Vector2 &scale : _lod_scales) {
		if (scale.x <= 0.f) {
			return INFINITY;
		}
		if (scale.y > 0.f) { // Orthogonal, so all have the same size
			distance = p_edge_length > scale.x ? real_t(INFINITY) : distance;
		} else {
			distance = MAX(distance, p_edge_length / scale.x);
		}
	}
	return distance;
}

void Terrain3DInstancer::_plan_draws(BatchPlan &p_plan, const Ref<Terrain3DMeshAsset> &p_ma) {
	constexpr int FADE_STEPS = 8;
	p_plan.draws.clear();
	p_plan.layers = p_ma->get_visibility_layers();
	// Splits a range between the automatic LODs. Or if fading, uses only one
	auto add_draws = [&](const int p_lod, const ShadowCasting p_shadows, const real_t p_begin, const real_t p_end, const int p_fade_step = 0, const real_t p_transparency = 0.f) {
		const bool is_impostor = p_lod == Terrain3DMeshAsset::SHADOW_LOD_ID;
		const Ref<Mesh> mesh = p_ma->get_mesh(is_impostor ? p_ma->get_shadow_impostor() : p_lod);
		if (mesh.is_null() || mesh->get_surface_count() == 0) {
			LOG(ERROR, "Mesh is null or empty for LOD ", p_lod);
			return;
		}
		MeshLevels *cached = _mesh_levels.getptr(mesh->get_rid());
		if (!cached) {
			MeshLevels created;
			created.mesh = mesh;
			created.levels = Terrain3DInstanceLods::create_mesh_levels(mesh->get_rid(), mesh->get_surface_count());
			_mesh_levels.insert(mesh->get_rid(), created);
			cached = _mesh_levels.getptr(mesh->get_rid());
		}
		const LocalVector<Terrain3DInstanceLods::MeshLevel> &levels = cached->levels;
		const real_t radius = mesh->get_aabb().size.length() * 0.5f; // Godot uses the distance to the AABB
		auto get_start = [&](const uint32_t p_level) {
			return p_level == 0 ? real_t(0.f) : (p_level > levels.size() ? real_t(INFINITY) : _get_level_distance(levels[p_level - 1].edge_length) + radius);
		};
		for (uint32_t level = 0; level <= levels.size(); level++) {
			const real_t start = get_start(level);
			const real_t next = get_start(level + 1);
			if (p_fade_step != 0 && (p_begin < start || p_begin >= next)) {
				continue;
			}
			BatchDraw draw;
			draw.range_begin = p_fade_step != 0 ? p_begin : MAX(p_begin, start);
			draw.range_end = p_fade_step != 0 || (p_end > 0.f && p_end <= next) ? p_end : (Math::is_inf(next) ? real_t(0.f) : next);
			if (Math::is_inf(draw.range_begin) || (draw.range_end > 0.f && draw.range_begin >= draw.range_end)) {
				continue;
			}
			draw.lod = p_lod;
			draw.level = level;
			draw.fade_step = p_fade_step;
			draw.shadows = p_shadows;
			draw.mesh = level == 0 ? mesh->get_rid() : levels[level - 1].mesh;
			draw.surface_count = mesh->get_surface_count();
			draw.transparency = p_transparency;
			if (level > 0) {
				for (int i = 0; i < draw.surface_count; i++) {
					const Ref<Material> material = mesh->surface_get_material(i);
					RS->mesh_surface_set_material(draw.mesh, i, material.is_valid() ? material->get_rid() : RID());
				}
			}
			p_plan.draws.push_back(draw);
		}
	};
	// Godot fades only in Forward+. A LOD fades in before its range and out after it, so another is always opaque
	const real_t margin = RS->get_current_rendering_method() == "forward_plus" ? p_ma->get_fade_margin() : 0.f;
	const bool shadows_only = p_ma->get_cast_shadows() == SHADOWS_ONLY;
	for (int lod = 0; lod <= p_ma->get_last_lod(); lod++) {
		if (shadows_only && (lod > p_ma->get_last_shadow_lod() || lod < p_ma->get_shadow_impostor())) {
			continue;
		}
		const ShadowCasting shadows = p_ma->get_lod_cast_shadows(lod);
		real_t begin = p_ma->get_lod_range_begin(lod);
		const real_t end = p_ma->get_lod_range_end(lod);
		if (shadows == SHADOWS_ONLY) {
			add_draws(lod, SHADOWS_ONLY, begin, end);
			continue;
		}
		if (_frustum_culling && shadows != SHADOWS_OFF) {
			add_draws(lod, SHADOWS_ONLY, begin, end); // Separate, as what is off screen can still cast a shadow on it
		}
		if (margin > 0.f) {
			const real_t step = 2.f * margin / FADE_STEPS;
			for (int i = 0; i < FADE_STEPS; i++) {
				const real_t alpha = Math::smoothstep(0.f, 1.f, (i + 0.5f) / FADE_STEPS);
				if (begin - margin > 0.001f && begin - 2.f * margin + step * (i + 1) > 0.f) {
					add_draws(lod, SHADOWS_OFF, MAX(begin - 2.f * margin + step * i, 0.f), begin - 2.f * margin + step * (i + 1), -i - 1, 1.f - alpha);
				}
				if (end > 0.f) {
					add_draws(lod, SHADOWS_OFF, end + step * i, end + step * (i + 1), i + 1, alpha);
				}
			}
			begin = begin - margin > 0.001f ? begin : 0.f;
		}
		add_draws(lod, _frustum_culling ? SHADOWS_OFF : shadows, begin, end);
	}
	if (p_ma->get_shadow_impostor() > 0 && p_ma->get_cast_shadows() != SHADOWS_OFF) {
		add_draws(Terrain3DMeshAsset::SHADOW_LOD_ID, SHADOWS_ONLY, 0.f, p_ma->get_lod_range_begin(p_ma->get_shadow_impostor()));
	}
}

// Changes the draws of a batch to those in the plan, and keeps what it can
void Terrain3DInstancer::_apply_plan(Batch &p_batch, const BatchPlan &p_plan, const Ref<Terrain3DMeshAsset> &p_ma) {
	LocalVector<BatchDraw> draws;
	draws = p_plan.draws;
	for (BatchDraw &old : p_batch.draws) {
		bool is_used = false;
		for (BatchDraw &draw : draws) {
			if (draw.is_same(old)) {
				draw.mmi = old.mmi;
				draw.mm = old.mm;
				draw.capacity = old.capacity;
				draw.aabb = old.aabb;
				draw.visible = old.visible;
				is_used = true;
				break;
			}
		}
		if (!is_used) {
			_free_batch_draw(old);
		}
	}
	p_batch.draws = draws;
	p_batch.needs_bounds = true;
	for (const BatchDraw &draw : p_batch.draws) {
		if (draw.mmi.is_valid()) {
			_set_mmi_materials(draw.mmi, p_ma);
			RS->instance_set_layer_mask(draw.mmi, p_plan.layers);
		}
	}
}

constexpr real_t BOUNDS_SLACK = 8.f; // How far viewers can move until the bounds are updated

// Finds how many instances may be in range of each draw, from the cells that are, to not keep larger buffers than needed.
// Also finds the AABB of those cells, so Godot can better leave out draws, such as from the splits of the sun's shadow
void Terrain3DInstancer::_update_bounds(Batch &p_batch, const BatchPlan &p_plan, const LocalVector<Viewer> &p_viewers, const Ref<Terrain3DMeshAsset> &p_ma) {
	p_batch.needs_bounds = false;
	auto get_distances = [&](const AABB &p_aabb) { // Nearest and farthest that an instance can be from the viewer nearest to it
		Vector2 result(INFINITY, INFINITY);
		for (const Viewer &viewer : p_viewers) {
			if (viewer.layers & p_plan.layers) {
				const Vector3 position = viewer.position - p_batch.origin;
				const Vector3 end = p_aabb.get_end();
				result.x = MIN(result.x, (p_aabb.position - position).max(position - end).max(V3_ZERO).length());
				result.y = MIN(result.y, (position - p_aabb.position).abs().max((position - end).abs()).length());
			}
		}
		return Vector2(result.x - BOUNDS_SLACK, result.y + BOUNDS_SLACK);
	};
	auto is_in_range = [](const BatchDraw &p_draw, const Vector2 &p_distances) {
		return p_distances.y >= p_draw.range_begin && (p_draw.range_end <= 0.f || p_distances.x < p_draw.range_end);
	};
	LocalVector<AABB> aabbs;
	aabbs.resize(p_batch.draws.size());
	const Vector2 batch_distances = get_distances(p_batch.aabb);
	bool any = false;
	for (BatchDraw &draw : p_batch.draws) {
		draw.bound = 0;
		any = any || is_in_range(draw, batch_distances);
	}
	if (any && !Math::is_inf(batch_distances.x)) {
		for (const KeyValue<Vector2i, BatchCell> &entry : p_batch.cells) {
			const Vector2 distances = get_distances(entry.value.aabb);
			for (uint32_t i = 0; i < p_batch.draws.size(); i++) {
				BatchDraw &draw = p_batch.draws[i];
				if (is_in_range(draw, distances)) {
					aabbs[i] = draw.bound == 0 ? entry.value.aabb : aabbs[i].merge(entry.value.aabb);
					draw.bound += int(entry.value.buffer.size() / 16);
				}
			}
		}
	}
	for (uint32_t i = 0; i < p_batch.draws.size(); i++) {
		BatchDraw &draw = p_batch.draws[i];
		if (draw.bound == 0) {
			if (draw.mmi.is_valid() && ++draw.unused_count > 4) {
				_free_batch_draw(draw);
			}
			continue;
		}
		draw.unused_count = 0;
		const bool resize = draw.bound > draw.capacity || draw.bound < draw.capacity / 4 - 16;
		if (resize) {
			const RID old = draw.mm;
			draw.capacity = MIN(draw.bound + draw.bound / 4 + 16, MAX(p_batch.count, draw.bound));
			draw.mm = RS->multimesh_create();
			RS->multimesh_allocate_data(draw.mm, draw.capacity, RenderingServer::MULTIMESH_TRANSFORM_3D, true, false, true);
			RS->multimesh_set_mesh(draw.mm, draw.mesh);
			if (draw.mmi.is_valid()) {
				RS->instance_set_base(draw.mmi, draw.mm);
				Terrain3DInstanceLods::free_multimesh(old);
			} else {
				draw.mmi = RS->instance_create2(draw.mm, _terrain->get_world_3d()->get_scenario());
				draw.visible = true;
				// Godot would switch to the index buffer of the mesh's automatic LODs, but not change the index count of
				// indirect draws, so prevent that
				RS->instance_geometry_set_lod_bias(draw.mmi, 1e9f);
				RS->instance_geometry_set_cast_shadows_setting(draw.mmi, draw.shadows);
				RS->instance_geometry_set_transparency(draw.mmi, draw.transparency);
				RS->instance_set_transform(draw.mmi, Transform3D(Basis(), p_batch.origin));
				RS->instance_set_layer_mask(draw.mmi, p_plan.layers);
				_set_mmi_materials(draw.mmi, p_ma);
			}
		}
		if (resize || draw.aabb != aabbs[i]) {
			draw.aabb = aabbs[i];
			RS->multimesh_set_custom_aabb(draw.mm, draw.aabb);
			RS->instance_set_custom_aabb(draw.mmi, draw.aabb);
		}
	}
}

void Terrain3DInstancer::_destroy_batches(const Vector2i &p_region_loc, const int p_mesh_id) {
	LocalVector<Vector4i> keys;
	for (const KeyValue<Vector4i, Batch> &entry : _batches) {
		if (entry.key.x == p_region_loc.x && entry.key.y == p_region_loc.y && entry.key.z == p_mesh_id) {
			keys.push_back(entry.key);
		}
	}
	for (const Vector4i &key : keys) {
		_destroy_batch(key);
	}
}

void Terrain3DInstancer::_destroy_batch(const Vector4i &p_key) {
	Batch *batch = _batches.getptr(p_key);
	if (!batch) {
		return;
	}
	for (BatchDraw &draw : batch->draws) {
		_free_batch_draw(draw);
	}
	if (batch->source.is_valid()) {
		RS->free_rid(batch->source);
	}
	Ref<Terrain3DMeshAsset> ma = _terrain->get_assets()->get_mesh_asset(p_key.z);
	if (ma.is_valid()) {
		ma->update_instance_count(-batch->count);
	}
	_batches.erase(p_key);
}

// Runs before each frame. Picks the LOD of every instance on the GPU
void Terrain3DInstancer::_update_batch_lods() {
	if (!_queued_updates.is_empty()) {
		_process_updates(); // Or new batches would be missing for a frame
	}
	if (_batches.is_empty() || !_terrain || !_terrain->is_inside_tree()) {
		return;
	}
	_track_nodes();
	PackedVector2Array lod_scales;
	LocalVector<Viewer> viewers = _get_viewers(lod_scales);
	if (viewers.is_empty()) {
		return;
	}

	// Find the lights with shadows
	const Ref<World3D> world = _terrain->get_world_3d();
	const DirectionalLight3D *sun = nullptr;
	int sun_count = 0;
	LocalVector<AABB> lamps;
	const Vector3 reference = viewers[0].position; // Keeps numbers on the GPU small
	Array state = Array::make(reference);
	for (const Viewer &viewer : viewers) {
		state.push_back(viewer.layers);
	}
	for (const uint64_t &id : _lights) {
		const Light3D *light = cast_to<Light3D>(ObjectDB::get_instance(id));
		if (!light || !light->is_inside_tree() || !light->has_shadow() || !light->is_visible_in_tree() || light->get_world_3d() != world) {
			continue;
		}
		if (const DirectionalLight3D *directional = cast_to<DirectionalLight3D>(light)) {
			if (directional->get_sky_mode() != DirectionalLight3D::SKY_MODE_SKY_ONLY) {
				sun = directional;
				sun_count++;
			}
		} else {
			lamps.push_back(light->get_global_transform().xform(light->get_aabb()));
			state.push_back(lamps[lamps.size() - 1]);
		}
	}
	state.push_back(sun_count);
	const bool culls_shadows = _frustum_culling && sun_count == 1;

	// A shadow moves along the light's direction, so only planes it never gets closer to can leave out what casts it
	if (culls_shadows) {
		const Vector3 direction = -sun->get_global_basis().get_column(2).normalized();
		const real_t spread = Math::sin(Math::deg_to_rad(real_t(sun->get_param(Light3D::PARAM_SIZE)))); // For soft shadows
		for (Viewer &viewer : viewers) {
			if (!viewer.has_planes) {
				continue;
			}
			int used = 0;
			for (int i = 0; i < 4; i++) {
				if (viewer.planes[0][i].normal.dot(direction) >= spread) {
					viewer.planes[1][used++] = viewer.planes[0][i];
				}
			}
			// Left and right point backward together, as do top and bottom
			const Vector3 backward = (viewer.planes[0][0].normal + viewer.planes[0][1].normal + viewer.planes[0][2].normal + viewer.planes[0][3].normal).normalized();
			if (used < 4 && backward.dot(direction) >= spread && backward.length_squared() > 0.5f) {
				viewer.planes[1][used++] = Plane(backward, backward.dot(viewer.position));
			}
			if (used < 4 && -backward.dot(direction) >= spread && backward.length_squared() > 0.5f) {
				viewer.planes[1][used++] = Plane(-backward, -backward.dot(viewer.position) + sun->get_param(Light3D::PARAM_SHADOW_MAX_DISTANCE));
			}
		}
	}
	PackedByteArray viewer_bytes;
	viewer_bytes.resize(viewers.size() * sizeof(Terrain3DInstanceLods::GpuViewer));
	viewer_bytes.fill(0);
	Terrain3DInstanceLods::GpuViewer *gpu_viewers = reinterpret_cast<Terrain3DInstanceLods::GpuViewer *>(viewer_bytes.ptrw());
	for (uint32_t v = 0; v < viewers.size(); v++) {
		const Vector3 position = viewers[v].position - reference;
		for (int axis = 0; axis < 3; axis++) {
			gpu_viewers[v].position[axis] = float(position[axis]);
		}
		for (int type = 0; type < 2; type++) {
			for (int i = 0; i < 4; i++) {
				const Plane &plane = viewers[v].planes[type][i];
				for (int axis = 0; axis < 3; axis++) {
					gpu_viewers[v].planes[type][i][axis] = float(plane.normal[axis]);
				}
				gpu_viewers[v].planes[type][i][3] = float(plane.d - plane.normal.dot(reference));
			}
		}
	}
	const bool scales_changed = lod_scales != _lod_scales;
	if (!_batches_changed && !scales_changed && viewer_bytes == _last_viewers && state == _last_state) {
		return;
	}
	const bool plans_changed = _batches_changed || scales_changed;
	_batches_changed = false;
	_last_viewers = viewer_bytes;
	_last_state = state;
	_lod_scales = lod_scales;

	const Ref<Terrain3DAssets> assets = _terrain->get_assets();
	if (plans_changed) {
		HashMap<int, bool> replanned;
		for (KeyValue<Vector4i, Batch> &entry : _batches) {
			const int mesh_id = entry.key.z;
			const Ref<Terrain3DMeshAsset> ma = assets->get_mesh_asset(mesh_id);
			BatchPlan &plan = _batch_plans[mesh_id];
			if (ma.is_null()) {
				continue;
			}
			if (!replanned.has(mesh_id)) {
				replanned[mesh_id] = plan.changed || scales_changed;
				if (replanned[mesh_id]) {
					_plan_draws(plan, ma);
					plan.changed = false;
				}
			}
			if (replanned[mesh_id]) {
				_apply_plan(entry.value, plan, ma);
			}
		}
		_free_mesh_levels(true);
	}
	bool viewers_moved = viewers.size() != _bound_viewers.size();
	for (uint32_t i = 0; i < viewers.size() && !viewers_moved; i++) {
		viewers_moved = viewers[i].layers != _bound_viewers[i].layers || viewers[i].position.distance_to(_bound_viewers[i].position) >= BOUNDS_SLACK;
	}
	if (viewers_moved) {
		_bound_viewers = viewers;
	}

	TypedArray<RID> multimeshes;
	LocalVector<Terrain3DInstanceLods::GpuParams> all_params;
	for (KeyValue<Vector4i, Batch> &entry : _batches) {
		Batch &batch = entry.value;
		const BatchPlan &plan = _batch_plans[entry.key.z];
		if (viewers_moved || batch.needs_bounds) {
			const Ref<Terrain3DMeshAsset> ma = assets->get_mesh_asset(entry.key.z);
			if (ma.is_null()) {
				continue;
			}
			_update_bounds(batch, plan, _bound_viewers, ma); // The viewers there, or the slack could be used twice
		}
		Terrain3DInstanceLods::GpuParams params = {};
		const Vector3 mesh_center = batch.mesh_aabb.get_center();
		const Vector3 origin = batch.origin - reference;
		for (int i = 0; i < 3; i++) {
			params.origin[i] = float(origin[i]);
			params.mesh_center[i] = float(mesh_center[i]);
		}
		params.instance_count = batch.count;
		params.mesh_radius = float(batch.mesh_aabb.size.length() * 0.5f);
		for (uint32_t v = 0; v < viewers.size(); v++) {
			params.viewer_mask |= viewers[v].layers & plan.layers ? 1u << v : 0u;
		}

		for (BatchDraw &draw : batch.draws) {
			if (!draw.mmi.is_valid()) {
				continue;
			}
			const bool is_shadow = draw.shadows == SHADOWS_ONLY;
			const AABB aabb(draw.aabb.position + batch.origin, draw.aabb.size);
			const Vector3 half = aabb.size * 0.5f;
			const Vector3 center = aabb.position + half;
			bool culls = _frustum_culling && (!is_shadow || culls_shadows);
			for (const AABB &lamp : lamps) {
				culls = culls && !(is_shadow && lamp.intersects(aabb));
			}
			real_t nearest = INFINITY;
			real_t farthest = INFINITY;
			bool is_seen = false;
			for (uint32_t v = 0; v < viewers.size(); v++) {
				if (!(params.viewer_mask & (1u << v))) {
					continue;
				}
				const Vector3 offset = (viewers[v].position - center).abs();
				nearest = MIN(nearest, (offset - half).max(V3_ZERO).length());
				farthest = MIN(farthest, (offset + half).length());
				bool inside = true;
				for (const Plane &plane : viewers[v].planes[is_shadow ? 1 : 0]) {
					inside = inside && (!culls || plane.normal.dot(center) - plane.d <= half.dot(plane.normal.abs()));
				}
				is_seen = is_seen || inside;
			}
			const bool in_range = draw.bound > 0 && params.viewer_mask != 0 && farthest >= draw.range_begin && (draw.range_end <= 0.f || nearest < draw.range_end);
			const bool visible = in_range && (is_seen || !is_shadow);
			if (visible != draw.visible) {
				draw.visible = visible;
				RS->instance_set_visible(draw.mmi, visible);
			}
			draw.skipped = !is_seen;
			if (!visible || draw.skipped) {
				continue; // Godot also won't draw it
			}
			params.range_begin = float(draw.range_begin);
			params.range_end = float(draw.range_end);
			params.surface_count = draw.surface_count;
			params.capacity = draw.capacity;
			params.culling = culls ? (is_shadow ? 2 : 1) : 0;
			multimeshes.push_back(batch.source);
			multimeshes.push_back(draw.mm);
			all_params.push_back(params);
		}
	}
	if (all_params.is_empty()) {
		return;
	}
	PackedByteArray bytes;
	bytes.resize(all_params.size() * sizeof(Terrain3DInstanceLods::GpuParams));
	memcpy(bytes.ptrw(), all_params.ptr(), bytes.size());
	Terrain3DInstanceLods::dispatch(multimeshes, bytes, viewer_bytes);
}

void Terrain3DInstancer::_backup_region(const Ref<Terrain3DRegion> &p_region) {
	if (p_region.is_null()) {
		return;
	}
	if (_terrain && _terrain->get_editor() && _terrain->get_editor()->is_operating()) {
		_terrain->get_editor()->backup_region(p_region);
	} else {
		p_region->set_modified(true);
	}
}

RID Terrain3DInstancer::_create_multimesh(const int p_mesh_id, const int p_lod, const TypedArray<Transform3D> &p_xforms, const PackedColorArray &p_colors) {
	RID mm;
	IS_INIT(mm);
	if (p_xforms.size() == 0) {
		return mm;
	}
	Ref<Terrain3DMeshAsset> mesh_asset = _terrain->get_assets()->get_mesh_asset(p_mesh_id);
	if (mesh_asset.is_null()) {
		LOG(ERROR, "No mesh id ", p_mesh_id, " found");
		return mm;
	}
	Ref<Mesh> mesh = mesh_asset->get_mesh(p_lod);
	if (mesh.is_null()) {
		LOG(ERROR, "No LOD ", p_lod, " for mesh id ", p_mesh_id, " found. Max: ", mesh_asset->get_lod_count());
		return mm;
	}
	// Fill the whole buffer in one call (one command for the RenderingServer instead of two per instance),
	// and keep the count and AABB so they never have to be read back
	const int count = p_xforms.size();
	MMInfo info;
	info.count = count;
	info.mesh_aabb = mesh->get_aabb();
	const PackedFloat32Array buffer = _make_buffer(p_xforms, p_colors, info.mesh_aabb, info.aabb);
	mm = RS->multimesh_create();
	RS->multimesh_allocate_data(mm, count, RenderingServer::MULTIMESH_TRANSFORM_3D, true, false, false);
	RS->multimesh_set_mesh(mm, mesh->get_rid());
	RS->multimesh_set_buffer(mm, buffer);
	_mm_info[mm] = info;
	return mm;
}

// The mesh can change without recreating the MM (eg. a new mesh dropped on the asset), so update the cached AABB
void Terrain3DInstancer::_set_multimesh_mesh(const RID &p_mm, const Ref<Mesh> &p_mesh, const TypedArray<Transform3D> &p_xforms) {
	RS->multimesh_set_mesh(p_mm, p_mesh->get_rid());
	MMInfo *info = _mm_info.getptr(p_mm);
	const AABB mesh_aabb = p_mesh->get_aabb();
	if (info && info->mesh_aabb != mesh_aabb) {
		info->mesh_aabb = mesh_aabb;
		for (int i = 0; i < p_xforms.size(); i++) {
			const AABB xaabb = Transform3D(p_xforms[i]).xform(mesh_aabb);
			info->aabb = (i == 0) ? xaabb : info->aabb.merge(xaabb);
		}
	}
}

void Terrain3DInstancer::_free_multimesh(const RID &p_mm) {
	_mm_info.erase(p_mm);
	RS->free_rid(p_mm);
}

int Terrain3DInstancer::_get_mm_instance_count(const RID &p_mm) const {
	const MMInfo *info = _mm_info.getptr(p_mm);
	return info ? info->count : RS->multimesh_get_instance_count(p_mm);
}

AABB Terrain3DInstancer::_get_mm_aabb(const RID &p_mm) const {
	const MMInfo *info = _mm_info.getptr(p_mm);
	return info ? info->aabb : RS->multimesh_get_aabb(p_mm);
}

Vector2i Terrain3DInstancer::_get_cell(const Vector3 &p_global_position) const {
	IS_INIT(V2I_ZERO);
	Vector2i img_pos = _terrain->get_data()->world_to_pixelv(p_global_position);
	return img_pos / CELL_SIZE;
}

// Get appropriate terrain height. Could find terrain (excluding slope or holes) or optional collision
Array Terrain3DInstancer::_get_usable_height(const Vector3 &p_global_position, const Vector2 &p_slope_range, const bool p_on_collision, const real_t p_raycast_start) const {
	IS_DATA_INIT(Array());
	const Terrain3DData *data = _terrain->get_data();
	real_t height = data->get_surface_height(p_global_position);
	Dictionary raycast_result;
	bool raycast_hit = false;
	real_t raycast_height = -FLT_MAX;
	Vector3 raycast_normal = V3_UP;
	// Raycast physics if using on_collision
	if (p_on_collision) {
		Vector3 start_pos = Vector3(p_global_position.x, (std::isnan(height) ? 0.f : height) + p_raycast_start, p_global_position.z);
		raycast_result = _terrain->get_raycast_result(start_pos, Vector3(0.0f, -p_raycast_start - 1.0f, 0.0f), 0xFFFFFFFF, true);
		if (raycast_result.has("position")) {
			raycast_hit = true;
			raycast_height = ((Vector3)raycast_result["position"]).y;
			raycast_normal = raycast_result["normal"];
		}
	}
	// Hole, use collision if can or quit
	if (std::isnan(height)) {
		if (!raycast_hit) {
			return Array();
		}
		height = raycast_height;
	}
	// No hole, use collision if higher
	else if (raycast_hit && raycast_height > height) {
		height = raycast_height;
	}
	// No hole or collision, use height if in slope or quit
	if (!data->is_in_slope(p_global_position, p_slope_range, raycast_hit ? raycast_normal : V3_ZERO)) {
		return Array();
	}
	Array triple;
	triple.resize(3);
	triple[0] = height;
	triple[1] = raycast_hit;
	triple[2] = raycast_normal;
	return triple;
}

///////////////////////////
// Public Functions
///////////////////////////

Terrain3DInstancer::~Terrain3DInstancer() {
	destroy();
	_set_uses_gpu(false);
}

void Terrain3DInstancer::initialize(Terrain3D *p_terrain) {
	if (p_terrain) {
		_terrain = p_terrain;
	}
	IS_DATA_INIT_MESG("Terrain3D not initialized yet", VOID);
	LOG(INFO, "Initializing Instancer");
	update_mmis();
}

void Terrain3DInstancer::destroy() {
	IS_DATA_INIT(VOID);
	_queued_updates.clear();
	LOG(INFO, "Destroying all MMIs");
	int mesh_count = _terrain->get_assets()->get_mesh_count();
	for (int m = 0; m < mesh_count; m++) {
		_destroy_mmi_by_mesh(m);
	}
	LocalVector<Vector4i> keys; // Of regions or meshes that were removed
	for (const KeyValue<Vector4i, Batch> &entry : _batches) {
		keys.push_back(entry.key);
	}
	for (const Vector4i &key : keys) {
		_destroy_batch(key);
	}
	_mm_info.clear();
}

void Terrain3DInstancer::clear_by_mesh(const int p_mesh_id) {
	LOG(INFO, "Deleting Multimeshes in all regions with mesh_id: ", p_mesh_id);
	TypedArray<Vector2i> region_locations = _terrain->get_data()->get_region_locations();
	for (const Vector2i &region_loc : region_locations) {
		clear_by_location(region_loc, p_mesh_id);
	}
	Ref<Terrain3DMeshAsset> ma = _terrain->get_assets()->get_mesh_asset(p_mesh_id);
	ma.is_valid() ? ma->set_instance_count(0) : void(); // Reset count for this mesh
}

void Terrain3DInstancer::clear_by_location(const Vector2i &p_region_loc, const int p_mesh_id) {
	LOG(INFO, "Deleting Multimeshes w/ mesh_id: ", p_mesh_id, " in region: ", p_region_loc);
	Ref<Terrain3DRegion> region = _terrain->get_data()->get_region(p_region_loc);
	clear_by_region(region, p_mesh_id);
}

void Terrain3DInstancer::clear_by_region(const Ref<Terrain3DRegion> &p_region, const int p_mesh_id) {
	if (p_region.is_null()) {
		LOG(ERROR, "Region is null");
		return;
	}
	Vector2i region_loc = p_region->get_location();
	LOG(INFO, "Deleting Multimeshes w/ mesh_id: ", p_mesh_id, " in region: ", region_loc);
	Dictionary mesh_inst_dict = p_region->get_instances();
	if (mesh_inst_dict.has(p_mesh_id)) {
		_backup_region(p_region);
		mesh_inst_dict.erase(p_mesh_id);
	}
	_destroy_mmi_by_location(region_loc, p_mesh_id);
}

void Terrain3DInstancer::set_mode(const InstancerMode p_mode) {
	LOG(INFO, "Setting instancer mode: ", p_mode);
	if (p_mode != _mode) {
		destroy(); // While it's known how they were made
		_mode = p_mode;
		const bool wants_gpu = _mode == PER_INSTANCE_LODS;
		if (wants_gpu && !Terrain3DInstanceLods::is_supported()) {
			LOG(WARN, "Per-instance LODs need the Forward+ or Mobile renderer. Picking LODs per cell instead");
		}
		_set_uses_gpu(wants_gpu && Terrain3DInstanceLods::is_supported());
		switch (_mode) {
			case NORMAL:
			case PER_INSTANCE_LODS:
				update_mmis(-1, V2I_MAX, true);
				break;
			//case PLACEHOLDER:
			//	break;
			default:
				destroy();
				break;
		}
	}
}

void Terrain3DInstancer::set_frustum_culling(const bool p_enabled) {
	SET_IF_DIFF(_frustum_culling, p_enabled);
	LOG(INFO, "Setting frustum culling: ", p_enabled);
	update_mmis();
}

void Terrain3DInstancer::set_batch_cells(const int p_cells) {
	SET_IF_DIFF(_batch_cells, CLAMP(p_cells, 1, 64));
	LOG(INFO, "Setting batch cells: ", _batch_cells);
	update_mmis(-1, V2I_MAX, true);
}

TypedArray<Dictionary> Terrain3DInstancer::read_batch(const Vector2i &p_region_loc, const int p_mesh_id) const {
	TypedArray<Dictionary> result;
	for (const KeyValue<Vector4i, Batch> &entry : _batches) {
		if (entry.key.x != p_region_loc.x || entry.key.y != p_region_loc.y || entry.key.z != p_mesh_id) {
			continue;
		}
		for (const BatchDraw &draw : entry.value.draws) {
			Dictionary d;
			d["lod"] = draw.lod;
			d["shadows"] = draw.shadows;
			const bool is_drawn = draw.mmi.is_valid() && draw.visible && !draw.skipped;
			d["level"] = draw.level;
			d["fade_step"] = draw.fade_step;
			d["transparency"] = draw.transparency;
			d["range"] = Vector2(draw.range_begin, draw.range_end);
			d["capacity"] = draw.capacity;
			d["visible"] = is_drawn;
			d["buffer"] = is_drawn ? Terrain3DInstanceLods::read_drawn(draw.mm) : PackedFloat32Array();
			result.push_back(d);
		}
	}
	return result;
}

void Terrain3DInstancer::add_instances(const Vector3 &p_global_position, const Dictionary &p_params) {
	IS_DATA_INIT_MESG("Instancer isn't initialized.", VOID);
	if (!p_params.has("mesh_asset_ids")) {
		LOG(ERROR, "We need an array of mesh_asset_ids");
		return;
	}

	real_t brush_size = CLAMP(real_t(p_params.get("size", 10.f)), 0.1f, 4096.f); // Meters
	real_t radius = brush_size * .5f;
	real_t strength = CLAMP(real_t(p_params.get("strength", .1f)), .01f, 100.f); // (premul) 1-10k%

	Array mesh_ids = p_params.get("mesh_asset_ids", Array());

	for (const int mesh_id : mesh_ids) {
		if (mesh_id < 0 || mesh_id >= _terrain->get_assets()->get_mesh_count()) {
			LOG(ERROR, "Mesh ID out of range: ", mesh_id, ", valid: 0 to ", _terrain->get_assets()->get_mesh_count() - 1);
			return;
		}

		real_t fixed_scale = CLAMP(real_t(p_params.get("fixed_scale", 100.f)) * .01f, .01f, 100.f); // 1-10k%
		real_t random_scale = CLAMP(real_t(p_params.get("random_scale", 0.f)) * .01f, 0.f, 10.f); // +/- 1000%
		Ref<Terrain3DMeshAsset> mesh_asset = _terrain->get_assets()->get_mesh_asset(mesh_id);
		real_t density = CLAMP(.1f * brush_size * strength * mesh_asset->get_density() /
						MAX(0.01f, fixed_scale + .5f * random_scale),
				.001f, 1000.f);
		// Density based on strength, mesh AABB and input scale determines how many to place, even fractional
		uint32_t count = _update_density_count(mesh_id, density);
		if (count <= 0) {
			continue;
		}
		LOG(EXTREME, "Adding ", count, " instances at ", p_global_position);

		real_t fixed_spin = CLAMP(real_t(p_params.get("fixed_spin", 0.f)), .0f, 360.f); // degrees
		real_t random_spin = CLAMP(real_t(p_params.get("random_spin", 360.f)), 0.f, 360.f); // degrees
		real_t fixed_tilt = CLAMP(real_t(p_params.get("fixed_tilt", 0.f)), -180.f, 180.f); // degrees
		real_t random_tilt = CLAMP(real_t(p_params.get("random_tilt", 10.f)), 0.f, 180.f); // degrees
		bool align_to_normal = bool(p_params.get("align_to_normal", false));

		real_t height_offset = CLAMP(real_t(p_params.get("height_offset", 0.f)), -100.0f, 100.f); // meters
		real_t random_height = CLAMP(real_t(p_params.get("random_height", 0.f)), 0.f, 100.f); // meters

		Color vertex_color = Color(p_params.get("vertex_color", COLOR_WHITE));
		real_t random_hue = CLAMP(real_t(p_params.get("random_hue", 0.f)) / 360.f, 0.f, 1.f); // degrees -> 0-1
		real_t random_darken = CLAMP(real_t(p_params.get("random_darken", 0.f)) * .01f, 0.f, 1.f); // 0-100%

		Vector2 slope_range = p_params.get("slope", Vector2(0.f, 90.f)); // 0-90 degrees
		slope_range.x = CLAMP(slope_range.x, 0.f, 90.f);
		slope_range.y = CLAMP(slope_range.y, 0.f, 90.f);
		bool on_collision = bool(p_params.get("on_collision", false));
		real_t raycast_height = p_params.get("raycast_height", 10.f);
		Terrain3DData *data = _terrain->get_data();

		TypedArray<Transform3D> xforms;
		PackedColorArray colors;
		for (int i = 0; i < count; i++) {
			Transform3D t;

			// Get random XZ position and height in a circle
			real_t r_radius = radius * sqrt(UtilityFunctions::randf());
			real_t r_theta = UtilityFunctions::randf() * Math::TAU;
			Vector3 rand_vec = Vector3(r_radius * cos(r_theta), 0.f, r_radius * sin(r_theta));
			Vector3 position = p_global_position + rand_vec;

			// Get height
			Array height_data = _get_usable_height(position, slope_range, on_collision, raycast_height);
			if (height_data.size() != 3) {
				continue;
			}
			position.y = height_data[0];
			bool raycast_hit = height_data[1];

			// Orientation
			Vector3 normal = V3_UP;
			if (align_to_normal) {
				// Use either collision normal or terrain normal
				normal = raycast_hit ? (Vector3)height_data[2] : data->get_normal(position);
				if (!normal.is_finite()) {
					normal = V3_UP;
				} else {
					normal = normal.normalized();
					Vector3 z_axis = Vector3(0.f, 0.f, 1.f);
					Vector3 x_axis = -z_axis.cross(normal);
					if (x_axis.length_squared() > 0.001f) {
						t.basis = Basis(x_axis, normal, z_axis).orthonormalized();
					}
				}
			}
			real_t spin = (fixed_spin + random_spin * UtilityFunctions::randf()) * Math::PI / 180.f;
			if (std::abs(spin) > 0.001f) {
				t.basis = t.basis.rotated(normal, spin);
			}
			real_t tilt = (fixed_tilt + random_tilt * (2.f * UtilityFunctions::randf() - 1.f)) * Math::PI / 180.f;
			if (std::abs(tilt) > 0.001f) {
				t.basis = t.basis.rotated(t.basis.get_column(0), tilt); // Rotate pitch, X-axis
			}

			// Scale
			real_t t_scale = CLAMP(fixed_scale + random_scale * (2.f * UtilityFunctions::randf() - 1.f), 0.01f, 10.f);
			t = t.scaled(Vector3(t_scale, t_scale, t_scale));

			// Position. mesh_asset height offset added in add_transforms
			real_t offset = height_offset + random_height * (2.f * UtilityFunctions::randf() - 1.f);
			position += t.basis.get_column(1) * offset; // Offset along UP axis
			t = t.translated(position);

			// Color
			Color col = vertex_color;
			col.set_v(CLAMP(col.get_v() - random_darken * UtilityFunctions::randf(), 0.f, 1.f));
			col.set_h(fmod(col.get_h() + random_hue * (2.f * UtilityFunctions::randf() - 1.f), 1.f));

			xforms.push_back(t);
			colors.push_back(col);
		}

		// Append multimesh
		if (xforms.size() > 0) {
			add_transforms(mesh_id, xforms, colors);
		}
	}
}

void Terrain3DInstancer::remove_instances(const Vector3 &p_global_position, const Dictionary &p_params) {
	IS_DATA_INIT_MESG("Instancer isn't initialized.", VOID);
	if (!p_params.has("mesh_asset_ids")) {
		LOG(ERROR, "We need an array of mesh_asset_ids");
		return;
	}
	Array mesh_ids = p_params.get("mesh_asset_ids", Array());
	int mesh_count = _terrain->get_assets()->get_mesh_count();

	bool modifier_shift = p_params.get("modifier_shift", false);
	if (modifier_shift) {
		Array all_mesh_ids;
		for (int i = 0; i < mesh_count; i++) {
			all_mesh_ids.push_back(i);
		}
		mesh_ids = all_mesh_ids;
	}

	if (mesh_ids.is_empty()) {
		LOG(ERROR, "We need an array of mesh_asset_ids");
		return;
	}

	for (const int mesh_id : mesh_ids) {
		if (mesh_id < 0 || mesh_id >= mesh_count) {
			LOG(ERROR, "Mesh ID out of range: ", mesh_id, ", valid: 0 to ", mesh_count - 1);
			return;
		}
	}

	Terrain3DData *data = _terrain->get_data();
	int region_size = _terrain->get_region_size();
	real_t vertex_spacing = _terrain->get_vertex_spacing();
	real_t brush_size = CLAMP(real_t(p_params.get("size", 10.f)), .5f, 4096.f); // Meters
	real_t half_brush_size = brush_size * 0.5f + 1.f; // 1m margin
	real_t radius = brush_size * .5f;
	real_t strength = CLAMP(real_t(p_params.get("strength", .1f)), .01f, 100.f); // (premul) 1-10k%
	Vector2 slope_range = p_params.get("slope", Vector2(0.f, 90.f)); // 0-90 degrees
	slope_range.x = CLAMP(slope_range.x, 0.f, 90.f);
	slope_range.y = CLAMP(slope_range.y, 0.f, 90.f);
	bool on_collision = bool(p_params.get("on_collision", false));
	real_t raycast_height = p_params.get("raycast_height", 10.f);

	// Build list of potential regions to search, rather than searching the entire terrain, calculate possible regions covered
	// and check if they are valid; if so add that location to the dictionary keys.
	Dictionary r_locs;
	// Calculate step distance to ensure every region is checked inside the bounds of brush size.
	real_t step = brush_size / ceil(brush_size / real_t(region_size) / vertex_spacing);
	for (real_t x = p_global_position.x - half_brush_size; x <= p_global_position.x + half_brush_size; x += step) {
		for (real_t z = p_global_position.z - half_brush_size; z <= p_global_position.z + half_brush_size; z += step) {
			Vector2i region_loc = data->get_region_location(Vector3(x, 0.f, z));
			if (data->has_region(region_loc)) {
				r_locs[region_loc] = 1;
			}
		}
	}

	Array region_queue = r_locs.keys();
	if (region_queue.size() == 0) {
		return;
	}

	for (const Vector2i &region_loc : region_queue) {
		Ref<Terrain3DRegion> region = data->get_region(region_loc);
		if (region.is_null()) {
			LOG(WARN, "Errant null region found at: ", region_loc);
			continue;
		}

		Dictionary mesh_inst_dict = region->get_instances();
		Array mesh_types = mesh_inst_dict.keys();
		if (mesh_types.size() == 0) {
			continue;
		}
		Vector3 global_local_offset = Vector3(region_loc.x * region_size * vertex_spacing, 0.f, region_loc.y * region_size * vertex_spacing);
		Vector2 localised_ring_center = Vector2(p_global_position.x - global_local_offset.x, p_global_position.z - global_local_offset.z);

		for (const int mesh_id : mesh_ids) {
			// Ensure this region has this mesh
			if (!mesh_inst_dict.has(mesh_id)) {
				continue;
			}
			Dictionary cell_inst_dict = mesh_inst_dict[mesh_id];
			Array cell_locations = cell_inst_dict.keys();
			// This shouldnt be empty
			if (cell_locations.size() == 0) {
				LOG(WARN, "Region at: ", region_loc, " has instance dictionary for mesh id: ", mesh_id, " but has no cells.")
				continue;
			}
			// Check potential cells rather than searching the entire region, whilst marginally
			// slower if there are very few cells for the given mesh present. It is significantly
			// faster when a large number of cells are present.
			Dictionary c_locs;
			// Calculate step distance to ensure every cell is checked inside the bounds of brush size.
			real_t cell_step = brush_size / ceil(brush_size / real_t(CELL_SIZE) / vertex_spacing);
			for (real_t x = p_global_position.x - half_brush_size; x <= p_global_position.x + half_brush_size; x += cell_step) {
				for (real_t z = p_global_position.z - half_brush_size; z <= p_global_position.z + half_brush_size; z += cell_step) {
					Vector3 cell_pos = Vector3(x, 0.f, z) - global_local_offset;
					// Manually calculate cell pos without modulus, locations not in the current region will not be found.
					Vector2i cell_loc;
					cell_loc.x = UtilityFunctions::floori(cell_pos.x / vertex_spacing) / CELL_SIZE;
					cell_loc.y = UtilityFunctions::floori(cell_pos.z / vertex_spacing) / CELL_SIZE;
					if (cell_locations.has(cell_loc)) {
						c_locs[cell_loc] = 1;
					}
				}
			}
			Array cell_queue = c_locs.keys();
			if (cell_queue.size() == 0) {
				continue;
			}
			Ref<Terrain3DMeshAsset> mesh_asset = _terrain->get_assets()->get_mesh_asset(mesh_id);
			real_t mesh_height_offset = mesh_asset->get_height_offset();
			for (int c = 0; c < cell_queue.size(); c++) {
				Vector2i cell = cell_queue[c];
				Array triple = cell_inst_dict[cell];
				TypedArray<Transform3D> xforms = triple[0];
				PackedColorArray colors = triple[1];
				TypedArray<Transform3D> updated_xforms;
				PackedColorArray updated_colors;
				// Remove transforms if inside ring radius
				for (int i = 0; i < xforms.size(); i++) {
					Transform3D t = xforms[i];
					// Use localised ring center
					real_t radial_distance = localised_ring_center.distance_to(Vector2(t.origin.x, t.origin.z));
					Vector3 height_offset = t.basis.get_column(1) * mesh_height_offset;
					if (radial_distance >= radius || UtilityFunctions::randf() >= CLAMP(0.175f * strength, 0.005f, 10.f)) {
						updated_xforms.push_back(t);
						updated_colors.push_back(colors[i]);
						continue;
					}
					Vector3 global_pos = t.origin + global_local_offset - t.basis.get_column(1) * mesh_height_offset;
					Array height_data = _get_usable_height(global_pos, slope_range, on_collision, raycast_height);
					if (height_data.size() != 3) {
						updated_xforms.push_back(t);
						updated_colors.push_back(colors[i]);
						continue;
					}
					_backup_region(region);
				}
				if (updated_xforms.size() > 0) {
					triple[0] = updated_xforms;
					triple[1] = updated_colors;
					triple[2] = true;
					cell_inst_dict[cell] = triple;
				} else {
					cell_inst_dict.erase(cell);
					_destroy_mmi_by_cell(region_loc, mesh_id, cell);
				}
			}
			if (cell_inst_dict.is_empty()) {
				mesh_inst_dict.erase(mesh_id);
			}
			update_mmis(mesh_id, region_loc);
		}
	}
}

void Terrain3DInstancer::add_multimesh(const int p_mesh_id, const Ref<MultiMesh> &p_multimesh, const Transform3D &p_xform, const bool p_update) {
	LOG(INFO, "Extracting ", p_multimesh->get_instance_count(), " transforms from multimesh");
	TypedArray<Transform3D> xforms;
	PackedColorArray colors;
	for (int i = 0; i < p_multimesh->get_instance_count(); i++) {
		xforms.push_back(p_xform * p_multimesh->get_instance_transform(i));
		Color c = COLOR_WHITE;
		if (p_multimesh->is_using_colors()) {
			c = p_multimesh->get_instance_color(i);
		}
		colors.push_back(c);
	}
	add_transforms(p_mesh_id, xforms, colors, p_update);
}

// Expects transforms in global space
void Terrain3DInstancer::add_transforms(const int p_mesh_id, const TypedArray<Transform3D> &p_xforms, const PackedColorArray &p_colors, const bool p_update) {
	IS_DATA_INIT_MESG("Instancer isn't initialized.", VOID);
	if (p_xforms.size() == 0) {
		return;
	}
	if (p_mesh_id < 0 || p_mesh_id >= _terrain->get_assets()->get_mesh_count()) {
		LOG(ERROR, "Mesh ID out of range: ", p_mesh_id, ", valid: 0 to ", _terrain->get_assets()->get_mesh_count() - 1);
		return;
	}

	Dictionary xforms_dict;
	Dictionary colors_dict;
	Ref<Terrain3DMeshAsset> mesh_asset = _terrain->get_assets()->get_mesh_asset(p_mesh_id);
	real_t height_offset = mesh_asset->get_height_offset();

	// Separate incoming transforms/colors by region Dict{ region_loc => Array() }
	LOG(INFO, "Separating ", p_xforms.size(), " transforms and ", p_colors.size(), " colors into regions");
	for (int i = 0; i < p_xforms.size(); i++) {
		// Get adjusted xform/color
		Transform3D trns = p_xforms[i];
		trns.origin += trns.basis.get_column(1) * height_offset; // Offset along UP axis
		Color col = COLOR_WHITE;
		if (p_colors.size() > i) {
			col = p_colors[i];
		}

		// Store by region offset
		Vector2i region_loc = _terrain->get_data()->get_region_location(trns.origin);
		if (!xforms_dict.has(region_loc)) {
			xforms_dict[region_loc] = TypedArray<Transform3D>();
			colors_dict[region_loc] = PackedColorArray();
		}
		TypedArray<Transform3D> xforms = xforms_dict[region_loc];
		PackedColorArray colors = colors_dict[region_loc];
		xforms.push_back(trns);
		colors.push_back(col);
		colors_dict[region_loc] = colors; // Note similar bug as godot-cpp#1149 needs this for PCA
	}

	// Merge incoming transforms with existing transforms
	Array region_locations = xforms_dict.keys();
	for (const Vector2i &region_loc : region_locations) {
		TypedArray<Transform3D> xforms = xforms_dict[region_loc];
		PackedColorArray colors = colors_dict[region_loc];
		//LOG(MESG, "Appending ", xforms.size(), " xforms, ", colors, " colors to region location: ", region_loc);
		append_location(region_loc, p_mesh_id, xforms, colors, p_update);
	}
}

// Appends new global transforms to existing cells, offsetting transforms to region space, scaled by vertex spacing
void Terrain3DInstancer::append_location(const Vector2i &p_region_loc, const int p_mesh_id,
		const TypedArray<Transform3D> &p_xforms, const PackedColorArray &p_colors, const bool p_update) {
	IS_DATA_INIT(VOID);
	Ref<Terrain3DRegion> region = _terrain->get_data()->get_region(p_region_loc);
	if (region.is_null()) {
		return;
	}
	int region_size = region->get_region_size();
	real_t vertex_spacing = _terrain->get_vertex_spacing();
	Vector2 global_local_offset = Vector2(p_region_loc.x * region_size * vertex_spacing, p_region_loc.y * region_size * vertex_spacing);
	TypedArray<Transform3D> localised_xforms;
	for (Transform3D t : p_xforms) {
		// Localise the transform to "region space"
		t.origin.x -= global_local_offset.x;
		t.origin.z -= global_local_offset.y;
		localised_xforms.push_back(t);
	}
	append_region(region, p_mesh_id, localised_xforms, p_colors, p_update);
}

// append_region requires all transforms are in region space, 0 - region_size * vertex_spacing
void Terrain3DInstancer::append_region(const Ref<Terrain3DRegion> &p_region, const int p_mesh_id,
		const TypedArray<Transform3D> &p_xforms, const PackedColorArray &p_colors, const bool p_update) {
	if (p_region.is_null()) {
		LOG(ERROR, "Null region provided. Doing nothing.");
		return;
	}
	if (p_xforms.size() == 0) {
		LOG(ERROR, "No transforms to add. Doing nothing.");
		return;
	}

	_backup_region(p_region);

	Dictionary cell_locations = p_region->get_instances()[p_mesh_id];

	for (int i = 0; i < p_xforms.size(); i++) {
		Transform3D xform = p_xforms[i];
		Color col = p_colors[i];
		Vector2i cell = _get_cell(xform.origin);

		// Get current instance arrays or create if none
		Array triple = cell_locations[cell];
		bool modified = true;
		if (triple.size() != 3) {
			LOG(DEBUG, "No data at ", p_region->get_location(), ":", cell, ". Creating triple");
			triple.resize(3);
			triple[0] = TypedArray<Transform3D>();
			triple[1] = PackedColorArray();
			triple[2] = modified;
		}
		TypedArray<Transform3D> xforms = triple[0];
		PackedColorArray colors = triple[1];
		xforms.push_back(xform);
		colors.push_back(col);

		// Must write back since there are copy constructors somewhere
		// see godot-cpp#1149
		triple[0] = xforms;
		triple[1] = colors;
		triple[2] = modified;
		cell_locations[cell] = triple;
	}

	// Write back dictionary. See above comments
	p_region->get_instances()[p_mesh_id] = cell_locations;
	if (p_update) {
		update_mmis(p_mesh_id, p_region->get_location());
	}
}

// Review all transforms in one area and adjust their transforms w/ the current height
void Terrain3DInstancer::update_transforms(const AABB &p_aabb) {
	IS_DATA_INIT_MESG("Instancer isn't initialized.", VOID);
	Rect2 rect = aabb2rect(p_aabb);
	LOG(EXTREME, "Updating transforms within ", rect);
	Vector2 global_position = rect.get_center();
	Vector2 size = rect.get_size();
	Vector2 half_size = size * 0.5f + V2(1.f); // 1m margin
	if (size.is_zero_approx()) {
		return;
	}

	Terrain3DData *data = _terrain->get_data();
	Dictionary params = _terrain->get_editor() ? _terrain->get_editor()->get_brush_data() : Dictionary();
	bool on_collision = params.get("on_collision", false);
	real_t raycast_height = params.get("raycast_height", 10.f);
	int region_size = _terrain->get_region_size();
	real_t vertex_spacing = _terrain->get_vertex_spacing();

	// Build list of valid regions within AABB; add the locations as dictionary keys.
	Dictionary r_locs;
	// Calculate step distance to ensure every region is checked inside the bounds of AABB size.
	Vector2 step = Vector2(size.x / ceil(size.x / real_t(region_size) / vertex_spacing), size.y / ceil(size.y / real_t(region_size) / vertex_spacing));
	for (real_t x = global_position.x - half_size.x; x <= global_position.x + half_size.x; x += step.x) {
		for (real_t z = global_position.y - half_size.y; z <= global_position.y + half_size.y; z += step.y) {
			Vector2i region_loc = data->get_region_location(Vector3(x, 0.f, z));
			if (data->has_region(region_loc)) {
				r_locs[region_loc] = 0;
			}
		}
	}

	Array region_queue = r_locs.keys();
	if (region_queue.size() == 0) {
		return;
	}

	for (const Vector2i &region_loc : region_queue) {
		Ref<Terrain3DRegion> region = data->get_region(region_loc);
		_backup_region(region);

		Dictionary mesh_inst_dict = region->get_instances();
		Array mesh_types = mesh_inst_dict.keys();
		if (mesh_types.size() == 0) {
			continue;
		}
		Vector3 global_local_offset = Vector3(region_loc.x * region_size * vertex_spacing, 0.f, region_loc.y * region_size * vertex_spacing);

		// For each mesh type in this region
		for (const int &region_mesh_id : mesh_types) {
			// Check potential cells rather than searching the entire region, whilst marginally
			// slower if there are very few cells for the given mesh present it is significantly
			// faster when a very large number of cells are present.
			Dictionary cell_inst_dict = mesh_inst_dict[region_mesh_id];
			Array cell_locations = cell_inst_dict.keys();
			if (cell_locations.size() == 0) {
				continue;
			}
			Dictionary c_locs;
			// Calculate step distance to ensure every cell is checked inside the bounds of brush size.
			Vector2 cell_step = Vector2(size.x / ceil(size.x / real_t(CELL_SIZE) / vertex_spacing), size.y / ceil(size.y / real_t(CELL_SIZE) / vertex_spacing));
			for (real_t x = global_position.x - half_size.x; x <= global_position.x + half_size.x; x += cell_step.x) {
				for (real_t z = global_position.y - half_size.y; z <= global_position.y + half_size.y; z += cell_step.y) {
					Vector3 cell_pos = Vector3(x, 0.f, z) - global_local_offset;
					// Manually calculate cell pos without modulus, locations not in the current region will not be found.
					Vector2i cell_loc;
					cell_loc.x = UtilityFunctions::floori(cell_pos.x / vertex_spacing) / CELL_SIZE;
					cell_loc.y = UtilityFunctions::floori(cell_pos.z / vertex_spacing) / CELL_SIZE;
					if (cell_locations.has(cell_loc)) {
						c_locs[cell_loc] = 0;
					}
				}
			}
			Array cell_queue = c_locs.keys();
			if (cell_queue.size() == 0) {
				continue;
			}
			Ref<Terrain3DMeshAsset> mesh_asset = _terrain->get_assets()->get_mesh_asset(region_mesh_id);
			real_t mesh_height_offset = mesh_asset->get_height_offset();
			for (const Vector2i &cell : cell_queue) {
				Array triple = cell_inst_dict[cell];
				TypedArray<Transform3D> xforms = triple[0];
				PackedColorArray colors = triple[1];
				TypedArray<Transform3D> updated_xforms;
				PackedColorArray updated_colors;
				for (int i = 0; i < xforms.size(); i++) {
					Transform3D t = xforms[i];
					Vector3 global_origin(t.origin + global_local_offset);
					if (rect.has_point(Vector2(global_origin.x, global_origin.z))) {
						Vector3 height_offset = t.basis.get_column(1) * mesh_height_offset;
						t.origin -= height_offset;
						Array height_data = _get_usable_height(global_origin, Vector2(0.f, 90.f), on_collision, raycast_height);
						if (height_data.size() != 3) {
							continue;
						}
						t.origin.y = height_data[0];
						t.origin += height_offset;
					}
					updated_xforms.push_back(t);
					updated_colors.push_back(colors[i]);
				}
				if (updated_xforms.size() > 0) {
					triple[0] = updated_xforms;
					triple[1] = updated_colors;
					triple[2] = true;
					cell_inst_dict[cell] = triple;
				} else {
					// Removed if a hole erased everything
					cell_inst_dict.erase(cell);
					_destroy_mmi_by_cell(region_loc, region_mesh_id, cell);
				}
				if (cell_inst_dict.is_empty()) {
					mesh_inst_dict.erase(region_mesh_id);
				}
			}
			update_mmis(region_mesh_id, region_loc);
		}
	}
}

int Terrain3DInstancer::get_closest_mesh_id(const Vector3 &p_global_position) const {
	LOG(INFO, "Finding mesh asset ID closest to specified position ", p_global_position);
	Vector2i region_loc = _terrain->get_data()->get_region_location(p_global_position);
	const Terrain3DRegion *region = _terrain->get_data()->get_region_ptr(region_loc);
	if (!region) {
		LOG(WARN, "No region found at position: ", p_global_position);
		return -1; // No region found
	}
	int region_size = region->get_region_size();
	Vector3 region_global_pos = v2iv3(region_loc) * real_t(region_size) * _terrain->get_vertex_spacing();
	Vector2i cell = _get_cell(p_global_position);
	Dictionary mesh_inst_dict = region->get_instances();
	if (mesh_inst_dict.is_empty()) {
		return -1; // No meshes found
	}
	if (mesh_inst_dict.size() == 1) {
		// Only one mesh type in this region, return it
		return mesh_inst_dict.keys()[0];
	}
	//Iterate through all mesh types looking for meshes in cell to find the closest transform
	int closest_id = -1;
	real_t closest_distance = FLT_MAX;
	Array mesh_instance_keys = mesh_inst_dict.keys();
	for (const int &mesh_id : mesh_instance_keys) {
		Dictionary cell_inst_dict = mesh_inst_dict[mesh_id];
		if (!cell_inst_dict.has(cell)) {
			continue; // No instances in this cell
		}
		Array triple = cell_inst_dict[cell];
		if (triple.size() != 3) {
			continue; // Invalid triple, skip
		}
		TypedArray<Transform3D> xforms = triple[0];
		if (xforms.is_empty()) {
			continue; // No transforms in this cell
		}
		for (const Transform3D &instance_transform : xforms) {
			Vector3 instance_origin = instance_transform.origin + region_global_pos; // Convert to global position
			real_t distance = instance_origin.distance_squared_to(p_global_position);
			if (distance < closest_distance) {
				closest_distance = distance;
				closest_id = mesh_id;
			}
		}
	}
	LOG(DEBUG, "Found closest Mesh Asset ID: ", closest_id, " at: ", closest_distance);
	return closest_id;
}

// Transfer foliage data from one region to another
// p_src_rect is the vertex/pixel offset into the region data, NOT a global position
// Need to update_mmis() after
void Terrain3DInstancer::copy_paste_dfr(const Terrain3DRegion *p_src_region, const Rect2i &p_src_rect, const Terrain3DRegion *p_dst_region) {
	if (!p_src_region || !p_dst_region) {
		LOG(ERROR, "Source (", p_src_region, ") or destination (", p_dst_region, ") regions are null");
		return;
	}
	LOG(INFO, "Copying foliage data from src ", p_src_region->get_location(), " to dest ", p_dst_region->get_location());

	real_t vertex_spacing = _terrain->get_vertex_spacing();
	// Offset to dst from src
	Vector2i src_region_loc = p_src_region->get_location();
	int src_region_size = p_src_region->get_region_size();
	Vector2i src_offset = Vector2i(src_region_loc.x * src_region_size, src_region_loc.y * src_region_size);
	Vector2i dst_region_loc = p_dst_region->get_location();
	int dst_region_size = p_dst_region->get_region_size();
	Vector2i dst_offset = src_offset - Vector2i(dst_region_loc.x * dst_region_size, dst_region_loc.y * dst_region_size);
	Vector3 dst_translate = Vector3(dst_offset.x, 0.f, dst_offset.y) * vertex_spacing;

	// Get all Cell locations in rect, which is already in region space.
	Vector2i cell_start = p_src_rect.get_position() / CELL_SIZE;
	Vector2i steps = p_src_rect.get_size() / CELL_SIZE;
	Dictionary cells_to_copy;
	for (int x = cell_start.x; x < cell_start.x + steps.x; x++) {
		for (int y = cell_start.y; y < cell_start.y + steps.y; y++) {
			cells_to_copy[Vector2i(x, y)] = 0;
		}
	}

	// For each mesh, for each cell, if in rect, convert xforms to target region space, append to target region.
	Dictionary mesh_inst_dict = p_src_region->get_instances();
	Array mesh_types = mesh_inst_dict.keys();
	for (const int &mesh_id : mesh_types) {
		TypedArray<Transform3D> xforms;
		PackedColorArray colors;
		Dictionary cell_inst_dict = p_src_region->get_instances()[mesh_id];
		Array cell_locs = cell_inst_dict.keys();
		for (const Vector2i &cell : cell_locs) {
			if (cells_to_copy.has(cell)) {
				Array triple = cell_inst_dict[cell];
				TypedArray<Transform3D> cell_xforms = triple[0];
				PackedColorArray cell_colors = triple[1];
				for (int i = 0; i < cell_xforms.size(); i++) {
					Transform3D t = cell_xforms[i];
					t.origin += dst_translate;
					xforms.push_back(t);
					colors.push_back(cell_colors[i]);
				}
			}
		}
		if (xforms.size() == 0) {
			continue;
		}
		append_region(Ref<Terrain3DRegion>(p_dst_region), mesh_id, xforms, colors, false);
	}
}

// Changes the ID of a mesh, without changing the mesh on the ground
// Called when the mesh asset id has changed. Updates Multimeshes and MMIs dictionary keys
void Terrain3DInstancer::swap_ids(const int p_src_id, const int p_dst_id) {
	IS_DATA_INIT_MESG("Instancer isn't initialized.", VOID);
	Ref<Terrain3DAssets> assets = _terrain->get_assets();
	int mesh_count = assets->get_mesh_count();
	LOG(INFO, "Swapping IDs of multimeshes: ", p_src_id, " and ", p_dst_id);
	if (p_src_id >= 0 && p_src_id < mesh_count && p_dst_id >= 0 && p_dst_id < mesh_count) {
		TypedArray<Vector2i> region_locations = _terrain->get_data()->get_region_locations();
		for (const Vector2i &region_loc : region_locations) {
			Ref<Terrain3DRegion> region = _terrain->get_data()->get_region(region_loc);
			if (region.is_null()) {
				LOG(WARN, "No region found at: ", region_loc);
				continue;
			}

			// mesh_inst_dict could have src, src+dst, dst or nothing. All 4 must be considered
			Dictionary mesh_inst_dict = region->get_instances();
			Dictionary cells_inst_dict_src;
			Dictionary cells_inst_dict_dst;
			// Extract src dict
			if (mesh_inst_dict.has(p_src_id)) {
				_backup_region(region);
				cells_inst_dict_src = mesh_inst_dict[p_src_id];
				mesh_inst_dict.erase(p_src_id);
			}
			// Extract dest dict
			if (mesh_inst_dict.has(p_dst_id)) {
				_backup_region(region);
				cells_inst_dict_dst = mesh_inst_dict[p_dst_id];
				mesh_inst_dict.erase(p_dst_id);
			}
			// If src exists, insert into dst slot
			if (!cells_inst_dict_src.is_empty()) {
				_backup_region(region);
				mesh_inst_dict[p_dst_id] = cells_inst_dict_src;
			}
			// If dst exists, insert into src slot
			if (!cells_inst_dict_dst.is_empty()) {
				_backup_region(region);
				mesh_inst_dict[p_src_id] = cells_inst_dict_dst;
			}
			LOG(DEBUG, "Swapped mesh_ids for region: ", region_loc);
		}
		update_mmis(-1, V2I_MAX, true);
	}
}

// Defaults to update all regions, all meshes
// If rebuild is true, will destroy all MMIs, then build everything
// If region_loc == V2I_MAX, will do all regions for meshes specified
// If mesh_id < 0, will do all meshes in the specified region
// You safely can call multiple times per frame, and select any combo of options without fillling up the queue.
void Terrain3DInstancer::update_mmis(const int p_mesh_id, const Vector2i &p_region_loc, const bool p_rebuild) {
	if (_mode == DISABLED) {
		LOG(INFO, "Instancer is disabled");
		return;
	}
	LOG(INFO, "Queueing MMI update for mesh id: ", p_mesh_id < 0 ? "all" : String::num_int64(p_mesh_id),
			", region: ", p_region_loc == V2I_MAX ? "all" : String(p_region_loc),
			p_rebuild ? ", destroying first" : "");
	// Set to destroy and rebuild everything
	if (p_rebuild) {
		_queued_updates.clear();
		_queued_updates.insert(Pair<Vector2i, int>(V2I_MAX, -2));
		if (!RS->is_connected("frame_pre_draw", callable_mp(this, &Terrain3DInstancer::_process_updates))) {
			LOG(DEBUG, "Connecting to RS::frame_pre_draw signal");
			RS->connect("frame_pre_draw", callable_mp(this, &Terrain3DInstancer::_process_updates));
		}
		return;
	}
	// If already set to destroy, build all, quit
	if (_queued_updates.has(Pair<Vector2i, int>(V2I_MAX, -2))) {
		return;
	}
	// If already set to build all, quit
	if (_queued_updates.has(Pair<Vector2i, int>(V2I_MAX, -1))) {
		return;
	}
	// If all meshes for region are queued, quit
	if (_queued_updates.has(Pair<Vector2i, int>(p_region_loc, -1))) {
		return;
	}
	// If all regions for mesh_id are queued, quit
	int mesh_id = CLAMP(p_mesh_id, -1, Terrain3DAssets::MAX_MESHES - 1);
	if (_queued_updates.has(Pair<Vector2i, int>(V2I_MAX, mesh_id))) {
		return;
	}
	// Else queue up this region/mesh combo
	_queued_updates.insert(Pair<Vector2i, int>(p_region_loc, mesh_id));
	if (!RS->is_connected("frame_pre_draw", callable_mp(this, &Terrain3DInstancer::_process_updates))) {
		LOG(DEBUG, "Connecting to RS::frame_pre_draw signal");
		RS->connect("frame_pre_draw", callable_mp(this, &Terrain3DInstancer::_process_updates));
	}
}

///////////////////////////
// Protected Functions
///////////////////////////

void Terrain3DInstancer::_bind_methods() {
	BIND_ENUM_CONSTANT(NORMAL);
	BIND_ENUM_CONSTANT(PER_INSTANCE_LODS);
	//BIND_ENUM_CONSTANT(PLACEHOLDER);
	BIND_ENUM_CONSTANT(DISABLED);

	ClassDB::bind_method(D_METHOD("clear_by_mesh", "mesh_id"), &Terrain3DInstancer::clear_by_mesh);
	ClassDB::bind_method(D_METHOD("clear_by_location", "region_location", "mesh_id"), &Terrain3DInstancer::clear_by_location);
	ClassDB::bind_method(D_METHOD("clear_by_region", "region", "mesh_id"), &Terrain3DInstancer::clear_by_region);
	ClassDB::bind_method(D_METHOD("set_mode", "mode"), &Terrain3DInstancer::set_mode);
	ClassDB::bind_method(D_METHOD("get_mode"), &Terrain3DInstancer::get_mode);
	ClassDB::bind_method(D_METHOD("is_enabled"), &Terrain3DInstancer::is_enabled);
	ClassDB::bind_method(D_METHOD("set_frustum_culling", "enabled"), &Terrain3DInstancer::set_frustum_culling);
	ClassDB::bind_method(D_METHOD("get_frustum_culling"), &Terrain3DInstancer::get_frustum_culling);
	ClassDB::bind_method(D_METHOD("set_batch_cells", "cells"), &Terrain3DInstancer::set_batch_cells);
	ClassDB::bind_method(D_METHOD("get_batch_cells"), &Terrain3DInstancer::get_batch_cells);
	ClassDB::bind_method(D_METHOD("read_batch", "region_location", "mesh_id"), &Terrain3DInstancer::read_batch);
	ClassDB::bind_method(D_METHOD("add_instances", "global_position", "params"), &Terrain3DInstancer::add_instances);
	ClassDB::bind_method(D_METHOD("remove_instances", "global_position", "params"), &Terrain3DInstancer::remove_instances);
	ClassDB::bind_method(D_METHOD("add_multimesh", "mesh_id", "multimesh", "transform", "update"), &Terrain3DInstancer::add_multimesh, DEFVAL(Transform3D()), DEFVAL(true));
	ClassDB::bind_method(D_METHOD("add_transforms", "mesh_id", "transforms", "colors", "update"), &Terrain3DInstancer::add_transforms, DEFVAL(PackedColorArray()), DEFVAL(true));
	ClassDB::bind_method(D_METHOD("append_location", "region_location", "mesh_id", "transforms", "colors", "update"), &Terrain3DInstancer::append_location, DEFVAL(true));
	ClassDB::bind_method(D_METHOD("append_region", "region", "mesh_id", "transforms", "colors", "update"), &Terrain3DInstancer::append_region, DEFVAL(true));
	ClassDB::bind_method(D_METHOD("update_transforms", "aabb"), &Terrain3DInstancer::update_transforms);
	ClassDB::bind_method(D_METHOD("get_closest_mesh_id", "global_position"), &Terrain3DInstancer::get_closest_mesh_id);
	ClassDB::bind_method(D_METHOD("update_mmis", "mesh_id", "region_location", "rebuild_all"), &Terrain3DInstancer::update_mmis, DEFVAL(-1), DEFVAL(V2I_MAX), DEFVAL(false));
	ClassDB::bind_method(D_METHOD("swap_ids", "src_id", "dest_id"), &Terrain3DInstancer::swap_ids);

	ADD_PROPERTY(PropertyInfo(Variant::INT, "mode", PROPERTY_HINT_ENUM, "Disabled,Normal,Per-Instance LODs"), "set_mode", "get_mode");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "frustum_culling"), "set_frustum_culling", "get_frustum_culling");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "batch_cells", PROPERTY_HINT_RANGE, "1,64"), "set_batch_cells", "get_batch_cells");
}
