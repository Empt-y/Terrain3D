// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#include <cstring>
#include <vector>

#include "logger.h"
#include "terrain_3d_cluster_mesh.h"
#include "terrain_3d_meshopt.h"

static_assert(sizeof(Terrain3DClusterMesh::Cluster) == 4 * sizeof(int32_t));
static_assert(sizeof(Terrain3DClusterMesh::Sphere) == 4 * sizeof(float));
static_assert(sizeof(Terrain3DClusterMesh::Group) == 5 * sizeof(float));

///////////////////////////
// Build Helpers
///////////////////////////

namespace {

struct BuildVertex {
	float position[3] = { 0.f, 0.f, 0.f };
	// Attributes. The builder refers to these by their index from here
	float normal[3] = { 0.f, 0.f, 0.f };
	float uv[2] = { 0.f, 0.f };
	float uv2[2] = { 0.f, 0.f };
	float tangent[4] = { 0.f, 0.f, 0.f, 0.f };
	float color[4] = { 1.f, 1.f, 1.f, 1.f };
};
constexpr float NORMAL_WEIGHTS[] = { 0.5f, 0.5f, 0.5f };
constexpr unsigned int UV_SEAM_MASK = (1 << 3) | (1 << 4);

// Stays below FLT_MAX, which marks groups that can't be simplified, so something is always selected
float to_error_limit(const real_t p_error) {
	return Math::is_nan(p_error) ? 0.f : float(CLAMP(double(p_error), 0.0, double(FLT_MAX) * 0.5));
}

struct BuildSurface {
	std::vector<unsigned int> indices;
};

float finite_or_zero(const real_t p_value) {
	return Math::is_finite(p_value) ? float(p_value) : 0.f;
}

// Appends a surface to r_vertices. Returns false if it can't be used
bool read_surface(const Array &p_arrays, std::vector<BuildVertex> &r_vertices, BuildSurface &r_surface) {
	if (p_arrays.size() != Mesh::ARRAY_MAX) {
		return false;
	}
	const PackedVector3Array vertices = p_arrays[Mesh::ARRAY_VERTEX];
	const PackedVector3Array normals = p_arrays[Mesh::ARRAY_NORMAL];
	const PackedFloat32Array tangents = p_arrays[Mesh::ARRAY_TANGENT];
	const PackedColorArray colors = p_arrays[Mesh::ARRAY_COLOR];
	const PackedVector2Array uvs = p_arrays[Mesh::ARRAY_TEX_UV];
	const PackedVector2Array uv2s = p_arrays[Mesh::ARRAY_TEX_UV2];
	const PackedInt32Array indices = p_arrays[Mesh::ARRAY_INDEX];
	const int vertex_count = vertices.size();
	const int index_count = indices.is_empty() ? vertex_count : indices.size();
	if (vertex_count == 0 || index_count == 0 || index_count % 3 != 0) {
		return false;
	}
	for (int i = 0; i < indices.size(); i++) {
		if (indices[i] < 0 || indices[i] >= vertex_count) {
			return false;
		}
	}

	std::vector<BuildVertex> source(vertex_count);
	for (int i = 0; i < vertex_count; i++) {
		if (!vertices[i].is_finite()) {
			return false;
		}
		BuildVertex &v = source[i];
		for (int j = 0; j < 3; j++) {
			v.position[j] = float(vertices[i][j]);
			v.normal[j] = i < normals.size() ? finite_or_zero(normals[i][j]) : 0.f;
		}
		for (int j = 0; j < 2; j++) {
			v.uv[j] = i < uvs.size() ? finite_or_zero(uvs[i][j]) : 0.f;
			v.uv2[j] = i < uv2s.size() ? finite_or_zero(uv2s[i][j]) : 0.f;
		}
		for (int j = 0; j < 4; j++) {
			v.tangent[j] = i * 4 + j < tangents.size() ? finite_or_zero(tangents[i * 4 + j]) : 0.f;
			v.color[j] = i < colors.size() ? finite_or_zero(colors[i][j]) : 1.f;
		}
	}

	// Merge identical vertices and drop unused ones. This also indexes surfaces without indices
	std::vector<unsigned int> source_indices(index_count);
	for (int i = 0; i < index_count; i++) {
		source_indices[i] = indices.is_empty() ? i : indices[i];
	}
	std::vector<unsigned int> remap(vertex_count);
	const size_t unique_count = meshopt_generateVertexRemap(remap.data(), source_indices.data(), index_count,
			source.data(), vertex_count, sizeof(BuildVertex));
	const size_t offset = r_vertices.size();
	r_vertices.resize(offset + unique_count);
	meshopt_remapVertexBuffer(r_vertices.data() + offset, source.data(), vertex_count, sizeof(BuildVertex), remap.data());
	r_surface.indices.resize(index_count);
	for (int i = 0; i < index_count; i++) {
		r_surface.indices[i] = unsigned(offset + remap[source_indices[i]]);
	}
	return true;
}

// Moves vertices that are almost in the same place to exactly the same place. Otherwise the builder sees a
// gap between them, which is too small to notice at first, but opens as each side is simplified differently.
// Models can have these from rounding, and importing compresses each surface separately, which moves matching
// vertices apart. The distance is the precision of that compression, so this isn't visible.
void weld_positions(std::vector<BuildVertex> &r_vertices) {
	Vector3 low = V3_MAX, high = -V3_MAX;
	for (const BuildVertex &v : r_vertices) {
		const Vector3 position(v.position[0], v.position[1], v.position[2]);
		low = low.min(position);
		high = high.max(position);
	}
	const Vector3 size = high - low;
	const real_t distance = MAX(size.x, MAX(size.y, size.z)) / 65535.f;
	if (distance <= 0.f || !Math::is_finite(distance)) {
		return;
	}
	HashMap<Vector3i, LocalVector<Vector3>> cells;
	for (BuildVertex &v : r_vertices) {
		const Vector3 position(v.position[0], v.position[1], v.position[2]);
		const Vector3i cell((position - low) / distance);
		const Vector3 *match = nullptr;
		for (int i = 0; i < 27 && !match; i++) {
			const LocalVector<Vector3> *points = cells.getptr(cell + Vector3i(i % 3, i / 3 % 3, i / 9) - Vector3i(1, 1, 1));
			for (uint32_t j = 0; points && !match && j < points->size(); j++) {
				if ((*points)[j].distance_squared_to(position) <= distance * distance) {
					match = &(*points)[j];
				}
			}
		}
		if (match) {
			for (int i = 0; i < 3; i++) {
				v.position[i] = float((*match)[i]);
			}
		} else {
			cells[cell].push_back(position);
		}
	}
}

// Surfaces are simplified separately, so lock the vertices where they meet, or cracks would open there
std::vector<unsigned char> lock_surface_seams(const std::vector<BuildVertex> &p_vertices, const std::vector<BuildSurface> &p_surfaces) {
	constexpr int UNUSED = -1;
	std::vector<unsigned int> points(p_vertices.size()); // First vertex in the same place
	meshopt_generatePositionRemap(points.data(), p_vertices[0].position, p_vertices.size(), sizeof(BuildVertex));
	std::vector<int> owners(p_vertices.size(), UNUSED);
	std::vector<unsigned char> locks(p_vertices.size(), 0);
	for (int s = 0; s < int(p_surfaces.size()); s++) {
		for (const unsigned int index : p_surfaces[s].indices) {
			int &owner = owners[points[index]];
			if (owner == UNUSED) {
				owner = s;
			} else if (owner != s) {
				locks[points[index]] = meshopt_SimplifyVertex_Lock;
			}
		}
	}
	for (size_t i = 0; i < p_vertices.size(); i++) {
		locks[i] = locks[points[i]];
	}
	return locks;
}

} // namespace

