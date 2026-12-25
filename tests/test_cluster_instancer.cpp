// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/os.hpp>
#include <godot_cpp/classes/performance.hpp>
#include <godot_cpp/classes/random_number_generator.hpp>
#include <godot_cpp/classes/resource_saver.hpp>
#include <godot_cpp/classes/sphere_mesh.hpp>

#include "terrain_3d.h"
#include "terrain_3d_assets.h"
#include "terrain_3d_cluster_material.h"
#include "terrain_3d_data.h"
#include "terrain_3d_streamer.h"
#include "tests.h"

using namespace Terrain3DTests;

// Tests that mesh assets drawn with clusters show the same instances as the ones drawn with MultiMeshes, however
// they are edited, and that they switch between the two when they must.

namespace {

constexpr int SIZE = 64;
const char *DIR = "user://terrain3d_tests_clusters";

RenderingServer *rs() { return RenderingServer::get_singleton(); }

Ref<Mesh> make_mesh(const int p_segments = 48, const real_t p_radius = 1.f) {
	Ref<SphereMesh> mesh;
	mesh.instantiate();
	mesh->set_radius(p_radius);
	mesh->set_height(p_radius * 2.f);
	mesh->set_radial_segments(p_segments);
	mesh->set_rings(p_segments / 2);
	return mesh;
}

Ref<StandardMaterial3D> make_material(const Color &p_color = Color(.6f, .4f, .2f)) {
	Ref<StandardMaterial3D> material;
	material.instantiate();
	material->set_albedo(p_color);
	return material;
}

// A scene with one mesh for each LOD
Ref<PackedScene> make_scene(const std::vector<Ref<Mesh>> &p_meshes, const Ref<Material> &p_material) {
	Node3D *root = memnew(Node3D);
	root->set_name("Rock");
	for (size_t i = 0; i < p_meshes.size(); i++) {
		MeshInstance3D *mi = memnew(MeshInstance3D);
		mi->set_name("RockLOD" + String::num_int64(i));
		mi->set_mesh(p_meshes[i]);
		for (int s = 0; s < p_meshes[i]->get_surface_count(); s++) {
			mi->set_surface_override_material(s, p_material);
		}
		root->add_child(mi);
		mi->set_owner(root);
	}
	Ref<PackedScene> scene;
	scene.instantiate();
	scene->pack(root);
	memdelete(root);
	return scene;
}

Ref<Terrain3DMeshAsset> make_asset(const String &p_name, const int p_lods = 1, const Ref<Material> &p_material = make_material(), const int p_segments = 48) {
	std::vector<Ref<Mesh>> meshes;
	for (int i = 0; i < p_lods; i++) {
		meshes.push_back(make_mesh(p_segments >> i));
	}
	Ref<Terrain3DMeshAsset> asset;
	asset.instantiate();
	asset->set_asset_name(p_name);
	asset->set_scene_file(make_scene(meshes, p_material));
	asset->set_lod_range(asset->get_last_lod(), 0.f); // No limit
	return asset;
}

void draw_frame() {
	rs()->force_draw(false);
}

// Waits for clusters to be built and drawn
bool wait_for_clusters(Terrain3D *p_terrain, const int p_id, const bool p_active = true) {
	for (int i = 0; i < 500; i++) {
		draw_frame();
		if (p_terrain->get_instancer()->is_drawing_clusters(p_id) == p_active && !p_terrain->get_assets()->get_mesh_asset(p_id)->is_building_clusters()) {
			return true;
		}
		OS::get_singleton()->delay_msec(5);
	}
	UtilityFunctions::print("  Status: ", p_terrain->get_instancer()->get_cluster_status(p_id));
	return false;
}

struct DrawnInstance {
	Transform3D transform;
	Color color;
};

std::vector<DrawnInstance> get_region_instances(Terrain3D *p_terrain, const int p_id) {
	std::vector<DrawnInstance> instances;
	const Terrain3DData *data = p_terrain->get_data();
	const TypedArray<Vector2i> locations = data->get_region_locations();
	for (const Vector2i &loc : locations) {
		const Dictionary meshes = data->get_region_ptr(loc)->get_instances();
		const Dictionary cells = meshes.get(p_id, Dictionary());
		const Array triples = cells.values();
		for (int i = 0; i < triples.size(); i++) {
			const Array triple = triples[i];
			const TypedArray<Transform3D> xforms = triple[0];
			const PackedColorArray colors = triple[1];
			for (int j = 0; j < xforms.size(); j++) {
				Transform3D t = xforms[j];
				t.origin += data->region_to_world(loc);
				instances.push_back({ t, j < colors.size() ? colors[j] : COLOR_WHITE });
			}
		}
	}
	return instances;
}

std::vector<DrawnInstance> get_drawn_instances(const Ref<Terrain3DClusterRenderer> &p_renderer, const bool p_shadow) {
	std::vector<DrawnInstance> instances;
	HashSet<int> found;
	const PackedByteArray data = p_renderer->read_draws(p_shadow);
	const int stride = Terrain3DClusterRenderer::DRAW_SIZE / sizeof(float);
	for (int i = 0; i < data.size() / Terrain3DClusterRenderer::DRAW_SIZE; i++) {
		const float *f = reinterpret_cast<const float *>(data.ptr()) + i * stride;
		if (found.has(int(f[18]))) {
			continue; // Another cluster of the same instance
		}
		found.insert(int(f[18]));
		const Transform3D t(Basis(f[0], f[1], f[2], f[4], f[5], f[6], f[8], f[9], f[10]), Vector3(f[3], f[7], f[11]));
		instances.push_back({ p_renderer->get_transform() * t, Color(f[12], f[13], f[14], f[15]) });
	}
	return instances;
}

// Compares what the GPU draws with the region data. MMIs of this mesh mustn't exist, unless it has a shadow impostor
void check_drawn(Terrain3D *p_terrain, const int p_id, const int p_line) {
	p_terrain->get_instancer()->set_cluster_culling(Terrain3DClusterRenderer::CULLING_NONE);
	draw_frame();
	const Ref<Terrain3DClusterRenderer> renderer = p_terrain->get_instancer()->get_cluster_renderer(p_id);
	if (renderer.is_null()) {
		fail("Not drawing clusters: " + p_terrain->get_instancer()->get_cluster_status(p_id), __FILE__, p_line);
		return;
	}
	const std::vector<DrawnInstance> expected = get_region_instances(p_terrain, p_id);
	int wrong = 0;
	for (const bool is_shadow : { false, true }) {
		const std::vector<DrawnInstance> drawn = get_drawn_instances(renderer, is_shadow);
		checks++;
		if (drawn.size() != expected.size()) {
			fail(String(is_shadow ? "Shadows: " : "") + "Drew " + String::num_int64(drawn.size()) + " instances of " + String::num_int64(expected.size()), __FILE__, p_line);
		}
		std::vector<bool> used(drawn.size(), false);
		for (const DrawnInstance &e : expected) {
			bool found = false;
			for (size_t i = 0; i < drawn.size() && !found; i++) {
				const DrawnInstance &d = drawn[i];
				if (!used[i] && d.transform.origin.distance_to(e.transform.origin) < .01f && d.color.is_equal_approx(e.color) &&
						(d.transform.basis.get_column(0) - e.transform.basis.get_column(0)).length() < .001f &&
						(d.transform.basis.get_column(1) - e.transform.basis.get_column(1)).length() < .001f) {
					used[i] = found = true;
				}
			}
			wrong += !found;
		}
	}
	checks += 2;
	if (wrong > 0) {
		fail(String::num_int64(wrong) + " instances are missing", __FILE__, p_line);
	}
	const int count = p_terrain->get_assets()->get_mesh_asset(p_id)->get_instance_count();
	if (count != int(expected.size())) {
		fail("Instance count is " + String::num_int64(count) + ", expected " + String::num_int64(expected.size()), __FILE__, p_line);
	}
}

void check_fallback(Terrain3D *p_terrain, const int p_id, const String &p_status, const int p_line) {
	draw_frame();
	const Terrain3DInstancer *instancer = p_terrain->get_instancer();
	checks += 3;
	if (instancer->is_drawing_clusters(p_id) || instancer->get_cluster_renderer(p_id).is_valid()) {
		fail("Still drawing clusters", __FILE__, p_line);
	}
	if (instancer->get_cluster_status(p_id) != p_status) {
		fail("Status is \"" + instancer->get_cluster_status(p_id) + "\", expected \"" + p_status + "\"", __FILE__, p_line);
	}
	const int expected = int(get_region_instances(p_terrain, p_id).size());
	const int count = p_terrain->get_assets()->get_mesh_asset(p_id)->get_instance_count();
	if (count != expected) {
		fail("Instance count is " + String::num_int64(count) + ", expected " + String::num_int64(expected), __FILE__, p_line);
	}
}

#define CHECK_DRAWN(id) check_drawn(terrain, id, __LINE__)
#define CHECK_FALLBACK(id, status) check_fallback(terrain, id, status, __LINE__)

void add_instances(Terrain3D *p_terrain, const int p_id, const int p_count, const real_t p_extent, const int p_seed = 1) {
	Ref<RandomNumberGenerator> rng;
	rng.instantiate();
	rng->set_seed(p_seed);
	TypedArray<Transform3D> xforms;
	PackedColorArray colors;
	for (int i = 0; i < p_count; i++) {
		const real_t scale = rng->randf_range(.5f, 2.f);
		const Basis basis = Basis(V3_UP, rng->randf_range(0.f, Math::TAU)).scaled(V3(scale));
		Vector3 pos(rng->randf_range(-p_extent, p_extent), 0.f, rng->randf_range(-p_extent, p_extent));
		pos.y = p_terrain->get_data()->get_height(pos);
		xforms.push_back(Transform3D(basis, pos));
		colors.push_back(Color(rng->randf(), rng->randf(), rng->randf()));
	}
	p_terrain->get_instancer()->add_transforms(p_id, xforms, colors);
}

// The camera of the scene is replaced while testing, so there is always one looking at the test terrain
struct TestScene {
	Terrain3D *terrain = nullptr;
	Camera3D *camera = nullptr;
	Camera3D *old_camera = nullptr;

