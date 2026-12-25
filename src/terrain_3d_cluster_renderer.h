// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#ifndef TERRAIN3D_CLUSTER_RENDERER_CLASS_H
#define TERRAIN3D_CLUSTER_RENDERER_CLASS_H

#include <atomic>
#include <vector>

#include "constants.h"
#include "terrain_3d_cluster_culler.h"
#include "terrain_3d_cluster_mesh.h"

/* Draws many instances of a Terrain3DClusterMesh, and picks the level of detail of every part on the GPU.
 *
 * - set_cluster_mesh() uploads the vertices and indices to textures, and the clusters and groups to buffers.
 * - Each surface has a MultiMesh, where every instance is one cluster of up to 128 triangles. The vertex shader
 *   reads the vertices of that cluster from the textures.
 * - update() runs a compute shader, which writes the clusters to draw into the buffer of the MultiMesh, and their
 *   count into its indirect command buffer. The CPU never needs to know what was picked.
 * - Shadows are cast by another MultiMesh for each surface, with its own list of clusters. So the visible list can
 *   leave out clusters the camera can't see, while their shadows remain.
 * - If set_view() is used, clusters that are off screen or hidden aren't drawn. Another MultiMesh has the ones that
 *   turn out to be visible while the frame is rendered. See Terrain3DClusterCuller.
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
	static constexpr int DEFAULT_MAX_CLUSTERS = 1 << 18; // Uses up to 20MB for each list

	// One instance as stored on the GPU. Matches cluster_select.glsl
	struct GpuInstance {
		float transform[12]; // Rows
		float inverse[12];
		float center[3]; // Of the area that is hidden together when too far from the camera
		float error_scale;
		float color[4];
		float base_error_scale;
		float pad[3];
	};
	static_assert(sizeof(GpuInstance) == 144);

	enum Culling {
		CULLING_NONE,
		CULLING_FRUSTUM, // Leave out what is off screen
		CULLING_OCCLUSION, // Also what is hidden behind other things
		CULLING_MAX,
	};

private:
	struct DrawList {
		RID multimesh; // Null if this list isn't needed
		RID instance;
		RID material;
		int max_draws = 0;
	};

	enum ListType {
		LIST_VISIBLE,
		LIST_SHADOW,
		LIST_LATE, // Visible, but only noticed while rendering the frame. Drawn with transparent objects
		LIST_MAX,
	};

	struct Surface {
		DrawList lists[LIST_MAX];
		int id = 0; // In the mesh
		int first_cluster = 0;
		int cluster_count = 0;
		int source_cluster_count = 0; // With the original triangles
		int root_cluster_count = 0; // That can't be simplified any further
		Ref<ShaderMaterial> material; // Copy of the source material
		Ref<ShaderMaterial> late_material;
		Ref<ShaderMaterial> shadow_material;
		uint64_t material_key = 0;
		int shadow_cull_mode = -1;
	};

	Ref<Terrain3DClusterMesh> _cluster_mesh;
	TypedArray<Transform3D> _instances; // Only if set with set_instances()
	int _instance_count = 0;
	AABB _instances_aabb;
	TypedArray<Material> _materials;
	RenderingServer::ShadowCastingSetting _cast_shadows = RenderingServer::SHADOW_CASTING_SETTING_ON;
	uint32_t _layers = 1;
	real_t _range_end = 0.f;
	real_t _shadow_range_begin = 0.f;
	real_t _shadow_range_end = 0.f;
	real_t _shadow_error = 0.f;
	std::vector<AABB> _shadow_error_exceptions;
	Transform3D _transform;
	RID _scenario;
	bool _visible = true;
	int _max_clusters = DEFAULT_MAX_CLUSTERS;
	Terrain3DClusterMesh::DebugColors _debug_colors = Terrain3DClusterMesh::COLORS_NONE;

	// Set by set_view()
	struct View {
		Culling culling = CULLING_NONE;
		Transform3D camera;
		Projection projection;
		real_t far = 0.f;
		real_t border = 0.f;
	};
	View _view;
	Ref<Terrain3DClusterCuller> _culler;

	Ref<Shader> _shader;
	Ref<ShaderMaterial> _material; // Used by surfaces without another
	Ref<ShaderMaterial> _late_material;
	HashMap<uint64_t, Ref<Shader>> _shaders; // For copies of other materials, from their code key
	HashMap<uint64_t, Ref<Shader>> _late_shaders;
	Ref<Shader> _shadow_shaders[3]; // For each cull mode
	Ref<ArrayMesh> _empty_mesh; // As many vertices as the largest cluster
	AABB _mesh_aabb;
	std::vector<Surface> _surfaces;

	// Written by the render thread
	std::atomic<int> _drawn_clusters{ 0 };
	std::atomic<int> _drawn_triangles{ 0 };
	std::atomic<int> _wanted_clusters{ 0 };
	PackedByteArray _read_draws;

	Ref<Texture2DRD> _index_texture;
	Ref<Texture2DRD> _vertex_texture;
	Ref<Texture2DRD> _attribute_texture;
	Ref<Texture2DRD> _extra_texture;

	bool _gpu_has_shaders = false;
	RID _gpu_indices;
	RID _gpu_vertices;
	RID _gpu_attributes;
	RID _gpu_extras;
	RID _gpu_clusters;
	RID _gpu_groups;
	RID _gpu_instances;
	RID _gpu_counts;
	RID _gpu_unused; // Bound in place of lists that aren't needed
	RID _gpu_culling;
	RID _gpu_commands; // For indirect dispatches
	int _gpu_commands_size = 0;
	std::vector<std::pair<RID, int>> _gpu_rejected; // Buffer and size for each surface
	int _gpu_instance_count = 0;
	bool _gpu_is_reading = false;
	// Of the last update, to add late clusters while rendering
	TypedArray<RID> _gpu_multimeshes;
	PackedInt32Array _gpu_ranges;
	PackedByteArray _gpu_params;
	Transform3D _gpu_transform;
	View _gpu_view;
	uint32_t _gpu_view_flags = 0; // GpuCulling::flags of the last update

	void _create_empty_mesh();
	void _create_surfaces();
	void _free_surfaces();
	void _create_list(DrawList &r_list, const ListType p_type);
	void _free_list(DrawList &r_list);
	void _update_lists(const bool p_shrink = false);
	void _allocate_list(DrawList &r_list, const int p_max_draws);
	void _update_visibility();
	void _update_materials();
	void _set_list_material(DrawList &r_list, const Ref<ShaderMaterial> &p_material) const;
	void _set_cluster_textures(const Ref<ShaderMaterial> &p_material) const;

	void _gpu_set_mesh(const Dictionary &p_buffers, const Ref<RefCounted> &p_self);
	void _gpu_set_instances(const PackedByteArray &p_data, const int p_count, const Ref<RefCounted> &p_self);
	void _gpu_update(const TypedArray<RID> &p_multimeshes, const PackedInt32Array &p_ranges, const PackedByteArray &p_params, const Array &p_view, const Ref<RefCounted> &p_self);
	void _gpu_select(const Terrain3DClusterCuller::GpuCulling &p_culling, const RID &p_pyramid, const bool p_late);
	std::vector<RID> _gpu_create_finish_sets(const ListType p_type) const;
	void _gpu_finish(const int64_t p_list, const ListType p_type, const std::vector<RID> &p_sets) const;
	RID _gpu_get_rejected(const int p_surface);
	void _gpu_request_counts();
	static void _gpu_counts_read(const PackedByteArray &p_data, const PackedInt32Array &p_max_draws, const int64_t p_renderer_id);
	void _gpu_read_draws(const TypedArray<RID> &p_multimeshes, const PackedInt32Array &p_max_draws, const Ref<RefCounted> &p_self);
	static void _gpu_free(const TypedArray<RID> &p_rids, const bool p_release_shaders);

	PackedByteArray _read_draws_of(const std::vector<ListType> &p_types);
	TypedArray<PackedInt32Array> _read_list(const bool p_shadow);

public:
	static constexpr int DRAW_SIZE = 80; // Bytes in one MultiMesh instance with colors and custom data

	Terrain3DClusterRenderer();
	~Terrain3DClusterRenderer();

	static bool is_supported();
	static void set_timestamps_enabled(const bool p_enabled); // For measuring

	void set_cluster_mesh(const Ref<Terrain3DClusterMesh> &p_mesh);
	Ref<Terrain3DClusterMesh> get_cluster_mesh() const { return _cluster_mesh; }
	void set_instances(const TypedArray<Transform3D> &p_instances);
	TypedArray<Transform3D> get_instances() const { return _instances; }
	// Faster than set_instances(), and allows colors. p_data is an array of GpuInstance
	void set_instance_data(const PackedByteArray &p_data, const AABB &p_aabb);
	int get_instance_count() const { return _instance_count; }
	static GpuInstance make_instance(const Transform3D &p_transform, const Color &p_color, const Vector3 &p_center);
	// Materials to copy for each surface. Only StandardMaterial3D and ORMMaterial3D, see Terrain3DClusterMaterial
	void set_materials(const TypedArray<Material> &p_materials);
	TypedArray<Material> get_materials() const { return _materials; }
	void set_cast_shadows(const RenderingServer::ShadowCastingSetting p_setting);
	RenderingServer::ShadowCastingSetting get_cast_shadows() const { return _cast_shadows; }
	void set_layers(const uint32_t p_layers);
	uint32_t get_layers() const { return _layers; }
	// Distances from the camera at which instances are drawn and cast shadows. 0 is no limit
	void set_visibility_range(const real_t p_end, const real_t p_shadow_begin, const real_t p_shadow_end);
	// Allowed at any distance in shadows, on top of the error given to update(). Not for instances that touch one of the
	// boxes, which are in global space
	void set_shadow_error(const real_t p_error, const std::vector<AABB> &p_exceptions = std::vector<AABB>());
	real_t get_shadow_error() const { return _shadow_error; }
	const std::vector<AABB> &get_shadow_error_exceptions() const { return _shadow_error_exceptions; }
	void teleport(); // Call after instances have jumped, so they don't get motion blur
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

	// What the camera sees for the next update(), so other clusters aren't drawn. Call every frame, after
	// Terrain3DClusterCuller::prepare(). Without a culler everything is drawn. p_border is how much more than the camera
	// sees is drawn, in units of half the screen
	void set_view(const Ref<Terrain3DClusterCuller> &p_culler, const Culling p_culling, const Transform3D &p_camera, const Projection &p_projection, const real_t p_far, const real_t p_border);
	Culling get_culling() const { return _view.culling; }
	// Used by Terrain3DClusterCuller on the render thread. Returns true if this isn't the view given to set_view()
	bool gpu_needs_depth() const { return _gpu_view.culling == CULLING_OCCLUSION; }
	bool gpu_add_late(const Terrain3DClusterCuller &p_culler, const Transform3D &p_camera, const Projection &p_projection, const bool p_has_depth, const bool p_is_single_view);

	// Picks the clusters to draw. Call every frame, or when the camera moves
	void update(const Vector3 &p_camera_position, const real_t p_error_per_distance, const real_t p_error = 0.f);

	// From a few frames ago
	int get_drawn_cluster_count() const { return _drawn_clusters; }
	int get_drawn_triangle_count() const { return _drawn_triangles; }
	// If more clusters were needed than get_max_clusters(), returns how many. Until there is more space, there is less detail
	int get_wanted_cluster_count() const { return _wanted_clusters; }
	// Waits for the GPU, so is slow. Returns a list of cluster ids for each instance
	TypedArray<PackedInt32Array> read_selection() { return _read_list(false); }
	TypedArray<PackedInt32Array> read_shadow_selection() { return _read_list(true); }
	int read_late_count(); // Of the visible clusters, how many were only noticed while rendering
	PackedByteArray read_draws(const bool p_shadow); // MultiMesh instances as written by the GPU, for all surfaces

protected:
	static void _bind_methods();
};

VARIANT_ENUM_CAST(Terrain3DClusterRenderer::Culling);

#endif // TERRAIN3D_CLUSTER_RENDERER_CLASS_H
