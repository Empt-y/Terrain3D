// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#ifndef TERRAIN3D_CLUSTER_RENDERER_CLASS_H
#define TERRAIN3D_CLUSTER_RENDERER_CLASS_H

#include <atomic>
#include <vector>

#include "constants.h"
#include "terrain_3d_cluster_mesh.h"

/* Draws many instances of a Terrain3DClusterMesh, and picks the level of detail of every part on the GPU.
 *
 * - set_cluster_mesh() uploads the vertices and indices to textures, and the clusters and groups to buffers.
 * - Each surface has a MultiMesh, where every instance is one cluster of up to 128 triangles. The vertex shader
 *   reads the vertices of that cluster from the textures.
 * - update() runs a compute shader, which writes the clusters to draw into the buffer of the MultiMesh, and their
 *   count into its indirect command buffer. The CPU never needs to know what was picked.
 *
 * Needs a RenderingDevice, so this doesn't work in the Compatibility renderer. Functions named _gpu_* run on the
 * render thread, and only they use variables with that name. They hold a reference to this, so it isn't freed early.
 */

class Terrain3DClusterRenderer : public RefCounted {
	GDCLASS(Terrain3DClusterRenderer, RefCounted);
	CLASS_NAME();

public:
	static constexpr int TEXTURE_WIDTH = 4096; // Also in cluster_material.glsl
	static constexpr int MAX_EXACT_FLOAT = 1 << 24; // Indices are sent to the vertex shader as floats
	static constexpr int DEFAULT_MAX_CLUSTERS = 1 << 18; // Uses up to 16MB

private:
	struct Surface {
		RID multimesh;
		RID instance;
		int first_cluster = 0;
		int cluster_count = 0;
		int max_draws = 0;
	};

	Ref<Terrain3DClusterMesh> _cluster_mesh;
	TypedArray<Transform3D> _instances;
	Transform3D _transform;
	RID _scenario;
	bool _visible = true;
	int _max_clusters = DEFAULT_MAX_CLUSTERS;
	Terrain3DClusterMesh::DebugColors _debug_colors = Terrain3DClusterMesh::COLORS_NONE;

	Ref<Shader> _shader;
	Ref<ShaderMaterial> _material;
	Ref<ArrayMesh> _empty_mesh; // As many vertices as the largest cluster
	AABB _mesh_aabb;
	std::vector<Surface> _surfaces;

	// Written by the render thread
	std::atomic<int> _drawn_clusters{ 0 };
	std::atomic<int> _drawn_triangles{ 0 };
	std::atomic<bool> _is_full{ false };
	bool _warned_full = false;
	PackedByteArray _read_draws;

	Ref<Texture2DRD> _index_texture;
	Ref<Texture2DRD> _vertex_texture;
	Ref<Texture2DRD> _attribute_texture;

	bool _gpu_has_shaders = false;
	RID _gpu_indices;
	RID _gpu_vertices;
	RID _gpu_attributes;
	RID _gpu_clusters;
	RID _gpu_groups;
	RID _gpu_instances;
	RID _gpu_counts;
	int _gpu_instance_count = 0;
	bool _gpu_is_reading = false;

	void _create_empty_mesh();
	void _create_surfaces();
	void _free_surfaces();
	void _update_instances();

	void _gpu_set_mesh(const Dictionary &p_buffers, const Ref<RefCounted> &p_self);
	void _gpu_set_instances(const PackedByteArray &p_data, const int p_count, const Ref<RefCounted> &p_self);
	void _gpu_update(const TypedArray<RID> &p_multimeshes, const PackedInt32Array &p_ranges, const PackedByteArray &p_params, const Ref<RefCounted> &p_self);
	static void _gpu_counts_read(const PackedByteArray &p_data, const PackedInt32Array &p_max_draws, const int64_t p_renderer_id);
	void _gpu_read_draws(const TypedArray<RID> &p_multimeshes, const PackedInt32Array &p_ranges, const Ref<RefCounted> &p_self);
	static void _gpu_free(const TypedArray<RID> &p_rids, const bool p_release_shaders);

	TypedArray<RID> _get_multimeshes() const;
	PackedInt32Array _get_ranges() const; // First cluster, cluster count, max draws of each surface

public:
	Terrain3DClusterRenderer();
	~Terrain3DClusterRenderer();

	static bool is_supported();

	void set_cluster_mesh(const Ref<Terrain3DClusterMesh> &p_mesh);
	Ref<Terrain3DClusterMesh> get_cluster_mesh() const { return _cluster_mesh; }
	void set_instances(const TypedArray<Transform3D> &p_instances);
	TypedArray<Transform3D> get_instances() const { return _instances; }
	void set_transform(const Transform3D &p_transform);
	Transform3D get_transform() const { return _transform; }
	void set_scenario(const RID &p_scenario);
	RID get_scenario() const { return _scenario; }
	void set_visible(const bool p_visible);
	bool is_visible() const { return _visible; }
	void set_max_clusters(const int p_count);
	int get_max_clusters() const { return _max_clusters; }
	void set_debug_colors(const Terrain3DClusterMesh::DebugColors p_colors);
	Terrain3DClusterMesh::DebugColors get_debug_colors() const { return _debug_colors; }
	Ref<ShaderMaterial> get_material() const { return _material; }

	// Picks the clusters to draw. Call every frame, or when the camera moves
	void update(const Vector3 &p_camera_position, const real_t p_error_per_distance);

	// From a few frames ago
	int get_drawn_cluster_count() const { return _drawn_clusters; }
	int get_drawn_triangle_count() const { return _drawn_triangles; }
	// Waits for the GPU, so is slow. Returns a list of cluster ids for each instance
	TypedArray<PackedInt32Array> read_selection();

protected:
	static void _bind_methods();
};

#endif // TERRAIN3D_CLUSTER_RENDERER_CLASS_H