///////////////////////////
// Private Functions
///////////////////////////

// Checks everything used as an index or a size, so a damaged file can't cause bad memory access
bool Terrain3DClusterMesh::_is_consistent() const {
	const int64_t vertex_count = _vertices.size();
	const int64_t cluster_count = _clusters.size() / 4;
	const int64_t group_count = _group_levels.size();
	if (vertex_count == 0 || cluster_count == 0 || group_count == 0) {
		return false;
	}
	if (_normals.size() != vertex_count || _tangents.size() != vertex_count * 4 || _colors.size() != vertex_count ||
			_uvs.size() != vertex_count || _uv2s.size() != vertex_count) {
		return false;
	}
	if (_clusters.size() != cluster_count * 4 || _cluster_spheres.size() != cluster_count * 4 ||
			_groups.size() != group_count * 5) {
		return false;
	}
	const int64_t surface_count = _surface_offsets.size() - 1;
	if (surface_count < 1 || _surface_offsets[0] != 0 || _surface_offsets[surface_count] != cluster_count) {
		return false;
	}
	for (int64_t i = 0; i < surface_count; i++) {
		if (_surface_offsets[i] > _surface_offsets[i + 1]) {
			return false;
		}
	}
	const int32_t *indices = _indices.ptr();
	for (int64_t i = 0; i < _indices.size(); i++) {
		if (indices[i] < 0 || indices[i] >= vertex_count) {
			return false;
		}
	}
	for (int64_t i = 0; i < cluster_count; i++) {
		const Cluster &cluster = get_clusters()[i];
		if (cluster.triangle_count < 1 || cluster.triangle_count > MAX_TRIANGLES || cluster.index_offset < 0 ||
				int64_t(cluster.index_offset) + cluster.triangle_count * 3 > _indices.size()) {
			return false;
		}
		// Groups are stored finest first, so a cluster is always made from an earlier group
		if (cluster.group < 0 || cluster.group >= group_count ||
				cluster.refined_group < SOURCE_GROUP || cluster.refined_group >= cluster.group) {
			return false;
		}
	}
	for (int64_t i = 0; i < group_count; i++) {
		if (_group_levels[i] < 0 || _group_levels[i] >= group_count || !(get_groups()[i].error >= 0.f)) {
			return false;
		}
	}
	return true;
}

