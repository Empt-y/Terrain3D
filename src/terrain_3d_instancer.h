// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#ifndef TERRAIN3D_INSTANCER_CLASS_H
#define TERRAIN3D_INSTANCER_CLASS_H

#include "constants.h"
#include "terrain_3d_instance_lods.h"
#include "terrain_3d_mesh_asset.h"
#include "terrain_3d_region.h"

class Terrain3D;
class Terrain3DAssets;

class Terrain3DInstancer : public Object {
	GDCLASS(Terrain3DInstancer, Object);
	CLASS_NAME();
	friend Terrain3D;

public: // Constants
	static inline const int CELL_SIZE = 32;

	enum InstancerMode {
		DISABLED,
		//PLACEHOLDER,
		NORMAL,
		PER_INSTANCE_LODS,
	};

private:
	Terrain3D *_terrain = nullptr;

	// MM Resources stored in Terrain3DRegion::_instances as
	// Region::_instances{mesh_id:int} -> cell{v2i} -> [ TypedArray<Transform3D>, PackedColorArray, modified:bool ]

	// A pair of MMI and MM RIDs, freed in destructor, stored as
	// _mmi_rids{region_loc} -> mesh{v2i(mesh_id,lod)} -> cell{v2i} -> Pair<RID: mmi_RID, mm_RID>

	using CellMMIDict = HashMap<Vector2i, Pair<RID, RID>>;
	using MeshMMIDict = HashMap<Vector2i, CellMMIDict>;
	HashMap<Vector2i, MeshMMIDict> _mmi_rids;

	// Instance count, AABB, and mesh AABB of each MM we create, so they're not read back from the
	// RenderingServer, which syncs with the render thread. Stored as _mm_info{mm_RID} -> MMInfo
	struct MMInfo {
		int count = 0;
		AABB aabb;
		AABB mesh_aabb;
	};
	HashMap<RID, MMInfo> _mm_info;

	// In PER_INSTANCE_LODS mode, all instances of a mesh in a tile of cells are one batch, instead of the MMIs above. A
	// compute shader sorts them into draws by distance. See Terrain3DInstanceLods
	struct BatchCell {
		PackedFloat32Array buffer; // As stored in a MultiMesh
		AABB aabb;
	};
	// Draws all instances within a range of distances. Each LOD has some, for Godot's automatic LODs of its mesh, and
	// for each step of transparency while it fades
	struct BatchDraw {
		int lod = 0; // Or SHADOW_LOD_ID
		int level = 0; // Of the automatic LODs, or 0 for the full mesh
		int fade_step = 0; // From 1 when fading out, from -1 when fading in
		ShadowCasting shadows = SHADOWS_ON;
		RID mesh;
		int surface_count = 0;
		real_t range_begin = 0.f;
		real_t range_end = 0.f; // 0 is no limit
		real_t transparency = 0.f;

		// Not set in plans
		RID mmi; // Only exists while instances may be in range
		RID mm;
		int capacity = 0;
		int bound = 0; // Most instances that can be in range
		int unused_count = 0;
		AABB aabb; // Of cells that may be in range
		bool visible = true;
		bool skipped = false; // Off screen, so not updated

		bool is_same(const BatchDraw &p_other) const {
			return lod == p_other.lod && level == p_other.level && fade_step == p_other.fade_step && shadows == p_other.shadows && mesh == p_other.mesh && surface_count == p_other.surface_count;
		}
	};
	struct Batch {
		RID source; // MultiMesh with all instances, not drawn
		int count = 0;
		HashMap<Vector2i, BatchCell> cells;
		LocalVector<BatchDraw> draws;
		AABB aabb;
		AABB mesh_aabb;
		Vector3 origin;
		bool needs_bounds = true;
	};
	struct BatchPlan { // The draws that every batch of a mesh needs
		LocalVector<BatchDraw> draws;
		uint32_t layers = 0;
		bool changed = true;
	};
	struct MeshLevels {
		Ref<Mesh> mesh;
		LocalVector<Terrain3DInstanceLods::MeshLevel> levels;
	};
	struct Viewer { // A camera or reflection probe
		Vector3 position;
		uint32_t layers = 0;
		bool has_planes = false;
		Plane planes[2][4]; // World space, see GpuViewer
	};
	struct ProbeState {
		Array settings;
		bool is_seen = false;
	};
	HashMap<Vector4i, Batch> _batches; // By (region_loc.x, region_loc.y, mesh_id, tile)
	HashMap<int, BatchPlan> _batch_plans; // By mesh_id
	HashMap<RID, MeshLevels> _mesh_levels; // By mesh
	int _batch_cells = 64; // On each side of a tile, so whole regions. Smaller tiles need more draw calls, but can be culled better
	bool _batches_changed = false;
	bool _uses_gpu = false;
	bool _frustum_culling = true;
	PackedByteArray _last_viewers;
	Array _last_state; // What else the draws depend on
	PackedVector2Array _lod_scales; // Of each camera, see _get_level_distance()
	LocalVector<Viewer> _bound_viewers; // Where they were when the draws' bounds were found
	bool _tracks_nodes = false;
	HashSet<uint64_t> _lights; // Instance ids of all in the scene
	HashMap<uint64_t, ProbeState> _probes;
	int _probe_frames = 0; // Until probes that update once must be done

