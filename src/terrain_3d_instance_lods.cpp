// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#include "terrain_3d_instance_lods.h"

namespace {

const char *SHADER_CODE =
#include "shaders/instance_lods.glsl"
		;

using Terrain3DInstanceLods::GpuParams;

// Only used on the render thread
struct Shared {
	int users = 0;
	RID shader;
	RID pipeline;
	RID viewers;
	HashMap<RID, RID> uniform_sets; // By drawn MultiMesh. Godot frees a set along with any of its buffers
};
Shared *shared = nullptr; // Not created until needed, as RIDs can't be used before Godot has loaded

void gpu_acquire() {
	if (!shared) {
		shared = memnew(Shared);
	}
	if (shared->users++ > 0) {
		return;
	}
	RenderingDevice *rd = RS->get_rendering_device();
	Ref<RDShaderSource> source;
	source.instantiate();
	source->set_language(RenderingDevice::SHADER_LANGUAGE_GLSL);
	source->set_stage_source(RenderingDevice::SHADER_STAGE_COMPUTE, String(SHADER_CODE).strip_edges());
	const Ref<RDShaderSPIRV> spirv = rd->shader_compile_spirv_from_source(source);
	const String error = spirv.is_valid() ? spirv->get_stage_compile_error(RenderingDevice::SHADER_STAGE_COMPUTE) : String("No result");
	if (!error.is_empty()) {
		UtilityFunctions::push_error("Terrain3D: Can't compile the instance LOD shader: ", error);
		return;
	}
	shared->shader = rd->shader_create_from_spirv(spirv, "Terrain3DInstanceLods");
	shared->pipeline = rd->compute_pipeline_create(shared->shader);
	shared->viewers = rd->storage_buffer_create(sizeof(Terrain3DInstanceLods::GpuViewer) * Terrain3DInstanceLods::MAX_VIEWERS);
}

void gpu_release() {
	if (!shared || --shared->users > 0) {
		return;
	}
	if (shared->shader.is_valid()) {
		RS->get_rendering_device()->free_rid(shared->viewers);
		RS->get_rendering_device()->free_rid(shared->shader); // Also frees the pipeline and uniform sets
	}
	memdelete(shared);
	shared = nullptr;
}

RID get_uniform_set(RenderingDevice *p_rd, const RID &p_source, const RID &p_drawn) {
	const RID *existing = shared->uniform_sets.getptr(p_drawn);
	if (existing && p_rd->uniform_set_is_valid(*existing)) {
		return *existing;
	}
	const RID buffers[] = { RS->multimesh_get_buffer_rd_rid(p_source), RS->multimesh_get_buffer_rd_rid(p_drawn), RS->multimesh_get_command_buffer_rd_rid(p_drawn), shared->viewers };
	TypedArray<Ref<RDUniform>> uniforms;
	for (int i = 0; i < 4; i++) {
		if (!buffers[i].is_valid()) {
			return RID();
		}
		Ref<RDUniform> uniform;
		uniform.instantiate();
		uniform->set_uniform_type(RenderingDevice::UNIFORM_TYPE_STORAGE_BUFFER);
		uniform->set_binding(i);
		uniform->add_id(buffers[i]);
		uniforms.push_back(uniform);
	}
	const RID set = p_rd->uniform_set_create(uniforms, shared->shader, 0);
	shared->uniform_sets.insert(p_drawn, set);
	return set;
}

void gpu_dispatch(const TypedArray<RID> &p_multimeshes, const PackedByteArray &p_params, const PackedByteArray &p_viewers) {
	if (!shared || !shared->pipeline.is_valid()) {
		return;
	}
	RenderingDevice *rd = RS->get_rendering_device();
	const int count = int(p_params.size() / sizeof(GpuParams));
	// Get all sets first. The RenderingServer can't be called while a compute list is open, as it may first run what
	// other threads are waiting for, and some of that ends the frame
	LocalVector<RID> sets;
	sets.resize(count);
	for (int i = 0; i < count; i++) {
		sets[i] = get_uniform_set(rd, p_multimeshes[i * 2], p_multimeshes[i * 2 + 1]);
	}
	if (int(shared->uniform_sets.size()) > count * 4 + 256) { // Forget those of freed MultiMeshes
		LocalVector<RID> old;
		for (const KeyValue<RID, RID> &entry : shared->uniform_sets) {
			if (!rd->uniform_set_is_valid(entry.value)) {
				old.push_back(entry.key);
			}
		}
		for (const RID &mm : old) {
			shared->uniform_sets.erase(mm);
		}
	}

	rd->buffer_update(shared->viewers, 0, uint32_t(p_viewers.size()), p_viewers);
	const GpuParams *params = reinterpret_cast<const GpuParams *>(p_params.ptr());
	PackedByteArray bytes;
	bytes.resize(sizeof(GpuParams));
	rd->capture_timestamp("Terrain3D Instance LODs Begin"); // For the visual profiler
	const int64_t list = rd->compute_list_begin();
	rd->compute_list_bind_compute_pipeline(list, shared->pipeline);
	for (const bool reset : { true, false }) {
		for (int i = 0; i < count; i++) {
			if (!sets[i].is_valid()) {
				continue;
			}
			GpuParams p = params[i];
			const uint32_t threads = reset ? p.surface_count : p.instance_count;
			if (reset) {
				p.instance_count = 0;
			}
			memcpy(bytes.ptrw(), &p, sizeof(GpuParams));
			rd->compute_list_bind_uniform_set(list, sets[i], 0);
			rd->compute_list_set_push_constant(list, bytes, sizeof(GpuParams));
			rd->compute_list_dispatch(list, (threads + 63) / 64, 1, 1);
		}
		if (reset) {
			rd->compute_list_add_barrier(list);
		}
	}
	rd->compute_list_end();
	rd->capture_timestamp("Terrain3D Instance LODs End");
}

// Before 4.8, Godot loses the indirect command buffer of a MultiMesh when it is freed
void gpu_free_multimesh(const RID &p_multimesh) {
	const RID commands = RS->multimesh_get_command_buffer_rd_rid(p_multimesh);
	RS->free_rid(p_multimesh);
	if (commands.is_valid()) {
		RS->get_rendering_device()->free_rid(commands);
	}
}

void gpu_read_drawn(const RID &p_multimesh, Array p_result) {
	RenderingDevice *rd = RS->get_rendering_device();
	const RID buffer = RS->multimesh_get_buffer_rd_rid(p_multimesh);
	const RID commands = RS->multimesh_get_command_buffer_rd_rid(p_multimesh);
	if (buffer.is_valid() && commands.is_valid()) {
		const int64_t count = rd->buffer_get_data(commands, sizeof(uint32_t), sizeof(uint32_t)).decode_u32(0);
		if (count > 0) {
			p_result.push_back(rd->buffer_get_data(buffer, 0, uint32_t(count * 16 * sizeof(float))).to_float32_array());
		}
	}
}

uint32_t read_index(const PackedByteArray &p_indices, const int p_width, const int64_t p_i) {
	return p_width == 2 ? uint32_t(reinterpret_cast<const uint16_t *>(p_indices.ptr())[p_i]) : reinterpret_cast<const uint32_t *>(p_indices.ptr())[p_i];
}

PackedByteArray copy_vertices(const PackedByteArray &p_data, const int64_t p_offset, const int64_t p_stride, const LocalVector<uint32_t> &p_used) {
	PackedByteArray result;
	result.resize(p_stride * p_used.size());
	uint8_t *w = result.ptrw();
	for (uint32_t i = 0; i < p_used.size(); i++) {
		memcpy(w + i * p_stride, p_data.ptr() + p_offset + p_used[i] * p_stride, p_stride);
	}
	return result;
}

// Returns the surface with other indices, and only the vertices they use. Or an empty one if its layout isn't supported
Dictionary make_surface(const Dictionary &p_surface, const PackedByteArray &p_indices, const int p_width) {
	const int64_t vertex_count = p_surface["vertex_count"];
	const int64_t format_flags = p_surface["format"];
	const BitField<RenderingServer::ArrayFormat> format = format_flags;
	const int64_t vertex_stride = RS->mesh_surface_get_format_vertex_stride(format, vertex_count);
	const int64_t normal_stride = RS->mesh_surface_get_format_normal_tangent_stride(format, vertex_count);
	const int64_t attribute_stride = RS->mesh_surface_get_format_attribute_stride(format, vertex_count);
	const PackedByteArray vertices = p_surface["vertex_data"];
	const PackedByteArray attributes = p_surface.get("attribute_data", PackedByteArray());
	const int64_t index_count = p_indices.size() / p_width;
	if (vertices.size() != (vertex_stride + normal_stride) * vertex_count || attributes.size() != attribute_stride * vertex_count) {
		return Dictionary();
	}
	LocalVector<uint32_t> used; // Old index of each vertex
	LocalVector<uint32_t> remap;
	LocalVector<uint32_t> indices;
	remap.resize(vertex_count);
	for (uint32_t &i : remap) {
		i = UINT32_MAX;
	}
	for (int64_t i = 0; i < index_count; i++) {
		const uint32_t old = read_index(p_indices, p_width, i);
		if (old >= remap.size()) {
			return Dictionary();
		}
		if (remap[old] == UINT32_MAX) {
			remap[old] = used.size();
			used.push_back(old);
		}
		indices.push_back(remap[old]);
	}
	const int width = used.size() <= 65536 ? 2 : 4; // As Godot expects
	PackedByteArray index_data;
	index_data.resize(index_count * width);
	for (int64_t i = 0; i < index_count; i++) {
		if (width == 2) {
			reinterpret_cast<uint16_t *>(index_data.ptrw())[i] = uint16_t(indices[i]);
		} else {
			reinterpret_cast<uint32_t *>(index_data.ptrw())[i] = indices[i];
		}
	}
	// Positions are first, then all normals and tangents
	PackedByteArray vertex_data = copy_vertices(vertices, 0, vertex_stride, used);
	vertex_data.append_array(copy_vertices(vertices, vertex_stride * vertex_count, normal_stride, used));
	Dictionary result = p_surface.duplicate();
	result.erase("lods");
	result["vertex_count"] = int64_t(used.size());
	result["vertex_data"] = vertex_data;
	if (attribute_stride > 0) {
		result["attribute_data"] = copy_vertices(attributes, 0, attribute_stride, used);
	}
	result["index_count"] = index_count;
	result["index_data"] = index_data;
	return result;
}

} // namespace