// Every selection must use this rule, with a p_is_good_enough that is also true for all finer groups below a
// group it is true for. Then each part of the mesh is drawn exactly once.
template <typename GoodEnough>
PackedInt32Array Terrain3DClusterMesh::_select(const GoodEnough &p_is_good_enough) const {
	std::vector<char> is_good_enough(get_group_count());
	for (int i = 0; i < get_group_count(); i++) {
		is_good_enough[i] = p_is_good_enough(get_groups()[i]);
	}
	PackedInt32Array selected;
	for (int i = 0; i < get_cluster_count(); i++) {
		const Cluster &cluster = get_clusters()[i];
		if (!is_good_enough[cluster.group] &&
				(cluster.refined_group == SOURCE_GROUP || is_good_enough[cluster.refined_group])) {
			selected.push_back(i);
		}
	}
	return selected;
}

Color Terrain3DClusterMesh::_get_debug_color(const int p_cluster_id, const DebugColors p_colors, const int p_level_count) const {
	const int group = get_clusters()[p_cluster_id].group;
	if (p_colors == COLORS_LEVELS) { // Red for the original triangles, through yellow and green, to blue
		return Color::from_hsv(0.67f * _group_levels[group] / MAX(1, p_level_count - 1), 0.75f, 0.95f);
	}
	// Steps by the golden ratio, so neighboring ids get very different hues
	const int id = p_colors == COLORS_GROUPS ? group : p_cluster_id;
	return Color::from_hsv(Math::fposmod(id * 0.61803398875, 1.0), 0.45f + 0.15f * (id % 3), 0.7f + 0.15f * (id / 3 % 3));
}

///////////////////////////
// Public Functions
///////////////////////////

// Replaces the contents with clusters made from p_mesh. Slow, so meant for the editor or a thread
Error Terrain3DClusterMesh::build(const Ref<Mesh> &p_mesh) {
	clear();
	if (p_mesh.is_null()) {
		LOG(ERROR, "No mesh to build clusters from");
		return ERR_INVALID_PARAMETER;
	}
	return build_from_arrays(read_arrays(p_mesh));
}