	// MMI Updates tracked in a unique Set of <region_location, mesh_id>
	// <V2I_MAX, -2> means destroy first, then update everything
	// <V2I_MAX, -1> means update everything
	// <reg_loc, -1> means update all meshes in that region
	// <V2I_MAX, N> means update mesh ID N in all regions
	using V2IIntPair = HashSet<Pair<Vector2i, int>>;
	V2IIntPair _queued_updates;

	InstancerMode _mode = NORMAL;
	LocalVector<uint32_t> _density_counters;

	uint32_t _update_density_count(const uint32_t p_id, const real_t p_density);
	int _get_master_lod(const Ref<Terrain3DMeshAsset> &p_ma);
	void _process_updates();
	void _update_mmi_by_region(const Terrain3DRegion *p_region, const int p_mesh_id);
	void _set_mmi_materials(const RID &p_mmi, const Ref<Terrain3DMeshAsset> &p_ma) const;
	void _set_mmi_lod_ranges(RID p_mmi, const Ref<Terrain3DMeshAsset> &p_ma, const int p_lod);
	void _update_vertex_spacing(const real_t p_vertex_spacing);
	void _destroy_mmi_by_mesh(const int p_mesh_id);
	void _destroy_mmi_by_location(const Vector2i &p_region_loc, const int p_mesh_id);
	void _destroy_mmi_by_cell(const Vector2i &p_region_loc, const int p_mesh_id, const Vector2i p_cell, const int p_lod = INT32_MAX);
	void _track_nodes();
	void _on_node_added(Node *p_node);
	void _on_node_removed(Node *p_node);
	void _set_uses_gpu(const bool p_enabled);
	void _update_batches(const Terrain3DRegion *p_region, const int p_mesh_id, const Ref<Terrain3DMeshAsset> &p_ma);
	void _update_batch(const Terrain3DRegion *p_region, const int p_mesh_id, const Ref<Terrain3DMeshAsset> &p_ma, const int p_tile, const LocalVector<Vector2i> &p_cells);
	void _free_batch_draw(BatchDraw &p_draw);
	void _free_mesh_levels(const bool p_unused_only);
	LocalVector<Viewer> _get_viewers(PackedVector2Array &r_lod_scales);
	real_t _get_level_distance(const real_t p_edge_length) const;
	void _plan_draws(BatchPlan &p_plan, const Ref<Terrain3DMeshAsset> &p_ma);
	void _apply_plan(Batch &p_batch, const BatchPlan &p_plan, const Ref<Terrain3DMeshAsset> &p_ma);
	void _update_bounds(Batch &p_batch, const BatchPlan &p_plan, const LocalVector<Viewer> &p_viewers, const Ref<Terrain3DMeshAsset> &p_ma);
	void _destroy_batch(const Vector4i &p_key);
	void _destroy_batches(const Vector2i &p_region_loc, const int p_mesh_id);
	void _update_batch_lods();
	void _backup_region(const Ref<Terrain3DRegion> &p_region);
	RID _create_multimesh(const int p_mesh_id, const int p_lod, const TypedArray<Transform3D> &p_xforms = TypedArray<Transform3D>(), const PackedColorArray &p_colors = PackedColorArray());
	void _set_multimesh_mesh(const RID &p_mm, const Ref<Mesh> &p_mesh, const TypedArray<Transform3D> &p_xforms);
	void _free_multimesh(const RID &p_mm);
	int _get_mm_instance_count(const RID &p_mm) const;
	AABB _get_mm_aabb(const RID &p_mm) const;
	Vector2i _get_cell(const Vector3 &p_global_position) const;
	Array _get_usable_height(const Vector3 &p_global_position, const Vector2 &p_slope_range, const bool p_on_collision, const real_t p_raycast_start) const;

public:
	Terrain3DInstancer() {}
	~Terrain3DInstancer();