	TestScene(Terrain3D *p_terrain, const Vector3 &p_position = Vector3(0.f, 60.f, 80.f)) {
		old_camera = p_terrain->get_viewport()->get_camera_3d();
		terrain = create_test_terrain(p_terrain, SIZE);
		camera = memnew(Camera3D);
		terrain->get_parent()->add_child(camera);
		camera->set_position(p_position);
		camera->set_far(4000.f);
		camera->make_current();
		terrain->set_camera(camera);
		terrain->get_instancer()->set_cluster_culling(Terrain3DClusterRenderer::CULLING_NONE); // To compare all instances
		terrain->get_assets()->set_mesh_asset(0, make_asset("A"));
		terrain->get_assets()->set_mesh_asset(1, make_asset("B", 3, make_material(Color(.1f, .8f, .3f))));
	}
	~TestScene() {
		free_test_terrain(terrain);
		remove_from_tree(camera);
		memdelete(camera);
		if (old_camera) {
			old_camera->make_current();
		}
	}
	void add_regions() {
		for (int y = -1; y <= 0; y++) {
			for (int x = -1; x <= 0; x++) {
				add_test_region(terrain, Vector2i(x, y));
			}
		}
	}
};

///////////////////////////
// Assets
///////////////////////////

void test_property() {
	Ref<Terrain3DMeshAsset> asset = make_asset("Property", 2);
	EXPECT_FALSE(asset->get_use_clusters());
	EXPECT_EQ(asset->get_cluster_error(), 2.f);
	asset->set_use_clusters(true);
	asset->set_cluster_error(3.5f);
	const String path = "user://terrain3d_test_cluster_asset.tres";
	EXPECT_EQ(int(ResourceSaver::get_singleton()->save(asset, path)), int(OK));
	const Ref<Terrain3DMeshAsset> loaded = ResourceLoader::get_singleton()->load(path, "", ResourceLoader::CACHE_MODE_IGNORE);
	EXPECT_TRUE(loaded.is_valid() && loaded->get_use_clusters() && loaded->get_cluster_error() == 3.5f);
	asset->set_cluster_error(-1.f);
	EXPECT_TRUE(asset->get_cluster_error() > 0.f);
	EXPECT_FALSE(FileAccess::get_file_as_string(path).contains("Terrain3DClusterMesh"));
	DirAccess::remove_absolute(path);
	asset->clear();
	EXPECT_FALSE(asset->get_use_clusters());
	EXPECT_EQ(asset->get_cluster_error(), 2.f);
}

Ref<Terrain3DClusterMesh> wait_for_mesh(const Ref<Terrain3DMeshAsset> &p_asset) {
	Ref<Terrain3DClusterMesh> mesh = p_asset->request_cluster_mesh();
	for (int i = 0; i < 2000 && mesh.is_null(); i++) {
		OS::get_singleton()->delay_msec(1);
		mesh = p_asset->request_cluster_mesh();
	}
	return mesh;
}

void test_building() {
	Ref<Terrain3DMeshAsset> asset = make_asset("Building");
	EXPECT_TRUE(asset->request_cluster_mesh().is_null());
	EXPECT_TRUE(asset->is_building_clusters());
	const Ref<Terrain3DClusterMesh> first = wait_for_mesh(asset);
	EXPECT_TRUE(first.is_valid() && first->is_built());
	EXPECT_TRUE(asset->get_cluster_problem() == nullptr);
	EXPECT_TRUE(asset->request_cluster_mesh() == first);
	const int triangles = first->get_level_triangle_count(0);

	// Editing the mesh must build again
	const Ref<SphereMesh> sphere = asset->get_mesh(0);
	EXPECT_TRUE(sphere.is_valid());
	sphere->set_radial_segments(96);
	(void)sphere->get_aabb(); // Updates are deferred
	EXPECT_TRUE(asset->request_cluster_mesh() != first);
	const Ref<Terrain3DClusterMesh> second = wait_for_mesh(asset);
	EXPECT_TRUE(second.is_valid() && second->get_level_triangle_count(0) > triangles * 3 / 2);

	// So must another scene, even if the last one wasn't finished
	asset->set_scene_file(make_scene({ make_mesh(200) }, make_material()));
	EXPECT_TRUE(asset->request_cluster_mesh().is_null());
	asset->set_scene_file(make_scene({ make_mesh(16) }, make_material()));
	EXPECT_TRUE(asset->request_cluster_mesh().is_null());
	const Ref<Terrain3DClusterMesh> third = wait_for_mesh(asset);
	EXPECT_TRUE(third.is_valid() && third->get_level_triangle_count(0) < triangles);

	// Freed while building
	asset->set_scene_file(make_scene({ make_mesh(200) }, make_material()));
	asset->request_cluster_mesh();
	asset.unref();
}

void test_problems() {
	const auto expect_problem = [](const Ref<Terrain3DMeshAsset> &p_asset, const String &p_problem, const int p_line) {
		wait_for_mesh(p_asset);
		const char *problem = p_asset->get_cluster_problem();
		checks++;
		if (String(problem ? problem : "") != p_problem) {
			fail("Problem is \"" + String(problem ? problem : "") + "\", expected \"" + p_problem + "\"", __FILE__, p_line);
		}
	};
	Ref<Terrain3DMeshAsset> asset = make_asset("Problems");
	expect_problem(asset, "", __LINE__);
	asset->set_fade_margin(5.f);
	expect_problem(asset, "Fade margin is not supported", __LINE__);
	asset->set_fade_margin(0.f);
	asset->set_material_overlay(make_material());
	expect_problem(asset, "Material overlay is not supported", __LINE__);
	asset->set_highlighted(true); // Hides the overlay
	expect_problem(asset, "", __LINE__);
	asset->set_highlighted(false);
	asset->set_material_overlay(Ref<Material>());
	Ref<ShaderMaterial> custom;
	custom.instantiate();
	asset->set_material_override(custom);
	expect_problem(asset, "Custom shaders are not supported", __LINE__);

	using Mat = BaseMaterial3D;
	const std::function<void(const Ref<StandardMaterial3D> &)> unsupported[] = {
		[](const Ref<StandardMaterial3D> &m) { m->set_transparency(Mat::TRANSPARENCY_ALPHA); },
		[](const Ref<StandardMaterial3D> &m) { m->set_transparency(Mat::TRANSPARENCY_ALPHA_SCISSOR); },
		[](const Ref<StandardMaterial3D> &m) { m->set_blend_mode(Mat::BLEND_MODE_ADD); },
		[](const Ref<StandardMaterial3D> &m) { m->set_distance_fade(Mat::DISTANCE_FADE_PIXEL_DITHER); },
		[](const Ref<StandardMaterial3D> &m) { m->set_next_pass(make_material()); },
		[](const Ref<StandardMaterial3D> &m) { m->set_billboard_mode(Mat::BILLBOARD_ENABLED); },
		[](const Ref<StandardMaterial3D> &m) { m->set_grow_enabled(true); },
		[](const Ref<StandardMaterial3D> &m) { m->set_shading_mode(Mat::SHADING_MODE_PER_VERTEX); },
		[](const Ref<StandardMaterial3D> &m) { m->set_flag(Mat::FLAG_DISABLE_DEPTH_TEST, true); },
		[](const Ref<StandardMaterial3D> &m) { m->set_feature(Mat::FEATURE_HEIGHT_MAPPING, true); },
		[](const Ref<StandardMaterial3D> &m) { m->set_feature(Mat::FEATURE_DETAIL, true); },
		[](const Ref<StandardMaterial3D> &m) { m->set_feature(Mat::FEATURE_REFRACTION, true); },
		[](const Ref<StandardMaterial3D> &m) { m->set_feature(Mat::FEATURE_SUBSURFACE_SCATTERING, true); },
	};
	for (const auto &change : unsupported) {
		const Ref<StandardMaterial3D> material = make_material();
		EXPECT_TRUE(Terrain3DClusterMaterial::get_problem(material) == nullptr);
		change(material);
		EXPECT_TRUE(Terrain3DClusterMaterial::get_problem(material) != nullptr);
	}
	EXPECT_TRUE(Terrain3DClusterMaterial::get_problem(Ref<Material>()) != nullptr);

	Array arrays = make_mesh()->surface_get_arrays(0);
	arrays[Mesh::ARRAY_TANGENT] = Variant();
	arrays[Mesh::ARRAY_NORMAL] = Variant();
	Ref<ArrayMesh> no_normals;
	no_normals.instantiate();
	no_normals->add_surface_from_arrays(Mesh::PRIMITIVE_TRIANGLES, arrays);
	asset = make_asset("Normals");
	asset->set_scene_file(make_scene({ no_normals }, make_material()));
	expect_problem(asset, "A surface has no normals", __LINE__);

	Ref<Terrain3DMeshAsset> card;
	card.instantiate();
	card->initialize();
	expect_problem(card, "Texture cards don't need clusters", __LINE__);
}

// The key must change with the code, or an edited material would keep an old shader
void test_material_keys() {
	using Mat = BaseMaterial3D;
	HashMap<uint64_t, String> codes;
	const auto add = [&codes](const Ref<BaseMaterial3D> &p_material) {
		const uint64_t key = Terrain3DClusterMaterial::get_code_key(p_material.ptr());
		const String code = Terrain3DClusterMaterial::get_code(p_material.ptr());
		if (codes.has(key)) {
			EXPECT_TRUE(codes[key] == code);
		}
		codes[key] = code;
	};
	for (const bool is_orm : { false, true }) {
		const auto make = [is_orm]() {
			Ref<BaseMaterial3D> material;
			material = is_orm ? Ref<BaseMaterial3D>(memnew(ORMMaterial3D)) : Ref<BaseMaterial3D>(memnew(StandardMaterial3D));
			return material;
		};
		add(make());
		for (int i = 0; i < Mat::FLAG_MAX; i++) {
			const Ref<BaseMaterial3D> material = make();
			material->set_flag(Mat::Flags(i), !material->get_flag(Mat::Flags(i)));
			add(material);
		}
		for (int i = 0; i < Mat::FEATURE_MAX; i++) {
			const Ref<BaseMaterial3D> material = make();
			material->set_feature(Mat::Feature(i), true);
			add(material);
			material->set_flag(Mat::FLAG_AO_ON_UV2, true);
			material->set_flag(Mat::FLAG_EMISSION_ON_UV2, true);
			add(material);
			material->set_emission_operator(Mat::EMISSION_OP_MULTIPLY);
			add(material);
			material->set_detail_uv(Mat::DETAIL_UV_2);
			add(material);
		}
		for (int i = 0; i < 6; i++) {
			const Ref<BaseMaterial3D> material = make();
			material->set_texture_filter(Mat::TextureFilter(i));
			material->set_cull_mode(Mat::CullMode(i % 3));
			material->set_diffuse_mode(Mat::DiffuseMode(i % 4));
			material->set_specular_mode(Mat::SpecularMode(i % 3));
			material->set_roughness_texture_channel(Mat::TextureChannel(i % 5));
			material->set_shading_mode(i % 2 ? Mat::SHADING_MODE_UNSHADED : Mat::SHADING_MODE_PER_PIXEL);
			add(material);
		}
	}
	HashSet<String> unique;
	for (const KeyValue<uint64_t, String> &code : codes) {
		unique.insert(code.value);
	}
	EXPECT_TRUE(unique.size() > 40);
}

///////////////////////////
// Instancer
///////////////////////////

void test_editing(Terrain3D *p_terrain) {
	TestScene scene(p_terrain);
	Terrain3D *terrain = scene.terrain;
	Terrain3DInstancer *instancer = terrain->get_instancer();
	Terrain3DAssets *assets = terrain->get_assets().ptr();
	scene.add_regions();
	add_instances(terrain, 0, 300, SIZE - 2.f);
	add_instances(terrain, 1, 200, SIZE - 2.f, 2);
	draw_frame();
	EXPECT_EQ(int(assets->get_mesh_asset(0)->get_instance_count()), 300);
	const int region_count = instancer->get_mmi_region_count();
	EXPECT_EQ(region_count, 4);
	EXPECT_EQ(instancer->get_cluster_status(0), String("Not used"));

	// On, only for this mesh
	assets->get_mesh_asset(0)->set_use_clusters(true);
	CHECK_FALLBACK(0, "Building clusters");
	EXPECT_TRUE(wait_for_clusters(terrain, 0));
	CHECK_DRAWN(0);
	EXPECT_FALSE(instancer->is_drawing_clusters(1));
	EXPECT_EQ(int(assets->get_mesh_asset(1)->get_instance_count()), 200);
	EXPECT_EQ(instancer->get_mmi_region_count(), region_count);

	// Painting: append to some cells, with the brush, then erase
	add_instances(terrain, 0, 5, 10.f, 3);
	CHECK_DRAWN(0);
	Dictionary brush;
	brush["mesh_asset_ids"] = Array::make(0);
	brush["asset_id"] = 0;
	brush["size"] = 30.f;
	brush["strength"] = 100.f;
	brush["density"] = 5.f;
	const int before_erase = assets->get_mesh_asset(0)->get_instance_count();
	instancer->remove_instances(Vector3(10.f, 0.f, 10.f) * -1.f, brush);
	CHECK_DRAWN(0);
	EXPECT_TRUE(int(assets->get_mesh_asset(0)->get_instance_count()) < before_erase);

	// Undo replaces the data in the regions
	const Ref<Terrain3DRegion> region = terrain->get_data()->get_region(V2I_ZERO);
	const Dictionary backup = region->get_instances().duplicate(true);
	instancer->clear_by_location(V2I_ZERO, 0);
	CHECK_DRAWN(0);
	region->set_instances(backup);
	instancer->update_mmis(-1, V2I_MAX, true);
	CHECK_DRAWN(0);
	EXPECT_EQ(int(assets->get_mesh_asset(1)->get_instance_count()), 200);

	// Heights
	for (int y = 0; y < 40; y++) {
		for (int x = 0; x < 40; x++) {
			terrain->get_data()->set_height(Vector3(x, 0.f, y), 25.f);
		}
	}
	instancer->update_transforms(AABB(Vector3(0.f, -100.f, 0.f), Vector3(40.f, 200.f, 40.f)));
	CHECK_DRAWN(0);

	// Moving the terrain in other ways
	const Ref<Terrain3DClusterRenderer> renderer = instancer->get_cluster_renderer(0);
	const Vector3 shift = terrain->shift_origin(Vector3(-10.f, 0.f, 6.f) * SIZE);
	EXPECT_FALSE(shift.is_zero_approx());
	scene.camera->set_position(scene.camera->get_position() + shift);
	CHECK_DRAWN(0);
	EXPECT_TRUE(instancer->get_cluster_renderer(0) == renderer);
	EXPECT_TRUE(terrain->shift_origin(-shift).is_equal_approx(-shift));
	scene.camera->set_position(Vector3(0.f, 60.f, 80.f));
	CHECK_DRAWN(0);
	terrain->set_vertex_spacing(1.5f);
	CHECK_DRAWN(0);
	terrain->set_vertex_spacing(1.f);
	CHECK_DRAWN(0);

	// Swapped with a mesh that doesn't use clusters, and back
	assets->get_mesh_asset(0)->set_id(1);
	EXPECT_TRUE(wait_for_clusters(terrain, 1));
	CHECK_DRAWN(1);
	EXPECT_FALSE(instancer->is_drawing_clusters(0));
	EXPECT_EQ(int(assets->get_mesh_asset(0)->get_instance_count()), 200);
	assets->get_mesh_asset(1)->set_id(0);
	EXPECT_TRUE(wait_for_clusters(terrain, 0));
	CHECK_DRAWN(0);

	// Hidden in different ways
	assets->get_mesh_asset(0)->set_enabled(false);
	draw_frame();
	EXPECT_FALSE(instancer->is_drawing_clusters(0));
	EXPECT_EQ(int(assets->get_mesh_asset(0)->get_instance_count()), 0);
	assets->get_mesh_asset(0)->set_enabled(true);
	CHECK_DRAWN(0);
	terrain->set_visible(false);
	draw_frame();
	EXPECT_FALSE(instancer->is_drawing_clusters(0));
	EXPECT_EQ(instancer->get_mmi_region_count(), 0);
	terrain->set_visible(true);
	CHECK_DRAWN(0);
	terrain->set_instancer_mode(Terrain3DInstancer::DISABLED);
	draw_frame();
	draw_frame();
	EXPECT_FALSE(instancer->is_drawing_clusters(0));
	EXPECT_EQ(int(assets->get_mesh_asset(0)->get_instance_count()), 0);
	terrain->set_instancer_mode(Terrain3DInstancer::NORMAL);
	CHECK_DRAWN(0);

	// Leaving the scene
	Node *parent = terrain->get_parent();
	parent->remove_child(terrain);
	draw_frame();
	parent->add_child(terrain);
	terrain->set_camera(scene.camera);
	instancer = terrain->get_instancer();
	EXPECT_TRUE(wait_for_clusters(terrain, 0));
	CHECK_DRAWN(0);

	// Off
	assets->get_mesh_asset(0)->set_use_clusters(false);
	CHECK_FALLBACK(0, "Not used");
	EXPECT_EQ(instancer->get_mmi_region_count(), region_count);
	assets->get_mesh_asset(0)->set_use_clusters(true);
	EXPECT_TRUE(wait_for_clusters(terrain, 0));
	CHECK_DRAWN(0);

	instancer->clear_by_mesh(0);
	draw_frame();
	EXPECT_EQ(int(assets->get_mesh_asset(0)->get_instance_count()), 0);
	add_instances(terrain, 0, 10, 20.f, 9);
	CHECK_DRAWN(0);

	// Regions
	terrain->get_data()->remove_regionl(Vector2i(-1, -1));
	CHECK_DRAWN(0);
	terrain->change_region_size(Terrain3D::SIZE_128);
	CHECK_DRAWN(0);
}

void test_settings(Terrain3D *p_terrain) {
	TestScene scene(p_terrain);
	Terrain3D *terrain = scene.terrain;
	Terrain3DInstancer *instancer = terrain->get_instancer();
	scene.add_regions();
	add_instances(terrain, 1, 200, SIZE - 2.f);
	const Ref<Terrain3DMeshAsset> ma = terrain->get_assets()->get_mesh_asset(1);
	ma->set_use_clusters(true);
	EXPECT_TRUE(wait_for_clusters(terrain, 1));
	CHECK_DRAWN(1);
	Ref<Terrain3DClusterRenderer> renderer = instancer->get_cluster_renderer(1);

	// Shadows
	const auto count = [&](const bool p_shadow) {
		draw_frame();
		return int(get_drawn_instances(instancer->get_cluster_renderer(1), p_shadow).size());
	};
	for (const ShadowCasting mode : { SHADOWS_OFF, SHADOWS_ONLY, RenderingServer::SHADOW_CASTING_SETTING_DOUBLE_SIDED, SHADOWS_ON }) {
		ma->set_cast_shadows(mode);
		EXPECT_EQ(count(false), mode == SHADOWS_ONLY ? 0 : 200);
		EXPECT_EQ(count(true), mode == SHADOWS_OFF ? 0 : 200);
		EXPECT_EQ(int(ma->get_instance_count()), 200);
	}

	// Distances. All instances in a cell are hidden together, when its center is too far
	const auto expect_in_range = [&](const real_t p_begin, const real_t p_end) {
		int expected = 0;
		const TypedArray<Vector2i> locations = terrain->get_data()->get_region_locations();
		for (const Vector2i &loc : locations) {
			const Dictionary meshes = terrain->get_data()->get_region_ptr(loc)->get_instances();
			const Array triples = Dictionary(meshes.get(1, Dictionary())).values();
			for (int i = 0; i < triples.size(); i++) {
				const TypedArray<Transform3D> xforms = Array(triples[i])[0];
				AABB aabb;
				for (int j = 0; j < xforms.size(); j++) {
					const AABB a = Transform3D(xforms[j]).xform(ma->get_mesh(0)->get_aabb());
					aabb = j == 0 ? a : aabb.merge(a);
				}
				const real_t distance = scene.camera->get_position().distance_to(aabb.get_center() + terrain->get_data()->region_to_world(loc));
				expected += distance >= p_begin && distance <= p_end ? xforms.size() : 0;
			}
		}
		return expected;
	};
	ma->set_lod_range(0, 60.f);
	ma->set_lod_range(1, 90.f);
	ma->set_lod_range(2, 110.f);
	const int near_count = expect_in_range(0.f, 110.f);
	EXPECT_TRUE(near_count > 0 && near_count < 200);
	EXPECT_EQ(count(false), near_count);
	EXPECT_EQ(count(true), near_count);
	ma->set_last_shadow_lod(1);
	EXPECT_EQ(count(false), near_count);
	EXPECT_EQ(count(true), expect_in_range(0.f, 90.f));
	ma->set_last_lod(1);
	EXPECT_EQ(count(false), expect_in_range(0.f, 90.f));
	ma->set_last_lod(2);
	ma->set_last_shadow_lod(2);

	// Close shadows come from another LOD, which stays a MultiMesh
	const int regions = instancer->get_mmi_region_count();
	ma->set_shadow_impostor(1);
	EXPECT_EQ(count(false), near_count);
	EXPECT_EQ(count(true), expect_in_range(60.f, 110.f));
	EXPECT_EQ(int(ma->get_instance_count()), 200);
	add_instances(terrain, 1, 7, 20.f, 4);
	draw_frame();
	EXPECT_EQ(int(ma->get_instance_count()), 207);
	ma->set_cast_shadows(SHADOWS_ONLY);
	draw_frame();
	EXPECT_EQ(int(ma->get_instance_count()), 207);
	ma->set_cast_shadows(SHADOWS_ON);
	ma->set_use_clusters(false);
	CHECK_FALLBACK(1, "Not used");
	ma->set_use_clusters(true);
	EXPECT_TRUE(wait_for_clusters(terrain, 1));
	EXPECT_EQ(int(ma->get_instance_count()), 207);
	ma->set_shadow_impostor(0);
	ma->set_lod_range(2, 0.f);
	CHECK_DRAWN(1);
	EXPECT_EQ(instancer->get_mmi_region_count(), regions);

	// Materials
	renderer = instancer->get_cluster_renderer(1);
	const auto surface_material = [&]() { return Ref<Material>(renderer->get_materials()[0]); };
	ma->set_highlighted(true);
	draw_frame();
	EXPECT_TRUE(surface_material() == ma->get_highlight_material());
	ma->set_highlighted(false);
	draw_frame();
	EXPECT_TRUE(surface_material() == ma->get_mesh(0)->surface_get_material(0));
	const Ref<StandardMaterial3D> material = make_material(Color(1.f, 0.f, 0.f));
	ma->set_material_override(material);
	draw_frame();
	EXPECT_TRUE(surface_material() == material);
	material->set_transparency(BaseMaterial3D::TRANSPARENCY_ALPHA);
	CHECK_FALLBACK(1, "Transparent materials are not supported");
	material->set_transparency(BaseMaterial3D::TRANSPARENCY_DISABLED);
	CHECK_DRAWN(1);

	ma->set_visibility_layers(4);
	CHECK_DRAWN(1);
	EXPECT_EQ(int(instancer->get_cluster_renderer(1)->get_layers()), 4);
	ma->set_visibility_layers(1);

	// The mesh changes
	ma->get_mesh(0)->call("set_radial_segments", 64);
	(void)ma->get_mesh(0)->get_aabb();
	CHECK_FALLBACK(1, "Building clusters");
	EXPECT_TRUE(wait_for_clusters(terrain, 1));
	CHECK_DRAWN(1);
	EXPECT_TRUE(instancer->get_cluster_renderer(1)->get_cluster_mesh() == ma->request_cluster_mesh());
	ma->set_scene_file(make_scene({ make_mesh(32, 2.f) }, make_material()));
	ma->set_lod_range(0, 0.f);
	EXPECT_TRUE(wait_for_clusters(terrain, 1));
	CHECK_DRAWN(1);

	ma->set_generated_type(Terrain3DMeshAsset::TYPE_TEXTURE_CARD);
	draw_frame();
	EXPECT_EQ(instancer->get_cluster_status(1), String("Texture cards don't need clusters"));
}

// The allowed error of the mesh asset, and of shadows, which depends on the lights
void test_error(Terrain3D *p_terrain) {
	TestScene scene(p_terrain, Vector3(0.f, 10.f, 30.f));
	Terrain3D *terrain = scene.terrain;
	scene.add_regions();
	terrain->get_assets()->set_mesh_asset(0, make_asset("A", 1, make_material(), 128));
	add_instances(terrain, 0, 50, 20.f);
	const Ref<Terrain3DMeshAsset> ma = terrain->get_assets()->get_mesh_asset(0);
	ma->set_use_clusters(true);
	EXPECT_TRUE(wait_for_clusters(terrain, 0));
	const Ref<Terrain3DClusterRenderer> renderer = terrain->get_instancer()->get_cluster_renderer(0);
	int last = 1 << 30;
	for (const real_t error : { .25f, 1.f, 4.f, 16.f }) {
		ma->set_cluster_error(error);
		CHECK_DRAWN(0);
		const int count = renderer->read_draws(false).size() / Terrain3DClusterRenderer::DRAW_SIZE;
		UtilityFunctions::print("Error of ", error, " px: ", count, " clusters");
		EXPECT_TRUE(count < last || count == 50); // One for each instance is the lowest detail
		last = count;
	}

	// The light with the smallest pixels in its shadow map counts
	const auto get_error = [&]() {
		draw_frame();
		return renderer->get_shadow_error();
	};
	const real_t before = get_error();
	DirectionalLight3D *sun = memnew(DirectionalLight3D);
	sun->set_shadow_mode(DirectionalLight3D::SHADOW_ORTHOGONAL);
	sun->set_param(Light3D::PARAM_SHADOW_MAX_DISTANCE, 20.f);
	terrain->get_parent()->add_child(sun);
	EXPECT_EQ(get_error(), before);
	sun->set_shadow(true);
	PackedVector3Array corners;
	const Size2 size = scene.camera->get_viewport()->get_visible_rect().size;
	for (const real_t depth : { real_t(scene.camera->get_near()), real_t(20.f) }) {
		for (const Vector2 &corner : { Vector2(), Vector2(size.x, 0.f), Vector2(0.f, size.y), Vector2(size) }) {
			corners.push_back(scene.camera->project_position(corner, depth));
		}
	}
	Vector3 center;
	for (const Vector3 &corner : corners) {
		center += corner / 8.f;
	}
	const int atlas_size = ProjectSettings::get_singleton()->get_setting_with_override("rendering/lights_and_shadows/directional_shadow/size");
	const real_t expected = corners[7].distance_to(center) / atlas_size; // Half a pixel
	EXPECT_TRUE(Math::abs(get_error() - expected) < expected * 0.01f);
	EXPECT_TRUE(before <= 0.f || expected < before);
	sun->set_visible(false);
	EXPECT_EQ(get_error(), before);
	sun->set_visible(true);

	// Lamps need full detail around them
	const size_t lamps = renderer->get_shadow_error_exceptions().size();
	OmniLight3D *lamp = memnew(OmniLight3D);
	lamp->set_param(Light3D::PARAM_RANGE, 7.f);
	terrain->get_parent()->add_child(lamp);
	draw_frame();
	EXPECT_EQ(renderer->get_shadow_error_exceptions().size(), lamps);
	lamp->set_shadow(true);
	draw_frame();
	EXPECT_EQ(renderer->get_shadow_error_exceptions().size(), lamps + 1);
	bool found = false;
	for (const AABB &box : renderer->get_shadow_error_exceptions()) {
		found = found || box.is_equal_approx(AABB(V3(-7.f), V3(14.f)));
	}
	EXPECT_TRUE(found);
	EXPECT_TRUE(get_error() > 0.f);
	CHECK_DRAWN(0);
	// A small lamp next to any instance gives its shadow more detail, wherever its cell is
	ma->set_cluster_error(.25f);
	lamp->set_param(Light3D::PARAM_RANGE, .5f);
	sun->set_param(Light3D::PARAM_SHADOW_MAX_DISTANCE, 4000.f); // Large pixels
	const auto count_shadows = [&]() {
		draw_frame();
		return int(renderer->read_draws(true).size() / Terrain3DClusterRenderer::DRAW_SIZE);
	};
	lamp->set_position(Vector3(0.f, 900.f, 0.f));
	const int coarse = count_shadows();
	int missed = 0;
	for (const DrawnInstance &instance : get_region_instances(terrain, 0)) {
		lamp->set_position(instance.transform.origin);
		missed += count_shadows() <= coarse;
	}
	UtilityFunctions::print("Shadows without lamps: ", coarse, " clusters. Lamps that changed nothing: ", missed);
	EXPECT_EQ(missed, 0);
	for (Node *node : { static_cast<Node *>(sun), static_cast<Node *>(lamp) }) {
		remove_from_tree(node);
		memdelete(node);
	}
	EXPECT_EQ(get_error(), before);
	EXPECT_EQ(renderer->get_shadow_error_exceptions().size(), lamps);
}

void test_viewers(Terrain3D *p_terrain) {
	TestScene scene(p_terrain);
	Terrain3D *terrain = scene.terrain;
	Terrain3DInstancer *instancer = terrain->get_instancer();
	scene.add_regions();
	add_instances(terrain, 0, 100, SIZE - 2.f);
	const Ref<Terrain3DMeshAsset> ma = terrain->get_assets()->get_mesh_asset(0);
	ma->set_use_clusters(true);
	EXPECT_TRUE(wait_for_clusters(terrain, 0));

	// Closer cameras pick more triangles
	const auto count_clusters = [&](const Vector3 &p_position) {
		scene.camera->set_position(p_position);
		draw_frame();
		return int(instancer->get_cluster_renderer(0)->read_draws(false).size() / Terrain3DClusterRenderer::DRAW_SIZE);
	};
	const int near_clusters = count_clusters(get_region_instances(terrain, 0)[0].transform.origin + Vector3(0.f, 3.f, 0.f));
	const int far_clusters = count_clusters(Vector3(0.f, 1500.f, 0.f));
	EXPECT_TRUE(near_clusters > far_clusters);
	EXPECT_EQ(far_clusters, 100);
	// Only the size matters without perspective
	scene.camera->set_orthogonal(5.f, .05f, 4000.f);
	const int ortho_clusters = count_clusters(Vector3(0.f, 1500.f, 0.f));
	EXPECT_TRUE(ortho_clusters > far_clusters * 2);
	EXPECT_EQ(count_clusters(Vector3(0.f, 100.f, 0.f)), ortho_clusters);
	scene.camera->set_perspective(75.f, .05f, 4000.f);
	// Another anchor
	count_clusters(Vector3(30000.f, 50.f, 0.f));
	CHECK_DRAWN(0);
	count_clusters(Vector3(0.f, 60.f, 80.f));
	CHECK_DRAWN(0);

	// Makes more space when there isn't enough. Until then all instances are still drawn
	const Ref<Terrain3DClusterRenderer> renderer = instancer->get_cluster_renderer(0);
	scene.camera->set_position(Vector3(0.f, 15.f, 0.f));
	terrain->get_assets()->get_mesh_asset(0)->set_cluster_error(1.f);
	draw_frame();
	const PackedByteArray draws = renderer->read_draws(false);
	renderer->set_max_clusters(150);
	for (int i = 0; i < 20; i++) {
		CHECK_DRAWN(0);
	}
	EXPECT_TRUE(renderer->get_max_clusters() > 150);
	EXPECT_EQ(renderer->read_draws(false).size(), draws.size());

	// Another viewport in the same world
	SubViewport *viewport = memnew(SubViewport);
	viewport->set_size(V2I(64));
	Camera3D *camera = memnew(Camera3D);
	viewport->add_child(camera);
	viewport->set_update_mode(SubViewport::UPDATE_ALWAYS);
	terrain->get_parent()->add_child(viewport);
	CHECK_FALLBACK(0, "More than one camera sees the mesh");
	camera->set_cull_mask(2);
	CHECK_DRAWN(0);
	camera->set_cull_mask(1);
	CHECK_FALLBACK(0, "More than one camera sees the mesh");
	viewport->set_use_own_world_3d(true);
	CHECK_DRAWN(0);
	viewport->set_use_own_world_3d(false);
	CHECK_FALLBACK(0, "More than one camera sees the mesh");
	viewport->set_update_mode(SubViewport::UPDATE_DISABLED);
	CHECK_DRAWN(0);
	remove_from_tree(viewport);
	memdelete(viewport);

	// Reflection probes
	ReflectionProbe *probe = memnew(ReflectionProbe);
	terrain->get_parent()->add_child(probe);
	CHECK_FALLBACK(0, "A reflection probe sees the mesh");
	probe->set_cull_mask(2);
	CHECK_DRAWN(0);
	probe->set_cull_mask(1);
	CHECK_FALLBACK(0, "A reflection probe sees the mesh");
	probe->set_visible(false);
	CHECK_DRAWN(0);
	probe->set_visible(true);
	remove_from_tree(probe);
	CHECK_DRAWN(0);
	memdelete(probe);

	// Without any camera it keeps what it has
	scene.camera->clear_current(false);
	draw_frame();
	EXPECT_TRUE(instancer->is_drawing_clusters(0));
	scene.camera->make_current();
	CHECK_DRAWN(0);
}

void test_streamed(Terrain3D *p_terrain) {
	DirAccess::make_dir_recursive_absolute(DIR);
	{
		TestScene scene(p_terrain);
		for (int y = -3; y <= 3; y++) {
			for (int x = -3; x <= 3; x++) {
				add_test_region(scene.terrain, Vector2i(x, y));
			}
		}
		add_instances(scene.terrain, 0, 600, SIZE * 2.9f);
		draw_frame();
		scene.terrain->get_data()->save_directory(DIR);
	}
	TestScene scene(p_terrain);
	Terrain3D *terrain = scene.terrain;
	terrain->get_assets()->get_mesh_asset(0)->set_use_clusters(true);
	terrain->set_clipmap_target(scene.camera);
	terrain->set_streaming_enabled(true);
	terrain->set_streaming_distance(1);
	terrain->set_streaming_slots(25);
	terrain->set_data_directory(DIR);
	const auto stream_to = [&](const Vector2i &p_loc) {
		scene.camera->set_position(terrain->get_data()->region_to_world(p_loc) + Vector3(SIZE * .5f, 40.f, SIZE * .5f));
		for (int i = 0; i < 300; i++) {
			terrain->get_streamer()->step();
			OS::get_singleton()->delay_msec(1);
		}
	};
	stream_to(V2I_ZERO);
	EXPECT_TRUE(wait_for_clusters(terrain, 0));
	CHECK_DRAWN(0);
	const int count = terrain->get_assets()->get_mesh_asset(0)->get_instance_count();
	EXPECT_TRUE(count > 0 && count < 600);
	for (const Vector2i &loc : { Vector2i(2, 0), Vector2i(-2, 1) }) {
		stream_to(loc);
		CHECK_DRAWN(0);
	}
	EXPECT_FALSE(terrain->shift_origin(Vector3(200.f, 0.f, -100.f) * SIZE).is_zero_approx());
	CHECK_DRAWN(0);
	stream_to(V2I_ZERO);
	CHECK_DRAWN(0);
}

// What is culled is tested in test_cluster_culling.cpp. This tests when
void test_culling(Terrain3D *p_terrain) {
	using Renderer = Terrain3DClusterRenderer;
	TestScene scene(p_terrain, Vector3(0.f, 20.f, 0.f));
	Terrain3D *terrain = scene.terrain;
	Terrain3DInstancer *instancer = terrain->get_instancer();
	scene.add_regions();
	add_instances(terrain, 0, 200, SIZE - 2.f);
	terrain->get_assets()->get_mesh_asset(0)->set_use_clusters(true);
	EXPECT_TRUE(wait_for_clusters(terrain, 0));
	scene.camera->set_rotation(Vector3(-.3f, 0.f, 0.f)); // Half of the instances are behind it
	scene.camera->force_update_transform();
	const Ref<Renderer> renderer = instancer->get_cluster_renderer(0);
	const auto draw_with = [&](const Renderer::Culling p_culling) {
		instancer->set_cluster_culling(p_culling);
		for (int i = 0; i < 3; i++) {
			draw_frame();
		}
		return renderer->get_culling();
	};
	EXPECT_EQ(draw_with(Renderer::CULLING_NONE), Renderer::CULLING_NONE);
	EXPECT_TRUE(instancer->get_cluster_culler().is_null());
	const TypedArray<PackedInt32Array> all = renderer->read_selection();
	const TypedArray<PackedInt32Array> shadows = renderer->read_shadow_selection();
	int counts[Renderer::CULLING_MAX] = {};
	for (const Renderer::Culling culling : { Renderer::CULLING_NONE, Renderer::CULLING_FRUSTUM, Renderer::CULLING_OCCLUSION }) {
		EXPECT_EQ(draw_with(culling), culling);
		EXPECT_TRUE(renderer->read_shadow_selection() == shadows);
		const TypedArray<PackedInt32Array> drawn = renderer->read_selection();
		for (int i = 0; i < drawn.size(); i++) {
			for (const int id : PackedInt32Array(drawn[i])) {
				counts[culling]++;
				EXPECT_TRUE(PackedInt32Array(all[i]).has(id));
			}
		}
	}
	UtilityFunctions::print("Without culling, frustum, occlusion: ", counts[0], ", ", counts[1], ", ", counts[2], " clusters");
	EXPECT_TRUE(counts[1] > 0 && counts[1] < counts[0] * 3 / 4);
	EXPECT_TRUE(counts[2] > 0 && counts[2] <= counts[1]);

	// SDFGI sees the visible instances from elsewhere, and so do height fields for particles
	Ref<Environment> environment;
	environment.instantiate();
	scene.camera->set_environment(environment);
	EXPECT_EQ(draw_with(Renderer::CULLING_OCCLUSION), Renderer::CULLING_OCCLUSION);
	environment->set_sdfgi_enabled(true);
	EXPECT_EQ(draw_with(Renderer::CULLING_OCCLUSION), Renderer::CULLING_NONE);
	EXPECT_TRUE(renderer->read_selection() == all);
	environment->set_sdfgi_enabled(false);
	EXPECT_EQ(draw_with(Renderer::CULLING_OCCLUSION), Renderer::CULLING_OCCLUSION);
	GPUParticlesCollisionHeightField3D *collider = memnew(GPUParticlesCollisionHeightField3D);
	terrain->get_parent()->add_child(collider);
	EXPECT_EQ(draw_with(Renderer::CULLING_OCCLUSION), Renderer::CULLING_NONE);
	collider->set_visible(false);
	EXPECT_EQ(draw_with(Renderer::CULLING_OCCLUSION), Renderer::CULLING_OCCLUSION);
	remove_from_tree(collider);
	memdelete(collider);
	EXPECT_EQ(draw_with(Renderer::CULLING_OCCLUSION), Renderer::CULLING_OCCLUSION);

	// Two terrains in one world use the same camera
	{
		TestScene other(p_terrain, Vector3(0.f, 20.f, 0.f));
		other.add_regions();
		add_instances(other.terrain, 0, 200, SIZE - 2.f);
		other.terrain->get_assets()->get_mesh_asset(0)->set_use_clusters(true);
		EXPECT_TRUE(wait_for_clusters(other.terrain, 0));
		other.terrain->get_instancer()->set_cluster_culling(Renderer::CULLING_OCCLUSION);
		EXPECT_EQ(draw_with(Renderer::CULLING_OCCLUSION), Renderer::CULLING_OCCLUSION);
		EXPECT_TRUE(instancer->get_cluster_culler().is_valid());
		EXPECT_TRUE(instancer->get_cluster_culler() == other.terrain->get_instancer()->get_cluster_culler());
		rs()->force_sync();
		EXPECT_TRUE(instancer->get_cluster_culler()->is_running());
	}
	EXPECT_EQ(draw_with(Renderer::CULLING_OCCLUSION), Renderer::CULLING_OCCLUSION);
	rs()->force_sync();
	EXPECT_TRUE(instancer->get_cluster_culler()->is_running());
	EXPECT_TRUE(renderer->read_shadow_selection() == shadows);
}

void test_leaks(Terrain3D *p_terrain) {
	using Usage = std::vector<int64_t>;
	const auto get_usage = []() {
		rs()->force_sync(); // Frames that are waiting to be drawn also hold objects
		return Usage({ int64_t(Performance::get_singleton()->get_monitor(Performance::OBJECT_COUNT)),
				int64_t(rs()->get_rendering_info(RenderingServer::RENDERING_INFO_BUFFER_MEM_USED)),
				int64_t(rs()->get_rendering_info(RenderingServer::RENDERING_INFO_TEXTURE_MEM_USED)) });
	};
	// Some nodes of the test scenes are only freed after the tests, so compare with not using clusters
	Usage growth[2];
	for (const bool use_clusters : { false, true }) {
		Usage before;
		for (int i = 0; i < 5; i++) {
			{
				TestScene scene(p_terrain);
				Terrain3D *terrain = scene.terrain;
				scene.add_regions();
				terrain->get_instancer()->set_cluster_culling(Terrain3DClusterRenderer::CULLING_OCCLUSION);
				add_instances(terrain, 0, 100, SIZE - 2.f);
				const Ref<Terrain3DMeshAsset> ma = terrain->get_assets()->get_mesh_asset(0);
				for (int j = 0; j < 4; j++) {
					ma->set_use_clusters(use_clusters);
					EXPECT_TRUE(wait_for_clusters(terrain, 0, use_clusters));
					ma->set_use_clusters(false);
					draw_frame();
				}
				ma->set_use_clusters(use_clusters);
				EXPECT_TRUE(wait_for_clusters(terrain, 0, use_clusters));
			}
			for (int j = 0; j < 5; j++) {
				draw_frame();
			}
			if (i == 1) { // Shaders and pools have settled
				before = get_usage();
			}
		}
		const Usage after = get_usage();
		for (size_t i = 0; i < after.size(); i++) {
			growth[use_clusters].push_back(after[i] - before[i]);
		}
	}
	for (size_t i = 0; i < growth[0].size(); i++) {
		EXPECT_EQ(growth[1][i], growth[0][i]);
	}
}

} // namespace