TypedArray<Array> Terrain3DClusterMesh::read_arrays(const Ref<Mesh> &p_mesh) {
	TypedArray<Array> arrays;
	const ArrayMesh *array_mesh = cast_to<ArrayMesh>(p_mesh.ptr());
	for (int s = 0; p_mesh.is_valid() && s < p_mesh->get_surface_count(); s++) {
		const bool has_triangles = !array_mesh || array_mesh->surface_get_primitive_type(s) == Mesh::PRIMITIVE_TRIANGLES;
		arrays.push_back(has_triangles ? p_mesh->surface_get_arrays(s) : Array());
	}
	return arrays;
}

Error Terrain3DClusterMesh::build_from_arrays(const TypedArray<Array> &p_arrays) {
	clear();
	const uint64_t start_time = Time::get_singleton()->get_ticks_msec();

	// Read the triangles. Surfaces that can't be used stay empty, so surface ids still match the mesh
	std::vector<BuildVertex> vertices;
	std::vector<BuildSurface> surfaces(p_arrays.size());
	for (int s = 0; s < int(surfaces.size()); s++) {
		if (!read_surface(p_arrays[s], vertices, surfaces[s])) {
			LOG(WARN, "Skipping surface ", s, ", it isn't made of valid triangles");
		}
	}
	if (vertices.empty()) {
		LOG(ERROR, "Mesh has no surfaces with valid triangles");
		return ERR_INVALID_DATA;
	}
	weld_positions(vertices);
	const std::vector<unsigned char> locks = lock_surface_seams(vertices, surfaces);

	clodConfig config = clodDefaultConfig(MAX_TRIANGLES);
	config.partition_sort = true; // Keeps neighbors close in memory
	config.optimize_bounds = true; // Tighter cluster spheres for culling

	std::vector<unsigned int> indices;
	std::vector<Cluster> clusters;
	std::vector<Sphere> spheres;
	std::vector<Group> groups;
	const auto to_sphere = [](const clodBounds &p_bounds) {
		return Sphere{ { p_bounds.center[0], p_bounds.center[1], p_bounds.center[2] }, p_bounds.radius };
	};
	_surface_offsets.push_back(0);
	for (const BuildSurface &surface : surfaces) {
		if (!surface.indices.empty()) {
			clodMesh mesh = {};
			mesh.indices = surface.indices.data();
			mesh.index_count = surface.indices.size();
			mesh.vertex_count = vertices.size();
			mesh.vertex_positions = vertices[0].position;
			mesh.vertex_positions_stride = sizeof(BuildVertex);
			mesh.vertex_attributes = vertices[0].normal;
			mesh.vertex_attributes_stride = sizeof(BuildVertex);
			mesh.vertex_lock = locks.data();
			mesh.attribute_weights = NORMAL_WEIGHTS;
			mesh.attribute_count = 3;
			mesh.attribute_protect_mask = UV_SEAM_MASK;
			clodBuild(config, mesh, [&](const clodGroup p_group, const clodCluster *p_clusters, const size_t p_count) {
				const int group_id = int(groups.size());
				groups.push_back({ to_sphere(p_group.simplified), p_group.simplified.error });
				_group_levels.push_back(p_group.depth);
				for (size_t i = 0; i < p_count; i++) {
					const clodCluster &cluster = p_clusters[i];
					clusters.push_back({ int32_t(indices.size()), int32_t(cluster.index_count / 3), group_id, cluster.refined });
					spheres.push_back(to_sphere(cluster.bounds));
					indices.insert(indices.end(), cluster.indices, cluster.indices + cluster.index_count);
				}
				return group_id;
			});
		}
		_surface_offsets.push_back(int32_t(clusters.size()));
	}

	const int64_t vertex_count = vertices.size();
	_vertices.resize(vertex_count);
	_normals.resize(vertex_count);
	_tangents.resize(vertex_count * 4);
	_colors.resize(vertex_count);
	_uvs.resize(vertex_count);
	_uv2s.resize(vertex_count);
	Vector3 *vertices_ptr = _vertices.ptrw();
	Vector3 *normals_ptr = _normals.ptrw();
	float *tangents_ptr = _tangents.ptrw();
	Color *colors_ptr = _colors.ptrw();
	Vector2 *uvs_ptr = _uvs.ptrw();
	Vector2 *uv2s_ptr = _uv2s.ptrw();
	for (int64_t i = 0; i < vertex_count; i++) {
		const BuildVertex &v = vertices[i];
		vertices_ptr[i] = Vector3(v.position[0], v.position[1], v.position[2]);
		normals_ptr[i] = Vector3(v.normal[0], v.normal[1], v.normal[2]);
		memcpy(tangents_ptr + i * 4, v.tangent, sizeof(v.tangent));
		colors_ptr[i] = Color(v.color[0], v.color[1], v.color[2], v.color[3]);
		uvs_ptr[i] = Vector2(v.uv[0], v.uv[1]);
		uv2s_ptr[i] = Vector2(v.uv2[0], v.uv2[1]);
	}
	_indices.resize(indices.size());
	memcpy(_indices.ptrw(), indices.data(), indices.size() * sizeof(int32_t));
	_clusters.resize(clusters.size() * 4);
	memcpy(_clusters.ptrw(), clusters.data(), clusters.size() * sizeof(Cluster));
	_cluster_spheres.resize(spheres.size() * 4);
	memcpy(_cluster_spheres.ptrw(), spheres.data(), spheres.size() * sizeof(Sphere));
	_groups.resize(groups.size() * 5);
	memcpy(_groups.ptrw(), groups.data(), groups.size() * sizeof(Group));

	if (!_is_consistent()) {
		LOG(ERROR, "Building clusters produced invalid data");
		clear();
		return FAILED;
	}
	LOG(INFO, "Built ", get_cluster_count(), " clusters in ", get_level_count(), " levels from ",
			get_level_triangle_count(0), " triangles in ", Time::get_singleton()->get_ticks_msec() - start_time, " ms");
	emit_changed();
	return OK;
}

