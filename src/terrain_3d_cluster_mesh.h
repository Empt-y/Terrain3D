// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#ifndef TERRAIN3D_CLUSTER_MESH_CLASS_H
#define TERRAIN3D_CLUSTER_MESH_CLASS_H

#include "constants.h"

/* A mesh split into small clusters of triangles at many levels of detail, similar to Unreal's Nanite.
 *
 * How it is built:
 * - The mesh is split into clusters of up to 128 triangles. This is level 0.
 * - Neighboring clusters are gathered into groups. Each group is simplified as one piece to about half
 *   its triangles, with the vertices it shares with other groups locked, then split into new clusters.
 *   These are the next level, and are grouped differently, so locked edges get simplified later on.
 * - This repeats until one cluster is left, or simplifying makes no more progress.
 *
 * How it is drawn:
 * - A group stores the error of its simplified version. Errors only increase up the levels.
 * - Draw a cluster if the simplified version of its own group isn't good enough, but the simplified
 *   group it was made from is. All clusters in a group share these numbers, so the whole group switches
 *   together. As its border is locked, there are never cracks, even next to groups at other levels.
 *
 * Simplifying only removes vertices, so all levels index the same vertex list.
 */

class Terrain3DClusterMesh : public Resource {
	GDCLASS(Terrain3DClusterMesh, Resource);
	CLASS_NAME();

public:
	static constexpr int DATA_VERSION = 1;
	static constexpr int MAX_TRIANGLES = 128; // Per cluster
	static constexpr int SOURCE_GROUP = -1; // refined_group of clusters with the original triangles

	enum DebugColors {
		COLORS_NONE, // Original vertex colors
		COLORS_CLUSTERS,
		COLORS_GROUPS,
		COLORS_LEVELS,
		COLORS_MAX,
	};

	struct Cluster {
		int32_t index_offset; // First of triangle_count * 3 entries in the index list
		int32_t triangle_count;
		int32_t group; // Group it is simplified with
		int32_t refined_group; // Finer group it was simplified from, or SOURCE_GROUP
	};

	struct Sphere {
		float center[3];
		float radius;
	};

	struct Group {
		Sphere sphere; // Contains the group, and all finer groups it was made from
		float error; // Of the simplified version, in mesh units. FLT_MAX if there is none
	};

private:
	// Saved data, as one dictionary. All per vertex arrays have the same length
	PackedVector3Array _vertices;
	PackedVector3Array _normals;
	PackedFloat32Array _tangents; // 4 per vertex
	PackedColorArray _colors;
	PackedVector2Array _uvs;
	PackedVector2Array _uv2s;
	PackedInt32Array _indices; // 3 per triangle
	PackedInt32Array _clusters; // Cluster structs
	PackedFloat32Array _cluster_spheres; // Sphere structs, for culling
	PackedFloat32Array _groups; // Group structs
	PackedInt32Array _group_levels;
	PackedInt32Array _surface_offsets; // First cluster of each surface, then the cluster count

	bool _is_consistent() const;
	template <typename GoodEnough>
	PackedInt32Array _select(const GoodEnough &p_is_good_enough) const;
	Color _get_debug_color(const int p_cluster_id, const DebugColors p_colors, const int p_level_count) const;

public:
	Terrain3DClusterMesh() {}
	~Terrain3DClusterMesh() {}

	Error build(const Ref<Mesh> &p_mesh);
	// The two steps of build(). The first must run on the main thread. The second is slow, but can run on any thread
	static TypedArray<Array> read_arrays(const Ref<Mesh> &p_mesh);
	Error build_from_arrays(const TypedArray<Array> &p_arrays);
	void clear();
	bool is_built() const { return !_clusters.is_empty(); }

	void set_data(const Dictionary &p_data);
	Dictionary get_data() const;

	int get_vertex_count() const { return _vertices.size(); }
	int get_surface_count() const { return MAX(0, int(_surface_offsets.size()) - 1); }
	int get_cluster_count() const { return _clusters.size() / 4; }
	int get_group_count() const { return _group_levels.size(); }
	int get_level_count() const;
	int get_level_triangle_count(const int p_level) const;
	int get_triangle_count(const PackedInt32Array &p_cluster_ids) const;

	// Clusters to draw so the surface moves by at most about p_error, in mesh units
	PackedInt32Array select_clusters(const real_t p_error) const;
	// As above, but allows more error further from the camera, which is in mesh space
	PackedInt32Array select_clusters_from(const Vector3 &p_camera, const real_t p_error_per_distance) const;
	// Makes an ordinary mesh of these clusters, for debugging
	Ref<ArrayMesh> create_debug_mesh(const PackedInt32Array &p_cluster_ids, const DebugColors p_colors = COLORS_CLUSTERS) const;

	// Unchecked, for the renderer and tests
	const Cluster *get_clusters() const { return reinterpret_cast<const Cluster *>(_clusters.ptr()); }
	const Sphere *get_cluster_spheres() const { return reinterpret_cast<const Sphere *>(_cluster_spheres.ptr()); }
	const Group *get_groups() const { return reinterpret_cast<const Group *>(_groups.ptr()); }
	const PackedInt32Array &get_group_levels() const { return _group_levels; }
	const PackedInt32Array &get_surface_offsets() const { return _surface_offsets; }
	const PackedInt32Array &get_indices() const { return _indices; }
	const PackedVector3Array &get_vertices() const { return _vertices; }
	const PackedVector3Array &get_normals() const { return _normals; }
	const PackedVector2Array &get_uvs() const { return _uvs; }
	const PackedVector2Array &get_uv2s() const { return _uv2s; }
	const PackedFloat32Array &get_tangents() const { return _tangents; }
	const PackedColorArray &get_colors() const { return _colors; }

protected:
	static void _bind_methods();
};

VARIANT_ENUM_CAST(Terrain3DClusterMesh::DebugColors);

#endif // TERRAIN3D_CLUSTER_MESH_CLASS_H
