// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#include <map>

#include "logger.h"
#include "terrain_3d_cluster_culler.h"
#include "terrain_3d_cluster_gpu.h"
#include "terrain_3d_cluster_renderer.h"

using namespace Terrain3DClusterGpu;

namespace {

struct DepthParams { // Matches cluster_depth.glsl
	int32_t source_size[2];
	int32_t source_offset;
	int32_t offset;
	int32_t samples;
	int32_t pad[3];
};

struct Shared {
	Ref<Terrain3DClusterCuller> culler;
	int users = 0;
};
std::map<uint64_t, Shared> *cullers = nullptr; // By world. Not created until needed, as with other Godot types

bool is_orthogonal(const Projection &p_projection) {
	return p_projection.columns[2][3] == 0.f;
}

} // namespace

///////////////////////////
// Private Functions
///////////////////////////

// The first WorldEnvironment in the tree is used, in the same way as Godot does it
Ref<Compositor> Terrain3DClusterCuller::_get_world_compositor() const {
	SceneTree *tree = cast_to<SceneTree>(Engine::get_singleton()->get_main_loop());
	const WorldEnvironment *node = tree ? cast_to<WorldEnvironment>(tree->get_first_node_in_group("_world_compositor_" + String::num_int64(_world->get_scenario().get_id()))) : nullptr;
	return node ? node->get_compositor() : Ref<Compositor>();
}

// Returns true if it must be given to the camera or world
bool Terrain3DClusterCuller::_install(Installed &r_installed, const Ref<Compositor> &p_user_compositor) const {
	const RID user_rid = p_user_compositor.is_valid() ? p_user_compositor->get_rid() : RID();
	Array effects;
	effects.push_back(_effect);
	if (p_user_compositor.is_valid()) {
		const TypedArray<CompositorEffect> user_effects = p_user_compositor->get_compositor_effects();
		for (int i = 0; i < user_effects.size(); i++) {
			const Ref<CompositorEffect> effect = user_effects[i];
			if (effect.is_valid()) {
				effects.push_back(effect->get_rid());
			}
		}
	}
	const bool is_new = !r_installed.compositor.is_valid() || r_installed.user_compositor != user_rid;
	if (!r_installed.compositor.is_valid()) {
		r_installed.compositor = RS->compositor_create();
	}
	if (r_installed.effects != effects) {
		RS->compositor_set_compositor_effects(r_installed.compositor, effects);
		r_installed.effects = effects;
	}
	r_installed.user_compositor = user_rid;
	return is_new;
}

void Terrain3DClusterCuller::_remove_from_camera() {
	const Camera3D *camera = cast_to<Camera3D>(ObjectDB::get_instance(_camera_compositor.camera_id));
	if (camera) {
		const Ref<Compositor> user_compositor = camera->get_compositor();
		RS->camera_set_compositor(camera->get_camera_rid(), user_compositor.is_valid() ? user_compositor->get_rid() : RID());
	}
	if (_camera_compositor.compositor.is_valid()) {
		RS->free_rid(_camera_compositor.compositor);
	}
	_camera_compositor = Installed();
}

void Terrain3DClusterCuller::_remove() {
	_remove_from_camera();
	const Ref<Compositor> user_compositor = _get_world_compositor();
	RS->scenario_set_compositor(_world->get_scenario(), user_compositor.is_valid() ? user_compositor->get_rid() : RID());
	if (_world_compositor.compositor.is_valid()) {
		RS->free_rid(_world_compositor.compositor);
	}
	_world_compositor = Installed();
	if (_effect.is_valid()) {
		RS->free_rid(_effect);
		_effect = RID();
		// Godot 4.8 crashes if a compositor is created before the render thread has freed this
		RS->force_sync();
	}
	// Holds a reference, so this is still there for frames that are waiting to be drawn
	RS->call_on_render_thread(callable_mp(this, &Terrain3DClusterCuller::_gpu_free).bind(Ref<RefCounted>(this)));
}

void Terrain3DClusterCuller::_gpu_begin_frame(const Ref<RefCounted> &p_self) {
	_gpu_renderers.clear();
	_is_running = _gpu_has_run;
	_gpu_has_run = false;
}

