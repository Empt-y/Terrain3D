// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#include <map>
#include <mutex>

#include "terrain_3d_cluster_renderer.h"
#include "logger.h"

using DebugColors = Terrain3DClusterMesh::DebugColors;

namespace {

constexpr int DRAW_SIZE = 64; // Bytes in one MultiMesh instance with custom data
constexpr int MAX_GROUPS = 65535; // Workgroups per dispatch
constexpr int LOCAL_SIZE = 64; // Clusters per workgroup, in cluster_select.glsl

const char *SELECT_SHADER =
#include "shaders/cluster_select.glsl"
		;
const char *FINISH_SHADER =
#include "shaders/cluster_finish.glsl"
		;
const char *MATERIAL_SHADER =
#include "shaders/cluster_material.glsl"
		;

// These structs match cluster_select.glsl

struct GpuGroup {
	float sphere[4];
	float error;
	float level;
	float pad[2];
};

struct GpuInstance {
	float transform[12];
	float inverse[12];
	float error_scale[4];
};

struct SelectParams {
	float camera[3];
	float error_per_distance;
	uint32_t first_cluster;
	uint32_t cluster_count;
	uint32_t first_instance;
	uint32_t max_draws;
	uint32_t surface;
	uint32_t debug_colors;
	uint32_t pad[2];
};

struct FinishParams {
	uint32_t surface;
	uint32_t max_draws;
	uint32_t pad[2];
};

// Compiled once and shared by all renderers. Only used on the render thread
struct SharedShaders {
	int users = 0;
	RID select;
	RID select_pipeline;
	RID finish;
	RID finish_pipeline;
};
SharedShaders *shared_shaders = nullptr; // Not created until needed, as RIDs can't be used before Godot has loaded

// Counts are read back a few frames late, when the renderer may be gone. They can't hold a reference to it, as one
// still waiting when the game quits would free the renderer after the RenderingServer
std::mutex renderers_mutex;
std::map<int64_t, Terrain3DClusterRenderer *> renderers; // By instance id

RID compile_shader(RenderingDevice *p_rd, const char *p_code, const String &p_name) {
	Ref<RDShaderSource> source;
	source.instantiate();
	source->set_language(RenderingDevice::SHADER_LANGUAGE_GLSL);
	source->set_stage_source(RenderingDevice::SHADER_STAGE_COMPUTE, String(p_code).strip_edges());
	const Ref<RDShaderSPIRV> spirv = p_rd->shader_compile_spirv_from_source(source);
	if (spirv.is_null()) {
		UtilityFunctions::push_error("Terrain3DClusterRenderer: Can't compile ", p_name);
		return RID();
	}
	const String error = spirv->get_stage_compile_error(RenderingDevice::SHADER_STAGE_COMPUTE);
	if (!error.is_empty()) {
		UtilityFunctions::push_error("Terrain3DClusterRenderer: Can't compile ", p_name, ": ", error);
		return RID();
	}
	return p_rd->shader_create_from_spirv(spirv, p_name);
}

void acquire_shaders(RenderingDevice *p_rd) {
	if (!shared_shaders) {
		shared_shaders = new SharedShaders();
		SharedShaders &shared = *shared_shaders;
		shared.select = compile_shader(p_rd, SELECT_SHADER, "Terrain3DClusterSelect");
		shared.finish = compile_shader(p_rd, FINISH_SHADER, "Terrain3DClusterFinish");
		if (shared.select.is_valid() && shared.finish.is_valid()) {
			shared.select_pipeline = p_rd->compute_pipeline_create(shared.select);
			shared.finish_pipeline = p_rd->compute_pipeline_create(shared.finish);
		}
	}
	shared_shaders->users++;
}

void release_shaders(RenderingDevice *p_rd) {
	if (shared_shaders && --shared_shaders->users == 0) {
		// Freeing a shader also frees its pipeline
		for (const RID &rid : { shared_shaders->select, shared_shaders->finish }) {
			if (rid.is_valid()) {
				p_rd->free_rid(rid);
			}
		}
		delete shared_shaders;
		shared_shaders = nullptr;
	}
}

template <typename T>
PackedByteArray to_bytes(const T *p_data, const size_t p_count) {
	PackedByteArray bytes;
	bytes.resize(p_count * sizeof(T));
	if (p_count > 0) {
		memcpy(bytes.ptrw(), p_data, bytes.size());
	}
	return bytes;
}

TypedArray<RID> to_rids(const std::vector<RID> &p_rids) {
	TypedArray<RID> rids;
	for (const RID &rid : p_rids) {
		rids.push_back(rid);
	}
	return rids;
}

// Pads the data to whole rows
PackedByteArray to_texture_bytes(const std::vector<float> &p_data, const int p_channels) {
	const size_t row = size_t(Terrain3DClusterRenderer::TEXTURE_WIDTH) * p_channels;
	PackedByteArray bytes;
	bytes.resize(MAX(size_t(1), (p_data.size() + row - 1) / row) * row * sizeof(float));
	bytes.fill(0);
	if (!p_data.empty()) {
		memcpy(bytes.ptrw(), p_data.data(), p_data.size() * sizeof(float));
	}
	return bytes;
}

RID create_texture(RenderingDevice *p_rd, const PackedByteArray &p_data, const RenderingDevice::DataFormat p_format, const int p_texel_size) {
	Ref<RDTextureFormat> format;
	format.instantiate();
	format->set_format(p_format);
	format->set_width(Terrain3DClusterRenderer::TEXTURE_WIDTH);
	format->set_height(p_data.size() / (Terrain3DClusterRenderer::TEXTURE_WIDTH * p_texel_size));
	format->set_usage_bits(RenderingDevice::TEXTURE_USAGE_SAMPLING_BIT | RenderingDevice::TEXTURE_USAGE_CAN_UPDATE_BIT);
	Ref<RDTextureView> view;
	view.instantiate();
	TypedArray<PackedByteArray> layers;
	layers.push_back(p_data);
	return p_rd->texture_create(format, view, layers);
}

RID create_uniform_set(RenderingDevice *p_rd, const RID &p_shader, const int p_set, const std::vector<RID> &p_buffers) {
	TypedArray<Ref<RDUniform>> uniforms;
	for (size_t i = 0; i < p_buffers.size(); i++) {
		Ref<RDUniform> uniform;
		uniform.instantiate();
		uniform->set_uniform_type(RenderingDevice::UNIFORM_TYPE_STORAGE_BUFFER);
		uniform->set_binding(int(i));
		uniform->add_id(p_buffers[i]);
		uniforms.push_back(uniform);
	}
	return p_rd->uniform_set_create(uniforms, p_shader, p_set);
}

// Packs two values from 0 to 1 into a whole number, which a float can store exactly
float pack(const float p_low, const float p_high, const float p_steps) {
	const float low = Math::round(CLAMP(p_low, 0.f, 1.f) * (p_steps - 1.f));
	const float high = Math::round(CLAMP(p_high, 0.f, 1.f) * (p_steps - 1.f));
	return low + high * p_steps;
}

float pack_normal(const Vector3 &p_normal) {
	const Vector3 n = p_normal.is_zero_approx() ? V3_UP : p_normal;
	Vector2 octahedron = Vector2(n.x, n.y) / (Math::abs(n.x) + Math::abs(n.y) + Math::abs(n.z));
	if (n.z < 0.f) {
		octahedron = Vector2((1.f - Math::abs(octahedron.y)) * (octahedron.x >= 0.f ? 1.f : -1.f),
				(1.f - Math::abs(octahedron.x)) * (octahedron.y >= 0.f ? 1.f : -1.f));
	}
	return pack(octahedron.x * 0.5f + 0.5f, octahedron.y * 0.5f + 0.5f, 4096.f);
}

void write_rows(const Transform3D &p_transform, float *r_rows) {
	for (int row = 0; row < 3; row++) {
		for (int column = 0; column < 3; column++) {
			r_rows[row * 4 + column] = float(p_transform.basis.rows[row][column]);
		}
		r_rows[row * 4 + 3] = float(p_transform.origin[row]);
	}
}

} // namespace

