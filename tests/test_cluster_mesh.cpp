// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#include <algorithm>
#include <iterator>
#include <map>
#include <set>
#include <tuple>
#include <vector>

#include "terrain_3d_cluster_mesh.h"
#include "terrain_3d_cluster_renderer.h"
#include "tests.h"

using namespace Terrain3DTests;

// Tests that clusters from different levels of detail always fit together without cracks, that each level
// has fewer triangles, and that saved data survives a round trip or is rejected if damaged

namespace {

using ClusterMesh = Terrain3DClusterMesh;
using Edge = std::pair<int, int>;

///////////////////////////
// Test Meshes
///////////////////////////

// Small random numbers that are the same on every platform
struct Random {
	uint32_t state;
	Random(const uint32_t p_seed) :
			state(p_seed) {}
	float next() {
		state = state * 1664525u + 1013904223u;
		return float(state >> 8) / float(1 << 24);
	}
};

// Distance from the center to the surface of the test sphere, in this direction
real_t bumpy_radius(const Vector3 &p_dir) {
	return 1.f + 0.06f * Math::sin(p_dir.x * 9.f) * Math::cos(p_dir.y * 7.f) + 0.03f * Math::sin(p_dir.z * 23.f + p_dir.x * 11.f);
}

Array make_arrays(const PackedVector3Array &p_vertices, const PackedVector3Array &p_normals, const PackedVector2Array &p_uvs, const PackedInt32Array &p_indices) {
	Array arrays;
	arrays.resize(Mesh::ARRAY_MAX);
	arrays[Mesh::ARRAY_VERTEX] = p_vertices;
	if (!p_normals.is_empty()) {
		arrays[Mesh::ARRAY_NORMAL] = p_normals;
	}
	if (!p_uvs.is_empty()) {
		arrays[Mesh::ARRAY_TEX_UV] = p_uvs;
	}
	if (!p_indices.is_empty()) {
		arrays[Mesh::ARRAY_INDEX] = p_indices;
	}
	return arrays;
}

// A closed, bumpy sphere with a UV seam down one side, where vertices share positions but not UVs. It can be
// split into surfaces that meet at the equator. Each may be shifted, to imitate per surface compression.
Ref<ArrayMesh> make_sphere(const int p_rings, const int p_segments, const int p_surfaces = 1, const real_t p_shift = 0.f) {
	Ref<ArrayMesh> mesh;
	mesh.instantiate();
	for (int s = 0; s < p_surfaces; s++) {
		const int first = p_rings * s / p_surfaces;
		const int last = p_rings * (s + 1) / p_surfaces;
		PackedVector3Array vertices, normals;
		PackedVector2Array uvs;
		PackedInt32Array indices;
		for (int ring = first; ring <= last; ring++) {
			for (int seg = 0; seg <= p_segments; seg++) {
				const real_t theta = Math::PI * ring / p_rings;
				const real_t phi = Math::TAU * (seg % p_segments) / p_segments;
				const bool is_pole = ring == 0 || ring == p_rings;
				const Vector3 dir = is_pole ? Vector3(0.f, ring == 0 ? 1.f : -1.f, 0.f)
											: Vector3(Math::sin(theta) * Math::cos(phi), Math::cos(theta), Math::sin(theta) * Math::sin(phi));
				vertices.push_back(dir * bumpy_radius(dir) + V3(p_shift * s));
				normals.push_back(dir);
				uvs.push_back(Vector2(real_t(seg) / p_segments, real_t(ring) / p_rings));
			}
		}
		const int stride = p_segments + 1;
		for (int ring = first; ring < last; ring++) {
			for (int seg = 0; seg < p_segments; seg++) {
				const int a = (ring - first) * stride + seg, b = a + 1, c = a + stride, d = c + 1;
				if (ring > 0) {
					indices.append_array(PackedInt32Array({ a, b, c }));
				}
				if (ring < p_rings - 1) {
					indices.append_array(PackedInt32Array({ b, d, c }));
				}
			}
		}
		mesh->add_surface_from_arrays(Mesh::PRIMITIVE_TRIANGLES, make_arrays(vertices, normals, uvs, indices));
	}
	return mesh;
}

// An open sheet of hills, with a border all around
Ref<ArrayMesh> make_sheet(const int p_size) {
	PackedVector3Array vertices;
	PackedInt32Array indices;
	for (int z = 0; z <= p_size; z++) {
		for (int x = 0; x <= p_size; x++) {
			vertices.push_back(Vector3(x, test_height(Vector2i(x, z)) * 0.3f, z));
		}
	}
	for (int z = 0; z < p_size; z++) {
		for (int x = 0; x < p_size; x++) {
			const int a = z * (p_size + 1) + x, b = a + 1, c = a + p_size + 1, d = c + 1;
			indices.append_array(PackedInt32Array({ a, b, c, b, d, c }));
		}
	}
	Ref<ArrayMesh> mesh;
	mesh.instantiate();
	mesh->add_surface_from_arrays(Mesh::PRIMITIVE_TRIANGLES, make_arrays(vertices, PackedVector3Array(), PackedVector2Array(), indices));
	return mesh;
}

///////////////////////////
// Crack Check
///////////////////////////

// Looks for cracks in a set of clusters without using anything the builder knows about groups or borders.
// Where two triangles meet, each has the shared edge in the opposite direction. An edge without a partner is
// open. That is a crack, unless it runs along a border the original mesh already had.
class CrackChecker {
	const Ref<ClusterMesh> _mesh;
	std::vector<int> _points; // Vertex -> id shared by all vertices in the same place
	std::set<int> _border_points;

