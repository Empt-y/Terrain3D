// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#include <map>
#include <mutex>

#include "logger.h"
#include "terrain_3d_cluster_gpu.h"
#include "terrain_3d_cluster_material.h"
#include "terrain_3d_cluster_renderer.h"

using namespace Terrain3DClusterGpu;
using GpuCulling = Terrain3DClusterCuller::GpuCulling;
using DebugColors = Terrain3DClusterMesh::DebugColors;
using GpuInstance = Terrain3DClusterRenderer::GpuInstance;

namespace {

constexpr int MAX_GROUPS = 65535; // Workgroups per dispatch
constexpr int LOCAL_SIZE = 64; // Clusters per workgroup, in cluster_select.glsl

const char *FETCH_SHADER =
#include "shaders/cluster_fetch.glsl"
		;
const char *MATERIAL_SHADER =
#include "shaders/cluster_material.glsl"
		;

// These structs match cluster_common.glsl and the shaders that use it

struct GpuCluster {
	uint32_t first_triangle;
	uint32_t triangle_count;
	int32_t group;
	int32_t refined_group;
	float sphere[4];
};

struct GpuCounts {
	uint32_t clusters;
	uint32_t triangles;
	uint32_t shadow_clusters;
	uint32_t shadow_triangles;
	uint32_t late_clusters;
	uint32_t late_triangles;
	uint32_t rejected;
	uint32_t wanted;
	uint32_t shadow_wanted;
	uint32_t step;
	uint32_t shadow_step;
	uint32_t pad;
	uint32_t histogram[8];
	uint32_t shadow_histogram[8];
};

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
	uint32_t mode;
	float shadow_error;
	float mesh_radius;
	float pad[2];
};

enum SelectMode {
	MODE_COUNT = 1,
	MODE_LATE = 2,
};

struct RetestParams {
	uint32_t surface;
	uint32_t max_draws;
	uint32_t debug_colors;
	uint32_t pad;
};

struct FitParams {
	uint32_t surface;
	uint32_t max_draws;
	uint32_t max_shadow_draws;
	uint32_t is_late;
	uint32_t groups;
	uint32_t instance_count;
	uint32_t max_groups;
	uint32_t first_command;
};

struct FinishParams {
	uint32_t count_index;
	uint32_t max_draws;
	uint32_t is_dispatch;
	uint32_t command_index;
};

// For each surface: first cluster, cluster count, max draws, max shadow draws, if there may not be enough space
constexpr int RANGES = 5;

// Counts are read back a few frames late, when the renderer may be gone. They can't hold a reference to it, as one
// still waiting when the game quits would free the renderer after the RenderingServer
std::mutex renderers_mutex;
std::map<int64_t, Terrain3DClusterRenderer *> renderers; // By instance id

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

// Before 4.8, Godot loses the indirect command buffer of a MultiMesh when it is resized or freed
bool loses_command_buffers() {
	static const bool result = int(Engine::get_singleton()->get_version_info()["hex"]) < 0x040800;
	return result;
}

void gpu_free_multimesh(const RID &p_multimesh) {
	const RID command = RS->multimesh_get_command_buffer_rd_rid(p_multimesh);
	RS->free_rid(p_multimesh);
	if (command.is_valid()) {
		RS->get_rendering_device()->free_rid(command);
	}
}

void free_multimesh(const RID &p_multimesh) {
	if (loses_command_buffers()) {
		RS->call_on_render_thread(callable_mp_static(&gpu_free_multimesh).bind(p_multimesh));
	} else {
		RS->free_rid(p_multimesh);
	}
}

// Makes a shader draw in the transparent pass, but look the same
String to_late_code(const String &p_code) {
	const int end = int(p_code.rfind("}"));
	return p_code.substr(0, end).replace("depth_draw_opaque", "depth_draw_always") + "	ALPHA = 1.0;\n}\n";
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

void Terrain3DClusterRenderer::_create_list(DrawList &r_list, const ListType p_type) {
	r_list.multimesh = RS->multimesh_create();
	r_list.instance = RS->instance_create2(r_list.multimesh, _scenario);
	r_list.max_draws = 0;
	RS->instance_set_transform(r_list.instance, _transform);
	RS->instance_set_layer_mask(r_list.instance, _layers);
	RS->instance_geometry_set_cast_shadows_setting(r_list.instance, p_type == LIST_SHADOW ? RenderingServer::SHADOW_CASTING_SETTING_SHADOWS_ONLY : RenderingServer::SHADOW_CASTING_SETTING_OFF);
	if (p_type != LIST_VISIBLE) {
		// Or SDFGI would see everything twice
		RS->instance_geometry_set_flag(r_list.instance, RenderingServer::INSTANCE_FLAG_USE_BAKED_LIGHT, false);
	}
	RS->instance_set_visible(r_list.instance, false);
}

void Terrain3DClusterRenderer::_free_list(DrawList &r_list) {
	if (r_list.multimesh.is_valid()) {
		RS->free_rid(r_list.instance);
		free_multimesh(r_list.multimesh);
	}
	r_list = DrawList();
}

void Terrain3DClusterRenderer::_free_surfaces() {
	for (Surface &surface : _surfaces) {
		for (DrawList &list : surface.lists) {
			_free_list(list);
		}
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
			const Terrain3DClusterMesh::Cluster &cluster = _cluster_mesh->get_clusters()[surface.first_cluster + c];
			surface.source_cluster_count += cluster.refined_group == Terrain3DClusterMesh::SOURCE_GROUP ? 1 : 0;
			surface.root_cluster_count += _cluster_mesh->get_groups()[cluster.group].error == FLT_MAX ? 1 : 0;
		}
		_surfaces.push_back(surface);
	}
}

