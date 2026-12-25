// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#ifndef TERRAIN3D_INSTANCER_CLASS_H
#define TERRAIN3D_INSTANCER_CLASS_H

#include "constants.h"
#include "terrain_3d_cluster_renderer.h"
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

	// MMI Updates tracked in a unique Set of <region_location, mesh_id>
	// <V2I_MAX, -2> means destroy first, then update everything
	// <V2I_MAX, -1> means update everything
	// <reg_loc, -1> means update all meshes in that region
	// <V2I_MAX, N> means update mesh ID N in all regions
	using V2IIntPair = HashSet<Pair<Vector2i, int>>;
	V2IIntPair _queued_updates;
	// Subset of _queued_updates that must update every cell. Pairs queued only by append_region()
	// update just the cells marked modified, leaving existing MMIs of unchanged cells as they are.
	V2IIntPair _queued_full_updates;

	static constexpr real_t CLUSTER_SHADOW_TEXELS = 0.5f; // By which shadows of clusters may be wrong
	// Meshes with Terrain3DMeshAsset::use_clusters are drawn by one Terrain3DClusterRenderer each, instead of the MMIs
	// above. Each frame decides which of the two can draw the mesh, and switching destroys one and builds the other from
	// region data before anything is drawn. If the mesh has a shadow impostor, that LOD still uses MMIs
	static constexpr real_t CLUSTER_ANCHOR_DISTANCE = 4096.f;
	static constexpr int CLUSTER_MAX_DRAWS = 1 << 21; // Uses up to 160MB for each list

	struct ClusterCell {
		std::vector<Terrain3DClusterRenderer::GpuInstance> instances; // Relative to the region
		AABB aabb;
		AABB mesh_aabb;
		AABB range_mesh_aabb;
	};
	using ClusterCellDict = HashMap<Vector2i, ClusterCell>;
	struct ClusterState {
		Ref<Terrain3DMeshAsset> asset;
		Ref<Terrain3DClusterMesh> mesh;
		Ref<Terrain3DClusterRenderer> renderer; // Only while clusters are drawn
		HashMap<Vector2i, ClusterCellDict> cells; // _cells{region_loc} -> cell{v2i} -> instances
		Vector2i anchor; // Region the renderer is positioned at. Keeps numbers sent to the GPU small
		bool dirty = false; // Send cells to the renderer
		String status;
	};
	HashMap<int, ClusterState> _clusters; // From mesh_id

	using ClusterCulling = Terrain3DClusterRenderer::Culling;
	struct ClusterViewer {
		Camera3D *camera = nullptr;
		uint32_t layers = 0;
		real_t height = 1.f; // In pixels
		real_t width = 1.f;
		bool is_xr = false;
	};
	// Reflection probes see the terrain from elsewhere, so must be known. Searching for them every frame is too slow
	HashSet<uint64_t> _probes;
	HashSet<uint64_t> _height_fields; // Also colliders of particles, which only need everything to be drawn
	HashSet<uint64_t> _lights; // And lights, to know how much detail their shadows can have
	ClusterCulling _cluster_culling = Terrain3DClusterRenderer::CULLING_OCCLUSION;
	Ref<Terrain3DClusterCuller> _culler; // While clusters are drawn
	Ref<World3D> _culler_world;
	uint64_t _probe_tree_id = 0;

	InstancerMode _mode = NORMAL;
	LocalVector<uint32_t> _density_counters;

	uint32_t _update_density_count(const uint32_t p_id, const real_t p_density);
	int _get_master_lod(const int p_mesh_id, const Ref<Terrain3DMeshAsset> &p_ma) const;
	void _connect_updates();
	void _process_updates();
	void _process_queue();
	void _destroy_mmis();
	void _update_mmi_by_region(const Terrain3DRegion *p_region, const int p_mesh_id, const bool p_modified_only = false);
	void _queue_update(const int p_mesh_id, const Vector2i &p_region_loc, const bool p_rebuild, const bool p_modified_only);
	void _set_mmi_lod_ranges(RID p_mmi, const Ref<Terrain3DMeshAsset> &p_ma, const int p_lod);
	void _update_origin();
	void _update_vertex_spacing(const real_t p_vertex_spacing);
	void _destroy_mmi_by_mesh(const int p_mesh_id);
	void _destroy_mmi_by_location(const Vector2i &p_region_loc, const int p_mesh_id);
	void _destroy_mmi_by_cell(const Vector2i &p_region_loc, const int p_mesh_id, const Vector2i p_cell, const int p_lod = INT32_MAX);
	bool _has_active_clusters(const int p_mesh_id) const;
	void _update_cluster_modes(const std::vector<ClusterViewer> &p_viewers);
	void _update_cluster_cell(const int p_mesh_id, const Vector2i &p_region_loc, const Vector2i &p_cell, const TypedArray<Transform3D> &p_xforms, const PackedColorArray &p_colors, const bool p_modified);
	void _destroy_cluster_cell(const int p_mesh_id, const Vector2i &p_region_loc, const Vector2i &p_cell);
	void _gather_clusters(ClusterState &p_state);
	void _draw_clusters(const std::vector<ClusterViewer> &p_viewers);
	void _clear_cluster_states();
	void _release_culler();
	void _update_culler(const std::vector<ClusterViewer> &p_viewers);
	ClusterCulling _get_culling(const ClusterViewer &p_viewer) const;
	real_t _get_shadow_texel(const ClusterViewer &p_viewer) const;
	std::vector<AABB> _get_near_lights() const;
	std::vector<ClusterViewer> _get_viewers() const;
	String _get_cluster_problem(ClusterState &p_state, const std::vector<ClusterViewer> &p_viewers, const bool p_is_active) const;
	void _set_tracking_probes(const bool p_enabled);
	void _on_node_added(Node *p_node);
	void _on_node_removed(Node *p_node);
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
	~Terrain3DInstancer() { destroy(); }

	void initialize(Terrain3D *p_terrain);
	void destroy();
	void destroy_mmis_by_region(const Vector2i &p_region_loc);
	int get_mmi_region_count() const;
	bool is_drawing_clusters(const int p_mesh_id) const { return _has_active_clusters(p_mesh_id); }
	String get_cluster_status(const int p_mesh_id) const;
	Ref<Terrain3DClusterRenderer> get_cluster_renderer(const int p_mesh_id) const;
	void set_cluster_culling(const Terrain3DClusterRenderer::Culling p_culling) { _cluster_culling = Terrain3DClusterRenderer::Culling(CLAMP(int(p_culling), 0, int(Terrain3DClusterRenderer::CULLING_MAX) - 1)); }
	Terrain3DClusterRenderer::Culling get_cluster_culling() const { return _cluster_culling; }
	Ref<Terrain3DClusterCuller> get_cluster_culler() const { return _culler; }

	void clear_by_mesh(const int p_mesh_id);
	void clear_by_location(const Vector2i &p_region_loc, const int p_mesh_id);
	void clear_by_region(const Ref<Terrain3DRegion> &p_region, const int p_mesh_id);

	void set_mode(const InstancerMode p_mode);
	InstancerMode get_mode() const { return _mode; }
	bool is_enabled() const { return _mode != DISABLED; }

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

inline bool Terrain3DInstancer::_has_active_clusters(const int p_mesh_id) const {
	const ClusterState *state = _clusters.getptr(p_mesh_id);
	return state && state->renderer.is_valid();
}

// Use lod0 to track instance counter and set AABB, but in shadows_only lod0 doesn't exist
// Clusters do both themselves, so then no LOD does
inline int Terrain3DInstancer::_get_master_lod(const int p_mesh_id, const Ref<Terrain3DMeshAsset> &p_ma) const {
	if (_has_active_clusters(p_mesh_id)) {
		return INT32_MIN;
	}
	if (p_ma.is_valid() && p_ma->get_cast_shadows() == SHADOWS_ONLY) {
		return p_ma->get_shadow_impostor();
	}
	return 0;
}

#endif // TERRAIN3D_INSTANCER_CLASS_H