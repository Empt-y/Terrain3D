// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#include <vector>

#include <godot_cpp/classes/omni_light3d.hpp>
#include <godot_cpp/classes/window.hpp>

#include "terrain_3d.h"
#include "terrain_3d_assets.h"
#include "terrain_3d_data.h"
#include "terrain_3d_instance_lods.h"
#include "terrain_3d_util.h"
#include "tests.h"

using namespace Terrain3DTests;

// Tests that the LODs picked on the GPU match the distance of every instance, however they are edited, and that
// everything on screen is drawn. Without a RenderingDevice, tests that the mode falls back to LODs per cell.

namespace {

constexpr int MESH = 0;

Ref<Mesh> make_mesh(const int p_surfaces) {
	Ref<ArrayMesh> mesh;
	mesh.instantiate();
	for (int i = 0; i < p_surfaces; i++) {
		PackedVector3Array vertices;
		vertices.push_back(Vector3(-0.5f, 0.f, i));
		vertices.push_back(Vector3(0.f, 2.f, i));
		vertices.push_back(Vector3(0.5f, 0.f, i));
		Array arrays;
		arrays.resize(Mesh::ARRAY_MAX);
		arrays[Mesh::ARRAY_VERTEX] = vertices;
		mesh->add_surface_from_arrays(Mesh::PRIMITIVE_TRIANGLES, arrays);
	}
	return mesh;
}

Ref<Terrain3DMeshAsset> make_asset() {
	Node3D *root = memnew(Node3D);
	root->set_name("Rock");
	for (int i = 0; i < 3; i++) {
		MeshInstance3D *mi = memnew(MeshInstance3D);
		mi->set_name("RockLOD" + String::num_int64(i));
		mi->set_mesh(make_mesh(i == 0 ? 2 : 1));
		root->add_child(mi);
		mi->set_owner(root);
	}
	Ref<PackedScene> scene;
	scene.instantiate();
	scene->pack(root);
	memdelete(root);
	Ref<Terrain3DMeshAsset> asset;
	asset.instantiate();
	asset->set_scene_file(scene);
	asset->set_last_lod(2);
	asset->set_last_shadow_lod(2);
	asset->set_lod_range(0, 20.f);
	asset->set_lod_range(1, 45.f);
	asset->set_lod_range(2, 90.f);
	return asset;
}

void draw_frame() { RenderingServer::get_singleton()->force_draw(false); }

int culled_shadows = 0;

// If the shadow of a point can be seen. Tries points along the light, so doesn't use the same method as the instancer
bool is_shadow_on_screen(const Camera3D *p_camera, const Vector3 &p_position) {
	const TypedArray<Node> lights = Object::cast_to<Node>(p_camera->get_tree()->get_root())->find_children("*", "Light3D", true, false);
	for (int i = 0; i < lights.size(); i++) {
		const Light3D *light = Object::cast_to<Light3D>(lights[i]);
		const DirectionalLight3D *sun = Object::cast_to<DirectionalLight3D>(light);
		if (!light->has_shadow()) {
			continue;
		}
		if (!sun) {
			if (light->get_global_transform().xform(light->get_aabb()).has_point(p_position)) {
				return true;
			}
			continue;
		}
		for (int j = 0; j < 400; j++) {
			if (p_camera->is_position_in_frustum(p_position - sun->get_global_basis().get_column(2) * j * 0.5f)) {
				return true;
			}
		}
	}
	return false;
}

// Compares what the GPU picked with the region data
void check(Terrain3D *p_terrain, const Camera3D *p_camera, const int p_line, const int p_min_drawn = 1) {
	draw_frame();
	const Terrain3DInstancer *instancer = p_terrain->get_instancer();
	const Ref<Terrain3DMeshAsset> asset = p_terrain->get_assets()->get_mesh_asset(MESH);
	const bool shadows_only = asset->get_cast_shadows() == SHADOWS_ONLY;
	const int impostor = asset->get_shadow_impostor();
	const Vector3 mesh_center = asset->get_mesh(shadows_only ? impostor : 0)->get_aabb().get_center();
	int wrong = 0, drawn_count = 0, total = 0;
	const TypedArray<Vector2i> locations = p_terrain->get_data()->get_region_locations();
	for (const Vector2i &loc : locations) {
		const Ref<Terrain3DRegion> region = p_terrain->get_data()->get_region(loc);
		const real_t width = p_terrain->get_region_size() * p_terrain->get_vertex_spacing();
		const Vector3 origin(loc.x * width, 0.f, loc.y * width);
		const Dictionary cells = region->get_instances().get(MESH, Dictionary());
		std::vector<Transform3D> all;
		const Array triples = cells.values();
		for (int i = 0; i < triples.size(); i++) {
			const TypedArray<Transform3D> xforms = Array(triples[i])[0];
			for (int j = 0; j < xforms.size(); j++) {
				all.push_back(xforms[j]);
			}
		}
		total += int(all.size());

		HashMap<Vector3, int> seen[2][4]; // By shadow pass and LOD
		const TypedArray<Dictionary> draws = instancer->read_batch(loc, MESH);
		if (all.empty() != draws.is_empty()) {
			wrong++;
		}
		for (int i = 0; i < draws.size(); i++) {
			const Dictionary draw = draws[i];
			const ShadowCasting shadows = ShadowCasting(int(draw["shadows"]));
			const int lod = int(draw["lod"]);
			const PackedFloat32Array buffer = draw["buffer"];
			for (int j = 0; j < buffer.size() / 16; j++) {
				const float *f = buffer.ptr() + j * 16;
				const Vector3 position(f[3], f[7], f[11]);
				if (shadows != SHADOWS_ONLY) {
					seen[0][lod][position]++;
					drawn_count++;
				}
				if (shadows != SHADOWS_OFF) {
					seen[1][lod < 0 ? 3 : lod][position]++;
				}
			}
		}

		for (const Transform3D &t : all) {
			const Vector3 center = origin + t.xform(mesh_center);
			const real_t distance = center.distance_to(p_camera->get_global_position());
			const bool on_screen = p_camera->is_position_in_frustum(center);
			const Vector3 key(float(t.origin.x), float(t.origin.y), float(t.origin.z));
			bool on_edge = false;
			for (int lod = 0; lod < 3; lod++) {
				on_edge = on_edge || Math::abs(distance - asset->get_lod_range(lod)) < 0.01f;
			}
			if (on_edge) {
				continue;
			}
			for (int lod = 0; lod < 3; lod++) {
				const bool in_range = lod <= asset->get_last_lod() && distance >= asset->get_lod_range_begin(lod) && distance < asset->get_lod_range_end(lod);
				const int *visible = seen[0][lod].getptr(key);
				if (visible && (*visible != 1 || !in_range || shadows_only)) {
					wrong++;
				} else if (!visible && in_range && !shadows_only && (on_screen || !instancer->get_frustum_culling())) {
					wrong++; // Off screen ones may be left out
				}
				const bool casts = in_range && asset->get_cast_shadows() != SHADOWS_OFF && lod >= impostor && lod <= asset->get_last_shadow_lod();
				const int *shadow = seen[1][lod].getptr(key);
				if (casts && !shadow && instancer->get_frustum_culling() && !is_shadow_on_screen(p_camera, center)) {
					culled_shadows++;
				} else if ((shadow ? *shadow : 0) != int(casts)) {
					wrong++;
				}
			}
			const bool needs_impostor = impostor > 0 && asset->get_cast_shadows() != SHADOWS_OFF && distance < asset->get_lod_range_begin(impostor);
			const int *shadow = seen[1][3].getptr(key);
			if (needs_impostor && !shadow && instancer->get_frustum_culling() && !is_shadow_on_screen(p_camera, center)) {
				culled_shadows++;
			} else if ((shadow ? *shadow : 0) != int(needs_impostor)) {
				wrong++;
			}
		}
	}
	checks++;
	if (wrong > 0) {
		fail(String::num_int64(wrong) + " wrong of " + String::num_int64(total) + " instances", __FILE__, p_line);
	}
	checks++;
	if (drawn_count < p_min_drawn) {
		fail("Only " + String::num_int64(drawn_count) + " drawn", __FILE__, p_line);
	}
	checks++;
	if (int(asset->get_instance_count()) != total) {
		fail("Instance count is " + String::num_int64(asset->get_instance_count()) + ", expected " + String::num_int64(total), __FILE__, p_line);
	}
}
#define CHECK(...) check(terrain, camera, __LINE__, ##__VA_ARGS__)

} // namespace