	void initialize(Terrain3D *p_terrain);
	void destroy();

	void clear_by_mesh(const int p_mesh_id);
	void clear_by_location(const Vector2i &p_region_loc, const int p_mesh_id);
	void clear_by_region(const Ref<Terrain3DRegion> &p_region, const int p_mesh_id);

	void set_mode(const InstancerMode p_mode);
	InstancerMode get_mode() const { return _mode; }
	bool is_enabled() const { return _mode != DISABLED; }
	// In PER_INSTANCE_LODS mode, don't draw instances off screen, or shadows that can't reach it.
	void set_frustum_culling(const bool p_enabled);
	bool get_frustum_culling() const { return _frustum_culling; }
	// Batches have this many cells on each side
	void set_batch_cells(const int p_cells);
	int get_batch_cells() const { return _batch_cells; }
	// What was drawn last frame in PER_INSTANCE_LODS mode, for testing. Waits for the GPU, so is slow
	TypedArray<Dictionary> read_batch(const Vector2i &p_region_loc, const int p_mesh_id) const;

	void add_instances(const Vector3 &p_global_position, const Dictionary &p_params);
	void remove_instances(const Vector3 &p_global_position, const Dictionary &p_params);
	void add_multimesh(const int p_mesh_id, const Ref<MultiMesh> &p_multimesh, const Transform3D &p_xform = Transform3D(), const bool p_update = true);
	void add_transforms(const int p_mesh_id, const TypedArray<Transform3D> &p_xforms, const PackedColorArray &p_colors = PackedColorArray(), const bool p_update = true);
	void append_location(const Vector2i &p_region_loc, const int p_mesh_id, const TypedArray<Transform3D> &p_xforms,
			const PackedColorArray &p_colors, const bool p_update = true);
	void append_region(const Ref<Terrain3DRegion> &p_region, const int p_mesh_id, const TypedArray<Transform3D> &p_xforms,
			const PackedColorArray &p_colors, const bool p_update = true);
	void update_transforms(const AABB &p_aabb);
	int get_closest_mesh_id(const Vector3 &p_global_position) const;
	void copy_paste_dfr(const Terrain3DRegion *p_src_region, const Rect2i &p_src_rect, const Terrain3DRegion *p_dst_region);

	void swap_ids(const int p_src_id, const int p_dst_id);
	void update_mmis(const int p_mesh_id = -1, const Vector2i &p_region_loc = V2I_MAX, const bool p_rebuild = false);

	void reset_density_counter() { _density_counters.clear(); }

protected:
	static void _bind_methods();
};

using InstancerMode = Terrain3DInstancer::InstancerMode;
VARIANT_ENUM_CAST(Terrain3DInstancer::InstancerMode);

// Allows us to instance every X function calls for sparse placement
// Modifies _density_counter, not const!
inline uint32_t Terrain3DInstancer::_update_density_count(const uint32_t p_id, const real_t p_density) {
	if (p_id >= _density_counters.size()) {
		_density_counters.resize_initialized(p_id + 1); // ensure new elements are zeroed!
	}
	if (p_density < 1.f) {
		uint32_t &counter = _density_counters[p_id];
		const uint32_t interval = uint32_t(1.f / p_density);
		return uint32_t(++counter % interval == 0);
	}
	return uint32_t(p_density);
}

// Use lod0 to track instance counter and set AABB, but in shadows_only lod0 doesn't exist
inline int Terrain3DInstancer::_get_master_lod(const Ref<Terrain3DMeshAsset> &p_ma) {
	if (p_ma.is_valid() && p_ma->get_cast_shadows() == SHADOWS_ONLY) {
		return p_ma->get_shadow_impostor();
	}
	return 0;
}

#endif // TERRAIN3D_INSTANCER_CLASS_H