// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#include <godot_cpp/classes/navigation_mesh.hpp>
#include <godot_cpp/classes/navigation_mesh_source_geometry_data3d.hpp>
#include <godot_cpp/classes/navigation_server3d.hpp>

#include "terrain_3d.h"
#include "tests.h"

using namespace Terrain3DTests;

namespace {

// Number of vertices Godot collects when it parses the scene to bake a navmesh
int parse_vertex_count(Terrain3D *p_terrain, const AABB &p_bounds) {
	Ref<NavigationMesh> nav_mesh;
	nav_mesh.instantiate();
	nav_mesh->set_filter_baking_aabb(p_bounds);
	// Excludes MeshInstance3Ds, as Godot would add the mouse picking quad inside Terrain3D
	nav_mesh->set_parsed_geometry_type(NavigationMesh::PARSED_GEOMETRY_STATIC_COLLIDERS);
	Ref<NavigationMeshSourceGeometryData3D> geometry;
	geometry.instantiate();
	NavigationServer3D::get_singleton()->parse_source_geometry_data(nav_mesh, geometry, p_terrain);
	return geometry->get_vertices().size() / 3;
}

} // namespace

void test_navigation(Terrain3D *p_terrain) {
	Terrain3D *terrain = create_test_terrain(p_terrain);
	Terrain3D *other = create_test_terrain(p_terrain); // Also registers a parser
	add_test_region(terrain, V2I_ZERO);
	const AABB bounds(Vector3(4.f, -1000.f, 4.f), Vector3(16.f, 2000.f, 16.f));

	terrain->set_navigation_bake_mode(Terrain3D::NAVIGATION_FULL);
	const int full = terrain->generate_nav_mesh_source_geometry(bounds, false).size();
	EXPECT_TRUE(full > 0);
	EXPECT_EQ(parse_vertex_count(terrain, bounds), full); // Once, not once per terrain

	terrain->set_navigation_bake_mode(Terrain3D::NAVIGATION_PAINTED);
	EXPECT_EQ(parse_vertex_count(terrain, bounds), 0);
	for (int i = 0; i < 9; i++) {
		terrain->get_data()->set_control_navigation(Vector3(8.f + i / 3, 0.f, 8.f + i % 3), true);
	}
	const int painted = parse_vertex_count(terrain, bounds);
	EXPECT_TRUE(painted > 0 && painted < full);
	EXPECT_EQ(painted, int(terrain->generate_nav_mesh_source_geometry(bounds, true).size()));

	terrain->set_navigation_bake_mode(Terrain3D::NAVIGATION_NONE);
	EXPECT_EQ(parse_vertex_count(terrain, bounds), 0);

	// A freed terrain must not leave its parser behind
	free_test_terrain(other);
	terrain->set_navigation_bake_mode(Terrain3D::NAVIGATION_FULL);
	EXPECT_EQ(parse_vertex_count(terrain, bounds), full);
	free_test_terrain(terrain);
}