///////////////////////////
// Private Functions
///////////////////////////

void Terrain3DClusterRenderer::_create_empty_mesh() {
	PackedVector3Array vertices;
	vertices.resize(Terrain3DClusterMesh::MAX_TRIANGLES * 3);
	vertices.fill(V3_ZERO);
	Array arrays;
	arrays.resize(Mesh::ARRAY_MAX);
	arrays[Mesh::ARRAY_VERTEX] = vertices;
	_empty_mesh.instantiate();
	_empty_mesh->add_surface_from_arrays(Mesh::PRIMITIVE_TRIANGLES, arrays);
	_empty_mesh->surface_set_material(0, _material);
}

void Terrain3DClusterRenderer::_free_surfaces() {
	for (const Surface &surface : _surfaces) {
		RS->free_rid(surface.instance);
		RS->free_rid(surface.multimesh);
	}
	_surfaces.clear();
}

void Terrain3DClusterRenderer::_create_surfaces() {
	_free_surfaces();
	if (_cluster_mesh.is_null() || !_cluster_mesh->is_built()) {
		return;
	}
	const PackedInt32Array &offsets = _cluster_mesh->get_surface_offsets();
	for (int i = 0; i < _cluster_mesh->get_surface_count(); i++) {
		if (offsets[i] == offsets[i + 1]) {
			continue;
		}
		Surface surface;
		surface.first_cluster = offsets[i];
		surface.cluster_count = offsets[i + 1] - offsets[i];
		surface.multimesh = RS->multimesh_create();
		surface.instance = RS->instance_create2(surface.multimesh, _scenario);
		RS->instance_set_transform(surface.instance, _transform);
		RS->instance_set_visible(surface.instance, false);
		_surfaces.push_back(surface);
	}
}

