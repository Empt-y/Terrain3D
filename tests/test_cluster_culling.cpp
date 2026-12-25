// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#include <functional>

#include <godot_cpp/classes/random_number_generator.hpp>
#include <godot_cpp/classes/sphere_mesh.hpp>

#include "terrain_3d.h"
#include "terrain_3d_assets.h"
#include "terrain_3d_cluster_culler.h"
#include "terrain_3d_cluster_renderer.h"
#include "tests.h"

using namespace Terrain3DTests;

// Tests that clusters which can be seen are never culled, in the same frame that they come into view. Everything in
// the test world is a box or an ellipsoid, so what is visible can be calculated exactly on the CPU

namespace {

using Renderer = Terrain3DClusterRenderer;
using Culler = Terrain3DClusterCuller;
using ClusterMesh = Terrain3DClusterMesh;

RenderingServer *rs() { return RenderingServer::get_singleton(); }

int effect_calls = 0;
void on_effect(const int p_type, Object *p_data) { effect_calls++; }

Ref<CompositorEffect> make_effect() {
	Ref<CompositorEffect> effect;
	effect.instantiate();
	rs()->compositor_effect_set_callback(effect->get_rid(), RenderingServer::COMPOSITOR_EFFECT_CALLBACK_TYPE_PRE_TRANSPARENT, callable_mp_static(&on_effect));
	return effect;
}

Ref<Compositor> make_compositor(const std::vector<Ref<CompositorEffect>> &p_effects) {
	Ref<Compositor> compositor;
	compositor.instantiate();
	TypedArray<CompositorEffect> effects;
	for (const Ref<CompositorEffect> &effect : p_effects) {
		effects.push_back(effect);
	}
	compositor->set_compositor_effects(effects);
	return compositor;
}

struct Stats {
	int frames = 0;
	int clusters = 0;
	int culled = 0;
	int late = 0;
	int late_frames = 0;
	int wrong = 0; // Culled, but visible
	int extra = 0; // Not in the selection without culling
	int views = 0; // Unexpected cameras
	int shadows = 0; // Frames with other shadows than without culling
};

struct CullingScene {
	SubViewport *viewport = nullptr;
	Camera3D *camera = nullptr;
	MeshInstance3D *wall = nullptr;
	Ref<Renderer> renderer;
	Ref<Culler> culler;
	Ref<ClusterMesh> mesh;
	real_t error = 0.002f;
	Renderer::Culling culling = Renderer::CULLING_OCCLUSION;

	CullingScene(Terrain3D *p_terrain, const Vector2i &p_size = Vector2i(301, 187)) {
		viewport = memnew(SubViewport);
		viewport->set_size(p_size);
		viewport->set_use_own_world_3d(true);
		viewport->set_update_mode(SubViewport::UPDATE_ALWAYS);
		camera = memnew(Camera3D);
		viewport->add_child(camera);
		wall = memnew(MeshInstance3D);
		Ref<BoxMesh> box;
		box.instantiate();
		box->set_size(Vector3(12.f, 8.f, 1.f));
		wall->set_mesh(box);
		viewport->add_child(wall);
		p_terrain->get_parent()->add_child(viewport);
		camera->set_far(500.f);
		camera->make_current();

		Ref<SphereMesh> sphere;
		sphere.instantiate();
		sphere->set_radius(1.f);
		sphere->set_height(2.f);
		sphere->set_radial_segments(96);
		sphere->set_rings(48);
		mesh.instantiate();
		mesh->build(sphere);
		renderer.instantiate();
		renderer->set_scenario(viewport->find_world_3d()->get_scenario());
		renderer->set_cluster_mesh(mesh);
		renderer->set_instances(make_instances());
		culler = Culler::acquire(viewport->find_world_3d());
	}

	~CullingScene() {
		renderer.unref();
		Culler::release(culler);
		culler.unref();
		remove_from_tree(viewport);
		memdelete(viewport);
	}

