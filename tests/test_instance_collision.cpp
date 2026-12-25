// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#include <godot_cpp/classes/box_mesh.hpp>
#include <godot_cpp/classes/box_shape3d.hpp>
#include <godot_cpp/classes/collision_shape3d.hpp>
#include <godot_cpp/classes/packed_scene.hpp>

#include "terrain_3d.h"
#include "terrain_3d_assets.h"
#include "terrain_3d_data.h"
#include "terrain_3d_instance_collision.h"
#include "terrain_3d_instancer.h"
#include "tests.h"

using namespace Terrain3DTests;

namespace {

// True if mesh 0 has a collision shape at p_position. Reads the body rather than casting a ray, as
// queries don't see new shapes until the next physics step.
bool has_shape_at(Terrain3D *p_terrain, const Vector3 &p_position) {
	PhysicsServer3D *ps = PhysicsServer3D::get_singleton();
	const RID body = p_terrain->get_instance_collision()->get_body_rid(0);
	if (!body.is_valid()) {
		return false;
	}
	for (int i = 0; i < ps->body_get_shape_count(body); i++) {
		if (ps->body_get_shape_transform(body, i).origin.distance_to(p_position) < 0.01f) {
			return true;
		}
	}
	return false;
}

Ref<Terrain3DMeshAsset> create_box_asset() {
	Node3D *root = memnew(Node3D);
	root->set_name("Box");
	MeshInstance3D *mi = memnew(MeshInstance3D);
	Ref<BoxMesh> mesh;
	mesh.instantiate();
	mi->set_mesh(mesh);
	mi->set_name("BoxLOD0");
	root->add_child(mi);
	mi->set_owner(root);
	CollisionShape3D *cs = memnew(CollisionShape3D);
	Ref<BoxShape3D> shape;
	shape.instantiate();
	cs->set_shape(shape);
	root->add_child(cs);
	cs->set_owner(root);
	Ref<PackedScene> scene;
	scene.instantiate();
	scene->pack(root);
	memdelete(root);
	Ref<Terrain3DMeshAsset> asset;
	asset.instantiate();
	asset->set_scene_file(scene);
	return asset;
}

} // namespace

// Instance collision must follow instances when they're added, removed, or the origin shifts
void test_instance_collision(Terrain3D *p_terrain) {
	Terrain3D *terrain = create_test_terrain(p_terrain, 64, 2.f);
	terrain->set_collision_mode(Terrain3DCollision::DISABLED);
	Terrain3DInstanceCollision *collision = terrain->get_instance_collision();
	for (int x = -1; x <= 0; x++) {
		for (int y = -1; y <= 0; y++) {
			add_test_region(terrain, Vector2i(x, y));
		}
	}
	terrain->get_assets()->set_mesh_asset(0, create_box_asset());
	EXPECT_EQ(terrain->get_assets()->get_mesh_asset(0)->get_shape_count(), 1);

	Node3D *target = memnew(Node3D);
	terrain->add_child(target);
	target->set_global_position(Vector3(-10.f, 0.f, 10.f));
	terrain->set_collision_target(target);

	const Vector3 instance(-20.f, 5.f, 14.f);
	TypedArray<Transform3D> xforms;
	xforms.push_back(Transform3D(Basis(), instance));
	PackedColorArray colors;
	colors.push_back(Color(1.f, 1.f, 1.f));
	terrain->get_instancer()->add_transforms(0, xforms, colors, false);
	EXPECT_FALSE(has_shape_at(terrain, instance));
	collision->set_dirty();
	collision->update();
	EXPECT_TRUE(has_shape_at(terrain, instance));
	EXPECT_FALSE(has_shape_at(terrain, instance + Vector3(3.f, 0.f, 0.f)));

	// The game moves the target after shifting. Shapes must be right before and after that.
	const Vector3 shift = terrain->shift_origin(Vector3(1280.f, 0.f, -2560.f));
	EXPECT_EQ(shift, Vector3(1280.f, 0.f, -2560.f));
	EXPECT_TRUE(has_shape_at(terrain, instance + shift));
	EXPECT_FALSE(has_shape_at(terrain, instance));
	target->set_global_position(target->get_global_position() + shift);
	collision->set_dirty();
	collision->update();
	EXPECT_TRUE(has_shape_at(terrain, instance + shift));
	EXPECT_FALSE(has_shape_at(terrain, instance));

	// Disabling removes shapes, and enabling restores them
	collision->set_mode(Terrain3DInstanceCollision::INSTANCE_COLLISION_DISABLED);
	EXPECT_FALSE(has_shape_at(terrain, instance + shift));
	collision->set_mode(Terrain3DInstanceCollision::INSTANCE_COLLISION_DYNAMIC_GAME);
	collision->update();
	EXPECT_TRUE(has_shape_at(terrain, instance + shift));

	// Moving far away removes them
	target->set_global_position(shift + Vector3(120.f, 0.f, -120.f));
	collision->update();
	EXPECT_FALSE(has_shape_at(terrain, instance + shift));
	free_test_terrain(terrain);
}