void Terrain3DClusterRenderer::_allocate_list(DrawList &r_list, const int p_max_draws) {
	const RID old = r_list.max_draws > 0 && loses_command_buffers() ? r_list.multimesh : RID();
	if (old.is_valid()) {
		r_list.multimesh = RS->multimesh_create();
	}
	r_list.max_draws = p_max_draws;
	RS->multimesh_allocate_data(r_list.multimesh, p_max_draws, RenderingServer::MULTIMESH_TRANSFORM_3D, true, true, true);
	RS->multimesh_set_mesh(r_list.multimesh, _empty_mesh->get_rid());
	if (old.is_valid()) {
		RS->instance_set_base(r_list.instance, r_list.multimesh);
		free_multimesh(old);
	}
}

// Creates or frees lists, and makes sure they have space
void Terrain3DClusterRenderer::_update_lists(const bool p_shrink) {
	const bool has_visible = _cast_shadows != RenderingServer::SHADOW_CASTING_SETTING_SHADOWS_ONLY;
	const bool is_used[LIST_MAX] = { has_visible, _cast_shadows != RenderingServer::SHADOW_CASTING_SETTING_OFF, has_visible && _view.culling != CULLING_NONE };
	for (Surface &surface : _surfaces) {
		// A selection never needs more clusters than the original triangles do. There must always be space for the
		// lowest detail, or there would be holes
		const int64_t limit = MAX(int64_t(_max_clusters), int64_t(surface.root_cluster_count) * _instance_count);
		const int needed = int(MIN(int64_t(surface.source_cluster_count) * _instance_count, limit));
		for (int type = 0; type < LIST_MAX; type++) {
			DrawList &list = surface.lists[type];
			if (!is_used[type]) {
				_free_list(list);
				continue;
			}
			if (!list.multimesh.is_valid()) {
				_create_list(list, ListType(type));
			}
			if (needed == 0) {
				continue;
			}
			if (type == LIST_LATE) {
				// All clusters that were left out of the visible list may be added to this one
				if (list.max_draws != surface.lists[LIST_VISIBLE].max_draws) {
					_allocate_list(list, surface.lists[LIST_VISIBLE].max_draws);
				}
			} else if (p_shrink || needed > list.max_draws || needed < list.max_draws / 4) {
				// Leave some space, so adding a few instances at a time doesn't always need new buffers
				_allocate_list(list, p_shrink ? needed : int(MIN(int64_t(needed) + needed / 4, limit)));
			}
			RS->multimesh_set_custom_aabb(list.multimesh, _instances_aabb);
		}
	}
	_wanted_clusters = 0;
	_update_materials();
	_update_visibility();
}

void Terrain3DClusterRenderer::_update_visibility() {
	for (const Surface &surface : _surfaces) {
		for (const DrawList &list : surface.lists) {
			if (list.instance.is_valid()) {
				RS->instance_set_visible(list.instance, _visible && _instance_count > 0);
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
		DrawList &visible = surface.lists[LIST_VISIBLE];
		DrawList &shadow = surface.lists[LIST_SHADOW];
		DrawList &late = surface.lists[LIST_LATE];
		if (visible.instance.is_valid()) {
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
					surface.late_material.unref();
				}
				Terrain3DClusterMaterial::copy_parameters(base, surface.material);
				if (late.instance.is_valid() && surface.late_material.is_null()) {
					Ref<Shader> &shader = _late_shaders[key];
					if (shader.is_null()) {
						shader.instantiate();
						shader->set_code(to_late_code(_shaders[key]->get_code()));
					}
					surface.late_material.instantiate();
					surface.late_material->set_shader(shader);
					surface.late_material->set_render_priority(Material::RENDER_PRIORITY_MIN); // Behind anything transparent
					_set_cluster_textures(surface.late_material);
				}
				if (late.instance.is_valid()) {
					Terrain3DClusterMaterial::copy_parameters(base, surface.late_material, false);
				}
			} else {
				surface.material.unref();
				surface.late_material.unref();
			}
			_set_list_material(visible, surface.material);
			if (late.instance.is_valid()) {
				if (!base) {
					for (const char *name : { "albedo", "roughness", "debug_colors" }) {
						const Variant value = _material->get_shader_parameter(name);
						if (_late_material->get_shader_parameter(name) != value) {
							_late_material->set_shader_parameter(name, value);
						}
					}
				}
				_set_list_material(late, base ? surface.late_material : _late_material);
			}
		}
		if (shadow.instance.is_valid()) {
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
			_set_list_material(shadow, surface.shadow_material);
		}
	}
}