	// Scaled, stretched, sheared and mirrored
	static TypedArray<Transform3D> make_instances() {
		Ref<RandomNumberGenerator> rng;
		rng.instantiate();
		rng->set_seed(5);
		TypedArray<Transform3D> transforms;
		for (int i = 0; i < 60; i++) {
			Basis basis = Basis(Vector3(rng->randf_range(-1.f, 1.f), 1.f, rng->randf_range(-1.f, 1.f)).normalized(), rng->randf_range(0.f, 6.f));
			switch (i % 5) {
				case 1:
					basis = basis.scaled(V3(rng->randf_range(.2f, 3.f)));
					break;
				case 2:
					basis = basis.scaled(Vector3(rng->randf_range(.2f, 3.f), rng->randf_range(.2f, 3.f), 1.f));
					break;
				case 3:
					basis = Basis(Vector3(1.f, 0.f, 0.f), Vector3(rng->randf_range(-2.f, 2.f), 1.f, .5f), Vector3(0.f, rng->randf_range(-1.f, 1.f), 1.f)) * basis;
					break;
				case 4:
					basis = basis.scaled(Vector3(-1.f, 1.f, rng->randf_range(.5f, 2.f)));
					break;
			}
			transforms.push_back(Transform3D(basis, Vector3(rng->randf_range(-15.f, 15.f), rng->randf_range(-6.f, 6.f), rng->randf_range(-30.f, 0.f))));
		}
		return transforms;
	}

	void update(const Renderer::Culling p_culling) {
		culler->prepare(viewport->get_instance_id(), { camera });
		const Vector2 size = Vector2(viewport->get_size()) * viewport->get_scaling_3d_scale();
		renderer->set_view(culler, p_culling, camera->get_camera_transform(), camera->get_camera_projection(), camera->get_far() * 1.01f, .01f + 4.f / MIN(size.x, size.y));
		const bool is_orthogonal = camera->get_projection() == Camera3D::PROJECTION_ORTHOGONAL;
		renderer->update(camera->get_camera_transform().origin, is_orthogonal ? 0.f : error, is_orthogonal ? error * 10.f : 0.f);
	}

	// Godot only tells the RenderingServer about moved nodes between frames
	void send_transforms() {
		camera->force_update_transform();
		wall->force_update_transform();
	}

	void draw() {
		update(culling);
		send_transforms();
		rs()->force_draw(false);
	}

	void look(const Vector3 &p_from, const Vector3 &p_to) {
		camera->look_at_from_position(p_from, p_to);
	}

	// If a point on the surface of an instance is certainly visible to a camera
	bool is_visible(const Camera3D *p_camera, const int p_instance, const Vector3 &p_local, const std::vector<Transform3D> &p_transforms) const {
		const Vector3 point = p_transforms[p_instance].xform(p_local);
		const Transform3D view = p_camera->get_camera_transform();
		const Vector3 in_view = view.affine_inverse().xform(point);
		if (-in_view.z < p_camera->get_near() * 1.01f || -in_view.z > p_camera->get_far() * .99f) {
			return false;
		}
		const Vector4 clip = p_camera->get_camera_projection().xform(Vector4(in_view.x, in_view.y, in_view.z, 1.f));
		if (Math::abs(clip.x / clip.w) > .98f || Math::abs(clip.y / clip.w) > .98f) {
			return false;
		}
		const Vector3 back = view.basis.get_column(2);
		const bool is_orthogonal = p_camera->get_projection() == Camera3D::PROJECTION_ORTHOGONAL;
		const Vector3 from = is_orthogonal ? point + back * (-in_view.z - p_camera->get_near()) : view.origin - (view.origin - point).normalized() * p_camera->get_near();
		if (wall->is_visible()) {
			const Transform3D to_wall = wall->get_global_transform().affine_inverse();
			if (AABB(Vector3(-6.f, -4.f, -.5f), Vector3(12.f, 8.f, 1.f)).grow(.05f).intersects_segment(to_wall.xform(from), to_wall.xform(point))) {
				return false;
			}
		}
		for (size_t i = 0; i < p_transforms.size(); i++) {
			const Transform3D inverse = p_transforms[i].affine_inverse();
			const Vector3 a = inverse.xform(from);
			const Vector3 b = int(i) == p_instance ? p_local : inverse.xform(point);
			if (int(i) == p_instance) {
				if ((a - b).normalized().dot(b.normalized()) < .15f) {
					return false; // On the other side, or almost
				}
				continue;
			}
			// The closest point of the line to the center
			const Vector3 line = b - a;
			const real_t t = CLAMP(-a.dot(line) / line.length_squared(), 0.f, 1.f);
			if ((a + line * t).length() < 1.05f) {
				return false;
			}
		}
		return true;
	}