void Terrain3DClusterRenderer::_update_instances() {
	if (_surfaces.empty()) {
		return;
	}
	const int count = _instances.size();
	std::vector<GpuInstance> data(count);
	AABB aabb;
	for (int i = 0; i < count; i++) {
		const Transform3D transform = _instances[i];
		const Vector3 scale = transform.basis.get_scale_abs();
		const real_t largest = MAX(scale.x, MAX(scale.y, scale.z));
		const real_t smallest = MIN(scale.x, MIN(scale.y, scale.z));
		GpuInstance &instance = data[i];
		write_rows(transform, instance.transform);
		// Something scaled to nothing can't be inverted, or seen
		const bool is_flat = Math::is_zero_approx(transform.basis.determinant());
		write_rows(is_flat ? Transform3D() : transform.affine_inverse(), instance.inverse);
		// Distances may shrink by the smallest scale, and errors grow by the largest. When all sides are scaled
		// the same, the two cancel out
		instance.error_scale[0] = largest > 0.f ? float(smallest / largest) : 1.f;
		instance.error_scale[1] = instance.error_scale[2] = instance.error_scale[3] = 0.f;
		const AABB instance_aabb = transform.xform(_mesh_aabb);
		aabb = i == 0 ? instance_aabb : aabb.merge(instance_aabb);
	}
	for (Surface &surface : _surfaces) {
		// A selection never needs more clusters than the original triangles do
		const int source_group = Terrain3DClusterMesh::SOURCE_GROUP;
		int64_t source_clusters = 0;
		for (int i = 0; i < surface.cluster_count; i++) {
			source_clusters += _cluster_mesh->get_clusters()[surface.first_cluster + i].refined_group == source_group ? 1 : 0;
		}
		surface.max_draws = int(MIN(source_clusters * count, int64_t(_max_clusters)));
		RS->instance_set_visible(surface.instance, _visible && count > 0);
		if (count > 0) {
			RS->multimesh_allocate_data(surface.multimesh, surface.max_draws, RenderingServer::MULTIMESH_TRANSFORM_3D, false, true, true);
			RS->multimesh_set_mesh(surface.multimesh, _empty_mesh->get_rid());
			RS->multimesh_set_custom_aabb(surface.multimesh, aabb);
		}
	}
	_warned_full = false;
	_is_full = false;
	RS->call_on_render_thread(callable_mp(this, &Terrain3DClusterRenderer::_gpu_set_instances).bind(to_bytes(data.data(), data.size()), count, Ref<RefCounted>(this)));
}

TypedArray<RID> Terrain3DClusterRenderer::_get_multimeshes() const {
	TypedArray<RID> rids;
	for (const Surface &surface : _surfaces) {
		rids.push_back(surface.multimesh);
	}
	return rids;
}

PackedInt32Array Terrain3DClusterRenderer::_get_ranges() const {
	PackedInt32Array ranges;
	for (const Surface &surface : _surfaces) {
		ranges.append_array(PackedInt32Array({ surface.first_cluster, surface.cluster_count, surface.max_draws }));
	}
	return ranges;
}