bool Terrain3DInstanceLods::is_supported() {
	return RS->get_rendering_device() != nullptr;
}

void Terrain3DInstanceLods::acquire() {
	RS->call_on_render_thread(callable_mp_static(&gpu_acquire));
}

void Terrain3DInstanceLods::release() {
	RS->call_on_render_thread(callable_mp_static(&gpu_release));
}

void Terrain3DInstanceLods::dispatch(const TypedArray<RID> &p_multimeshes, const PackedByteArray &p_params, const PackedByteArray &p_viewers) {
	RS->call_on_render_thread(callable_mp_static(&gpu_dispatch).bind(p_multimeshes, p_params, p_viewers));
}

void Terrain3DInstanceLods::free_multimesh(const RID &p_multimesh) {
	static const bool loses_commands = int(Engine::get_singleton()->get_version_info()["hex"]) < 0x040800;
	if (loses_commands) {
		RS->call_on_render_thread(callable_mp_static(&gpu_free_multimesh).bind(p_multimesh));
	} else {
		RS->free_rid(p_multimesh);
	}
}

PackedFloat32Array Terrain3DInstanceLods::read_drawn(const RID &p_multimesh) {
	Array result; // Shared with the render thread
	RS->call_on_render_thread(callable_mp_static(&gpu_read_drawn).bind(p_multimesh, result));
	RS->force_sync();
	return result.is_empty() ? PackedFloat32Array() : PackedFloat32Array(result[0]);
}

