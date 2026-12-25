// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/display_server.hpp>
#include <godot_cpp/classes/os.hpp>
#include <godot_cpp/classes/resource_saver.hpp>

#include "terrain_3d.h"
#include "terrain_3d_assets.h"
#include "terrain_3d_data.h"
#include "terrain_3d_streamer.h"
#include "tests.h"

using namespace Terrain3DTests;

// Tests region streaming together with origin shifting, color maps, and compression, and that the
// shader receives matching tables. Also see project/tests/ for tests of streaming over many frames.

namespace {

constexpr int SIZE = 64;
constexpr int EXTENT = 3; // Regions from -3 to 3
const char *DIR = "user://terrain3d_tests_streaming";

// The dummy renderer used by --headless doesn't store shader parameters or textures to read back
bool can_read_back() {
	return DisplayServer::get_singleton()->get_name() != "headless";
}

// Moves the target to the center of a region, given without the origin offset, and streams until idle
void stream_to(Terrain3D *p_terrain, Node3D *p_target, const Vector2i &p_region_loc) {
	Terrain3DData *data = p_terrain->get_data();
	p_target->set_global_position(data->region_to_world(p_region_loc) + Vector3(SIZE * .5f, 0.f, SIZE * .5f));
	Terrain3DStreamer *streamer = p_terrain->get_streamer();
	int idle = 0;
	for (int i = 0; i < 2000 && idle < 3; i++) {
		const Dictionary before = streamer->get_stats();
		streamer->step();
		const Dictionary after = streamer->get_stats();
		idle = (int(after["inflight"]) == 0 && before["landed_total"] == after["landed_total"] && before["evicted_total"] == after["evicted_total"]) ? idle + 1 : 0;
		OS::get_singleton()->delay_msec(1);
	}
}

// Checks the resident regions, their heights, and that the tables sent to the shader match them
void check_window(Terrain3D *p_terrain, const Vector2i &p_center, const int p_line) {
	Terrain3DData *data = p_terrain->get_data();
	const TypedArray<Vector2i> locations = data->get_region_locations();
	int missing = 0;
	for (int y = -1; y <= 1; y++) {
		for (int x = -1; x <= 1; x++) {
			missing += !data->has_region(p_center + Vector2i(x, y));
		}
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	const RID material = p_terrain->get_material()->get_material_rid();
	const PackedVector2Array shader_locations = rs->material_get_param(material, "_region_locations");
	const PackedInt32Array shader_map = rs->material_get_param(material, "_region_map");
	int wrong_heights = 0;
	int wrong_layers = 0;
	for (const Vector2i &loc : locations) {
		const Vector2i vgrid = loc * SIZE + Vector2i(7, 21);
		wrong_heights += std::abs(data->get_height(data->vgrid_to_world(vgrid)) - test_height(vgrid)) > .001f;
		if (!can_read_back()) {
			continue;
		}
		// The shader reads the layer from the map, then the location of that layer
		const int map_index = Terrain3DData::get_region_map_index(loc);
		const int layer = map_index < shader_map.size() ? shader_map[map_index] - 1 : -1;
		wrong_layers += layer < 0 || layer >= shader_locations.size() || shader_locations[layer] != Vector2(loc);
	}
	if (missing > 0 || wrong_heights > 0 || wrong_layers > 0) {
		UtilityFunctions::print("  Center ", p_center, " on line ", p_line, ": ", missing, " missing, ", wrong_heights, " wrong heights, ",
				wrong_layers, " wrong layers, of ", locations.size());
	}
	EXPECT_EQ(missing, 0);
	EXPECT_EQ(wrong_heights, 0);
	EXPECT_EQ(wrong_layers, 0);
	EXPECT_EQ(data->get_free_slot_count() + locations.size(), data->get_slot_capacity());
	EXPECT_TRUE(data->validate_region_ptrs());
}

} // namespace

void test_streaming(Terrain3D *p_terrain) {
	// Write regions to stream. Colors on one region are compressed
	DirAccess::make_dir_recursive_absolute(DIR);
	Terrain3D *terrain = create_test_terrain(p_terrain, SIZE);
	for (int y = -EXTENT; y <= EXTENT; y++) {
		for (int x = -EXTENT; x <= EXTENT; x++) {
			add_test_region(terrain, Vector2i(x, y));
		}
	}
	const Vector3 red_pos(5.f, 0.f, 5.f);
	terrain->get_data()->set_color(red_pos, Color(1.f, 0.f, 0.f, 1.f));
	Ref<Terrain3DRegion> compressed = terrain->get_data()->get_region(Vector2i(1, 1));
	terrain->get_data()->save_directory(DIR);
	// As saved by the editor with compression enabled
	Ref<Image> color_map = compressed->get_color_map()->duplicate();
	color_map->compress_from_channels(Image::COMPRESS_S3TC, Image::USED_CHANNELS_RGBA);
	compressed->set_compressed_color_map(color_map);
	EXPECT_TRUE(compressed->is_color_compressed());
	ResourceSaver::get_singleton()->save(compressed, compressed->get_path(), ResourceSaver::FLAG_COMPRESS);
	free_test_terrain(terrain);

	// Enabling streaming without a data directory keeps the unsaved terrain
	terrain = create_test_terrain(p_terrain, SIZE);
	add_test_region(terrain, V2I_ZERO);
	terrain->set_streaming_enabled(true);
	EXPECT_FALSE(terrain->is_streaming_active());
	EXPECT_TRUE(terrain->get_data()->has_region(V2I_ZERO));
	free_test_terrain(terrain);

	// Without streaming nothing changes: edits aren't pinned, or saved when freed
	terrain = create_test_terrain(p_terrain, SIZE);
	EXPECT_FALSE(terrain->is_streaming_active());
	terrain->set_data_directory(DIR);
	const int count = (EXTENT * 2 + 1) * (EXTENT * 2 + 1);
	EXPECT_EQ(terrain->get_data()->get_region_count(), count);
	terrain->get_data()->set_height(red_pos, 500.f);
	terrain->get_data()->set_region_pinned(V2I_ZERO, true);
	EXPECT_EQ(terrain->get_data()->get_pinned_locations().size(), 0);
	free_test_terrain(terrain);

	terrain = create_test_terrain(p_terrain, SIZE);
	Node3D *target = memnew(Node3D);
	terrain->add_child(target);
	target->set_as_top_level(true);
	terrain->set_clipmap_target(target);
	terrain->set_streaming_enabled(true);
	terrain->set_streaming_distance(1);
	terrain->set_streaming_slots(25);
	terrain->set_data_directory(DIR);
	Terrain3DData *data = terrain->get_data();
	EXPECT_TRUE(data->is_streaming());

	stream_to(terrain, target, V2I_ZERO);
	check_window(terrain, V2I_ZERO, __LINE__);
	EXPECT_EQ(data->get_region_count(), 9);
	EXPECT_TRUE(std::abs(data->get_height(red_pos) - 500.f) > 1.f);
	EXPECT_NEAR(data->get_color(red_pos).g, 0.f, .01f);

	// Move so slots are reused out of order
	const Vector2i path[] = { Vector2i(2, 0), Vector2i(2, 2), Vector2i(-2, 1), Vector2i(0, 0) };
	for (const Vector2i &center : path) {
		stream_to(terrain, target, center);
		check_window(terrain, center, __LINE__);
	}
	EXPECT_FALSE(data->has_region(Vector2i(-3, 3)));

	// Shift the origin. The same regions should stay, then stream on around the shifted target
	const Vector3 shift = Vector3(-20.f, 0.f, 12.f) * SIZE;
	const PackedInt32Array before = data->get_region_map();
	const Vector3 applied = terrain->shift_origin(shift);
	EXPECT_TRUE(applied.is_equal_approx(shift));
	EXPECT_TRUE(data->get_region_map() == before);
	stream_to(terrain, target, V2I_ZERO);
	EXPECT_TRUE(target->get_global_position().distance_to(shift) < SIZE);
	EXPECT_TRUE(data->get_region_map() == before);
	check_window(terrain, V2I_ZERO, __LINE__);
	for (const Vector2i &center : path) {
		stream_to(terrain, target, center);
		check_window(terrain, center, __LINE__);
	}

	// Disable color maps while streaming, move, and enable them again
	EXPECT_TRUE(data->get_color_maps_rid().is_valid());
	terrain->set_color_map_enabled(false);
	EXPECT_FALSE(data->get_color_maps_rid().is_valid());
	stream_to(terrain, target, Vector2i(1, 1));
	check_window(terrain, Vector2i(1, 1), __LINE__);
	EXPECT_FALSE(data->get_color_maps_rid().is_valid());
	terrain->set_color_map_enabled(true);
	EXPECT_TRUE(data->get_color_maps_rid().is_valid());
	const int layer = data->get_region_id(V2I_ZERO);
	if (can_read_back()) {
		const Ref<Image> layer_image = RenderingServer::get_singleton()->texture_2d_layer_get(data->get_color_maps_rid(), layer);
		EXPECT_TRUE(layer_image.is_valid() && layer_image->get_pixel(5, 5).g < .01f);
	} else {
		UtilityFunctions::print("  Skipped shader tables and textures, which can't be read back with --headless");
	}

	// Remove a region, which mustn't stream in again, then add it back
	stream_to(terrain, target, V2I_ZERO);
	const Vector2i loc(1, 0);
	Ref<Terrain3DRegion> region = data->get_region(loc);
	data->remove_region(region);
	EXPECT_FALSE(data->has_region(loc));
	stream_to(terrain, target, V2I_ZERO);
	EXPECT_FALSE(data->has_region(loc));
	EXPECT_TRUE(data->get_region(loc) == region);
	EXPECT_EQ(int(data->add_region(region)), int(OK));
	check_window(terrain, V2I_ZERO, __LINE__);

	// Adding over a region that's only on disk would lose it. New ones are fine
	{
		ExpectErrors expect;
		EXPECT_TRUE(data->add_region_blank(Vector2i(3, 3)).is_null());
		data->change_region_size(128);
		data->load_directory(DIR);
	}
	EXPECT_TRUE(data->is_streaming());
	EXPECT_EQ(int(terrain->get_region_size()), SIZE);
	EXPECT_TRUE(data->add_region_blank(Vector2i(0, 5)).is_valid());
	EXPECT_TRUE(data->has_region(Vector2i(0, 5)));

	// Reads every region again when disabled
	terrain->set_streaming_enabled(false);
	EXPECT_EQ(terrain->get_data()->get_region_count(), count);

	terrain->remove_child(target);
	memdelete(target);
	free_test_terrain(terrain);
	for (const String &file : DirAccess::get_files_at(DIR)) {
		DirAccess::remove_absolute(String(DIR) + "/" + file);
	}
	DirAccess::remove_absolute(DIR);
}