void Terrain3DClusterRenderer::_gpu_set_mesh(const Dictionary &p_buffers, const Ref<RefCounted> &p_self) {
	RenderingDevice *rd = RS->get_rendering_device();
	const TypedArray<RID> old = to_rids({ _gpu_indices, _gpu_vertices, _gpu_attributes, _gpu_clusters, _gpu_groups, _gpu_counts });
	_gpu_indices = create_texture(rd, p_buffers["indices"], RenderingDevice::DATA_FORMAT_R32_SFLOAT, 4);
	_gpu_vertices = create_texture(rd, p_buffers["vertices"], RenderingDevice::DATA_FORMAT_R32G32B32A32_SFLOAT, 16);
	_gpu_attributes = create_texture(rd, p_buffers["attributes"], RenderingDevice::DATA_FORMAT_R32G32B32A32_SFLOAT, 16);
	// Replace the old textures before freeing them. Never set these to an empty RID first, or they get a new id,
	// and the material would still use the old one
	_index_texture->set_texture_rd_rid(_gpu_indices);
	_vertex_texture->set_texture_rd_rid(_gpu_vertices);
	_attribute_texture->set_texture_rd_rid(_gpu_attributes);

	_gpu_clusters = _gpu_groups = _gpu_counts = RID();
	const PackedByteArray clusters = p_buffers["clusters"];
	const PackedByteArray groups = p_buffers["groups"];
	const PackedByteArray counts = p_buffers["counts"];
	if (!clusters.is_empty()) {
		_gpu_clusters = rd->storage_buffer_create(clusters.size(), clusters);
		_gpu_groups = rd->storage_buffer_create(groups.size(), groups);
		_gpu_counts = rd->storage_buffer_create(counts.size(), counts);
		if (!_gpu_has_shaders) {
			_gpu_has_shaders = true;
			acquire_shaders(rd);
		}
	}
	_gpu_free(old, false);
}

void Terrain3DClusterRenderer::_gpu_set_instances(const PackedByteArray &p_data, const int p_count, const Ref<RefCounted> &p_self) {
	_gpu_free(to_rids({ _gpu_instances }), false);
	_gpu_instances = p_count > 0 ? RS->get_rendering_device()->storage_buffer_create(p_data.size(), p_data) : RID();
	_gpu_instance_count = p_count;
}

void Terrain3DClusterRenderer::_gpu_update(const TypedArray<RID> &p_multimeshes, const PackedInt32Array &p_ranges, const PackedByteArray &p_params, const Ref<RefCounted> &p_self) {
	if (!_gpu_has_shaders) {
		return;
	}
	const SharedShaders &shared = *shared_shaders;
	if (!shared.select_pipeline.is_valid() || !shared.finish_pipeline.is_valid() || !_gpu_clusters.is_valid() || !_gpu_instances.is_valid()) {
		return;
	}
	RenderingDevice *rd = RS->get_rendering_device();
	const int surface_count = p_multimeshes.size();
	SelectParams params;
	memcpy(&params, p_params.ptr(), sizeof(SelectParams));

	TypedArray<RID> sets; // Freed afterwards, as the buffers of a MultiMesh can change at any time
	const RID input_set = create_uniform_set(rd, shared.select, 0, { _gpu_clusters, _gpu_groups, _gpu_instances, _gpu_counts });
	sets.push_back(input_set);
	std::vector<RID> draw_sets, command_sets;
	for (int i = 0; i < surface_count; i++) {
		draw_sets.push_back(create_uniform_set(rd, shared.select, 1, { RS->multimesh_get_buffer_rd_rid(p_multimeshes[i]) }));
		command_sets.push_back(create_uniform_set(rd, shared.finish, 0, { _gpu_counts, RS->multimesh_get_command_buffer_rd_rid(p_multimeshes[i]) }));
		sets.push_back(draw_sets.back());
		sets.push_back(command_sets.back());
	}

	rd->buffer_clear(_gpu_counts, 0, surface_count * 2 * sizeof(uint32_t));
	const int64_t list = rd->compute_list_begin();
	rd->compute_list_bind_compute_pipeline(list, shared.select_pipeline);
	rd->compute_list_bind_uniform_set(list, input_set, 0);
	for (int i = 0; i < surface_count; i++) {
		rd->compute_list_bind_uniform_set(list, draw_sets[i], 1);
		params.surface = i;
		params.first_cluster = p_ranges[i * 3];
		params.cluster_count = p_ranges[i * 3 + 1];
		params.max_draws = p_ranges[i * 3 + 2];
		for (int first = 0; first < _gpu_instance_count; first += MAX_GROUPS) {
			params.first_instance = first;
			rd->compute_list_set_push_constant(list, to_bytes(&params, 1), sizeof(SelectParams));
			rd->compute_list_dispatch(list, (params.cluster_count + LOCAL_SIZE - 1) / LOCAL_SIZE, MIN(MAX_GROUPS, _gpu_instance_count - first), 1);
		}
	}
	rd->compute_list_add_barrier(list);
	rd->compute_list_bind_compute_pipeline(list, shared.finish_pipeline);
	PackedInt32Array max_draws;
	for (int i = 0; i < surface_count; i++) {
		const FinishParams finish = { uint32_t(i), uint32_t(p_ranges[i * 3 + 2]), {} };
		max_draws.push_back(p_ranges[i * 3 + 2]);
		rd->compute_list_bind_uniform_set(list, command_sets[i], 0);
		rd->compute_list_set_push_constant(list, to_bytes(&finish, 1), sizeof(FinishParams));
		rd->compute_list_dispatch(list, 1, 1, 1);
	}
	rd->compute_list_end();
	_gpu_free(sets, false);

	if (!_gpu_is_reading) {
		const Callable callback = callable_mp_static(&Terrain3DClusterRenderer::_gpu_counts_read).bind(max_draws, int64_t(get_instance_id()));
		_gpu_is_reading = rd->buffer_get_data_async(_gpu_counts, callback, 0, surface_count * 2 * sizeof(uint32_t)) == OK;
	}
}