void Terrain3DClusterMesh::clear() {
	_vertices.clear();
	_normals.clear();
	_tangents.clear();
	_colors.clear();
	_uvs.clear();
	_uv2s.clear();
	_indices.clear();
	_clusters.clear();
	_cluster_spheres.clear();
	_groups.clear();
	_group_levels.clear();
	_surface_offsets.clear();
}

void Terrain3DClusterMesh::set_data(const Dictionary &p_data) {
	clear();
	if (!p_data.is_empty()) {
		const int version = p_data.get("version", 0);
		if (version != DATA_VERSION) {
			LOG(ERROR, "Cluster data is version ", version, ", but this Terrain3D needs ", DATA_VERSION, ". Rebuild it");
		} else {
			_vertices = p_data.get("vertices", PackedVector3Array());
			_normals = p_data.get("normals", PackedVector3Array());
			_tangents = p_data.get("tangents", PackedFloat32Array());
			_colors = p_data.get("colors", PackedColorArray());
			_uvs = p_data.get("uvs", PackedVector2Array());
			_uv2s = p_data.get("uv2s", PackedVector2Array());
			_indices = p_data.get("indices", PackedInt32Array());
			_clusters = p_data.get("clusters", PackedInt32Array());
			_cluster_spheres = p_data.get("cluster_spheres", PackedFloat32Array());
			_groups = p_data.get("groups", PackedFloat32Array());
			_group_levels = p_data.get("group_levels", PackedInt32Array());
			_surface_offsets = p_data.get("surface_offsets", PackedInt32Array());
			if (!_is_consistent()) {
				LOG(ERROR, "Cluster data is damaged. Rebuild it");
				clear();
			}
		}
	}
	emit_changed();
}

Dictionary Terrain3DClusterMesh::get_data() const {
	Dictionary data;
	if (is_built()) {
		data["version"] = DATA_VERSION;
		data["vertices"] = _vertices;
		data["normals"] = _normals;
		data["tangents"] = _tangents;
		data["colors"] = _colors;
		data["uvs"] = _uvs;
		data["uv2s"] = _uv2s;
		data["indices"] = _indices;
		data["clusters"] = _clusters;
		data["cluster_spheres"] = _cluster_spheres;
		data["groups"] = _groups;
		data["group_levels"] = _group_levels;
		data["surface_offsets"] = _surface_offsets;
	}
	return data;
}