	void check_frame(const TypedArray<PackedInt32Array> &p_all, const TypedArray<PackedInt32Array> &p_drawn, Stats &r_stats, const Camera3D *p_camera = nullptr) const {
		std::vector<Transform3D> transforms;
		const TypedArray<Transform3D> instances = renderer->get_instances();
		for (int i = 0; i < instances.size(); i++) {
			transforms.push_back(renderer->get_transform() * Transform3D(instances[i]));
		}
		r_stats.frames++;
		for (int i = 0; i < p_all.size(); i++) {
			const PackedInt32Array all = p_all[i];
			const PackedInt32Array drawn = i < p_drawn.size() ? PackedInt32Array(p_drawn[i]) : PackedInt32Array();
			r_stats.clusters += all.size();
			for (const int id : drawn) {
				r_stats.extra += !all.has(id);
			}
			for (const int id : all) {
				if (drawn.has(id)) {
					continue;
				}
				r_stats.culled++;
				const ClusterMesh::Cluster &cluster = mesh->get_clusters()[id];
				for (int v = 0; v < cluster.triangle_count * 3; v++) {
					if (is_visible(p_camera ? p_camera : camera, i, mesh->get_vertices()[mesh->get_indices()[cluster.index_offset + v]], transforms)) {
						r_stats.wrong++;
						break;
					}
				}
			}
		}
	}