void Terrain3DClusterCuller::_gpu_render_callback(const int p_type, Object *p_render_data) {
	const RenderData *data = cast_to<RenderData>(p_render_data);
	RenderSceneData *scene_data = data ? data->get_render_scene_data() : nullptr;
	const Ref<RenderSceneBuffersRD> buffers = data ? data->get_render_scene_buffers() : Ref<RenderSceneBuffers>();
	if (!scene_data || _gpu_renderers.empty()) {
		return;
	}
	const bool is_single_view = scene_data->get_view_count() == 1;
	_gpu_camera = scene_data->get_cam_transform();
	_gpu_projection = scene_data->get_cam_projection();
	RenderingDevice *rd = RS->get_rendering_device();
	add_timestamp(rd, "Terrain3D Retest Begin");
	bool needs_depth = false;
	for (const Ref<RefCounted> &ref : _gpu_renderers) {
		needs_depth = needs_depth || cast_to<Terrain3DClusterRenderer>(ref.ptr())->gpu_needs_depth();
	}
	_gpu_is_valid = needs_depth && is_single_view && buffers.is_valid() && _gpu_make_pyramid(buffers.ptr());
	add_timestamp(rd, "Terrain3D Retest Depth");
	for (const Ref<RefCounted> &ref : _gpu_renderers) {
		Terrain3DClusterRenderer *renderer = cast_to<Terrain3DClusterRenderer>(ref.ptr());
		if (renderer->gpu_add_late(*this, _gpu_camera, _gpu_projection, _gpu_is_valid, is_single_view)) {
			_late_views++;
		}
	}
	add_timestamp(rd, "Terrain3D Retest End");
	_gpu_has_run = true;
}

bool Terrain3DClusterCuller::_gpu_make_pyramid(RenderSceneBuffersRD *p_buffers) {
	RenderingDevice *rd = RS->get_rendering_device();
	if (!_gpu_has_shaders) {
		_gpu_has_shaders = true;
		acquire_shaders(rd);
	}
	const Vector2i size = p_buffers->get_internal_size();
	const bool is_multisampled = p_buffers->get_msaa_3d() != RenderingServer::VIEWPORT_MSAA_DISABLED;
	const RID depth = p_buffers->get_depth_texture(is_multisampled);
	const ShaderId first_shader = is_multisampled ? SHADER_DEPTH_MULTISAMPLED : SHADER_DEPTH_FIRST;
	if (!depth.is_valid() || size.x < 1 || size.y < 1 || !get_pipeline(first_shader).is_valid() || !get_pipeline(SHADER_DEPTH).is_valid()) {
		return false;
	}
	std::vector<Vector2i> sizes = { size };
	_gpu_depth_offsets.clear();
	int total = 0;
	do {
		sizes.push_back((sizes.back() + V2I(1)) / 2);
		_gpu_depth_offsets.push_back(total);
		total += sizes.back().x * sizes.back().y;
	} while (sizes.back() != V2I(1) && _gpu_depth_offsets.size() < MAX_DEPTH_LEVELS);
	if (total != _gpu_pyramid_size) {
		if (_gpu_pyramid.is_valid()) {
			rd->free_rid(_gpu_pyramid);
		}
		_gpu_pyramid = rd->storage_buffer_create(total * sizeof(float));
		_gpu_pyramid_size = total;
	}
	_gpu_depth_size = size;

	Ref<RDUniform> uniform;
	uniform.instantiate();
	uniform->set_uniform_type(RenderingDevice::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE);
	uniform->set_binding(0);
	uniform->add_id(get_nearest_sampler());
	uniform->add_id(depth);
	TypedArray<Ref<RDUniform>> uniforms;
	uniforms.push_back(uniform);
	const RID depth_set = rd->uniform_set_create(uniforms, get_shader(first_shader), 1);
	const RID first_set = create_uniform_set(rd, get_shader(first_shader), 0, { _gpu_pyramid });
	const RID level_set = create_uniform_set(rd, get_shader(SHADER_DEPTH), 0, { _gpu_pyramid });
	const int64_t list = rd->compute_list_begin();
	for (size_t i = 0; i < _gpu_depth_offsets.size(); i++) {
		rd->compute_list_bind_compute_pipeline(list, get_pipeline(i == 0 ? first_shader : SHADER_DEPTH));
		rd->compute_list_bind_uniform_set(list, i == 0 ? first_set : level_set, 0);
		if (i == 0) {
			rd->compute_list_bind_uniform_set(list, depth_set, 1);
		} else {
			rd->compute_list_add_barrier(list);
		}
		const DepthParams params = { { sizes[i].x, sizes[i].y }, i == 0 ? 0 : _gpu_depth_offsets[i - 1], _gpu_depth_offsets[i],
			1 << int(p_buffers->get_msaa_3d()), {} };
		rd->compute_list_set_push_constant(list, to_bytes(&params, 1), sizeof(DepthParams));
		rd->compute_list_dispatch(list, (sizes[i + 1].x + 7) / 8, (sizes[i + 1].y + 7) / 8, 1);
	}
	rd->compute_list_end();
	free_rids({ depth_set, first_set, level_set });
	return true;
}