int Terrain3DClusterMesh::get_level_count() const {
	int count = 0;
	for (int i = 0; i < _group_levels.size(); i++) {
		count = MAX(count, _group_levels[i] + 1);
	}
	return count;
}

// Triangles in all clusters made at this level. Parts of the mesh that couldn't be simplified further
// are not in later levels, so only level 0 is certain to cover the whole mesh. See select_clusters()
int Terrain3DClusterMesh::get_level_triangle_count(const int p_level) const {
	int count = 0;
	for (int i = 0; i < get_cluster_count(); i++) {
		const Cluster &cluster = get_clusters()[i];
		if (_group_levels[cluster.group] == p_level) {
			count += cluster.triangle_count;
		}
	}
	return count;
}

int Terrain3DClusterMesh::get_triangle_count(const PackedInt32Array &p_cluster_ids) const {
	int count = 0;
	for (int i = 0; i < p_cluster_ids.size(); i++) {
		const int id = p_cluster_ids[i];
		if (id >= 0 && id < get_cluster_count()) {
			count += get_clusters()[id].triangle_count;
		}
	}
	return count;
}

PackedInt32Array Terrain3DClusterMesh::select_clusters(const real_t p_error) const {
	const float error = to_error_limit(p_error);
	return _select([&](const Group &p_group) { return p_group.error <= error; });
}

// p_error_per_distance is the error allowed 1 unit from the camera. For an error of some pixels on screen, use
// pixels * 2 * tan(vertical_fov / 2) / viewport_height. If the mesh is scaled evenly this value stays the same,
// as long as the camera position is transformed into mesh space.
PackedInt32Array Terrain3DClusterMesh::select_clusters_from(const Vector3 &p_camera, const real_t p_error_per_distance) const {
	const float error = to_error_limit(p_error_per_distance);
	const Vector3 camera = p_camera.is_finite() ? p_camera : V3_ZERO;
	return _select([&](const Group &p_group) {
		if (p_group.error == FLT_MAX) {
			return false;
		}
		// Uses the closest point of the sphere. It contains the spheres of all finer groups, which are then never
		// closer, so a group can't look good enough while a finer one below it doesn't.
		const Sphere &sphere = p_group.sphere;
		const Vector3 center(sphere.center[0], sphere.center[1], sphere.center[2]);
		const double distance = MAX(double(camera.distance_to(center)) - sphere.radius, 0.0);
		return double(p_group.error) <= distance * error;
	});
}

