// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#ifndef TERRAIN3D_CLUSTER_CULLER_CLASS_H
#define TERRAIN3D_CLUSTER_CULLER_CLASS_H

#include <atomic>
#include <vector>

#include "constants.h"

class Terrain3DClusterRenderer;

/* Finds clusters that are hidden behind other things, for all Terrain3DClusterRenderers in a world.
 *
 * - Before a frame, renderers test their clusters against the depth of the last frame. Hidden ones aren't drawn.
 * - After all opaque objects are drawn, a compositor effect makes a depth pyramid of this frame, and renderers test the
 *   hidden clusters again. The ones that are visible after all are drawn with the transparent objects. So clusters
 *   never appear late, and the depth of the last frame can be completely wrong.
 * - The effect also sees which camera is used. If it sees more than the one that clusters were picked for, all that
 *   it sees are drawn late.
 *
 * Godot uses the compositor of the camera, or of the world if the camera has none. This makes its own for either,
 * with the effects the user has set, and gives them only to the RenderingServer. So nodes and resources of the user
 * never change. Functions named _gpu_* run on the render thread, and only they use variables with that name.
 */

class Terrain3DClusterCuller : public RefCounted {
	GDCLASS(Terrain3DClusterCuller, RefCounted);
	CLASS_NAME();

public:
	static constexpr int MAX_DEPTH_LEVELS = 16; // Matches cluster_common.glsl
	static constexpr int MAX_LIGHTS = 16; // Also

	// Matches cluster_common.glsl, where it is explained
	struct GpuCulling {
		float planes[5][4];
		float view[3][4];
		float projection[4];
		float projection_offset[4];
		float depth_size[2];
		float near;
		float margin;
		uint32_t flags;
		uint32_t depth_levels;
		uint32_t light_count;
		uint32_t pad;
		uint32_t depth_offsets[MAX_DEPTH_LEVELS];
		float lights[MAX_LIGHTS][2][4];
	};
	enum CullingFlags {
		CULL_FLAG_FRUSTUM = 1,
		CULL_FLAG_OCCLUSION = 2,
		CULL_FLAG_ORTHOGONAL = 4,
	};

private:
	// A compositor on the server, with the effects of the user's and our own
	struct Installed {
		RID compositor;
		RID user_compositor;
		Array effects;
		uint64_t camera_id = 0;
	};

	Ref<World3D> _world;
	RID _effect;
	Installed _world_compositor;
	Installed _camera_compositor;
	HashSet<uint64_t> _users; // That have prepared this frame
	std::atomic<bool> _is_running{ false }; // If the effect ran in the last frame
	bool _was_running = false;
	std::atomic<int> _late_views{ 0 };

	std::vector<Ref<RefCounted>> _gpu_renderers; // Updated for this frame
	bool _gpu_has_run = false;
	bool _gpu_has_shaders = false;
	RID _gpu_pyramid;
	int _gpu_pyramid_size = 0;
	bool _gpu_is_valid = false; // If the pyramid has the depth of the last frame
	Transform3D _gpu_camera;
	Projection _gpu_projection;
	Vector2i _gpu_depth_size;
	std::vector<int> _gpu_depth_offsets;

	Ref<Compositor> _get_world_compositor() const;
	bool _install(Installed &r_installed, const Ref<Compositor> &p_user_compositor) const;
	void _remove_from_camera();
	void _remove();

	void _gpu_begin_frame(const Ref<RefCounted> &p_self);
	void _gpu_render_callback(const int p_type, Object *p_render_data);
	bool _gpu_make_pyramid(RenderSceneBuffersRD *p_buffers);
	void _gpu_invalidate(const Ref<RefCounted> &p_self) { _gpu_is_valid = false; }
	void _gpu_free(const Ref<RefCounted> &p_self);

public:
	Terrain3DClusterCuller() {}
	~Terrain3DClusterCuller() {}

	// Shared by all users in the same world. Each must release it
	static Ref<Terrain3DClusterCuller> acquire(const Ref<World3D> &p_world);
	static void release(const Ref<Terrain3DClusterCuller> &p_culler);

	// Call before each frame, before updating renderers
	void prepare(const uint64_t p_user_id, const std::vector<Camera3D *> &p_cameras);
	void invalidate(); // Call after things have jumped, so the depth of the last frame isn't used
	bool is_running() const { return _is_running; }
	int get_late_view_count() const { return _late_views; } // Views that weren't of the expected camera, for tests

	// Only for the render thread
	void gpu_add_renderer(const Ref<RefCounted> &p_renderer) { _gpu_renderers.push_back(p_renderer); }
	bool gpu_can_use_last_depth() const { return _is_running && _gpu_is_valid; }
	RID gpu_get_pyramid() const { return _gpu_pyramid; }
	void gpu_set_occlusion(const Transform3D &p_transform, GpuCulling &r_culling) const;
	static void gpu_set_frustum(const Transform3D &p_transform, const Transform3D &p_camera, const Projection &p_projection, const real_t p_far, const real_t p_border, GpuCulling &r_culling);
	// If the first camera sees everything that the second sees. p_border is how much wider the first is, in units of half the screen
	static bool contains_view(const Transform3D &p_camera, const Projection &p_projection, const real_t p_border, const Transform3D &p_other_camera, const Projection &p_other_projection);

protected:
	static void _bind_methods() {}
};

#endif // TERRAIN3D_CLUSTER_CULLER_CLASS_H