void Terrain3DClusterCuller::_gpu_free(const Ref<RefCounted> &p_self) {
	_gpu_renderers.clear();
	_gpu_is_valid = false;
	free_rids({ _gpu_pyramid });
	_gpu_pyramid = RID();
	_gpu_pyramid_size = 0;
	if (_gpu_has_shaders) {
		_gpu_has_shaders = false;
		release_shaders(RS->get_rendering_device());
	}
}

///////////////////////////
// Public Functions
///////////////////////////

Ref<Terrain3DClusterCuller> Terrain3DClusterCuller::acquire(const Ref<World3D> &p_world) {
	if (!cullers) {
		cullers = new std::map<uint64_t, Shared>();
	}
	Shared &shared = (*cullers)[p_world->get_instance_id()];
	if (shared.culler.is_null()) {
		shared.culler.instantiate();
		shared.culler->_world = p_world;
	}
	shared.users++;
	return shared.culler;
}

void Terrain3DClusterCuller::release(const Ref<Terrain3DClusterCuller> &p_culler) {
	if (p_culler.is_null() || !cullers) {
		return;
	}
	const auto it = cullers->find(p_culler->_world->get_instance_id());
	if (it == cullers->end() || --it->second.users > 0) {
		return;
	}
	p_culler->_remove();
	cullers->erase(it);
	if (cullers->empty()) {
		delete cullers;
		cullers = nullptr;
	}
}

void Terrain3DClusterCuller::prepare(const uint64_t p_user_id, const std::vector<Camera3D *> &p_cameras) {
	if (_users.is_empty() || _users.has(p_user_id)) {
		_users.clear();
		RS->call_on_render_thread(callable_mp(this, &Terrain3DClusterCuller::_gpu_begin_frame).bind(Ref<RefCounted>(this)));
	}
	_users.insert(p_user_id);
	if (!_effect.is_valid()) {
		_effect = RS->compositor_effect_create();
		RS->compositor_effect_set_callback(_effect, RenderingServer::COMPOSITOR_EFFECT_CALLBACK_TYPE_POST_OPAQUE, callable_mp(this, &Terrain3DClusterCuller::_gpu_render_callback));
	}
	// Setting the same compositor again on a node replaces ours, without a way to notice. So always set it, but not in
	// the editor, as that would make it redraw all the time. There, do it once after our effect has stopped running
	const bool is_running = _is_running;
	const bool force = !Engine::get_singleton()->is_editor_hint() || (_was_running && !is_running);
	_was_running = is_running;

	if (_install(_world_compositor, _get_world_compositor()) || force) {
		RS->scenario_set_compositor(_world->get_scenario(), _world_compositor.compositor);
	}
	const Camera3D *camera = nullptr;
	for (const Camera3D *c : p_cameras) {
		if (c->get_compositor().is_valid()) {
			camera = c;
		}
	}
	const uint64_t camera_id = camera ? uint64_t(camera->get_instance_id()) : 0;
	if (_camera_compositor.camera_id != camera_id) {
		_remove_from_camera();
	}
	if (camera && (_install(_camera_compositor, camera->get_compositor()) || force)) {
		_camera_compositor.camera_id = camera_id;
		RS->camera_set_compositor(camera->get_camera_rid(), _camera_compositor.compositor);
	}
}

void Terrain3DClusterCuller::invalidate() {
	RS->call_on_render_thread(callable_mp(this, &Terrain3DClusterCuller::_gpu_invalidate).bind(Ref<RefCounted>(this)));
}