void Terrain3DClusterRenderer::_gpu_counts_read(const PackedByteArray &p_data, const PackedInt32Array &p_max_draws, const int64_t p_renderer_id) {
	const uint32_t *counts = reinterpret_cast<const uint32_t *>(p_data.ptr());
	int clusters = 0, triangles = 0;
	bool is_full = false;
	for (int i = 0; i < p_max_draws.size() && (i + 1) * 8 <= p_data.size(); i++) {
		clusters += int(MIN(counts[i * 2], uint32_t(p_max_draws[i])));
		triangles += int(counts[i * 2 + 1]);
		is_full = is_full || counts[i * 2] > uint32_t(p_max_draws[i]);
	}
	std::lock_guard<std::mutex> lock(renderers_mutex); // The destructor waits for this
	const auto it = renderers.find(p_renderer_id);
	if (it == renderers.end()) {
		return;
	}
	it->second->_gpu_is_reading = false;
	it->second->_drawn_clusters = clusters;
	it->second->_drawn_triangles = triangles;
	it->second->_is_full = is_full;
}

void Terrain3DClusterRenderer::_gpu_read_draws(const TypedArray<RID> &p_multimeshes, const PackedInt32Array &p_ranges, const Ref<RefCounted> &p_self) {
	_read_draws = PackedByteArray();
	RenderingDevice *rd = RS->get_rendering_device();
	for (int i = 0; i < p_multimeshes.size(); i++) {
		const RID buffer = RS->multimesh_get_buffer_rd_rid(p_multimeshes[i]);
		const RID command = RS->multimesh_get_command_buffer_rd_rid(p_multimeshes[i]);
		if (!buffer.is_valid() || !command.is_valid()) {
			continue;
		}
		const int64_t count = MIN(int64_t(rd->buffer_get_data(command, sizeof(uint32_t), sizeof(uint32_t)).decode_u32(0)), int64_t(p_ranges[i * 3 + 2]));
		if (count > 0) {
			_read_draws.append_array(rd->buffer_get_data(buffer, 0, uint32_t(count * DRAW_SIZE)));
		}
	}
}

void Terrain3DClusterRenderer::_gpu_free(const TypedArray<RID> &p_rids, const bool p_release_shaders) {
	RenderingDevice *rd = RS->get_rendering_device();
	if (!rd) {
		return;
	}
	for (int i = 0; i < p_rids.size(); i++) {
		const RID rid = p_rids[i];
		if (rid.is_valid()) {
			rd->free_rid(rid);
		}
	}
	if (p_release_shaders) {
		release_shaders(rd);
	}
}

///////////////////////////
// Public Functions
///////////////////////////