void Terrain3DClusterRenderer::_gpu_set_mesh(const Dictionary &p_buffers, const Ref<RefCounted> &p_self) {
	RenderingDevice *rd = RS->get_rendering_device();
	const TypedArray<RID> old = to_rids({ _gpu_indices, _gpu_vertices, _gpu_attributes, _gpu_extras, _gpu_clusters, _gpu_groups, _gpu_counts, _gpu_unused, _gpu_culling });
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

	_gpu_clusters = _gpu_groups = _gpu_counts = _gpu_unused = _gpu_culling = RID();
	_gpu_multimeshes = TypedArray<RID>(); // Until the next update
	const PackedByteArray clusters = p_buffers["clusters"];
	const PackedByteArray groups = p_buffers["groups"];
	const PackedByteArray counts = p_buffers["counts"];
	if (!clusters.is_empty()) {
		_gpu_clusters = rd->storage_buffer_create(clusters.size(), clusters);
		_gpu_groups = rd->storage_buffer_create(groups.size(), groups);
		_gpu_counts = rd->storage_buffer_create(counts.size(), counts);
		_gpu_unused = rd->storage_buffer_create(DRAW_SIZE);
		_gpu_culling = rd->storage_buffer_create(sizeof(GpuCulling));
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

// Returns a buffer for clusters that were left out of the visible list
RID Terrain3DClusterRenderer::_gpu_get_rejected(const int p_surface) {
	const int max_draws = _gpu_ranges[p_surface * RANGES + 2];
	if (_gpu_rejected.size() <= size_t(p_surface)) {
		_gpu_rejected.resize(p_surface + 1);
	}
	std::pair<RID, int> &rejected = _gpu_rejected[p_surface];
	if (rejected.second != max_draws) {
		free_rids({ rejected.first });
		rejected = { max_draws > 0 ? RS->get_rendering_device()->storage_buffer_create(max_draws * 2 * sizeof(uint32_t)) : RID(), max_draws };
	}
	return rejected.first.is_valid() ? rejected.first : _gpu_unused;
}

// Returns a set for each surface, to use with _gpu_finish()
std::vector<RID> Terrain3DClusterRenderer::_gpu_create_finish_sets(const ListType p_type) const {
	std::vector<RID> sets;
	for (int i = 0; i < _gpu_ranges.size() / RANGES; i++) {
		const RID multimesh = _gpu_multimeshes[i * LIST_MAX + p_type];
		sets.push_back(multimesh.is_valid() ? create_uniform_set(RS->get_rendering_device(), get_shader(SHADER_FINISH), 0, { _gpu_counts, RS->multimesh_get_command_buffer_rd_rid(multimesh) }) : RID());
	}
	return sets;
}

// Copies the count of a list to its MultiMeshes
// Never call the RenderingServer while a compute list is open. It first runs what other threads are waiting for, and
// some of that ends the frame, such as reading a texture for a preview in the editor
void Terrain3DClusterRenderer::_gpu_finish(const int64_t p_list, const ListType p_type, const std::vector<RID> &p_sets) const {
	RenderingDevice *rd = RS->get_rendering_device();
	constexpr size_t members[LIST_MAX] = { offsetof(GpuCounts, clusters), offsetof(GpuCounts, shadow_clusters), offsetof(GpuCounts, late_clusters) };
	rd->compute_list_bind_compute_pipeline(p_list, get_pipeline(SHADER_FINISH));
	for (int i = 0; i < _gpu_ranges.size() / RANGES; i++) {
		if (!p_sets[i].is_valid()) {
			continue;
		}
		const FinishParams params = { uint32_t((i * sizeof(GpuCounts) + members[p_type]) / sizeof(uint32_t)), uint32_t(_gpu_ranges[i * RANGES + (p_type == LIST_SHADOW ? 3 : 2)]), 0, 0 };
		rd->compute_list_bind_uniform_set(p_list, p_sets[i], 0);
		rd->compute_list_set_push_constant(p_list, to_bytes(&params, 1), sizeof(params));
		rd->compute_list_dispatch(p_list, 1, 1, 1);
	}
}

// Fills the visible and shadow lists, or only the late list with everything the camera sees
void Terrain3DClusterRenderer::_gpu_select(const GpuCulling &p_culling, const RID &p_pyramid, const bool p_late) {
	RenderingDevice *rd = RS->get_rendering_device();
	const int surface_count = _gpu_ranges.size() / RANGES;
	const int batches = (_gpu_instance_count + MAX_GROUPS - 1) / MAX_GROUPS;
	const int commands = 3 * (1 + batches); // For each surface: to test rejected clusters again, and to select again
	const int commands_size = surface_count * commands * int(sizeof(uint32_t));
	if (commands_size > _gpu_commands_size) {
		free_rids({ _gpu_commands });
		_gpu_commands = rd->storage_buffer_create(commands_size, PackedByteArray(), RenderingDevice::STORAGE_BUFFER_USAGE_DISPATCH_INDIRECT);
		_gpu_commands_size = commands_size;
	}
	SelectParams base_params;
	memcpy(&base_params, _gpu_params.ptr(), sizeof(SelectParams));

	const RID select = get_shader(SHADER_SELECT);
	const auto get_draws = [this](const int p_surface, const ListType p_type) {
		const RID multimesh = _gpu_multimeshes[p_surface * LIST_MAX + p_type];
		return multimesh.is_valid() ? RS->multimesh_get_buffer_rd_rid(multimesh) : _gpu_unused;
	};
	std::vector<RID> sets; // Freed afterwards, as the buffers of a MultiMesh can change at any time
	const auto add_set = [&](const ShaderId p_shader, const int p_set, const std::vector<RID> &p_buffers) {
		sets.push_back(create_uniform_set(rd, get_shader(p_shader), p_set, p_buffers));
		return sets.back();
	};
	const RID input_set = add_set(SHADER_SELECT, 0, { _gpu_clusters, _gpu_groups, _gpu_instances, _gpu_counts, _gpu_culling, p_pyramid.is_valid() ? p_pyramid : _gpu_unused });
	std::vector<RID> draw_sets, shadow_sets;
	bool can_overflow = false;
	for (int i = 0; i < surface_count; i++) {
		const bool can_reject = (p_culling.flags & Terrain3DClusterCuller::CULL_FLAG_OCCLUSION) && !p_late;
		draw_sets.push_back(add_set(SHADER_SELECT, 1, { get_draws(i, p_late ? LIST_LATE : LIST_VISIBLE), can_reject ? _gpu_get_rejected(i) : _gpu_unused }));
		shadow_sets.push_back(p_late ? add_set(SHADER_SELECT, 2, { _gpu_unused }) : add_set(SHADER_SELECT, 2, { get_draws(i, LIST_SHADOW) }));
		can_overflow = can_overflow || _gpu_ranges[i * RANGES + 4] != 0;
	}

	std::vector<RID> finish_sets[LIST_MAX];
	finish_sets[LIST_LATE] = _gpu_create_finish_sets(LIST_LATE);
	if (!p_late) {
		finish_sets[LIST_VISIBLE] = _gpu_create_finish_sets(LIST_VISIBLE);
		finish_sets[LIST_SHADOW] = _gpu_create_finish_sets(LIST_SHADOW);
	}

	rd->buffer_update(_gpu_culling, 0, sizeof(GpuCulling), to_bytes(&p_culling, 1));
	if (p_late) {
		for (int i = 0; i < surface_count; i++) {
			rd->buffer_clear(_gpu_counts, i * sizeof(GpuCounts) + offsetof(GpuCounts, late_clusters), 2 * sizeof(uint32_t));
		}
	} else {
		rd->buffer_clear(_gpu_counts, 0, surface_count * sizeof(GpuCounts));
	}

	int64_t list = rd->compute_list_begin();
	const auto dispatch_select = [&](const uint32_t p_mode, const bool p_indirect) {
		rd->compute_list_bind_compute_pipeline(list, get_pipeline(SHADER_SELECT));
		rd->compute_list_bind_uniform_set(list, input_set, 0);
		for (int i = 0; i < surface_count; i++) {
			if (p_indirect && !_gpu_ranges[i * RANGES + 4]) {
				continue;
			}
			rd->compute_list_bind_uniform_set(list, draw_sets[i], 1);
			rd->compute_list_bind_uniform_set(list, shadow_sets[i], 2);
			SelectParams params = base_params;
			params.surface = i;
			params.first_cluster = _gpu_ranges[i * RANGES];
			params.cluster_count = _gpu_ranges[i * RANGES + 1];
			params.max_draws = _gpu_ranges[i * RANGES + 2];
			params.max_shadow_draws = p_late ? 0 : _gpu_ranges[i * RANGES + 3];
			params.mode = p_mode | (p_late ? MODE_LATE : 0);
			for (int batch = 0; batch < batches; batch++) {
				params.first_instance = batch * MAX_GROUPS;
				rd->compute_list_set_push_constant(list, to_bytes(&params, 1), sizeof(SelectParams));
				if (p_indirect) {
					rd->compute_list_dispatch_indirect(list, _gpu_commands, (i * commands + 3 + batch * 3) * sizeof(uint32_t));
				} else {
					rd->compute_list_dispatch(list, (params.cluster_count + LOCAL_SIZE - 1) / LOCAL_SIZE, MIN(MAX_GROUPS, _gpu_instance_count - batch * MAX_GROUPS), 1);
				}
			}
		}
		rd->compute_list_add_barrier(list);
	};
	const auto dispatch_fit = [&](const ShaderId p_shader) {
		const RID set = p_shader == SHADER_FIT_CHECK ? add_set(p_shader, 0, { _gpu_counts, _gpu_commands }) : add_set(p_shader, 0, { _gpu_counts });
		rd->compute_list_bind_compute_pipeline(list, get_pipeline(p_shader));
		rd->compute_list_bind_uniform_set(list, set, 0);
		for (int i = 0; i < surface_count; i++) {
			if (_gpu_ranges[i * RANGES + 4]) {
				const FitParams params = { uint32_t(i), uint32_t(_gpu_ranges[i * RANGES + 2]), uint32_t(_gpu_ranges[i * RANGES + 3]), p_late,
					uint32_t(_gpu_ranges[i * RANGES + 1] + LOCAL_SIZE - 1) / LOCAL_SIZE, uint32_t(_gpu_instance_count), MAX_GROUPS, uint32_t(i * commands + 3) };
				rd->compute_list_set_push_constant(list, to_bytes(&params, 1), sizeof(params));
				rd->compute_list_dispatch(list, 1, 1, 1);
			}
		}
		rd->compute_list_add_barrier(list);
	};
	dispatch_select(0, false);
	if (can_overflow) {
		dispatch_fit(SHADER_FIT_CHECK);
		// The commands can't be written and used in the same list
		rd->compute_list_end();
		list = rd->compute_list_begin();
		dispatch_select(MODE_COUNT, true);
		dispatch_fit(SHADER_FIT_PICK);
		dispatch_select(0, true);
	}
	_gpu_finish(list, LIST_LATE, finish_sets[LIST_LATE]); // None for now, unless this fills it
	if (!p_late) {
		_gpu_finish(list, LIST_VISIBLE, finish_sets[LIST_VISIBLE]);
		_gpu_finish(list, LIST_SHADOW, finish_sets[LIST_SHADOW]);
	}
	rd->compute_list_end();

	if (!p_late && (p_culling.flags & Terrain3DClusterCuller::CULL_FLAG_OCCLUSION)) {
		list = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(list, get_pipeline(SHADER_FINISH));
		rd->compute_list_bind_uniform_set(list, add_set(SHADER_FINISH, 0, { _gpu_counts, _gpu_commands }), 0);
		for (int i = 0; i < surface_count; i++) {
			const FinishParams params = { uint32_t((i * sizeof(GpuCounts) + offsetof(GpuCounts, rejected)) / sizeof(uint32_t)), uint32_t(_gpu_ranges[i * RANGES + 2]), 1, uint32_t(i * commands) };
			rd->compute_list_set_push_constant(list, to_bytes(&params, 1), sizeof(params));
			rd->compute_list_dispatch(list, 1, 1, 1);
		}
		rd->compute_list_end();
	}
	free_rids(sets);
	for (const std::vector<RID> &type_sets : finish_sets) {
		free_rids(type_sets);
	}
}

void Terrain3DClusterRenderer::_gpu_update(const TypedArray<RID> &p_multimeshes, const PackedInt32Array &p_ranges, const PackedByteArray &p_params, const Array &p_view, const Ref<RefCounted> &p_self) {
	if (!_gpu_has_shaders || !has_all_shaders() || !_gpu_clusters.is_valid() || !_gpu_instances.is_valid()) {
		return;
	}
	_gpu_multimeshes = p_multimeshes;
	_gpu_ranges = p_ranges;
	_gpu_params = p_params;
	const Ref<Terrain3DClusterCuller> culler = p_view[1];
	_gpu_transform = p_view[2];
	_gpu_view = { Culling(int(p_view[0])), p_view[3], p_view[4], p_view[5], p_view[6] };

	RenderingDevice *rd = RS->get_rendering_device();
	GpuCulling culling = {};
	bool is_rendered_later = false;
	if (culler.is_valid() && _gpu_view.culling != CULLING_NONE) {
		Terrain3DClusterCuller::gpu_set_frustum(_gpu_transform, _gpu_view.camera, _gpu_view.projection, _gpu_view.far, _gpu_view.border, culling);
		if (_gpu_view.culling == CULLING_OCCLUSION && culler->gpu_can_use_last_depth()) {
			culler->gpu_set_occlusion(_gpu_transform, culling);
		}
		culler->gpu_add_renderer(p_self);
		is_rendered_later = culler->is_running();
	}
	const TypedArray<AABB> lights = p_view[7];
	culling.light_count = uint32_t(lights.size());
	for (int i = 0; i < lights.size(); i++) {
		const AABB box = lights[i];
		for (int axis = 0; axis < 3; axis++) {
			culling.lights[i][0][axis] = float(box.position[axis]);
			culling.lights[i][1][axis] = float(box.position[axis] + box.size[axis]);
		}
	}
	add_timestamp(rd, "Terrain3D Select Begin");
	_gpu_select(culling, culler.is_valid() ? culler->gpu_get_pyramid() : RID(), false);
	add_timestamp(rd, "Terrain3D Select End");
	_gpu_view_flags = culling.flags;
	if (!is_rendered_later) {
		_gpu_request_counts();
	}
}

bool Terrain3DClusterRenderer::gpu_add_late(const Terrain3DClusterCuller &p_culler, const Transform3D &p_camera, const Projection &p_projection, const bool p_has_depth, const bool p_is_single_view) {
	if (_gpu_multimeshes.is_empty() || !_gpu_counts.is_valid() || !_gpu_instances.is_valid()) {
		return false;
	}
	RenderingDevice *rd = RS->get_rendering_device();
	GpuCulling culling = {};
	const bool use_depth = p_has_depth && _gpu_view.culling == CULLING_OCCLUSION;
	if (use_depth) {
		p_culler.gpu_set_occlusion(_gpu_transform, culling);
	}
	const bool is_expected = p_is_single_view && Terrain3DClusterCuller::contains_view(_gpu_view.camera, _gpu_view.projection, _gpu_view.border, p_camera, p_projection);
	if (!is_expected) {
		if (p_is_single_view) {
			Terrain3DClusterCuller::gpu_set_frustum(_gpu_transform, p_camera, p_projection, FLT_MAX, 0.01f, culling);
		}
		_gpu_select(culling, p_culler.gpu_get_pyramid(), true);
	} else if (_gpu_view_flags & Terrain3DClusterCuller::CULL_FLAG_OCCLUSION) {
		// Without depth nothing is hidden, so all rejected clusters are drawn
		const int surface_count = _gpu_ranges.size() / RANGES;
		SelectParams select_params;
		memcpy(&select_params, _gpu_params.ptr(), sizeof(SelectParams));
		if (!use_depth) {
			culling.near = FLT_MAX;
		}
		rd->buffer_update(_gpu_culling, 0, sizeof(GpuCulling), to_bytes(&culling, 1));
		for (int i = 0; i < surface_count; i++) {
			rd->buffer_clear(_gpu_counts, i * sizeof(GpuCounts) + offsetof(GpuCounts, late_clusters), 2 * sizeof(uint32_t));
		}
		const RID shader = get_shader(SHADER_RETEST);
		const RID pyramid = p_culler.gpu_get_pyramid();
		const int commands = 3 * (1 + (_gpu_instance_count + MAX_GROUPS - 1) / MAX_GROUPS);
		std::vector<RID> sets;
		sets.push_back(create_uniform_set(rd, shader, 0, { _gpu_clusters, _gpu_groups, _gpu_instances, _gpu_counts, _gpu_culling, pyramid.is_valid() ? pyramid : _gpu_unused }));
		for (int i = 0; i < surface_count; i++) {
			const RID multimesh = _gpu_multimeshes[i * LIST_MAX + LIST_LATE];
			sets.push_back(multimesh.is_valid() ? create_uniform_set(rd, shader, 1, { RS->multimesh_get_buffer_rd_rid(multimesh), _gpu_get_rejected(i) }) : RID());
		}
		const std::vector<RID> finish_sets = _gpu_create_finish_sets(LIST_LATE);
		const int64_t list = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(list, get_pipeline(SHADER_RETEST));
		rd->compute_list_bind_uniform_set(list, sets[0], 0);
		for (int i = 0; i < surface_count; i++) {
			if (!sets[i + 1].is_valid()) {
				continue;
			}
			const RetestParams params = { uint32_t(i), uint32_t(_gpu_ranges[i * RANGES + 2]), select_params.debug_colors, 0 };
			rd->compute_list_bind_uniform_set(list, sets[i + 1], 1);
			rd->compute_list_set_push_constant(list, to_bytes(&params, 1), sizeof(params));
			rd->compute_list_dispatch_indirect(list, _gpu_commands, i * commands * sizeof(uint32_t));
		}
		rd->compute_list_add_barrier(list);
		_gpu_finish(list, LIST_LATE, finish_sets);
		rd->compute_list_end();
		free_rids(sets);
		free_rids(finish_sets);
	}
	_gpu_request_counts();
	return !is_expected;
}

void Terrain3DClusterRenderer::_gpu_request_counts() {
	if (_gpu_is_reading) {
		return;
	}
	PackedInt32Array max_draws;
	for (int i = 0; i < _gpu_ranges.size(); i += RANGES) {
		max_draws.push_back(_gpu_ranges[i + 2]);
	}
	const Callable callback = callable_mp_static(&Terrain3DClusterRenderer::_gpu_counts_read).bind(max_draws, int64_t(get_instance_id()));
	_gpu_is_reading = RS->get_rendering_device()->buffer_get_data_async(_gpu_counts, callback, 0, max_draws.size() * sizeof(GpuCounts)) == OK;
}

void Terrain3DClusterRenderer::_gpu_counts_read(const PackedByteArray &p_data, const PackedInt32Array &p_max_draws, const int64_t p_renderer_id) {
	const GpuCounts *counts = reinterpret_cast<const GpuCounts *>(p_data.ptr());
	uint32_t clusters = 0, triangles = 0, wanted = 0;
	for (int i = 0; i < p_max_draws.size() && (i + 1) * int64_t(sizeof(GpuCounts)) <= p_data.size(); i++) { // Shadows aren't included
		const uint32_t max_draws = p_max_draws[i];
		clusters += MIN(counts[i].clusters, max_draws) + MIN(counts[i].late_clusters, max_draws);
		triangles += counts[i].triangles + counts[i].late_triangles;
		wanted = MAX(wanted, MAX(counts[i].wanted, counts[i].shadow_wanted));
	}
	std::lock_guard<std::mutex> lock(renderers_mutex); // The destructor waits for this
	const auto it = renderers.find(p_renderer_id);
	if (it == renderers.end()) {
		return;
	}
	it->second->_gpu_is_reading = false;
	it->second->_drawn_clusters = int(clusters);
	it->second->_drawn_triangles = int(triangles);
	it->second->_wanted_clusters = int(wanted);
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
	_shader->set_code("shader_type spatial;\nrender_mode depth_draw_opaque, diffuse_burley, specular_schlick_ggx;\n" + String(FETCH_SHADER) + String(MATERIAL_SHADER)); // Shaded like StandardMaterial3D
	_material.instantiate();
	_material->set_shader(_shader);
	_index_texture.instantiate();
	_vertex_texture.instantiate();
	_attribute_texture.instantiate();
	_extra_texture.instantiate();
	Ref<Shader> late_shader;
	late_shader.instantiate();
	late_shader->set_code(to_late_code(_shader->get_code()));
	_late_material.instantiate();
	_late_material->set_shader(late_shader);
	_late_material->set_render_priority(Material::RENDER_PRIORITY_MIN);
	_set_cluster_textures(_material);
	_set_cluster_textures(_late_material);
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
		_late_material->set_shader_parameter(name, Variant());
	}
	for (const Ref<Texture2DRD> &texture : { _index_texture, _vertex_texture, _attribute_texture, _extra_texture }) {
		texture->set_texture_rd_rid(RID());
	}
	std::vector<RID> rids = { _gpu_indices, _gpu_vertices, _gpu_attributes, _gpu_extras, _gpu_clusters, _gpu_groups, _gpu_instances, _gpu_counts, _gpu_unused, _gpu_culling, _gpu_commands };
	for (const std::pair<RID, int> &rejected : _gpu_rejected) {
		rids.push_back(rejected.first);
	}
	RS->call_on_render_thread(callable_mp_static(&Terrain3DClusterRenderer::_gpu_free).bind(to_rids(rids), _gpu_has_shaders));
}

void Terrain3DClusterRenderer::set_timestamps_enabled(const bool p_enabled) {
	Terrain3DClusterGpu::set_timestamps_enabled(p_enabled);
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
	std::vector<GpuCluster> clusters;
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
		clusters.resize(mesh->get_cluster_count());
		for (size_t i = 0; i < clusters.size(); i++) {
			const Terrain3DClusterMesh::Cluster &cluster = mesh->get_clusters()[i];
			const Terrain3DClusterMesh::Sphere &sphere = mesh->get_cluster_spheres()[i];
			// A bit larger, as the center and radius are rounded
			clusters[i] = { uint32_t(cluster.index_offset / 3), uint32_t(cluster.triangle_count), cluster.group, cluster.refined_group,
				{ sphere.center[0], sphere.center[1], sphere.center[2], sphere.radius * 1.0001f } };
		}
		groups.resize(mesh->get_group_count());
		const float last_level = float(MAX(1, mesh->get_level_count() - 1));
		for (size_t i = 0; i < groups.size(); i++) {
			const Terrain3DClusterMesh::Group &group = mesh->get_groups()[i];
			groups[i] = { { group.sphere.center[0], group.sphere.center[1], group.sphere.center[2], group.sphere.radius },
				group.error == FLT_MAX ? -1.f : group.error, mesh->get_group_levels()[i] / last_level, {} };
		}
	}
	const std::vector<GpuCounts> counts(_surfaces.size(), GpuCounts{});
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
		for (const DrawList &list : surface.lists) {
			if (list.instance.is_valid()) {
				RS->instance_set_layer_mask(list.instance, _layers);
			}
		}
	}
}