	std::vector<Edge> _find_open_edges(const std::vector<int> &p_clusters) const {
		std::vector<Edge> edges;
		for (const int id : p_clusters) {
			const ClusterMesh::Cluster &cluster = _mesh->get_clusters()[id];
			for (int t = 0; t < cluster.triangle_count; t++) {
				int p[3];
				for (int i = 0; i < 3; i++) {
					p[i] = _points[_mesh->get_indices()[cluster.index_offset + t * 3 + i]];
				}
				if (p[0] == p[1] || p[1] == p[2] || p[2] == p[0]) {
					continue; // Has no area, so leaves no hole
				}
				for (int i = 0; i < 3; i++) {
					edges.push_back({ p[i], p[(i + 1) % 3] });
				}
			}
		}
		std::sort(edges.begin(), edges.end());
		std::vector<Edge> open;
		for (const Edge &edge : edges) {
			if (!std::binary_search(edges.begin(), edges.end(), Edge(edge.second, edge.first))) {
				open.push_back(edge);
			}
		}
		return open;
	}

public:
	CrackChecker(const Ref<ClusterMesh> &p_mesh) :
			_mesh(p_mesh) {
		std::map<std::tuple<real_t, real_t, real_t>, int> ids;
		for (int i = 0; i < p_mesh->get_vertex_count(); i++) {
			const Vector3 v = p_mesh->get_vertices()[i];
			_points.push_back(ids.insert({ { v.x, v.y, v.z }, int(ids.size()) }).first->second);
		}
		for (const Edge &edge : _find_open_edges(get_source_clusters())) {
			_border_points.insert(edge.first);
			_border_points.insert(edge.second);
		}
	}

	std::vector<int> get_source_clusters() const {
		std::vector<int> clusters;
		for (int i = 0; i < _mesh->get_cluster_count(); i++) {
			if (_mesh->get_clusters()[i].refined_group == ClusterMesh::SOURCE_GROUP) {
				clusters.push_back(i);
			}
		}
		return clusters;
	}

	bool is_closed() const { return _border_points.empty(); }