	// Draws one frame, and compares it with the same frame without culling
	void check(Stats &r_stats) {
		const int views = culler->get_late_view_count();
		draw();
		const TypedArray<PackedInt32Array> drawn = renderer->read_selection();
		const TypedArray<PackedInt32Array> shadows = renderer->read_shadow_selection();
		const int late = renderer->read_late_count();
		r_stats.late += late;
		r_stats.views += culler->get_late_view_count() - views;
		r_stats.late_frames += late > 0;
		// Without drawing, so the depth of the last frame stays
		reference.instantiate();
		reference->set_cluster_mesh(mesh);
		reference->set_instances(renderer->get_instances());
		reference->set_transform(renderer->get_transform());
		const bool is_orthogonal = camera->get_projection() == Camera3D::PROJECTION_ORTHOGONAL;
		reference->update(camera->get_camera_transform().origin, is_orthogonal ? 0.f : error, is_orthogonal ? error * 10.f : 0.f);
		r_stats.shadows += reference->read_shadow_selection() != shadows;
		check_frame(reference->read_selection(), drawn, r_stats);
		reference.unref();
	}
	Ref<Renderer> reference;
};

void check_stats(const String &p_name, const Stats &p_stats, const int p_line, const bool p_expect_late = true, const bool p_expect_culled = true) {
	UtilityFunctions::print(p_name, ": ", p_stats.frames, " frames, ", p_stats.clusters, " clusters, ", p_stats.culled, " culled, ", p_stats.late, " late in ", p_stats.late_frames, " frames, ", p_stats.wrong, " visible but culled");
	checks += 6;
	if (p_stats.views > 0) {
		fail(p_name + String(": The camera wasn't recognized"), __FILE__, p_line);
	}
	if (p_stats.wrong > 0) {
		fail(p_name + String(": Culled visible clusters"), __FILE__, p_line);
	}
	if (p_stats.extra > 0) {
		fail(p_name + String(": Drew clusters that weren't picked"), __FILE__, p_line);
	}
	if (p_stats.shadows > 0) {
		fail(p_name + String(": Shadows changed"), __FILE__, p_line);
	}
	if (p_expect_culled && p_stats.culled < p_stats.clusters / 10) {
		fail(p_name + String(": Almost nothing was culled"), __FILE__, p_line);
	}
	if (p_expect_late && p_stats.late == 0) {
		fail(p_name + String(": Nothing was late, so this tests nothing"), __FILE__, p_line);
	}
}

// Every frame has another camera and wall, so the depth of the last frame is always wrong
void check_jumps(CullingScene &p_scene, const String &p_name, const int p_line, const int p_frames = 25, const bool p_expect_late = true) {
	Ref<RandomNumberGenerator> rng;
	rng.instantiate();
	rng->set_seed(9);
	Stats stats;
	p_scene.draw();
	p_scene.draw();
	for (int i = 0; i < p_frames; i++) {
		const Vector3 from(rng->randf_range(-12.f, 12.f), rng->randf_range(-3.f, 6.f), i % 4 == 0 ? rng->randf_range(-25.f, -5.f) : rng->randf_range(8.f, 25.f));
		p_scene.look(from, Vector3(rng->randf_range(-8.f, 8.f), 0.f, -15.f));
		p_scene.wall->set_transform(Transform3D(Basis(V3_UP, rng->randf_range(-.5f, .5f)), Vector3(rng->randf_range(-8.f, 8.f), 0.f, 4.f)));
		p_scene.check(stats);
	}
	check_stats(p_name, stats, p_line, p_expect_late);
}

void test_views(Terrain3D *p_terrain) {
	{
		CullingScene scene(p_terrain);
		check_jumps(scene, "Perspective", __LINE__, 60);
		scene.camera->set_frustum(.08f, Vector2(.03f, -.02f), .05f, 500.f);
		check_jumps(scene, "Off center", __LINE__);
		scene.camera->set_orthogonal(15.f, .05f, 500.f);
		check_jumps(scene, "Orthogonal", __LINE__);
		scene.camera->set_perspective(100.f, 3.f, 60.f); // Cuts through instances
		check_jumps(scene, "Large near plane", __LINE__);
		scene.camera->set_perspective(75.f, .05f, 500.f);
		scene.renderer->set_transform(Transform3D(Basis(V3_UP, .3f).scaled(Vector3(1.f, .8f, 1.2f)), Vector3(2.f, 1.f, -3.f)));
		check_jumps(scene, "Moved", __LINE__);
	}
	for (const Vector2i &size : { Vector2i(256, 256), Vector2i(1023, 77), Vector2i(65, 513), Vector2i(8, 5) }) {
		CullingScene scene(p_terrain, size);
		check_jumps(scene, String("Size ") + String(size), __LINE__, 12, size.x > 8);
	}
	for (const Viewport::MSAA msaa : { Viewport::MSAA_2X, Viewport::MSAA_4X, Viewport::MSAA_8X }) {
		CullingScene scene(p_terrain);
		scene.viewport->set_msaa_3d(msaa);
		check_jumps(scene, String("MSAA ") + String::num_int64(1 << int(msaa)), __LINE__, 12);
	}
	for (const real_t scale : { .37f, .77f, 1.5f }) {
		CullingScene scene(p_terrain);
		scene.viewport->set_scaling_3d_scale(scale);
		check_jumps(scene, String("Scale ") + String::num(scale), __LINE__, 12);
	}
	{
		CullingScene scene(p_terrain);
		scene.viewport->set_use_taa(true);
		check_jumps(scene, "TAA", __LINE__, 12);
		scene.viewport->set_use_taa(false);
		scene.viewport->set_scaling_3d_mode(Viewport::SCALING_3D_MODE_FSR2);
		scene.viewport->set_scaling_3d_scale(.6f);
		check_jumps(scene, "FSR 2", __LINE__, 12);
	}
}

// Things that make the depth of the last frame useless. The first frame after must still be complete
void test_changes(Terrain3D *p_terrain) {
	CullingScene scene(p_terrain);
	const auto settle = [&]() {
		scene.look(Vector3(0.f, 0.f, 15.f), Vector3(0.f, 0.f, -15.f));
		scene.wall->set_transform(Transform3D(Basis(), Vector3(0.f, 0.f, 8.f)));
		scene.wall->set_visible(true);
		for (int i = 0; i < 3; i++) {
			scene.draw();
		}
		rs()->force_sync(); // This is set while drawing
		EXPECT_TRUE(scene.culler->is_running());
	};
	const auto check_change = [&](const String &p_name, const std::function<void()> &p_change, const int p_line, const bool p_expect_late = true) {
		settle();
		Stats stats;
		p_change();
		scene.check(stats);
		scene.check(stats);
		check_stats(p_name, stats, p_line, p_expect_late, false);
	};
	{
		settle();
		Stats stats;
		scene.check(stats);
		check_stats("Nothing changed", stats, __LINE__, false);
		EXPECT_EQ(stats.late, 0);
	}
	check_change("Wall removed", [&]() { scene.wall->set_visible(false); }, __LINE__);
	check_change("Camera cut", [&]() { scene.look(Vector3(20.f, 3.f, -40.f), Vector3(0.f, 0.f, -10.f)); }, __LINE__);
	check_change("Resized", [&]() {
		scene.viewport->set_size(Vector2i(411, 222));
		scene.wall->set_visible(false); }, __LINE__);
	check_change("Skipped frames", [&]() {
		scene.viewport->set_update_mode(SubViewport::UPDATE_DISABLED);
		scene.draw();
		scene.draw();
		scene.viewport->set_update_mode(SubViewport::UPDATE_ALWAYS);
		scene.wall->set_visible(false); }, __LINE__, false);
	check_change("Off and on again", [&]() {
		scene.culling = Renderer::CULLING_NONE;
		scene.draw();
		scene.culling = Renderer::CULLING_OCCLUSION;
		scene.wall->set_visible(false); }, __LINE__, false);
	check_change("Instances changed", [&]() {
		TypedArray<Transform3D> instances = CullingScene::make_instances();
		instances.resize(40);
		scene.renderer->set_instances(instances);
		scene.wall->set_visible(false); }, __LINE__);
	// Everything moves with the origin
	check_change("Origin shift", [&]() {
		const Vector3 offset(-2000.f, 0.f, 1000.f);
		scene.renderer->set_transform(Transform3D(Basis(), offset));
		scene.renderer->teleport();
		scene.culler->invalidate();
		scene.camera->set_position(scene.camera->get_position() + offset);
		scene.wall->set_position(scene.wall->get_position() + offset); }, __LINE__, false);
	scene.renderer->set_transform(Transform3D());
	check_change("Without telling the shift", [&]() { scene.renderer->set_transform(Transform3D(Basis(), Vector3(0.f, 14.f, 0.f))); }, __LINE__, false);
	scene.renderer->set_transform(Transform3D());
	Camera3D *other = memnew(Camera3D);
	other->set_far(500.f);
	scene.viewport->add_child(other);
	other->look_at_from_position(Vector3(-18.f, 5.f, 3.f), Vector3(0.f, 0.f, -15.f));
	check_change("Other camera", [&]() {
		other->make_current();
		SWAP(scene.camera, other); }, __LINE__);
	SWAP(scene.camera, other);
	scene.camera->make_current();
	check_change("Projection", [&]() { scene.camera->set_orthogonal(25.f, .05f, 500.f); }, __LINE__, false);
	scene.camera->set_perspective(75.f, .05f, 500.f);

	// The camera moves after clusters were picked, which nothing could have known
	settle();
	Stats stats;
	const int late_views = scene.culler->get_late_view_count();
	scene.update(Renderer::CULLING_OCCLUSION);
	scene.look(Vector3(20.f, 3.f, -40.f), Vector3(0.f, 0.f, -10.f));
	scene.send_transforms();
	rs()->force_draw(false);
	TypedArray<PackedInt32Array> drawn = scene.renderer->read_selection();
	EXPECT_EQ(scene.culler->get_late_view_count(), late_views + 1);
	settle();
	scene.look(Vector3(0.f, 0.f, 15.f), Vector3(0.f, 0.f, -15.f));
	Renderer::Culling none = Renderer::CULLING_NONE;
	scene.update(none);
	rs()->force_draw(false);
	const TypedArray<PackedInt32Array> all = scene.renderer->read_selection();
	scene.look(Vector3(20.f, 3.f, -40.f), Vector3(0.f, 0.f, -10.f));
	scene.check_frame(all, drawn, stats);
	check_stats("Moved after picking", stats, __LINE__, false, false);

	// A viewport that isn't known, which is drawn last
	settle();
	SubViewport *viewport = memnew(SubViewport);
	viewport->set_size(Vector2i(200, 150));
	viewport->set_world_3d(scene.viewport->find_world_3d());
	viewport->set_update_mode(SubViewport::UPDATE_ALWAYS);
	Camera3D *hidden = memnew(Camera3D);
	hidden->set_far(500.f);
	viewport->add_child(hidden);
	p_terrain->get_parent()->add_child(viewport);
	hidden->make_current();
	hidden->look_at_from_position(Vector3(20.f, 3.f, -40.f), Vector3(0.f, 0.f, -10.f));
	hidden->force_update_transform();
	scene.draw();
	stats = Stats();
	scene.check_frame(all, scene.renderer->read_selection(), stats, hidden);
	check_stats("Unknown viewport", stats, __LINE__, false, false);
	remove_from_tree(viewport);
	memdelete(viewport);
}

void test_compositors(Terrain3D *p_terrain) {
	CullingScene scene(p_terrain);
	const Ref<CompositorEffect> a = make_effect();
	const Ref<CompositorEffect> b = make_effect();
	const auto count_calls = [&]() {
		scene.look(Vector3(0.f, 0.f, 15.f), Vector3(0.f, 0.f, -15.f));
		scene.wall->set_transform(Transform3D(Basis(), Vector3(0.f, 0.f, 8.f)));
		for (int i = 0; i < 3; i++) {
			scene.draw();
		}
		rs()->force_sync();
		effect_calls = 0;
		Stats stats;
		scene.wall->set_position(Vector3(9.f, 0.f, 8.f));
		scene.check(stats);
		rs()->force_sync();
		const int calls = effect_calls; // Before drawing more
		EXPECT_EQ(stats.wrong, 0);
		EXPECT_TRUE(stats.late > 0);
		EXPECT_TRUE(scene.culler->is_running());
		return calls;
	};
	EXPECT_EQ(count_calls(), 0);
	const Ref<Compositor> compositor = make_compositor({ a });
	scene.camera->set_compositor(compositor);
	EXPECT_EQ(count_calls(), 1);
	compositor->set_compositor_effects(make_compositor({ a, b })->get_compositor_effects());
	EXPECT_EQ(count_calls(), 2);
	scene.camera->set_compositor(compositor); // Again, which replaces ours
	EXPECT_EQ(count_calls(), 2);
	b->set_enabled(false);
	EXPECT_EQ(count_calls(), 1);
	b->set_enabled(true);
	EXPECT_TRUE(scene.camera->get_compositor() == compositor);
	EXPECT_EQ(compositor->get_compositor_effects().size(), 2);

	// The one of the camera is used instead of the one of the world
	WorldEnvironment *environment = memnew(WorldEnvironment);
	environment->set_compositor(make_compositor({ a }));
	scene.viewport->add_child(environment);
	EXPECT_EQ(count_calls(), 2);
	scene.camera->set_compositor(Ref<Compositor>());
	EXPECT_EQ(count_calls(), 1);
	environment->set_compositor(make_compositor({ a, b }));
	EXPECT_EQ(count_calls(), 2);
	scene.camera->set_compositor(make_compositor({ a }));
	EXPECT_EQ(count_calls(), 1);

	// Without culling, everything is as the user has set it
	const auto count_restored = [&]() {
		scene.renderer->set_view(Ref<Culler>(), Renderer::CULLING_NONE, Transform3D(), Projection(), 0.f, 0.f);
		Culler::release(scene.culler);
		scene.culler.unref();
		rs()->force_sync();
		effect_calls = 0;
		rs()->force_draw(false);
		rs()->force_sync();
		const int calls = effect_calls;
		scene.culler = Culler::acquire(scene.viewport->find_world_3d());
		return calls;
	};
	EXPECT_EQ(count_restored(), 1);
	EXPECT_EQ(count_calls(), 1);
	scene.camera->set_compositor(Ref<Compositor>());
	EXPECT_EQ(count_calls(), 2);
	EXPECT_EQ(count_restored(), 2);
	remove_from_tree(environment);
	memdelete(environment);
	EXPECT_EQ(count_calls(), 0);
	EXPECT_EQ(count_restored(), 0);

	// Two users of the same world
	const Ref<Culler> second = Culler::acquire(scene.viewport->find_world_3d());
	EXPECT_TRUE(second == scene.culler);
	Culler::release(second);
	EXPECT_EQ(count_calls(), 0);
}

void test_contains_view() {
	const Transform3D camera(Basis(V3_UP, .3f), Vector3(100.f, 5.f, 3.f));
	const Projection p = Projection::create_perspective(75.f, 1.6f, .05f, 1000.f);
	EXPECT_TRUE(Culler::contains_view(camera, p, .01f, camera, p));
	EXPECT_FALSE(Culler::contains_view(camera, p, .01f, camera.translated(Vector3(0.f, 0.f, .01f)), p));
	EXPECT_FALSE(Culler::contains_view(camera, p, .01f, Transform3D(camera.basis.rotated(V3_UP, .01f), camera.origin), p));
	EXPECT_FALSE(Culler::contains_view(camera, p, .01f, camera, Projection::create_perspective(78.f, 1.6f, .05f, 1000.f)));
	EXPECT_TRUE(Culler::contains_view(camera, p, .01f, camera, Projection::create_perspective(70.f, 1.6f, .05f, 1000.f)));
	EXPECT_FALSE(Culler::contains_view(camera, p, .01f, camera, Projection::create_perspective(75.f, 1.7f, .05f, 1000.f)));
	const Projection o = Projection::create_orthogonal(-8.f, 8.f, -5.f, 5.f, .05f, 100.f);
	EXPECT_FALSE(Culler::contains_view(camera, p, .01f, camera, o));
	EXPECT_TRUE(Culler::contains_view(camera, o, .01f, camera, o));
	EXPECT_FALSE(Culler::contains_view(camera, o, .01f, camera, Projection::create_orthogonal(-8.f, 9.f, -5.f, 5.f, .05f, 100.f)));
}

} // namespace

void test_cluster_culling(Terrain3D *p_terrain) {
	test_contains_view();
	if (!Renderer::is_supported() || RS->get_current_rendering_method() != "forward_plus") {
		UtilityFunctions::print("The rest is skipped, as it needs the Forward+ renderer. Don't use --headless to run it");
		return;
	}
	test_views(p_terrain);
	test_changes(p_terrain);
	test_compositors(p_terrain);
}