void Terrain3DClusterRenderer::set_visibility_range(const real_t p_end, const real_t p_shadow_begin, const real_t p_shadow_end) {
	_range_end = p_end;
	_shadow_range_begin = p_shadow_begin;
	_shadow_range_end = p_shadow_end;
}

void Terrain3DClusterRenderer::set_shadow_error(const real_t p_error, const std::vector<AABB> &p_exceptions) {
	_shadow_error = p_error;
	_shadow_error_exceptions.clear();
	for (const AABB &box : p_exceptions) {
		if (_shadow_error_exceptions.size() < size_t(Terrain3DClusterCuller::MAX_LIGHTS)) {
			_shadow_error_exceptions.push_back(box);
		} else {
			_shadow_error_exceptions.back().merge_with(box);
		}
	}
}

void Terrain3DClusterRenderer::teleport() {
	for (const Surface &surface : _surfaces) {
		for (const DrawList &list : surface.lists) {
			if (list.instance.is_valid()) {
				RS->instance_teleport(list.instance);
			}
		}
	}
}

void Terrain3DClusterRenderer::set_transform(const Transform3D &p_transform) {
	_transform = p_transform;
	for (const Surface &surface : _surfaces) {
		for (const DrawList &list : surface.lists) {
			if (list.instance.is_valid()) {
				RS->instance_set_transform(list.instance, _transform);
			}
		}
	}
}

