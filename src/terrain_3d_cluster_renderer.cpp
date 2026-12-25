// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#include <map>
#include <mutex>

#include "terrain_3d_cluster_material.h"
#include "terrain_3d_cluster_renderer.h"
#include "logger.h"

using DebugColors = Terrain3DClusterMesh::DebugColors;
using GpuInstance = Terrain3DClusterRenderer::GpuInstance;

namespace {

constexpr int COUNTS = 4; // For each surface in the counts buffer: clusters, triangles, then the same in shadows
constexpr int MAX_GROUPS = 65535; // Workgroups per dispatch
constexpr int LOCAL_SIZE = 64; // Clusters per workgroup, in cluster_select.glsl

const char *SELECT_SHADER =
#include "shaders/cluster_select.glsl"
		;
const char *FINISH_SHADER =
#include "shaders/cluster_finish.glsl"
		;
const char *FETCH_SHADER =
#include "shaders/cluster_fetch.glsl"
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

struct SelectParams {
	float camera[3];
	float error_per_distance;
	uint32_t first_cluster;
	uint32_t cluster_count;
	uint32_t first_instance;
	uint32_t surface;
	uint32_t max_draws;
	uint32_t max_shadow_draws;
	float error;
	uint32_t debug_colors;
	float range_end;
	float shadow_range_begin;
	float shadow_range_end;
	uint32_t pad;
};

struct FinishParams {
	uint32_t count_index;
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

Vector3 to_vector(const float *p_values) {
	return Vector3(p_values[0], p_values[1], p_values[2]);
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

void Terrain3DClusterRenderer::_create_list(DrawList &r_list, const bool p_is_shadow) {
	r_list.multimesh = RS->multimesh_create();
	r_list.instance = RS->instance_create2(r_list.multimesh, _scenario);
	r_list.max_draws = 0;
	RS->instance_set_transform(r_list.instance, _transform);
	RS->instance_set_layer_mask(r_list.instance, _layers);
	RS->instance_geometry_set_cast_shadows_setting(r_list.instance, p_is_shadow ? RenderingServer::SHADOW_CASTING_SETTING_SHADOWS_ONLY : RenderingServer::SHADOW_CASTING_SETTING_OFF);
	if (p_is_shadow) {
		// Or SDFGI would see everything twice
		RS->instance_geometry_set_flag(r_list.instance, RenderingServer::INSTANCE_FLAG_USE_BAKED_LIGHT, false);
	}
	RS->instance_set_visible(r_list.instance, false);
}

void Terrain3DClusterRenderer::_free_list(DrawList &r_list) {
	if (r_list.multimesh.is_valid()) {
		RS->free_rid(r_list.instance);
		RS->free_rid(r_list.multimesh);
	}
	r_list = DrawList();
}

void Terrain3DClusterRenderer::_free_surfaces() {
	for (Surface &surface : _surfaces) {
		_free_list(surface.visible);
		_free_list(surface.shadow);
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
		surface.id = i;
		surface.first_cluster = offsets[i];
		surface.cluster_count = offsets[i + 1] - offsets[i];
		for (int c = 0; c < surface.cluster_count; c++) {
			surface.source_cluster_count += _cluster_mesh->get_clusters()[surface.first_cluster + c].refined_group == Terrain3DClusterMesh::SOURCE_GROUP ? 1 : 0;
		}
		_surfaces.push_back(surface);
	}
}

// Creates or frees lists, and makes sure they have space
void Terrain3DClusterRenderer::_update_lists(const bool p_shrink) {
	const bool has_visible = _cast_shadows != RenderingServer::SHADOW_CASTING_SETTING_SHADOWS_ONLY;
	const bool has_shadow = _cast_shadows != RenderingServer::SHADOW_CASTING_SETTING_OFF;
	for (Surface &surface : _surfaces) {
		// A selection never needs more clusters than the original triangles do
		const int needed = int(MIN(int64_t(surface.source_cluster_count) * _instance_count, int64_t(_max_clusters)));
		for (const bool is_shadow : { false, true }) {
			DrawList &list = is_shadow ? surface.shadow : surface.visible;
			if (!(is_shadow ? has_shadow : has_visible)) {
				_free_list(list);
				continue;
			}
			if (!list.multimesh.is_valid()) {
				_create_list(list, is_shadow);
			}
			if (needed == 0) {
				continue;
			}
			// Leave some space, so adding a few instances at a time doesn't always need new buffers
			if (p_shrink || needed > list.max_draws || needed < list.max_draws / 4) {
				list.max_draws = p_shrink ? needed : int(MIN(int64_t(needed) + needed / 4, int64_t(_max_clusters)));
				RS->multimesh_allocate_data(list.multimesh, list.max_draws, RenderingServer::MULTIMESH_TRANSFORM_3D, true, true, true);
				RS->multimesh_set_mesh(list.multimesh, _empty_mesh->get_rid());
			}
			RS->multimesh_set_custom_aabb(list.multimesh, _instances_aabb);
		}
	}
	_warned_full = false;
	_is_full = false;
	_update_materials();
	_update_visibility();
}

void Terrain3DClusterRenderer::_update_visibility() {
	for (const Surface &surface : _surfaces) {
		for (const DrawList *list : { &surface.visible, &surface.shadow }) {
			if (list->instance.is_valid()) {
				RS->instance_set_visible(list->instance, _visible && _instance_count > 0);
			}
		}
	}
}

void Terrain3DClusterRenderer::_set_cluster_textures(const Ref<ShaderMaterial> &p_material) const {
	p_material->set_shader_parameter("_cluster_indices", _index_texture);
	p_material->set_shader_parameter("_cluster_vertices", _vertex_texture);
	p_material->set_shader_parameter("_cluster_attributes", _attribute_texture);
	p_material->set_shader_parameter("_cluster_extras", _extra_texture);
}

void Terrain3DClusterRenderer::_set_list_material(DrawList &r_list, const Ref<ShaderMaterial> &p_material) const {
	// Setting it every frame would make the editor redraw all the time
	const RID material = p_material.is_valid() ? p_material->get_rid() : RID();
	if (r_list.material != material) {
		RS->instance_geometry_set_material_override(r_list.instance, material);
		r_list.material = material;
	}
}

// Copies changes made to the source materials. They don't always emit a signal, so this checks every update
void Terrain3DClusterRenderer::_update_materials() {
	for (Surface &surface : _surfaces) {
		const Ref<Material> source = surface.id < _materials.size() ? Ref<Material>(_materials[surface.id]) : Ref<Material>();
		const BaseMaterial3D *base = _debug_colors == Terrain3DClusterMesh::COLORS_NONE && !Terrain3DClusterMaterial::get_problem(source) ? cast_to<BaseMaterial3D>(source.ptr()) : nullptr;
		if (surface.visible.instance.is_valid()) {
			if (base) {
				const uint64_t key = Terrain3DClusterMaterial::get_code_key(base);
				if (surface.material.is_null() || surface.material_key != key) {
					Ref<Shader> &shader = _shaders[key];
					if (shader.is_null()) {
						shader.instantiate();
						shader->set_code(Terrain3DClusterMaterial::get_code(base));
					}
					surface.material.instantiate();
					surface.material->set_shader(shader);
					surface.material_key = key;
					_set_cluster_textures(surface.material);
				}
				Terrain3DClusterMaterial::copy_parameters(base, surface.material);
			} else {
				surface.material.unref();
			}
			_set_list_material(surface.visible, surface.material);
		}
		if (surface.shadow.instance.is_valid()) {
			const bool double_sided = _cast_shadows == RenderingServer::SHADOW_CASTING_SETTING_DOUBLE_SIDED;
			const int cull_mode = double_sided ? BaseMaterial3D::CULL_DISABLED : (base ? int(base->get_cull_mode()) : int(BaseMaterial3D::CULL_BACK));
			if (surface.shadow_material.is_null() || surface.shadow_cull_mode != cull_mode) {
				Ref<Shader> &shader = _shadow_shaders[cull_mode];
				if (shader.is_null()) {
					shader.instantiate();
					shader->set_code(Terrain3DClusterMaterial::get_shadow_code(BaseMaterial3D::CullMode(cull_mode)));
				}
				surface.shadow_material.instantiate();
				surface.shadow_material->set_shader(shader);
				surface.shadow_cull_mode = cull_mode;
				surface.shadow_material->set_shader_parameter("_cluster_indices", _index_texture);
				surface.shadow_material->set_shader_parameter("_cluster_vertices", _vertex_texture);
			}
			_set_list_material(surface.shadow, surface.shadow_material);
		}
	}
}

void Terrain3DClusterRenderer::_gpu_set_mesh(const Dictionary &p_buffers, const Ref<RefCounted> &p_self) {
	RenderingDevice *rd = RS->get_rendering_device();
	const TypedArray<RID> old = to_rids({ _gpu_indices, _gpu_vertices, _gpu_attributes, _gpu_extras, _gpu_clusters, _gpu_groups, _gpu_counts, _gpu_unused });
	_gpu_indices = create_texture(rd, p_buffers["indices"], RenderingDevice::DATA_FORMAT_R32_SFLOAT, 4);
	_gpu_vertices = create_texture(rd, p_buffers["vertices"], RenderingDevice::DATA_FORMAT_R32G32B32A32_SFLOAT, 16);
	_gpu_attributes = create_texture(rd, p_buffers["attributes"], RenderingDevice::DATA_FORMAT_R32G32B32A32_SFLOAT, 16);
	_gpu_extras = create_texture(rd, p_buffers["extras"], RenderingDevice::DATA_FORMAT_R32G32B32A32_SFLOAT, 16);
	// Replace the old textures before freeing them. Never set these to an empty RID first, or they get a new id,
	// and the material would still use the old one
	_index_texture->set_texture_rd_rid(_gpu_indices);
	_vertex_texture->set_texture_rd_rid(_gpu_vertices);
	_attribute_texture->set_texture_rd_rid(_gpu_attributes);
	_extra_texture->set_texture_rd_rid(_gpu_extras);

	_gpu_clusters = _gpu_groups = _gpu_counts = _gpu_unused = RID();
	const PackedByteArray clusters = p_buffers["clusters"];
	const PackedByteArray groups = p_buffers["groups"];
	const PackedByteArray counts = p_buffers["counts"];
	if (!clusters.is_empty()) {
		_gpu_clusters = rd->storage_buffer_create(clusters.size(), clusters);
		_gpu_groups = rd->storage_buffer_create(groups.size(), groups);
		_gpu_counts = rd->storage_buffer_create(counts.size(), counts);
		_gpu_unused = rd->storage_buffer_create(DRAW_SIZE);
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
	const int surface_count = p_ranges.size() / 4;
	SelectParams params;
	memcpy(&params, p_params.ptr(), sizeof(SelectParams));

	TypedArray<RID> sets; // Freed afterwards, as the buffers of a MultiMesh can change at any time
	const RID input_set = create_uniform_set(rd, shared.select, 0, { _gpu_clusters, _gpu_groups, _gpu_instances, _gpu_counts });
	sets.push_back(input_set);
	std::vector<RID> draw_sets, command_sets; // Two for each surface: visible, shadow
	for (int i = 0; i < surface_count * 2; i++) {
		const RID multimesh = p_multimeshes[i];
		const RID draws = multimesh.is_valid() ? RS->multimesh_get_buffer_rd_rid(multimesh) : _gpu_unused;
		draw_sets.push_back(create_uniform_set(rd, shared.select, 1 + i % 2, { draws }));
		sets.push_back(draw_sets.back());
		command_sets.push_back(multimesh.is_valid() ? create_uniform_set(rd, shared.finish, 0, { _gpu_counts, RS->multimesh_get_command_buffer_rd_rid(multimesh) }) : RID());
		sets.push_back(command_sets.back());
	}

	const uint32_t counts_size = surface_count * COUNTS * sizeof(uint32_t);
	rd->buffer_clear(_gpu_counts, 0, counts_size);
	const int64_t list = rd->compute_list_begin();
	rd->compute_list_bind_compute_pipeline(list, shared.select_pipeline);
	rd->compute_list_bind_uniform_set(list, input_set, 0);
	for (int i = 0; i < surface_count; i++) {
		rd->compute_list_bind_uniform_set(list, draw_sets[i * 2], 1);
		rd->compute_list_bind_uniform_set(list, draw_sets[i * 2 + 1], 2);
		params.surface = i;
		params.first_cluster = p_ranges[i * 4];
		params.cluster_count = p_ranges[i * 4 + 1];
		params.max_draws = p_ranges[i * 4 + 2];
		params.max_shadow_draws = p_ranges[i * 4 + 3];
		for (int first = 0; first < _gpu_instance_count; first += MAX_GROUPS) {
			params.first_instance = first;
			rd->compute_list_set_push_constant(list, to_bytes(&params, 1), sizeof(SelectParams));
			rd->compute_list_dispatch(list, (params.cluster_count + LOCAL_SIZE - 1) / LOCAL_SIZE, MIN(MAX_GROUPS, _gpu_instance_count - first), 1);
		}
	}
	rd->compute_list_add_barrier(list);
	rd->compute_list_bind_compute_pipeline(list, shared.finish_pipeline);
	PackedInt32Array max_draws;
	for (int i = 0; i < surface_count * 2; i++) {
		const int max = p_ranges[(i / 2) * 4 + 2 + i % 2];
		max_draws.push_back(max);
		if (command_sets[i].is_valid()) {
			const FinishParams finish = { uint32_t(i * 2), uint32_t(max), {} };
			rd->compute_list_bind_uniform_set(list, command_sets[i], 0);
			rd->compute_list_set_push_constant(list, to_bytes(&finish, 1), sizeof(FinishParams));
			rd->compute_list_dispatch(list, 1, 1, 1);
		}
	}
	rd->compute_list_end();
	_gpu_free(sets, false);

	if (!_gpu_is_reading) {
		const Callable callback = callable_mp_static(&Terrain3DClusterRenderer::_gpu_counts_read).bind(max_draws, int64_t(get_instance_id()));
		_gpu_is_reading = rd->buffer_get_data_async(_gpu_counts, callback, 0, counts_size) == OK;
	}
}

void Terrain3DClusterRenderer::_gpu_counts_read(const PackedByteArray &p_data, const PackedInt32Array &p_max_draws, const int64_t p_renderer_id) {
	const uint32_t *counts = reinterpret_cast<const uint32_t *>(p_data.ptr());
	int clusters = 0, triangles = 0;
	bool is_full = false;
	for (int i = 0; i < p_max_draws.size() && (i + 1) * 8 <= p_data.size(); i++) {
		if (i % 2 == 0) { // Shadows aren't included
			clusters += int(MIN(counts[i * 2], uint32_t(p_max_draws[i])));
			triangles += int(counts[i * 2 + 1]);
		}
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

void Terrain3DClusterRenderer::_gpu_read_draws(const TypedArray<RID> &p_multimeshes, const PackedInt32Array &p_max_draws, const Ref<RefCounted> &p_self) {
	_read_draws = PackedByteArray();
	RenderingDevice *rd = RS->get_rendering_device();
	for (int i = 0; i < p_multimeshes.size(); i++) {
		const RID buffer = RS->multimesh_get_buffer_rd_rid(p_multimeshes[i]);
		const RID command = RS->multimesh_get_command_buffer_rd_rid(p_multimeshes[i]);
		if (!buffer.is_valid() || !command.is_valid()) {
			continue;
		}
		const int64_t count = MIN(int64_t(rd->buffer_get_data(command, sizeof(uint32_t), sizeof(uint32_t)).decode_u32(0)), int64_t(p_max_draws[i]));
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
	_shader->set_code("shader_type spatial;\nrender_mode diffuse_burley, specular_schlick_ggx;\n" + String(FETCH_SHADER) + String(MATERIAL_SHADER)); // Shaded like StandardMaterial3D
	_material.instantiate();
	_material->set_shader(_shader);
	_index_texture.instantiate();
	_vertex_texture.instantiate();
	_attribute_texture.instantiate();
	_extra_texture.instantiate();
	_set_cluster_textures(_material);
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
	// Take the textures out of the material before freeing them. The others were freed with the surfaces
	for (const char *name : { "_cluster_indices", "_cluster_vertices", "_cluster_attributes", "_cluster_extras" }) {
		_material->set_shader_parameter(name, Variant());
	}
	for (const Ref<Texture2DRD> &texture : { _index_texture, _vertex_texture, _attribute_texture, _extra_texture }) {
		texture->set_texture_rd_rid(RID());
	}
	const TypedArray<RID> rids = to_rids({ _gpu_indices, _gpu_vertices, _gpu_attributes, _gpu_extras, _gpu_clusters, _gpu_groups, _gpu_instances, _gpu_counts, _gpu_unused });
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
	std::vector<float> indices, vertices, attributes, extras;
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
		extras.resize(size_t(vertex_count) * 4);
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
			const Vector2 &uv2 = mesh->get_uv2s().ptr()[i];
			const float *tangent = mesh->get_tangents().ptr() + size_t(i) * 4;
			float *e = &extras[size_t(i) * 4];
			e[0] = float(uv2.x);
			e[1] = float(uv2.y);
			e[2] = (pack_normal(to_vector(tangent)) + 1.f) * (tangent[3] < 0.f ? -1.f : 1.f);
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
	const std::vector<uint32_t> counts(_surfaces.size() * COUNTS, 0);
	Dictionary buffers;
	buffers["indices"] = to_texture_bytes(indices, 1);
	buffers["vertices"] = to_texture_bytes(vertices, 4);
	buffers["attributes"] = to_texture_bytes(attributes, 4);
	buffers["extras"] = to_texture_bytes(extras, 4);
	buffers["clusters"] = to_bytes(clusters.data(), clusters.size());
	buffers["groups"] = to_bytes(groups.data(), groups.size());
	buffers["counts"] = to_bytes(counts.data(), counts.size());
	RS->call_on_render_thread(callable_mp(this, &Terrain3DClusterRenderer::_gpu_set_mesh).bind(buffers, Ref<RefCounted>(this)));
	_drawn_clusters = 0;
	_drawn_triangles = 0;
	if (_instances.is_empty()) {
		_update_lists();
	} else {
		set_instances(_instances); // The size of the mesh may have changed
	}
}

GpuInstance Terrain3DClusterRenderer::make_instance(const Transform3D &p_transform, const Color &p_color, const Vector3 &p_center) {
	GpuInstance instance = {};
	const Vector3 scale = p_transform.basis.get_scale_abs();
	const real_t largest = MAX(scale.x, MAX(scale.y, scale.z));
	const real_t smallest = MIN(scale.x, MIN(scale.y, scale.z));
	write_rows(p_transform, instance.transform);
	// Something scaled to nothing can't be inverted, or seen
	const bool is_flat = Math::is_zero_approx(p_transform.basis.determinant());
	write_rows(is_flat ? Transform3D() : p_transform.affine_inverse(), instance.inverse);
	// Distances may shrink by the smallest scale, and errors grow by the largest. When all sides are scaled the
	// same, the two cancel out
	instance.error_scale = largest > 0.f ? float(smallest / largest) : 1.f;
	instance.base_error_scale = largest > 0.f ? float(1.f / largest) : 1.f;
	for (int i = 0; i < 3; i++) {
		instance.center[i] = float(p_center[i]);
	}
	for (int i = 0; i < 4; i++) {
		instance.color[i] = p_color[i];
	}
	return instance;
}

void Terrain3DClusterRenderer::set_instances(const TypedArray<Transform3D> &p_instances) {
	if (p_instances.size() > MAX_EXACT_FLOAT) {
		LOG(ERROR, "Too many instances");
		return;
	}
	const TypedArray<Transform3D> instances = p_instances.duplicate();
	std::vector<GpuInstance> data(instances.size());
	AABB aabb;
	for (size_t i = 0; i < data.size(); i++) {
		const Transform3D transform = instances[i];
		const AABB instance_aabb = transform.xform(_mesh_aabb);
		aabb = i == 0 ? instance_aabb : aabb.merge(instance_aabb);
		data[i] = make_instance(transform, COLOR_WHITE, instance_aabb.get_center());
	}
	set_instance_data(to_bytes(data.data(), data.size()), aabb);
	_instances = instances;
}

void Terrain3DClusterRenderer::set_instance_data(const PackedByteArray &p_data, const AABB &p_aabb) {
	const int64_t count = p_data.size() / int64_t(sizeof(GpuInstance));
	if (count > MAX_EXACT_FLOAT) {
		LOG(ERROR, "Too many instances");
		return;
	}
	_instances = TypedArray<Transform3D>();
	_instance_count = int(count);
	_instances_aabb = p_aabb;
	_update_lists();
	RS->call_on_render_thread(callable_mp(this, &Terrain3DClusterRenderer::_gpu_set_instances).bind(p_data, _instance_count, Ref<RefCounted>(this)));
}

void Terrain3DClusterRenderer::set_materials(const TypedArray<Material> &p_materials) {
	if (_materials != p_materials) {
		_materials = p_materials.duplicate();
		_update_materials();
	}
}

void Terrain3DClusterRenderer::set_cast_shadows(const RenderingServer::ShadowCastingSetting p_setting) {
	if (_cast_shadows != p_setting) {
		_cast_shadows = RenderingServer::ShadowCastingSetting(CLAMP(int(p_setting), 0, 3));
		_update_lists();
	}
}

void Terrain3DClusterRenderer::set_layers(const uint32_t p_layers) {
	SET_IF_DIFF(_layers, p_layers);
	for (const Surface &surface : _surfaces) {
		for (const DrawList *list : { &surface.visible, &surface.shadow }) {
			if (list->instance.is_valid()) {
				RS->instance_set_layer_mask(list->instance, _layers);
			}
		}
	}
}

void Terrain3DClusterRenderer::set_visibility_range(const real_t p_end, const real_t p_shadow_begin, const real_t p_shadow_end) {
	_range_end = p_end;
	_shadow_range_begin = p_shadow_begin;
	_shadow_range_end = p_shadow_end;
}

void Terrain3DClusterRenderer::teleport() {
	for (const Surface &surface : _surfaces) {
		for (const DrawList *list : { &surface.visible, &surface.shadow }) {
			if (list->instance.is_valid()) {
				RS->instance_teleport(list->instance);
			}
		}
	}
}

void Terrain3DClusterRenderer::set_transform(const Transform3D &p_transform) {
	_transform = p_transform;
	for (const Surface &surface : _surfaces) {
		for (const DrawList *list : { &surface.visible, &surface.shadow }) {
			if (list->instance.is_valid()) {
				RS->instance_set_transform(list->instance, _transform);
			}
		}
	}
}

void Terrain3DClusterRenderer::set_scenario(const RID &p_scenario) {
	_scenario = p_scenario;
	for (const Surface &surface : _surfaces) {
		for (const DrawList *list : { &surface.visible, &surface.shadow }) {
			if (list->instance.is_valid()) {
				RS->instance_set_scenario(list->instance, _scenario);
			}
		}
	}
}

void Terrain3DClusterRenderer::set_visible(const bool p_visible) {
	_visible = p_visible;
	_update_visibility();
}

void Terrain3DClusterRenderer::set_max_clusters(const int p_count) {
	const int count = CLAMP(p_count, 1, 1 << 24);
	if (_max_clusters != count) {
		_max_clusters = count;
		_update_lists(true);
	}
}

void Terrain3DClusterRenderer::set_debug_colors(const DebugColors p_colors) {
	_debug_colors = DebugColors(CLAMP(int(p_colors), 0, int(Terrain3DClusterMesh::COLORS_MAX) - 1));
	_material->set_shader_parameter("debug_colors", int(_debug_colors));
	_update_materials();
}

void Terrain3DClusterRenderer::update(const Vector3 &p_camera_position, const real_t p_error_per_distance, const real_t p_error) {
	if (_surfaces.empty() || _instance_count == 0 || !_visible) {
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
	const auto to_limit = [](const real_t p_value) {
		return Math::is_nan(p_value) ? 0.f : float(CLAMP(double(p_value), 0.0, double(FLT_MAX) * 0.5));
	};
	params.error_per_distance = to_limit(p_error_per_distance);
	params.error = to_limit(p_error);
	params.debug_colors = _debug_colors;
	params.range_end = float(_range_end);
	params.shadow_range_begin = float(_shadow_range_begin);
	params.shadow_range_end = float(_shadow_range_end);
	_update_materials();
	TypedArray<RID> multimeshes; // Two for each surface: visible, shadow
	PackedInt32Array ranges; // First cluster, cluster count, max draws, max shadow draws of each surface
	for (const Surface &surface : _surfaces) {
		multimeshes.push_back(surface.visible.multimesh);
		multimeshes.push_back(surface.shadow.multimesh);
		ranges.append_array(PackedInt32Array({ surface.first_cluster, surface.cluster_count, surface.visible.max_draws, surface.shadow.max_draws }));
	}
	RS->call_on_render_thread(callable_mp(this, &Terrain3DClusterRenderer::_gpu_update).bind(multimeshes, ranges, to_bytes(&params, 1), Ref<RefCounted>(this)));
}

PackedByteArray Terrain3DClusterRenderer::read_draws(const bool p_shadow) {
	if (_surfaces.empty() || _instance_count == 0) {
		return PackedByteArray();
	}
	TypedArray<RID> multimeshes;
	PackedInt32Array max_draws;
	for (const Surface &surface : _surfaces) {
		const DrawList &list = p_shadow ? surface.shadow : surface.visible;
		if (list.multimesh.is_valid()) {
			multimeshes.push_back(list.multimesh);
			max_draws.push_back(list.max_draws);
		}
	}
	RS->call_on_render_thread(callable_mp(this, &Terrain3DClusterRenderer::_gpu_read_draws).bind(multimeshes, max_draws, Ref<RefCounted>(this)));
	RS->force_sync();
	const PackedByteArray draws = _read_draws;
	_read_draws = PackedByteArray();
	return draws;
}

TypedArray<PackedInt32Array> Terrain3DClusterRenderer::_read_list(const bool p_shadow) {
	TypedArray<PackedInt32Array> selections;
	if (_surfaces.empty() || _instance_count == 0) {
		return selections;
	}
	const PackedByteArray data = read_draws(p_shadow);

	HashMap<int, int> ids; // From first triangle
	for (int i = 0; i < _cluster_mesh->get_cluster_count(); i++) {
		ids[_cluster_mesh->get_clusters()[i].index_offset / 3] = i;
	}
	std::vector<PackedInt32Array> lists(_instance_count);
	const float *draws = reinterpret_cast<const float *>(data.ptr());
	for (int i = 0; i < data.size() / DRAW_SIZE; i++) {
		const float *custom = draws + i * (DRAW_SIZE / sizeof(float)) + 16;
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
	ClassDB::bind_method(D_METHOD("set_materials", "materials"), &Terrain3DClusterRenderer::set_materials);
	ClassDB::bind_method(D_METHOD("get_materials"), &Terrain3DClusterRenderer::get_materials);
	ClassDB::bind_method(D_METHOD("set_cast_shadows", "setting"), &Terrain3DClusterRenderer::set_cast_shadows);
	ClassDB::bind_method(D_METHOD("get_cast_shadows"), &Terrain3DClusterRenderer::get_cast_shadows);
	ClassDB::bind_method(D_METHOD("set_layers", "layers"), &Terrain3DClusterRenderer::set_layers);
	ClassDB::bind_method(D_METHOD("get_layers"), &Terrain3DClusterRenderer::get_layers);
	ClassDB::bind_method(D_METHOD("get_instance_count"), &Terrain3DClusterRenderer::get_instance_count);
	ClassDB::bind_method(D_METHOD("set_max_clusters", "count"), &Terrain3DClusterRenderer::set_max_clusters);
	ClassDB::bind_method(D_METHOD("get_max_clusters"), &Terrain3DClusterRenderer::get_max_clusters);
	ClassDB::bind_method(D_METHOD("set_debug_colors", "colors"), &Terrain3DClusterRenderer::set_debug_colors);
	ClassDB::bind_method(D_METHOD("get_debug_colors"), &Terrain3DClusterRenderer::get_debug_colors);
	ClassDB::bind_method(D_METHOD("get_material"), &Terrain3DClusterRenderer::get_material);
	ClassDB::bind_method(D_METHOD("update", "camera_position", "error_per_distance", "error"), &Terrain3DClusterRenderer::update, DEFVAL(0.f));
	ClassDB::bind_method(D_METHOD("get_drawn_cluster_count"), &Terrain3DClusterRenderer::get_drawn_cluster_count);
	ClassDB::bind_method(D_METHOD("get_drawn_triangle_count"), &Terrain3DClusterRenderer::get_drawn_triangle_count);
	ClassDB::bind_method(D_METHOD("read_selection"), &Terrain3DClusterRenderer::read_selection);
	ClassDB::bind_method(D_METHOD("read_shadow_selection"), &Terrain3DClusterRenderer::read_shadow_selection);

	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "cluster_mesh", PROPERTY_HINT_RESOURCE_TYPE, "Terrain3DClusterMesh"), "set_cluster_mesh", "get_cluster_mesh");
	ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "instances", PROPERTY_HINT_ARRAY_TYPE, "Transform3D"), "set_instances", "get_instances");
	ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "materials", PROPERTY_HINT_ARRAY_TYPE, "Material"), "set_materials", "get_materials");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "cast_shadows", PROPERTY_HINT_ENUM, "Off,On,Double-Sided,Shadows Only"), "set_cast_shadows", "get_cast_shadows");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "layers", PROPERTY_HINT_LAYERS_3D_RENDER), "set_layers", "get_layers");
	ADD_PROPERTY(PropertyInfo(Variant::TRANSFORM3D, "transform"), "set_transform", "get_transform");
	ADD_PROPERTY(PropertyInfo(Variant::RID, "scenario"), "set_scenario", "get_scenario");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "visible"), "set_visible", "is_visible");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "max_clusters"), "set_max_clusters", "get_max_clusters");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "debug_colors", PROPERTY_HINT_ENUM, "None,Clusters,Groups,Levels"), "set_debug_colors", "get_debug_colors");
}