void test_cluster_assets(Terrain3D *p_terrain) {
	test_property();
	test_building();
	test_problems();
	test_material_keys();
}

void test_cluster_instancer(Terrain3D *p_terrain) {
	if (!Terrain3DClusterRenderer::is_supported() || RS->get_current_rendering_method() != "forward_plus") {
		// Everything must keep working with MultiMeshes
		TestScene scene(p_terrain);
		Terrain3D *terrain = scene.terrain;
		scene.add_regions();
		add_instances(terrain, 0, 100, SIZE - 2.f);
		terrain->get_assets()->get_mesh_asset(0)->set_use_clusters(true);
		CHECK_FALLBACK(0, "Clusters need the Forward+ renderer");
		EXPECT_EQ(terrain->get_instancer()->get_mmi_region_count(), 4);
		terrain->get_assets()->get_mesh_asset(0)->set_use_clusters(false);
		CHECK_FALLBACK(0, "Not used");
		UtilityFunctions::print("The rest is skipped, as it needs the Forward+ renderer. Don't use --headless to run it");
		return;
	}
	test_editing(p_terrain);
	test_settings(p_terrain);
	test_error(p_terrain);
	test_viewers(p_terrain);
	test_streamed(p_terrain);
	test_culling(p_terrain);
	test_leaks(p_terrain);
}