void Terrain3DClusterRenderer::set_scenario(const RID &p_scenario) {
	_scenario = p_scenario;
	for (const Surface &surface : _surfaces) {
		for (const DrawList &list : surface.lists) {
			if (list.instance.is_valid()) {
				RS->instance_set_scenario(list.instance, _scenario);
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
	params.shadow_error = to_limit(p_error + _shadow_error);
	params.mesh_radius = float(_mesh_aabb.position.abs().max(_mesh_aabb.get_end().abs()).length()) * 1.0001f;
	params.debug_colors = _debug_colors;
	params.range_end = float(_range_end);
	params.shadow_range_begin = float(_shadow_range_begin);
	params.shadow_range_end = float(_shadow_range_end);
	_update_materials();
	TypedArray<RID> multimeshes; // Of each list of each surface
	PackedInt32Array ranges;
	for (const Surface &surface : _surfaces) {
		for (const DrawList &list : surface.lists) {
			multimeshes.push_back(list.multimesh);
		}
		const int max_draws = surface.lists[LIST_VISIBLE].max_draws;
		const int max_shadow_draws = surface.lists[LIST_SHADOW].max_draws;
		const int64_t needed = int64_t(surface.source_cluster_count) * _instance_count;
		const bool can_overflow = (max_draws > 0 && needed > max_draws) || (max_shadow_draws > 0 && needed > max_shadow_draws);
		ranges.append_array(PackedInt32Array({ surface.first_cluster, surface.cluster_count, max_draws, max_shadow_draws, can_overflow }));
	}
	Array view;
	view.push_back(_view.culling);
	view.push_back(_culler);
	view.push_back(_transform);
	view.push_back(_view.camera);
	view.push_back(_view.projection);
	view.push_back(_view.far);
	view.push_back(_view.border);
	TypedArray<AABB> lights;
	const Transform3D inverse = _transform.affine_inverse();
	for (const AABB &box : _shadow_error_exceptions) {
		lights.push_back(inverse.xform(box));
	}
	view.push_back(lights);
	RS->call_on_render_thread(callable_mp(this, &Terrain3DClusterRenderer::_gpu_update).bind(multimeshes, ranges, to_bytes(&params, 1), view, Ref<RefCounted>(this)));
}

void Terrain3DClusterRenderer::set_view(const Ref<Terrain3DClusterCuller> &p_culler, const Culling p_culling, const Transform3D &p_camera, const Projection &p_projection, const real_t p_far, const real_t p_border) {
	const Culling culling = p_culler.is_valid() ? p_culling : CULLING_NONE;
	const bool lists_changed = (culling == CULLING_NONE) != (_view.culling == CULLING_NONE);
	_culler = culling == CULLING_NONE ? Ref<Terrain3DClusterCuller>() : p_culler;
	_view = { culling, p_camera, p_projection, p_far, p_border };
	if (lists_changed) {
		_update_lists();
	}
}

PackedByteArray Terrain3DClusterRenderer::_read_draws_of(const std::vector<ListType> &p_types) {
	if (_surfaces.empty() || _instance_count == 0) {
		return PackedByteArray();
	}
	TypedArray<RID> multimeshes;
	PackedInt32Array max_draws;
	for (const Surface &surface : _surfaces) {
		for (const ListType type : p_types) {
			const DrawList &list = surface.lists[type];
			if (list.multimesh.is_valid()) {
				multimeshes.push_back(list.multimesh);
				max_draws.push_back(list.max_draws);
			}
		}
	}
	RS->call_on_render_thread(callable_mp(this, &Terrain3DClusterRenderer::_gpu_read_draws).bind(multimeshes, max_draws, Ref<RefCounted>(this)));
	RS->force_sync();
	const PackedByteArray draws = _read_draws;
	_read_draws = PackedByteArray();
	return draws;
}

PackedByteArray Terrain3DClusterRenderer::read_draws(const bool p_shadow) {
	return p_shadow ? _read_draws_of({ LIST_SHADOW }) : _read_draws_of({ LIST_VISIBLE, LIST_LATE });
}

int Terrain3DClusterRenderer::read_late_count() {
	return int(_read_draws_of({ LIST_LATE }).size() / DRAW_SIZE);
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
		if (id && instance >= 0 && instance < int(lists.size()) && !lists[instance].has(*id)) {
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
	BIND_ENUM_CONSTANT(CULLING_NONE);
	BIND_ENUM_CONSTANT(CULLING_FRUSTUM);
	BIND_ENUM_CONSTANT(CULLING_OCCLUSION);

	ClassDB::bind_static_method("Terrain3DClusterRenderer", D_METHOD("set_timestamps_enabled", "enabled"), &Terrain3DClusterRenderer::set_timestamps_enabled);
	ClassDB::bind_method(D_METHOD("get_culling"), &Terrain3DClusterRenderer::get_culling);
	ClassDB::bind_method(D_METHOD("get_wanted_cluster_count"), &Terrain3DClusterRenderer::get_wanted_cluster_count);
	ClassDB::bind_method(D_METHOD("read_late_count"), &Terrain3DClusterRenderer::read_late_count);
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