Terrain3DClusterRenderer::Terrain3DClusterRenderer() {
	_shader.instantiate();
	_shader->set_code(MATERIAL_SHADER);
	_material.instantiate();
	_material->set_shader(_shader);
	_index_texture.instantiate();
	_vertex_texture.instantiate();
	_attribute_texture.instantiate();
	_material->set_shader_parameter("_cluster_indices", _index_texture);
	_material->set_shader_parameter("_cluster_vertices", _vertex_texture);
	_material->set_shader_parameter("_cluster_attributes", _attribute_texture);
	_create_empty_mesh();
	std::lock_guard<std::mutex> lock(renderers_mutex);
	renderers[int64_t(get_instance_id())] = this;
}

Terrain3DClusterRenderer::~Terrain3DClusterRenderer() {
	{
		std::lock_guard<std::mutex> lock(renderers_mutex);
		renderers.erase(int64_t(get_instance_id()));
	}
	_free_surfaces();
	// Take the textures out of the material before freeing them
	for (const char *name : { "_cluster_indices", "_cluster_vertices", "_cluster_attributes" }) {
		_material->set_shader_parameter(name, Variant());
	}
	for (const Ref<Texture2DRD> &texture : { _index_texture, _vertex_texture, _attribute_texture }) {
		texture->set_texture_rd_rid(RID());
	}
	const TypedArray<RID> rids = to_rids({ _gpu_indices, _gpu_vertices, _gpu_attributes, _gpu_clusters, _gpu_groups, _gpu_instances, _gpu_counts });
	RS->call_on_render_thread(callable_mp_static(&Terrain3DClusterRenderer::_gpu_free).bind(rids, _gpu_has_shaders));
}

bool Terrain3DClusterRenderer::is_supported() {
	return RS->get_rendering_device() != nullptr;
}

void Terrain3DClusterRenderer::set_cluster_mesh(const Ref<Terrain3DClusterMesh> &p_mesh) {
	if (!is_supported()) {
		LOG(ERROR, "Clusters can only be drawn with the Forward+ or Mobile renderer");
		return;
	}
	Ref<Terrain3DClusterMesh> mesh = p_mesh;
	if (mesh.is_valid() && mesh->is_built()) {
		const int64_t max_texels = int64_t(TEXTURE_WIDTH) * RS->get_rendering_device()->limit_get(RenderingDevice::LIMIT_MAX_TEXTURE_SIZE_2D);
		if (mesh->get_indices().size() > max_texels || mesh->get_indices().size() / 3 > MAX_EXACT_FLOAT || mesh->get_vertex_count() > MAX_EXACT_FLOAT) {
			LOG(ERROR, "This mesh has too many triangles to draw as clusters");
			mesh.unref();
		}
	}
	_cluster_mesh = mesh;
	_create_surfaces();

	// These stay empty without a mesh
	std::vector<float> indices, vertices, attributes;
	std::vector<Terrain3DClusterMesh::Cluster> clusters;
	std::vector<GpuGroup> groups;
	if (!_surfaces.empty()) {
		indices.resize(mesh->get_indices().size());
		for (size_t i = 0; i < indices.size(); i++) {
			indices[i] = float(mesh->get_indices().ptr()[i]);
		}
		const int vertex_count = mesh->get_vertex_count();
		vertices.resize(size_t(vertex_count) * 4);
		attributes.resize(size_t(vertex_count) * 4);
		_mesh_aabb = AABB(mesh->get_vertices()[0], V3_ZERO);
		for (int i = 0; i < vertex_count; i++) {
			const Vector3 &vertex = mesh->get_vertices().ptr()[i];
			const Vector2 &uv = mesh->get_uvs().ptr()[i];
			const Color &color = mesh->get_colors().ptr()[i];
			_mesh_aabb.expand_to(vertex);
			float *v = &vertices[size_t(i) * 4];
			v[0] = float(vertex.x);
			v[1] = float(vertex.y);
			v[2] = float(vertex.z);
			v[3] = pack_normal(mesh->get_normals().ptr()[i]);
			float *a = &attributes[size_t(i) * 4];
			a[0] = float(uv.x);
			a[1] = float(uv.y);
			a[2] = pack(color.r, color.g, 256.f);
			a[3] = pack(color.b, color.a, 256.f);
		}
		clusters.assign(mesh->get_clusters(), mesh->get_clusters() + mesh->get_cluster_count());
		for (Terrain3DClusterMesh::Cluster &cluster : clusters) {
			cluster.index_offset /= 3; // First triangle
		}
		groups.resize(mesh->get_group_count());
		const float last_level = float(MAX(1, mesh->get_level_count() - 1));
		for (size_t i = 0; i < groups.size(); i++) {
			const Terrain3DClusterMesh::Group &group = mesh->get_groups()[i];
			groups[i] = { { group.sphere.center[0], group.sphere.center[1], group.sphere.center[2], group.sphere.radius },
				group.error == FLT_MAX ? -1.f : group.error, mesh->get_group_levels()[i] / last_level, {} };
		}
	}
	const std::vector<uint32_t> counts(_surfaces.size() * 2, 0);
	Dictionary buffers;
	buffers["indices"] = to_texture_bytes(indices, 1);
	buffers["vertices"] = to_texture_bytes(vertices, 4);
	buffers["attributes"] = to_texture_bytes(attributes, 4);
	buffers["clusters"] = to_bytes(clusters.data(), clusters.size());
	buffers["groups"] = to_bytes(groups.data(), groups.size());
	buffers["counts"] = to_bytes(counts.data(), counts.size());
	RS->call_on_render_thread(callable_mp(this, &Terrain3DClusterRenderer::_gpu_set_mesh).bind(buffers, Ref<RefCounted>(this)));
	_drawn_clusters = 0;
	_drawn_triangles = 0;
	_update_instances();
}