Ref<ArrayMesh> Terrain3DClusterMesh::create_debug_mesh(const PackedInt32Array &p_cluster_ids, const DebugColors p_colors) const {
	Ref<ArrayMesh> mesh;
	mesh.instantiate();
	const int level_count = get_level_count();
	for (int s = 0; s < get_surface_count(); s++) {
		// Colors change at cluster borders, so each cluster gets its own vertices
		std::vector<unsigned int> sources; // Vertex in this resource, for each new vertex
		PackedInt32Array indices;
		std::vector<Color> cluster_colors; // For each new vertex
		for (int i = 0; i < p_cluster_ids.size(); i++) {
			const int id = p_cluster_ids[i];
			if (id < _surface_offsets[s] || id >= _surface_offsets[s + 1]) {
				continue;
			}
			const Cluster &cluster = get_clusters()[id];
			const int index_count = cluster.triangle_count * 3;
			unsigned int local_vertices[MAX_TRIANGLES * 3];
			unsigned char local_indices[MAX_TRIANGLES * 3];
			const size_t vertex_count = clodLocalIndices(local_vertices, local_indices,
					reinterpret_cast<const unsigned int *>(_indices.ptr()) + cluster.index_offset, index_count);
			const int first_vertex = int(sources.size());
			sources.insert(sources.end(), local_vertices, local_vertices + vertex_count);
			if (p_colors != COLORS_NONE) {
				cluster_colors.resize(sources.size(), _get_debug_color(id, p_colors, level_count));
			}
			const int64_t first_index = indices.size();
			indices.resize(first_index + index_count);
			int32_t *indices_ptr = indices.ptrw() + first_index;
			for (int j = 0; j < index_count; j++) {
				indices_ptr[j] = first_vertex + local_indices[j];
			}
		}
		if (sources.empty()) {
			continue;
		}
		PackedVector3Array vertices, normals;
		PackedVector2Array uvs;
		PackedColorArray colors;
		vertices.resize(sources.size());
		normals.resize(sources.size());
		uvs.resize(sources.size());
		colors.resize(sources.size());
		Vector3 *vertices_ptr = vertices.ptrw();
		Vector3 *normals_ptr = normals.ptrw();
		Vector2 *uvs_ptr = uvs.ptrw();
		Color *colors_ptr = colors.ptrw();
		for (size_t i = 0; i < sources.size(); i++) {
			const unsigned int source = sources[i];
			vertices_ptr[i] = _vertices.ptr()[source];
			normals_ptr[i] = _normals.ptr()[source];
			uvs_ptr[i] = _uvs.ptr()[source];
			colors_ptr[i] = p_colors == COLORS_NONE ? _colors.ptr()[source] : cluster_colors[i];
		}
		Array arrays;
		arrays.resize(Mesh::ARRAY_MAX);
		arrays[Mesh::ARRAY_VERTEX] = vertices;
		arrays[Mesh::ARRAY_NORMAL] = normals;
		arrays[Mesh::ARRAY_TEX_UV] = uvs;
		arrays[Mesh::ARRAY_COLOR] = colors;
		arrays[Mesh::ARRAY_INDEX] = indices;
		mesh->add_surface_from_arrays(Mesh::PRIMITIVE_TRIANGLES, arrays);
	}
	return mesh;
}

///////////////////////////
// Protected Functions
///////////////////////////

void Terrain3DClusterMesh::_bind_methods() {
	BIND_ENUM_CONSTANT(COLORS_NONE);
	BIND_ENUM_CONSTANT(COLORS_CLUSTERS);
	BIND_ENUM_CONSTANT(COLORS_GROUPS);
	BIND_ENUM_CONSTANT(COLORS_LEVELS);

	ClassDB::bind_method(D_METHOD("build", "mesh"), &Terrain3DClusterMesh::build);
	ClassDB::bind_method(D_METHOD("clear"), &Terrain3DClusterMesh::clear);
	ClassDB::bind_method(D_METHOD("is_built"), &Terrain3DClusterMesh::is_built);
	ClassDB::bind_method(D_METHOD("set_data", "data"), &Terrain3DClusterMesh::set_data);
	ClassDB::bind_method(D_METHOD("get_data"), &Terrain3DClusterMesh::get_data);
	ClassDB::bind_method(D_METHOD("get_vertex_count"), &Terrain3DClusterMesh::get_vertex_count);
	ClassDB::bind_method(D_METHOD("get_surface_count"), &Terrain3DClusterMesh::get_surface_count);
	ClassDB::bind_method(D_METHOD("get_cluster_count"), &Terrain3DClusterMesh::get_cluster_count);
	ClassDB::bind_method(D_METHOD("get_group_count"), &Terrain3DClusterMesh::get_group_count);
	ClassDB::bind_method(D_METHOD("get_level_count"), &Terrain3DClusterMesh::get_level_count);
	ClassDB::bind_method(D_METHOD("get_level_triangle_count", "level"), &Terrain3DClusterMesh::get_level_triangle_count);
	ClassDB::bind_method(D_METHOD("get_triangle_count", "cluster_ids"), &Terrain3DClusterMesh::get_triangle_count);
	ClassDB::bind_method(D_METHOD("select_clusters", "error"), &Terrain3DClusterMesh::select_clusters);
	ClassDB::bind_method(D_METHOD("select_clusters_from", "camera_position", "error_per_distance"), &Terrain3DClusterMesh::select_clusters_from);
	ClassDB::bind_method(D_METHOD("create_debug_mesh", "cluster_ids", "colors"), &Terrain3DClusterMesh::create_debug_mesh, DEFVAL(COLORS_CLUSTERS));

	ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "data", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_STORAGE), "set_data", "get_data");
}
