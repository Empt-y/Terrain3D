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
}

void gpu_release() {
	if (!shared || --shared->users > 0) {
		return;
	}
	if (shared->shader.is_valid()) {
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
	const RID buffers[] = { RS->multimesh_get_buffer_rd_rid(p_source), RS->multimesh_get_buffer_rd_rid(p_drawn), RS->multimesh_get_command_buffer_rd_rid(p_drawn) };
	TypedArray<Ref<RDUniform>> uniforms;
	for (int i = 0; i < 3; i++) {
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

void gpu_dispatch(const TypedArray<RID> &p_multimeshes, const PackedByteArray &p_params) {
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

void Terrain3DInstanceLods::dispatch(const TypedArray<RID> &p_multimeshes, const PackedByteArray &p_params) {
	RS->call_on_render_thread(callable_mp_static(&gpu_dispatch).bind(p_multimeshes, p_params));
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