void Terrain3DClusterRenderer::set_instances(const TypedArray<Transform3D> &p_instances) {
	if (p_instances.size() > MAX_EXACT_FLOAT) {
		LOG(ERROR, "Too many instances");
		return;
	}
	_instances = p_instances.duplicate();
	_update_instances();
}

void Terrain3DClusterRenderer::set_transform(const Transform3D &p_transform) {
	_transform = p_transform;
	for (const Surface &surface : _surfaces) {
		RS->instance_set_transform(surface.instance, _transform);
	}
}

void Terrain3DClusterRenderer::set_scenario(const RID &p_scenario) {
	_scenario = p_scenario;
	for (const Surface &surface : _surfaces) {
		RS->instance_set_scenario(surface.instance, _scenario);
	}
}

void Terrain3DClusterRenderer::set_visible(const bool p_visible) {
	_visible = p_visible;
	for (const Surface &surface : _surfaces) {
		RS->instance_set_visible(surface.instance, _visible && !_instances.is_empty());
	}
}

void Terrain3DClusterRenderer::set_max_clusters(const int p_count) {
	const int count = CLAMP(p_count, 1, 1 << 24);
	if (_max_clusters != count) {
		_max_clusters = count;
		_update_instances();
	}
}

void Terrain3DClusterRenderer::set_debug_colors(const DebugColors p_colors) {
	_debug_colors = DebugColors(CLAMP(int(p_colors), 0, int(Terrain3DClusterMesh::COLORS_MAX) - 1));
	_material->set_shader_parameter("debug_colors", int(_debug_colors));
}

void Terrain3DClusterRenderer::update(const Vector3 &p_camera_position, const real_t p_error_per_distance) {
	if (_surfaces.empty() || _instances.is_empty() || !_visible) {
		return;
	}
	if (_is_full && !_warned_full) {
		_warned_full = true;
		LOG(WARN, "Too many clusters to draw, so there are holes. Increase max_clusters or the allowed error");
	}
	const Vector3 camera = p_camera_position.is_finite() ? _transform.affine_inverse().xform(p_camera_position) : V3_ZERO;
	SelectParams params = {};
	for (int i = 0; i < 3; i++) {
		params.camera[i] = float(camera[i]);
	}
	params.error_per_distance = Math::is_nan(p_error_per_distance) ? 0.f : float(CLAMP(double(p_error_per_distance), 0.0, double(FLT_MAX) * 0.5));
	params.debug_colors = _debug_colors;
	RS->call_on_render_thread(callable_mp(this, &Terrain3DClusterRenderer::_gpu_update).bind(_get_multimeshes(), _get_ranges(), to_bytes(&params, 1), Ref<RefCounted>(this)));
}