	int count_cracks(const std::vector<int> &p_clusters) const {
		int count = 0;
		for (const Edge &edge : _find_open_edges(p_clusters)) {
			count += _border_points.count(edge.first) && _border_points.count(edge.second) ? 0 : 1;
		}
		return count;
	}
};

std::vector<int> to_vector(const PackedInt32Array &p_array) {
	return std::vector<int>(p_array.ptr(), p_array.ptr() + p_array.size());
}

int count_triangles(const Ref<ClusterMesh> &p_mesh, const std::vector<int> &p_clusters) {
	int count = 0;
	for (const int id : p_clusters) {
		count += p_mesh->get_clusters()[id].triangle_count;
	}
	return count;
}

// Volume inside a closed set of clusters. Overlapping clusters, or missing ones, change it
double get_volume(const Ref<ClusterMesh> &p_mesh, const std::vector<int> &p_clusters) {
	double volume = 0.0;
	for (const int id : p_clusters) {
		const ClusterMesh::Cluster &cluster = p_mesh->get_clusters()[id];
		for (int i = cluster.index_offset; i < cluster.index_offset + cluster.triangle_count * 3; i += 3) {
			const Vector3 a = p_mesh->get_vertices()[p_mesh->get_indices()[i]];
			const Vector3 b = p_mesh->get_vertices()[p_mesh->get_indices()[i + 1]];
			const Vector3 c = p_mesh->get_vertices()[p_mesh->get_indices()[i + 2]];
			volume += a.dot(b.cross(c)) / 6.0;
		}
	}
	return Math::abs(volume);
}

// Picks a random level for each part of the mesh. A group may only be simplified if all of the finer
// groups below it are. This allows wilder mixes than any camera position would.
std::vector<int> select_random(const Ref<ClusterMesh> &p_mesh, Random &r_random, const float p_chance) {
	const int group_count = p_mesh->get_group_count();
	std::vector<char> simplified(group_count, 1);
	for (int i = 0; i < p_mesh->get_cluster_count(); i++) { // Sorted by group, finest first
		const ClusterMesh::Cluster &cluster = p_mesh->get_clusters()[i];
		if (i == 0 || cluster.group != p_mesh->get_clusters()[i - 1].group) {
			simplified[cluster.group] = p_mesh->get_groups()[cluster.group].error < FLT_MAX && r_random.next() < p_chance;
		}
		if (cluster.refined_group != ClusterMesh::SOURCE_GROUP && !simplified[cluster.refined_group]) {
			simplified[cluster.group] = 0;
		}
	}
	std::vector<int> selected;
	for (int i = 0; i < p_mesh->get_cluster_count(); i++) {
		const ClusterMesh::Cluster &cluster = p_mesh->get_clusters()[i];
		if (!simplified[cluster.group] && (cluster.refined_group == ClusterMesh::SOURCE_GROUP || simplified[cluster.refined_group])) {
			selected.push_back(i);
		}
	}
	return selected;
}

// Picks clusters as the renderer will, by how large each error looks from the camera
std::vector<int> select_from_camera(const Ref<ClusterMesh> &p_mesh, const Vector3 &p_camera, const real_t p_angle) {
	const auto is_good_enough = [&](const int p_group) {
		const ClusterMesh::Group &group = p_mesh->get_groups()[p_group];
		const Vector3 center(group.sphere.center[0], group.sphere.center[1], group.sphere.center[2]);
		return group.error <= MAX(p_camera.distance_to(center) - group.sphere.radius, real_t(0.f)) * p_angle;
	};
	std::vector<int> selected;
	for (int i = 0; i < p_mesh->get_cluster_count(); i++) {
		const ClusterMesh::Cluster &cluster = p_mesh->get_clusters()[i];
		if (!is_good_enough(cluster.group) && (cluster.refined_group == ClusterMesh::SOURCE_GROUP || is_good_enough(cluster.refined_group))) {
			selected.push_back(i);
		}
	}
	// The real selection must match this, which calculates it separately
	EXPECT_TRUE(selected == to_vector(p_mesh->select_clusters_from(p_camera, p_angle)));
	return selected;
}

int count_mesh_triangles(const Ref<Mesh> &p_mesh) {
	int count = 0;
	for (int s = 0; s < p_mesh->get_surface_count(); s++) {
		const Array arrays = p_mesh->surface_get_arrays(s);
		const PackedInt32Array indices = arrays[Mesh::ARRAY_INDEX];
		const PackedVector3Array vertices = arrays[Mesh::ARRAY_VERTEX];
		count += (indices.is_empty() ? vertices.size() : indices.size()) / 3;
	}
	return count;
}

// Runs every check that should hold for any mesh
void check_mesh(const String &p_name, const Ref<Mesh> &p_mesh, const bool p_closed = true) {
	Ref<ClusterMesh> clusters;
	clusters.instantiate();
	const uint64_t start = Time::get_singleton()->get_ticks_msec();
	EXPECT_EQ(int(clusters->build(p_mesh)), int(OK));
	const uint64_t build_time = Time::get_singleton()->get_ticks_msec() - start;
	if (!clusters->is_built()) {
		return;
	}
	const CrackChecker checker(clusters);
	EXPECT_EQ(checker.is_closed(), p_closed); // Gaps in the original would hide cracks

	// The finest level is the whole original mesh
	const int source_triangles = count_mesh_triangles(p_mesh);
	EXPECT_EQ(count_triangles(clusters, checker.get_source_clusters()), source_triangles);

	// Errors only grow, and spheres contain the finer groups. Otherwise a fine and coarse version of the
	// same place could both be drawn, or neither
	int bad_order = 0;
	for (int i = 0; i < clusters->get_cluster_count(); i++) {
		const ClusterMesh::Cluster &cluster = clusters->get_clusters()[i];
		if (cluster.refined_group == ClusterMesh::SOURCE_GROUP) {
			continue;
		}
		const ClusterMesh::Group &group = clusters->get_groups()[cluster.group];
		const ClusterMesh::Group &finer = clusters->get_groups()[cluster.refined_group];
		const Vector3 center(group.sphere.center[0], group.sphere.center[1], group.sphere.center[2]);
		const Vector3 finer_center(finer.sphere.center[0], finer.sphere.center[1], finer.sphere.center[2]);
		const bool contained = center.distance_to(finer_center) + finer.sphere.radius <= group.sphere.radius * 1.0001f + 0.0001f;
		bad_order += finer.error > group.error || !contained ? 1 : 0;
	}
	EXPECT_EQ(bad_order, 0);

	// Every mix of levels is free of cracks, and covers the mesh once
	std::vector<std::vector<int>> selections;
	std::set<float> errors = { 0.f };
	for (int i = 0; i < clusters->get_group_count(); i++) {
		const float error = clusters->get_groups()[i].error;
		if (error < FLT_MAX) {
			errors.insert(error);
		}
	}
	const int step = MAX(1, int(errors.size()) / 25);
	int n = 0;
	for (const float error : errors) {
		if (n++ % step == 0 || error == *errors.rbegin()) {
			selections.push_back(to_vector(clusters->select_clusters(error)));
		}
	}
	const int coarsest = int(selections.size()) - 1;
	Random random(12345);
	for (int i = 0; i < 40; i++) {
		selections.push_back(select_random(clusters, random, 0.5f + 0.5f * random.next()));
	}
	const AABB aabb = p_mesh->get_aabb();
	for (int i = 0; i < 25; i++) {
		const Vector3 offset(random.next() * 3.f - 1.f, random.next() * 3.f - 1.f, random.next() * 3.f - 1.f);
		selections.push_back(select_from_camera(clusters, aabb.position + aabb.size * offset, 0.0005f * Math::pow(2.f, i % 8)));
	}
	const double volume = get_volume(clusters, checker.get_source_clusters());
	const real_t small_error = aabb.get_longest_axis_size() * 0.05f;
	int cracks = 0, empty = 0, wrong_volume = 0, volumes_checked = 0, mixed = 0;
	for (const std::vector<int> &selection : selections) {
		cracks += checker.count_cracks(selection);
		empty += selection.empty() ? 1 : 0;
		std::set<int> levels;
		float largest_error = 0.f;
		for (const int id : selection) {
			const ClusterMesh::Cluster &cluster = clusters->get_clusters()[id];
			levels.insert(clusters->get_group_levels()[cluster.group]);
			if (cluster.refined_group != ClusterMesh::SOURCE_GROUP) {
				largest_error = MAX(largest_error, clusters->get_groups()[cluster.refined_group].error);
			}
		}
		mixed += levels.size() > 1 ? 1 : 0;
		// Overlapping or missing parts would change the volume. The coarsest levels do too, so are skipped
		if (checker.is_closed() && largest_error < small_error) {
			wrong_volume += Math::abs(get_volume(clusters, selection) / volume - 1.0) > 0.15 ? 1 : 0;
			volumes_checked++;
		}
	}
	EXPECT_EQ(cracks, 0);
	EXPECT_EQ(empty, 0);
	EXPECT_EQ(wrong_volume, 0);
	EXPECT_TRUE(!checker.is_closed() || volumes_checked > 0);
	if (clusters->get_cluster_count() > 100) { // Small meshes have one group per level, so can't mix them
		EXPECT_TRUE(mixed > 40);
	}

	String levels;
	for (int i = 0; i < clusters->get_level_count(); i++) {
		levels += (i > 0 ? " " : "") + String::num_int64(clusters->get_level_triangle_count(i));
	}
	UtilityFunctions::print(p_name, ": ", build_time, " ms, ", clusters->get_cluster_count(), " clusters, ",
			checker.is_closed() ? "closed" : "open", ", ", int64_t(selections.size()), " mixes (", mixed, " of several levels, ", volumes_checked, " volumes), coarsest ",
			count_triangles(clusters, selections[coarsest]), ", triangles per level: ", levels);
}

///////////////////////////
// Tests
///////////////////////////

void test_levels() {
	Ref<ClusterMesh> clusters;
	clusters.instantiate();
	EXPECT_EQ(int(clusters->build(make_sphere(100, 200))), int(OK));
	EXPECT_EQ(clusters->get_level_triangle_count(0), 100 * 200 * 2 - 2 * 200);

	// Each level has about half of the triangles, until few are left
	for (int i = 1; i < clusters->get_level_count(); i++) {
		const int finer = clusters->get_level_triangle_count(i - 1);
		if (finer > 1000) {
			EXPECT_NEAR(real_t(clusters->get_level_triangle_count(i)) / finer, 0.5f, 0.1f);
		}
	}
	EXPECT_TRUE(clusters->get_triangle_count(clusters->select_clusters(1000.f)) <= ClusterMesh::MAX_TRIANGLES);

	// Allowing more error selects fewer triangles, and the surface stays about that close to the real shape
	int previous = INT32_MAX;
	real_t source_distance = 0.f; // The original triangles are flat, so aren't exactly on the shape either
	for (const real_t error : { 0.f, 0.001f, 0.003f, 0.01f, 0.03f, 0.1f }) {
		const PackedInt32Array selected = clusters->select_clusters(error);
		const int triangles = clusters->get_triangle_count(selected);
		EXPECT_TRUE(triangles <= previous);
		previous = triangles;
		real_t furthest = 0.f;
		for (int i = 0; i < selected.size(); i++) {
			const ClusterMesh::Cluster &cluster = clusters->get_clusters()[selected[i]];
			for (int t = 0; t < cluster.triangle_count; t++) {
				Vector3 middle;
				for (int j = 0; j < 3; j++) {
					middle += clusters->get_vertices()[clusters->get_indices()[cluster.index_offset + t * 3 + j]] / 3.f;
				}
				furthest = MAX(furthest, Math::abs(middle.length() - bumpy_radius(middle.normalized())));
			}
		}
		UtilityFunctions::print("error ", error, ": ", triangles, " triangles, furthest from the real shape ", furthest);
		if (error == 0.f) {
			source_distance = furthest;
		}
		EXPECT_TRUE(furthest <= error * 2.f + source_distance);
	}
	// Odd values still select something
	EXPECT_TRUE(clusters->select_clusters(INFINITY).size() > 0);
	EXPECT_EQ(clusters->get_triangle_count(clusters->select_clusters(NAN)), clusters->get_level_triangle_count(0));
	EXPECT_EQ(clusters->get_triangle_count(clusters->select_clusters(-1.f)), clusters->get_level_triangle_count(0));

	// The bounding sphere used for culling contains the cluster
	int outside = 0;
	for (int i = 0; i < clusters->get_cluster_count(); i++) {
		const ClusterMesh::Cluster &cluster = clusters->get_clusters()[i];
		const ClusterMesh::Sphere &sphere = clusters->get_cluster_spheres()[i];
		const Vector3 center(sphere.center[0], sphere.center[1], sphere.center[2]);
		for (int j = 0; j < cluster.triangle_count * 3; j++) {
			const Vector3 vertex = clusters->get_vertices()[clusters->get_indices()[cluster.index_offset + j]];
			outside += vertex.distance_to(center) > sphere.radius * 1.0001f + 0.0001f ? 1 : 0;
		}
	}
	EXPECT_EQ(outside, 0);
}

// The crack check must find cracks when they exist, or passing it means nothing
void test_crack_checker() {
	Ref<ClusterMesh> clusters;
	clusters.instantiate();
	clusters->build(make_sphere(60, 120));
	const CrackChecker checker(clusters);
	EXPECT_TRUE(checker.is_closed());

	std::vector<int> missing_one = checker.get_source_clusters();
	missing_one.pop_back();
	EXPECT_TRUE(checker.count_cracks(missing_one) > 0);

	// Ordinary LODs side by side: full detail on one half of the mesh, and level 3 on the other
	std::vector<int> halves;
	for (int i = 0; i < clusters->get_cluster_count(); i++) {
		const bool is_right = clusters->get_cluster_spheres()[i].center[0] > 0.f;
		if (clusters->get_group_levels()[clusters->get_clusters()[i].group] == (is_right ? 0 : 3)) {
			halves.push_back(i);
		}
	}
	EXPECT_TRUE(checker.count_cracks(halves) > 0);
}

// Counts triangles close to, and far from, the camera
void test_camera() {
	Ref<ClusterMesh> clusters;
	clusters.instantiate();
	clusters->build(make_sphere(200, 400));
	const Vector3 camera(1.3f, 0.f, 0.f);
	const PackedInt32Array selected = clusters->select_clusters_from(camera, 0.003f);
	int near_level = 0, far_level = 0, near_count = 0, far_count = 0;
	for (int i = 0; i < selected.size(); i++) {
		const int level = clusters->get_group_levels()[clusters->get_clusters()[selected[i]].group];
		const real_t x = clusters->get_cluster_spheres()[selected[i]].center[0];
		if (x > 0.8f) {
			near_level += level;
			near_count++;
		} else if (x < 0.f) {
			far_level += level;
			far_count++;
		}
	}
	EXPECT_TRUE(near_count > 0 && far_count > 0);
	EXPECT_TRUE(real_t(near_level) / MAX(near_count, 1) + 1.f < real_t(far_level) / MAX(far_count, 1));

	// Moving away, or allowing more error, needs fewer triangles
	int previous = INT32_MAX;
	for (const real_t distance : { 1.2f, 2.f, 5.f, 20.f, 100.f }) {
		const int triangles = clusters->get_triangle_count(clusters->select_clusters_from(Vector3(0.f, distance, 0.f), 0.001f));
		EXPECT_TRUE(triangles < previous);
		previous = triangles;
	}
	// Odd values still show the whole mesh
	const int source = clusters->get_level_triangle_count(0);
	EXPECT_EQ(clusters->get_triangle_count(clusters->select_clusters_from(camera, 0.f)), source);
	EXPECT_EQ(clusters->get_triangle_count(clusters->select_clusters_from(camera, NAN)), source);
	EXPECT_TRUE(clusters->select_clusters_from(camera, INFINITY).size() > 0);
	EXPECT_TRUE(clusters->select_clusters_from(V3_NAN, 0.001f).size() > 0);
}

void test_debug_mesh() {
	Ref<ClusterMesh> clusters;
	clusters.instantiate();
	EXPECT_EQ(clusters->create_debug_mesh(PackedInt32Array({ 0 }))->get_surface_count(), 0); // Not built
	clusters->build(make_sphere(60, 120, 2));
	PackedInt32Array selected = clusters->select_clusters(0.01f);
	const int triangles = clusters->get_triangle_count(selected);
	for (int colors = 0; colors < ClusterMesh::COLORS_MAX; colors++) {
		const Ref<ArrayMesh> mesh = clusters->create_debug_mesh(selected, ClusterMesh::DebugColors(colors));
		EXPECT_EQ(mesh->get_surface_count(), 2);
		EXPECT_EQ(count_mesh_triangles(mesh), triangles);
		// The same triangles, so they enclose the same volume
		Ref<ClusterMesh> copy;
		copy.instantiate();
		copy->build(mesh);
		EXPECT_NEAR(get_volume(copy, to_vector(copy->select_clusters(0.f))), get_volume(clusters, to_vector(selected)), 0.0001);
	}
	// Ids that don't exist are ignored
	selected.push_back(-1);
	selected.push_back(clusters->get_cluster_count());
	EXPECT_EQ(count_mesh_triangles(clusters->create_debug_mesh(selected)), triangles);
}

void test_cracks() {
	check_mesh("Sphere", make_sphere(100, 200));
	check_mesh("Sphere, 2 surfaces", make_sphere(80, 160, 2));
	check_mesh("Sphere, 3 surfaces with a tiny gap", make_sphere(80, 160, 3, 0.00001f));
	check_mesh("Sheet", make_sheet(100), false);
	Ref<BoxMesh> box;
	box.instantiate();
	check_mesh("Box", box);

	for (const String &name : PackedStringArray({ "RockA", "RockB", "RockC", "Tunnel" })) {
		const String path = "res://demo/assets/models/" + name + ".glb";
		if (!RLDR->exists(path)) {
			continue;
		}
		const Ref<PackedScene> scene = RLDR->load(path);
		Node *node = scene.is_valid() ? scene->instantiate() : nullptr;
		if (!node) {
			continue;
		}
		const TypedArray<Node> instances = node->find_children("*", "MeshInstance3D", true, false);
		for (int i = 0; i < instances.size(); i++) {
			const MeshInstance3D *instance = Object::cast_to<MeshInstance3D>(instances[i]);
			check_mesh(name + String(" ") + String(instance->get_name()), instance->get_mesh());
		}
		memdelete(node);
	}
}

void test_saving() {
	Ref<ClusterMesh> clusters;
	clusters.instantiate();
	clusters->build(make_sphere(30, 60, 2));
	const Dictionary data = clusters->get_data();
	for (const String extension : { ".res", ".tres" }) {
		const String path = "user://terrain3d_test_clusters_" + String::num_int64(OS::get_singleton()->get_process_id()) + extension;
		EXPECT_EQ(int(RSVR->save(clusters, path)), int(OK));
		const Ref<ClusterMesh> loaded = RLDR->load(path, "", ResourceLoader::CACHE_MODE_IGNORE);
		EXPECT_TRUE(loaded.is_valid() && loaded->is_built());
		DirAccess::remove_absolute(path);
		if (loaded.is_null()) {
			continue;
		}
		const Dictionary loaded_data = loaded->get_data();
		if (extension == ".res") {
			EXPECT_TRUE(loaded_data == data);
		}
		// Text files slightly round vectors in double precision builds
		for (const char *key : { "indices", "clusters", "cluster_spheres", "groups", "group_levels", "surface_offsets" }) {
			EXPECT_TRUE(loaded_data[key] == data[key]);
		}
		real_t furthest = 0.f;
		for (int i = 0; i < MIN(loaded->get_vertex_count(), clusters->get_vertex_count()); i++) {
			furthest = MAX(furthest, loaded->get_vertices()[i].distance_to(clusters->get_vertices()[i]));
		}
		EXPECT_EQ(loaded->get_vertex_count(), clusters->get_vertex_count());
		EXPECT_NEAR(furthest, 0.f, 0.000001f);
		EXPECT_TRUE(loaded->select_clusters(0.01f) == clusters->select_clusters(0.01f));
	}

	// Damaged data is rejected instead of read out of bounds
	const auto is_rejected = [&](const char *p_key, const Variant &p_value) {
		Dictionary damaged = data.duplicate();
		damaged[p_key] = p_value;
		Ref<ClusterMesh> mesh;
		mesh.instantiate();
		ExpectErrors expect;
		mesh->set_data(damaged);
		return !mesh->is_built() && mesh->get_vertex_count() == 0 && mesh->select_clusters(0.f).is_empty();
	};
	EXPECT_TRUE(is_rejected("version", ClusterMesh::DATA_VERSION + 1));
	for (const char *key : { "vertices", "normals", "tangents", "colors", "uvs", "uv2s", "indices", "clusters",
				 "cluster_spheres", "groups", "group_levels", "surface_offsets" }) {
		EXPECT_TRUE(is_rejected(key, Variant()));
	}
	const auto with_value = [&](const char *p_key, const int p_index, const int p_value) {
		PackedInt32Array array = data[p_key];
		array.set(p_index, p_value);
		return array;
	};
	const PackedInt32Array cluster_data = data["clusters"];
	const int last = cluster_data.size() - 4;
	EXPECT_TRUE(is_rejected("indices", with_value("indices", 5, clusters->get_vertex_count())));
	EXPECT_TRUE(is_rejected("indices", with_value("indices", 5, -1)));
	EXPECT_TRUE(is_rejected("clusters", with_value("clusters", last, INT32_MAX))); // Index offset
	EXPECT_TRUE(is_rejected("clusters", with_value("clusters", last + 1, 0))); // Triangle count
	EXPECT_TRUE(is_rejected("clusters", with_value("clusters", last + 1, ClusterMesh::MAX_TRIANGLES + 1)));
	EXPECT_TRUE(is_rejected("clusters", with_value("clusters", last + 2, clusters->get_group_count()))); // Group
	EXPECT_TRUE(is_rejected("clusters", with_value("clusters", last + 3, clusters->get_group_count() - 1))); // Made from itself
	EXPECT_TRUE(is_rejected("surface_offsets", with_value("surface_offsets", 1, clusters->get_cluster_count() + 1)));
}

void test_bad_meshes() {
	Ref<ClusterMesh> clusters;
	clusters.instantiate();
	const auto build = [&](const Ref<Mesh> &p_mesh) {
		ExpectErrors expect;
		return clusters->build(p_mesh);
	};
	const auto to_mesh = [](const PackedVector3Array &p_vertices, const Mesh::PrimitiveType p_type = Mesh::PRIMITIVE_TRIANGLES) {
		Ref<ArrayMesh> mesh;
		mesh.instantiate();
		mesh->add_surface_from_arrays(p_type, make_arrays(p_vertices, PackedVector3Array(), PackedVector2Array(), PackedInt32Array()));
		return mesh;
	};
	Ref<ArrayMesh> empty;
	empty.instantiate();
	EXPECT_TRUE(build(Ref<Mesh>()) != OK);
	EXPECT_TRUE(build(empty) != OK);
	EXPECT_FALSE(clusters->is_built());
	EXPECT_TRUE(clusters->get_data().is_empty());
	EXPECT_EQ(clusters->get_level_count(), 0);

	// A triangle without indices or normals
	const PackedVector3Array triangle({ V3_ZERO, Vector3(1.f, 0.f, 0.f), Vector3(0.f, 0.f, 1.f) });
	EXPECT_TRUE(build(to_mesh(triangle)) == OK);
	EXPECT_EQ(clusters->get_triangle_count(clusters->select_clusters(0.f)), 1);

	// A triangle without any area
	EXPECT_TRUE(build(to_mesh(PackedVector3Array({ V3_ZERO, V3_ZERO, V3_ZERO }))) == OK);
	EXPECT_EQ(clusters->get_cluster_count(), 1);

	// A failed build leaves nothing of the previous one
	EXPECT_TRUE(build(to_mesh(triangle, Mesh::PRIMITIVE_LINE_STRIP)) != OK);
	EXPECT_FALSE(clusters->is_built());

	// Surfaces that can't be used are skipped, but keep their place so materials still match
	Ref<ArrayMesh> mixed = to_mesh(triangle, Mesh::PRIMITIVE_LINE_STRIP);
	mixed->add_surface_from_arrays(Mesh::PRIMITIVE_TRIANGLES, make_arrays(triangle, PackedVector3Array(), PackedVector2Array(), PackedInt32Array()));
	EXPECT_TRUE(build(mixed) == OK);
	EXPECT_TRUE(clusters->get_surface_offsets() == PackedInt32Array({ 0, 0, 1 }));
}

///////////////////////////
// GPU
///////////////////////////

using Renderer = Terrain3DClusterRenderer;

TypedArray<Transform3D> make_transforms() {
	TypedArray<Transform3D> transforms;
	transforms.push_back(Transform3D());
	transforms.push_back(Transform3D(Basis(Vector3(0.f, 1.f, 0.f), 1.f), Vector3(4.f, 1.f, -6.f)));
	transforms.push_back(Transform3D(Basis::from_scale(V3(3.f)), Vector3(-30.f, 0.f, -20.f)));
	transforms.push_back(Transform3D(Basis::from_scale(Vector3(1.f, 2.f, 0.5f)), Vector3(9.f, 0.f, 3.f)));
	transforms.push_back(Transform3D(Basis(Vector3(1.f, 0.f, 0.f), 2.f).scaled(V3(0.1f)), Vector3(0.f, 2.f, 0.f)));
	transforms.push_back(Transform3D(Basis(), Vector3(5000.f, 100.f, -8000.f)));
	return transforms;
}

// Compares what the GPU picked with Terrain3DClusterMesh::select_clusters_from()
void compare_selection(const Ref<Renderer> &p_renderer, const CrackChecker &p_checker, const Vector3 &p_camera, const real_t p_error, int &r_clusters, int &r_different, int &r_wrong) {
	const Ref<ClusterMesh> mesh = p_renderer->get_cluster_mesh();
	const TypedArray<Transform3D> transforms = p_renderer->get_instances();
	p_renderer->update(p_camera, p_error);
	const TypedArray<PackedInt32Array> selections = p_renderer->read_selection();
	EXPECT_EQ(selections.size(), transforms.size());
	for (int i = 0; i < MIN(selections.size(), transforms.size()); i++) {
		const Transform3D transform = p_renderer->get_transform() * Transform3D(transforms[i]);
		const Vector3 scale = transform.basis.get_scale_abs();
		const real_t error = p_error * MIN(scale.x, MIN(scale.y, scale.z)) / MAX(scale.x, MAX(scale.y, scale.z));
		const Vector3 camera = transform.affine_inverse().xform(p_camera);
		const std::vector<int> gpu = to_vector(selections[i]);
		const std::vector<int> cpu = to_vector(mesh->select_clusters_from(camera, error));
		r_clusters += int(cpu.size());
		if (gpu == cpu) {
			continue;
		}
		// Rounding may change the answer for a group that is almost exactly at the limit. That is fine, as long
		// as the whole group changes, so there are still no cracks
		std::vector<int> different;
		std::set_symmetric_difference(gpu.begin(), gpu.end(), cpu.begin(), cpu.end(), std::back_inserter(different));
		r_different += int(different.size());
		for (const int id : different) {
			const ClusterMesh::Cluster &cluster = mesh->get_clusters()[id];
			bool is_close = false;
			for (const int group_id : { cluster.group, cluster.refined_group }) {
				if (group_id != ClusterMesh::SOURCE_GROUP) {
					const ClusterMesh::Group &group = mesh->get_groups()[group_id];
					const Vector3 center(group.sphere.center[0], group.sphere.center[1], group.sphere.center[2]);
					const double allowed = MAX(0.0, double(camera.distance_to(center)) - group.sphere.radius) * error;
					is_close = is_close || Math::abs(group.error - allowed) <= allowed * 0.001;
				}
			}
			r_wrong += is_close ? 0 : 1;
		}
		r_wrong += p_checker.count_cracks(gpu);
	}
}

void test_gpu_selection() {
	for (int surfaces = 1; surfaces <= 2; surfaces++) {
		Ref<ClusterMesh> mesh;
		mesh.instantiate();
		mesh->build(make_sphere(100, 200, surfaces));
		const CrackChecker checker(mesh);
		Ref<Renderer> renderer;
		renderer.instantiate();
		renderer->set_cluster_mesh(mesh);
		renderer->set_instances(make_transforms());

		int clusters = 0, different = 0, wrong = 0, count = 0;
		for (const Transform3D &transform : { Transform3D(), Transform3D(Basis(V3_UP, 0.5f), Vector3(10.f, -5.f, 2.f)) }) {
			renderer->set_transform(transform);
			for (const real_t error : { 0.f, 0.0005f, 0.002f, 0.01f, 0.1f, 10.f }) {
				for (const Vector3 &camera : { Vector3(0.f, 0.f, 0.f), Vector3(1.5f, 0.2f, 0.f), Vector3(6.f, 3.f, 2.f), Vector3(-40.f, 10.f, 60.f), Vector3(4990.f, 100.f, -8000.f) }) {
					compare_selection(renderer, checker, camera, error, clusters, different, wrong);
					count++;
				}
			}
		}
		UtilityFunctions::print("GPU, ", surfaces, " surfaces: ", count, " views, ", clusters, " clusters, ", different, " different by rounding, ", wrong, " wrong");
		EXPECT_EQ(wrong, 0);
		EXPECT_TRUE(different < clusters / 1000);
		EXPECT_TRUE(clusters > 1000);
	}
}

// Shadows can have less detail, except for instances that touch one of the boxes
void test_gpu_shadow_error() {
	Ref<ClusterMesh> mesh;
	mesh.instantiate();
	mesh->build(make_sphere(100, 200));
	const CrackChecker checker(mesh);
	Ref<Renderer> renderer;
	renderer.instantiate();
	renderer->set_cluster_mesh(mesh);
	renderer->set_instances(make_transforms());
	renderer->set_transform(Transform3D(Basis(), Vector3(100.f, 0.f, 20.f)));
	const Vector3 camera(101.5f, 0.2f, 20.f);
	const real_t error = 0.0005f, shadow_error = 0.02f;
	const auto read = [&](const real_t p_error, const bool p_shadow) {
		renderer->update(camera, error, p_error);
		return p_shadow ? renderer->read_shadow_selection() : renderer->read_selection();
	};
	const TypedArray<PackedInt32Array> fine = read(0.f, false);
	const TypedArray<PackedInt32Array> coarse = read(shadow_error, false);
	EXPECT_TRUE(read(0.f, true) == fine);
	EXPECT_TRUE(PackedInt32Array(coarse[0]).size() < PackedInt32Array(fine[0]).size() / 2);

	renderer->set_shadow_error(shadow_error);
	EXPECT_TRUE(read(0.f, false) == fine);
	const TypedArray<PackedInt32Array> shadows = read(0.f, true);
	EXPECT_TRUE(shadows == coarse);
	for (int i = 0; i < shadows.size(); i++) {
		EXPECT_EQ(checker.count_cracks(to_vector(shadows[i])), 0);
	}

	// Around the first two instances, in global space. More boxes than fit are merged, so nothing is missed
	for (const int count : { 1, 40 }) {
		std::vector<AABB> boxes(count - 1, AABB(Vector3(-900.f, 0.f, 0.f), V3(1.f)));
		boxes.push_back(AABB(Vector3(99.f, -1.f, 12.f), Vector3(6.f, 3.f, 10.f)));
		renderer->set_shadow_error(shadow_error, boxes);
		EXPECT_EQ(int(renderer->get_shadow_error_exceptions().size()), MIN(count, Terrain3DClusterCuller::MAX_LIGHTS));
		const TypedArray<PackedInt32Array> mixed = read(0.f, true);
		for (int i = 0; i < 2; i++) {
			EXPECT_TRUE(PackedInt32Array(mixed[i]) == PackedInt32Array(fine[i]));
		}
		EXPECT_TRUE(PackedInt32Array(mixed[5]) == PackedInt32Array(coarse[5]));
	}
	// Next to the surface of an instance that is 3 times as large, but far from its center. Then just too far
	const TypedArray<Transform3D> transforms = make_transforms();
	const Vector3 center = Vector3(100.f, 0.f, 20.f) + Transform3D(transforms[2]).origin;
	renderer->set_shadow_error(shadow_error, { AABB(center + Vector3(2.9f, 0.f, 0.f), V3(0.1f)) });
	EXPECT_TRUE(PackedInt32Array(read(0.f, true)[2]) == PackedInt32Array(fine[2]));
	renderer->set_shadow_error(shadow_error, { AABB(center + Vector3(6.f, 0.f, 0.f), V3(0.1f)) });
	EXPECT_TRUE(PackedInt32Array(read(0.f, true)[2]) == PackedInt32Array(coarse[2]));
	renderer->set_shadow_error(0.f);
	EXPECT_TRUE(read(0.f, true) == fine);
}

void test_gpu_changes() {
	Ref<ClusterMesh> sphere, sheet;
	sphere.instantiate();
	sphere->build(make_sphere(40, 80));
	sheet.instantiate();
	sheet->build(make_sheet(60));
	const Vector3 camera(0.f, 0.f, 3.f);

	Ref<Renderer> renderer;
	renderer.instantiate();
	// Nothing to draw yet
	renderer->update(camera, 0.01f);
	EXPECT_EQ(renderer->read_selection().size(), 0);
	renderer->set_instances(make_transforms());
	renderer->update(camera, 0.01f);
	EXPECT_EQ(renderer->read_selection().size(), 0);

	// Other meshes and instance counts, also while the GPU is busy
	for (int i = 0; i < 6; i++) {
		const Ref<ClusterMesh> mesh = i % 2 ? sheet : sphere;
		const CrackChecker checker(mesh);
		renderer->set_cluster_mesh(mesh);
		TypedArray<Transform3D> transforms = make_transforms();
		transforms.resize(1 + i);
		renderer->set_instances(transforms);
		int clusters = 0, different = 0, wrong = 0;
		compare_selection(renderer, checker, camera, 0.003f, clusters, different, wrong);
		EXPECT_EQ(wrong, 0);
	}

	// More than one dispatch of 65535 instances
	TypedArray<Transform3D> many;
	many.resize(70000);
	for (int i = 0; i < many.size(); i++) {
		many[i] = Transform3D(Basis(), Vector3(real_t(i % 300) * 3.f, 0.f, real_t(i / 300) * -3.f));
	}
	Ref<BoxMesh> box;
	box.instantiate();
	Ref<ClusterMesh> small;
	small.instantiate();
	small->build(box);
	renderer->set_cluster_mesh(small);
	renderer->set_instances(many);
	renderer->update(camera, 0.f);
	TypedArray<PackedInt32Array> selections = renderer->read_selection();
	int missing = 0;
	for (int i = 0; i < selections.size(); i++) {
		missing += PackedInt32Array(selections[i]).size() == 1 ? 0 : 1;
	}
	EXPECT_EQ(selections.size(), many.size());
	EXPECT_EQ(missing, 0);

	// There is always space for the lowest detail of all instances
	renderer->set_max_clusters(100);
	renderer->update(camera, 0.f);
	selections = renderer->read_selection();
	missing = 0;
	for (int i = 0; i < selections.size(); i++) {
		missing += PackedInt32Array(selections[i]).size() == 1 ? 0 : 1;
	}
	EXPECT_EQ(selections.size(), many.size());
	EXPECT_EQ(missing, 0);

	// With too little space there is less detail in the same frame, but never a hole
	const CrackChecker checker(sphere);
	many.resize(200);
	renderer->set_cluster_mesh(sphere);
	renderer->set_instances(many);
	int last_count = 1 << 30;
	for (const int max_clusters : { 1 << 18, 5000, 3000, 1000, 500, 1 }) {
		renderer->set_max_clusters(max_clusters);
		renderer->update(camera, 0.0005f);
		for (const bool is_shadow : { false, true }) {
			selections = is_shadow ? renderer->read_shadow_selection() : renderer->read_selection();
			int drawn = 0, cracks = 0, empty = 0;
			for (int i = 0; i < selections.size(); i++) {
				const std::vector<int> selection = to_vector(selections[i]);
				drawn += int(selection.size());
				empty += selection.empty();
				cracks += checker.count_cracks(selection);
			}
			UtilityFunctions::print("Space for ", max_clusters, is_shadow ? ", shadows: " : ": ", drawn, " clusters, ", cracks, " cracks");
			EXPECT_EQ(selections.size(), many.size());
			EXPECT_EQ(empty, 0);
			EXPECT_EQ(cracks, 0);
			EXPECT_TRUE(drawn <= MAX(max_clusters, 200));
			if (is_shadow) {
				EXPECT_TRUE(drawn <= last_count);
				last_count = drawn;
			}
		}
	}
	EXPECT_EQ(last_count, 200);

	renderer->set_max_clusters(Renderer::DEFAULT_MAX_CLUSTERS);
	renderer->set_instances(TypedArray<Transform3D>());
	renderer->update(camera, 0.f);
	EXPECT_EQ(renderer->read_selection().size(), 0);
	renderer->set_cluster_mesh(Ref<ClusterMesh>());
	renderer->update(camera, 0.f);
	EXPECT_EQ(renderer->read_selection().size(), 0);

	// Freed straight after use
	for (int i = 0; i < 10; i++) {
		Ref<Renderer> temporary;
		temporary.instantiate();
		temporary->set_cluster_mesh(sphere);
		temporary->set_instances(make_transforms());
		temporary->update(camera, 0.01f);
	}
	RS->force_sync();
}

} // namespace

void test_cluster_renderer(Terrain3D *p_terrain) {
	if (!Renderer::is_supported()) {
		UtilityFunctions::print("Skipped, as there is no RenderingDevice. Don't use --headless to run this");
		return;
	}
	test_gpu_selection();
	test_gpu_shadow_error();
	test_gpu_changes();
}

void test_cluster_mesh(Terrain3D *p_terrain) {
	test_levels();
	test_crack_checker();
	test_cracks();
	test_camera();
	test_debug_mesh();
	test_saving();
	test_bad_meshes();
}