// p_transform moves the instances
void Terrain3DClusterCuller::gpu_set_occlusion(const Transform3D &p_transform, GpuCulling &r_culling) const {
	const Projection &p = _gpu_projection;
	const bool is_ortho = is_orthogonal(p);
	write_rows(_gpu_camera.affine_inverse() * p_transform, &r_culling.view[0][0]);
	const float projection[4] = { float(p.columns[0][0]), float(p.columns[1][1]), float(p.columns[2][0]), float(p.columns[2][1]) };
	const float offset[4] = { float(p.columns[3][0]), float(p.columns[3][1]), float(p.columns[2][2]), float(p.columns[3][2]) };
	memcpy(r_culling.projection, projection, sizeof(projection));
	memcpy(r_culling.projection_offset, offset, sizeof(offset));
	r_culling.depth_size[0] = float(_gpu_depth_size.x);
	r_culling.depth_size[1] = float(_gpu_depth_size.y);
	// Where the depth is 1. Things closer than this are cut, so their depth isn't known
	const float near = float(is_ortho ? (p.columns[3][2] - 1.f) / p.columns[2][2] : p.columns[3][2] / (p.columns[2][2] + 1.f));
	r_culling.near = near + Math::abs(near) * 0.001f;
	r_culling.margin = float(MAX(_gpu_camera.origin.length(), p_transform.origin.length()) * 1e-6 + 1e-6);
	r_culling.depth_levels = uint32_t(_gpu_depth_offsets.size());
	for (size_t i = 0; i < _gpu_depth_offsets.size(); i++) {
		r_culling.depth_offsets[i] = uint32_t(_gpu_depth_offsets[i]);
	}
	r_culling.flags |= CULL_FLAG_OCCLUSION | (is_ortho ? CULL_FLAG_ORTHOGONAL : 0);
}

void Terrain3DClusterCuller::gpu_set_frustum(const Transform3D &p_transform, const Transform3D &p_camera, const Projection &p_projection, const real_t p_far, const real_t p_border, GpuCulling &r_culling) {
	const Transform3D view = p_camera.affine_inverse() * p_transform;
	const Projection &p = p_projection;
	const bool is_ortho = is_orthogonal(p);
	const real_t limit = 1.f + p_border;
	for (int i = 0; i < 5; i++) {
		Vector3 normal(0.f, 0.f, 1.f); // The last is the far plane
		real_t offset = p_far;
		if (i < 4) {
			// -limit <= (scale * x + skew * z + shift) / w <= limit, where w is 1, or -z with perspective
			const int axis = i / 2;
			const real_t side = i % 2 == 0 ? 1.f : -1.f;
			normal = V3_ZERO;
			normal[axis] = side * p.columns[axis][axis];
			normal.z = side * p.columns[2][axis] - (is_ortho ? 0.f : limit);
			offset = side * p.columns[3][axis] + (is_ortho ? limit : 0.f);
		}
		const real_t length = normal.length();
		normal /= length;
		offset /= length;
		const Vector3 local = view.basis.xform_inv(normal); // Transposed, which is correct for any transform
		for (int j = 0; j < 3; j++) {
			r_culling.planes[i][j] = float(local[j]);
		}
		r_culling.planes[i][3] = float(normal.dot(view.origin) + offset);
	}
	r_culling.margin = float(MAX(p_camera.origin.length(), p_transform.origin.length()) * 1e-6 + 1e-6);
	r_culling.flags |= CULL_FLAG_FRUSTUM;
}

bool Terrain3DClusterCuller::contains_view(const Transform3D &p_camera, const Projection &p_projection, const real_t p_border, const Transform3D &p_other_camera, const Projection &p_other_projection) {
	const real_t distance = p_camera.origin.distance_to(p_other_camera.origin);
	if (!(distance <= 1e-5f + p_camera.origin.length() * 1e-6f) || is_orthogonal(p_projection) != is_orthogonal(p_other_projection)) {
		return false;
	}
	for (int i = 0; i < 3; i++) {
		if (!(p_camera.basis.get_column(i).distance_to(p_other_camera.basis.get_column(i)) <= 1e-4f)) {
			return false;
		}
	}
	// The sides of what each sees at a distance of 1, with a sign that depends on which way is up
	const bool is_ortho = is_orthogonal(p_projection);
	const auto get_sides = [&](const Projection &p_p, const int p_axis, const real_t p_limit) {
		const real_t shift = is_ortho ? -p_p.columns[3][p_axis] : p_p.columns[2][p_axis];
		const real_t a = (-p_limit + shift) / p_p.columns[p_axis][p_axis];
		const real_t b = (p_limit + shift) / p_p.columns[p_axis][p_axis];
		return Vector2(MIN(a, b), MAX(a, b));
	};
	for (int axis = 0; axis < 2; axis++) {
		const Vector2 outer = get_sides(p_projection, axis, 1.f + p_border);
		const Vector2 inner = get_sides(p_other_projection, axis, 1.f);
		if (!(outer.x <= inner.x && outer.y >= inner.y)) {
			return false;
		}
	}
	return true;
}