TypedArray<PackedInt32Array> Terrain3DClusterRenderer::read_selection() {
	TypedArray<PackedInt32Array> selections;
	if (_surfaces.empty() || _instances.is_empty()) {
		return selections;
	}
	RS->call_on_render_thread(callable_mp(this, &Terrain3DClusterRenderer::_gpu_read_draws).bind(_get_multimeshes(), _get_ranges(), Ref<RefCounted>(this)));
	RS->force_sync();

	HashMap<int, int> ids; // From first triangle
	for (int i = 0; i < _cluster_mesh->get_cluster_count(); i++) {
		ids[_cluster_mesh->get_clusters()[i].index_offset / 3] = i;
	}
	std::vector<PackedInt32Array> lists(_instances.size());
	const float *draws = reinterpret_cast<const float *>(_read_draws.ptr());
	for (int i = 0; i < _read_draws.size() / DRAW_SIZE; i++) {
		const float *custom = draws + i * (DRAW_SIZE / sizeof(float)) + 12;
		const int instance = int(custom[2]);
		const int *id = ids.getptr(int(custom[0]));
		if (id && instance >= 0 && instance < int(lists.size())) {
			lists[instance].push_back(*id);
		}
	}
	for (PackedInt32Array &list : lists) {
		list.sort(); // The GPU writes them in any order
		selections.push_back(list);
	}
	return selections;
}

///////////////////////////
// Protected Functions
///////////////////////////

void Terrain3DClusterRenderer::_bind_methods() {
	ClassDB::bind_static_method("Terrain3DClusterRenderer", D_METHOD("is_supported"), &Terrain3DClusterRenderer::is_supported);
	ClassDB::bind_method(D_METHOD("set_cluster_mesh", "mesh"), &Terrain3DClusterRenderer::set_cluster_mesh);
	ClassDB::bind_method(D_METHOD("get_cluster_mesh"), &Terrain3DClusterRenderer::get_cluster_mesh);
	ClassDB::bind_method(D_METHOD("set_instances", "transforms"), &Terrain3DClusterRenderer::set_instances);
	ClassDB::bind_method(D_METHOD("get_instances"), &Terrain3DClusterRenderer::get_instances);
	ClassDB::bind_method(D_METHOD("set_transform", "transform"), &Terrain3DClusterRenderer::set_transform);
	ClassDB::bind_method(D_METHOD("get_transform"), &Terrain3DClusterRenderer::get_transform);
	ClassDB::bind_method(D_METHOD("set_scenario", "scenario"), &Terrain3DClusterRenderer::set_scenario);
	ClassDB::bind_method(D_METHOD("get_scenario"), &Terrain3DClusterRenderer::get_scenario);
	ClassDB::bind_method(D_METHOD("set_visible", "visible"), &Terrain3DClusterRenderer::set_visible);
	ClassDB::bind_method(D_METHOD("is_visible"), &Terrain3DClusterRenderer::is_visible);
	ClassDB::bind_method(D_METHOD("set_max_clusters", "count"), &Terrain3DClusterRenderer::set_max_clusters);
	ClassDB::bind_method(D_METHOD("get_max_clusters"), &Terrain3DClusterRenderer::get_max_clusters);
	ClassDB::bind_method(D_METHOD("set_debug_colors", "colors"), &Terrain3DClusterRenderer::set_debug_colors);
	ClassDB::bind_method(D_METHOD("get_debug_colors"), &Terrain3DClusterRenderer::get_debug_colors);
	ClassDB::bind_method(D_METHOD("get_material"), &Terrain3DClusterRenderer::get_material);
	ClassDB::bind_method(D_METHOD("update", "camera_position", "error_per_distance"), &Terrain3DClusterRenderer::update);
	ClassDB::bind_method(D_METHOD("get_drawn_cluster_count"), &Terrain3DClusterRenderer::get_drawn_cluster_count);
	ClassDB::bind_method(D_METHOD("get_drawn_triangle_count"), &Terrain3DClusterRenderer::get_drawn_triangle_count);
	ClassDB::bind_method(D_METHOD("read_selection"), &Terrain3DClusterRenderer::read_selection);

	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "cluster_mesh", PROPERTY_HINT_RESOURCE_TYPE, "Terrain3DClusterMesh"), "set_cluster_mesh", "get_cluster_mesh");
	ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "instances", PROPERTY_HINT_ARRAY_TYPE, "Transform3D"), "set_instances", "get_instances");
	ADD_PROPERTY(PropertyInfo(Variant::TRANSFORM3D, "transform"), "set_transform", "get_transform");
	ADD_PROPERTY(PropertyInfo(Variant::RID, "scenario"), "set_scenario", "get_scenario");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "visible"), "set_visible", "is_visible");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "max_clusters"), "set_max_clusters", "get_max_clusters");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "debug_colors", PROPERTY_HINT_ENUM, "None,Clusters,Groups,Levels"), "set_debug_colors", "get_debug_colors");
}