void test_instance_lods(Terrain3D *p_terrain) {
	Terrain3D *terrain = create_test_terrain(p_terrain);
	for (const Vector2i loc : { Vector2i(0, 0), Vector2i(-1, 0), Vector2i(0, -1), Vector2i(-1, -1) }) {
		add_test_region(terrain, loc);
	}
	Camera3D *camera = memnew(Camera3D);
	terrain->get_parent()->add_child(camera);
	camera->set_global_position(Vector3(5.f, 12.f, 5.f));
	terrain->set_camera(camera);
	Ref<Terrain3DMeshAsset> asset = make_asset();
	terrain->get_assets()->set_mesh_asset(MESH, asset);
	Terrain3DInstancer *instancer = terrain->get_instancer();

	TypedArray<Transform3D> xforms;
	PackedColorArray colors;
	for (int i = 0; i < 3000; i++) {
		const Vector3 position(Math::fposmod(i * 37.7f, 126.f) - 63.f, i * 0.003f, Math::fposmod(i * 11.3f, 125.f) - 62.f);
		xforms.push_back(Transform3D(Basis::from_euler(Vector3(0.f, i, 0.2f)).scaled(V3(0.5f + (i % 7) * 0.3f)), position));
		colors.push_back(Color(i / 3000.f, 0.f, 1.f));
	}
	instancer->add_transforms(MESH, xforms, colors);
	draw_frame();
	EXPECT_EQ(int(asset->get_instance_count()), 3000);

	terrain->set_instancer_mode(Terrain3DInstancer::PER_INSTANCE_LODS);
	draw_frame();
	EXPECT_EQ(int(asset->get_instance_count()), 3000);
	if (!Terrain3DInstanceLods::is_supported()) {
		UtilityFunctions::print("  No RenderingDevice, only tested the fallback");
		EXPECT_TRUE(instancer->read_batch(V2I_ZERO, MESH).is_empty());
	} else {
		for (const bool cull : { false, true }) {
			instancer->set_frustum_culling(cull);
			instancer->set_batch_cells(cull ? 1 : 8); // Regions have 2 x 2 cells
			CHECK(cull ? 100 : 2500);
			camera->set_global_position(Vector3(-40.f, 3.f, 20.f));
			camera->set_rotation(Vector3(-0.2f, 2.f, 0.1f));
			CHECK();
			camera->set_global_position(Vector3(-200.f, 3.f, 20.f)); // Out of range
			CHECK(0);
			camera->set_global_position(Vector3(-100.f, 30.f, 20.f)); // Only far LODs
			camera->set_rotation(Vector3(-0.3f, -1.5f, 0.f));
			CHECK();
			camera->set_global_position(Vector3(5.f, 12.f, 5.f));
			camera->set_rotation(V3_ZERO);

			for (const int impostor : { 0, 1, 2 }) {
				for (const ShadowCasting shadows : { SHADOWS_ON, SHADOWS_OFF, SHADOWS_ONLY }) {
					asset->set_shadow_impostor(impostor);
					asset->set_cast_shadows(shadows);
					CHECK(shadows == SHADOWS_ONLY ? 0 : 100);
				}
			}
			asset->set_shadow_impostor(0);
			asset->set_cast_shadows(SHADOWS_ON);
			asset->set_lod_range(0, 30.f);
			CHECK();
			asset->set_last_lod(1);
			CHECK();
			asset->set_last_lod(2);
			asset->set_lod_range(0, 20.f);
			CHECK();
		}

		// Shadows that can't be seen are left out, but not with lights that shine in many directions
		EXPECT_TRUE(culled_shadows > 1000);
		for (const Vector3 rotation : { Vector3(-1.5f, 0.f, 0.f), Vector3(0.6f, 1.f, 0.f), Vector3(-0.2f, 4.f, 0.3f) }) {
			camera->set_rotation(rotation);
			CHECK(0);
		}
		camera->set_rotation(V3_ZERO);
		OmniLight3D *lamp = memnew(OmniLight3D);
		lamp->set_shadow(true);
		lamp->set_param(Light3D::PARAM_RANGE, 300.f);
		terrain->get_parent()->add_child(lamp);
		culled_shadows = 0;
		CHECK();
		EXPECT_EQ(culled_shadows, 0);
		lamp->set_visible(false);
		draw_frame();
		memdelete(lamp);

		// Editing
		Array ids;
		ids.push_back(MESH);
		Dictionary params;
		params["mesh_asset_ids"] = ids;
		params["asset_id"] = MESH;
		params["size"] = 30.f;
		params["strength"] = 100.f;
		instancer->remove_instances(Vector3(1.f, 0.f, 1.f), params); // Touches four regions
		CHECK();
		EXPECT_TRUE(asset->get_instance_count() < 3000);
		TypedArray<Transform3D> more_xforms;
		for (int i = 0; i < xforms.size(); i++) {
			more_xforms.push_back(Transform3D(xforms[i]).translated(Vector3(0.f, 0.5f, 0.f)));
		}
		instancer->add_transforms(MESH, more_xforms, colors);
		CHECK();
		EXPECT_TRUE(asset->get_instance_count() > 5000); // Needs larger buffers
		terrain->set_vertex_spacing(1.5f);
		CHECK();
		terrain->set_vertex_spacing(1.f);
		CHECK();
		instancer->clear_by_location(Vector2i(0, 0), MESH);
		CHECK();
		terrain->get_data()->remove_regionl(Vector2i(-1, 0));
		CHECK();
		asset->set_enabled(false);
		draw_frame();
		EXPECT_TRUE(instancer->read_batch(Vector2i(0, -1), MESH).is_empty());
		EXPECT_EQ(int(asset->get_instance_count()), 0);
		asset->set_enabled(true);
		CHECK();
		const uint32_t count = asset->get_instance_count();
		terrain->set_instancer_mode(Terrain3DInstancer::NORMAL);
		draw_frame();
		EXPECT_EQ(asset->get_instance_count(), count);
		EXPECT_TRUE(instancer->read_batch(Vector2i(0, -1), MESH).is_empty());
		terrain->set_instancer_mode(Terrain3DInstancer::PER_INSTANCE_LODS);
		CHECK();
		terrain->set_instancer_mode(Terrain3DInstancer::DISABLED);
		draw_frame();
		EXPECT_EQ(int(asset->get_instance_count()), 0);
		terrain->set_instancer_mode(Terrain3DInstancer::PER_INSTANCE_LODS);
		CHECK();
		instancer->clear_by_mesh(MESH);
		CHECK(0);
		EXPECT_EQ(int(asset->get_instance_count()), 0);
	}
	free_test_terrain(terrain);
	memdelete(camera);
	draw_frame();
}