LocalVector<Terrain3DInstanceLods::MeshLevel> Terrain3DInstanceLods::create_mesh_levels(const RID &p_mesh, const int p_surface_count) {
	constexpr int MAX_LEVELS = 6;
	constexpr real_t MAX_SIZE = 0.4f; // Compared to the previous level. Similar ones aren't worth another draw call
	LocalVector<MeshLevel> levels;
	LocalVector<Dictionary> surfaces;
	LocalVector<int> widths; // Bytes per index
	LocalVector<real_t> edges;
	int64_t last_size = 0;
	for (int i = 0; i < p_surface_count; i++) {
		const Dictionary surface = RS->mesh_get_surface(p_mesh, i);
		const int64_t index_count = surface.get("index_count", 0);
		const Array lods = surface.get("lods", Array());
		if (!PackedByteArray(surface.get("blend_shape_data", PackedByteArray())).is_empty() || !Array(surface.get("bone_aabbs", Array())).is_empty()) {
			return levels; // Never deformed in a MultiMesh, but also can't be copied
		}
		surfaces.push_back(surface);
		widths.push_back(index_count > 0 ? int(PackedByteArray(surface["index_data"]).size() / index_count) : 0);
		last_size += index_count > 0 ? index_count : int64_t(surface["vertex_count"]);
		for (int j = 0; j < lods.size(); j++) {
			edges.push_back(real_t(Dictionary(lods[j])["edge_length"]));
		}
	}
	edges.sort();
	for (const real_t edge : edges) {
		// Find what Godot would draw for each surface
		LocalVector<PackedByteArray> indices;
		int64_t size = 0;
		for (uint32_t i = 0; i < surfaces.size(); i++) {
			PackedByteArray data;
			const Array lods = surfaces[i].get("lods", Array());
			for (int j = 0; j < lods.size() && real_t(Dictionary(lods[j])["edge_length"]) <= edge; j++) {
				data = Dictionary(lods[j])["index_data"];
			}
			if (data.is_empty() && widths[i] > 0) {
				data = surfaces[i]["index_data"];
			}
			size += data.is_empty() ? int64_t(surfaces[i]["vertex_count"]) : data.size() / widths[i];
			indices.push_back(data);
		}
		if (size > last_size * MAX_SIZE) {
			continue;
		}
		MeshLevel level;
		level.edge_length = edge;
		level.mesh = RS->mesh_create();
		for (uint32_t i = 0; i < surfaces.size(); i++) {
			const Dictionary surface = indices[i].is_empty() ? surfaces[i] : make_surface(surfaces[i], indices[i], widths[i]);
			if (surface.is_empty()) {
				RS->free_rid(level.mesh);
				return levels;
			}
			RS->mesh_add_surface(level.mesh, surface);
		}
		levels.push_back(level);
		last_size = size;
		if (levels.size() == MAX_LEVELS) {
			break;
		}
	}
	return levels;
}
