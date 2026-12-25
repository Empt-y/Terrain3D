// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#include <atomic>

#include "logger.h"
#include "terrain_3d_cluster_gpu.h"

namespace {

using namespace Terrain3DClusterGpu;

const char *COMMON_CODE =
#include "shaders/cluster_common.glsl"
		;
const char *SELECT_CODE =
#include "shaders/cluster_select.glsl"
		;
const char *RETEST_CODE =
#include "shaders/cluster_retest.glsl"
		;
const char *FIT_CODE =
#include "shaders/cluster_fit.glsl"
		;
const char *FINISH_CODE =
#include "shaders/cluster_finish.glsl"
		;
const char *DEPTH_CODE =
#include "shaders/cluster_depth.glsl"
		;

struct SharedShaders {
	int users = 0;
	RID shaders[SHADER_MAX];
	RID pipelines[SHADER_MAX];
	RID sampler;
};
SharedShaders *shared = nullptr; // Not created until needed, as RIDs can't be used before Godot has loaded
std::atomic<bool> timestamps_enabled{ false };

RID compile_shader(RenderingDevice *p_rd, const String &p_code, const String &p_name) {
	Ref<RDShaderSource> source;
	source.instantiate();
	source->set_language(RenderingDevice::SHADER_LANGUAGE_GLSL);
	source->set_stage_source(RenderingDevice::SHADER_STAGE_COMPUTE, "#version 450\n" + p_code);
	const Ref<RDShaderSPIRV> spirv = p_rd->shader_compile_spirv_from_source(source);
	const String error = spirv.is_valid() ? spirv->get_stage_compile_error(RenderingDevice::SHADER_STAGE_COMPUTE) : String("No result");
	if (!error.is_empty()) {
		UtilityFunctions::push_error("Terrain3D: Can't compile ", p_name, ": ", error);
		return RID();
	}
	return p_rd->shader_create_from_spirv(spirv, p_name);
}

} // namespace

void Terrain3DClusterGpu::acquire_shaders(RenderingDevice *p_rd) {
	if (!shared) {
		shared = new SharedShaders();
		const String codes[SHADER_MAX] = {
			String(COMMON_CODE) + SELECT_CODE,
			String(COMMON_CODE) + RETEST_CODE,
			String("#define MODE_CHECK\n") + FIT_CODE,
			FIT_CODE,
			FINISH_CODE,
			DEPTH_CODE,
			String("#define MODE_FIRST\n") + DEPTH_CODE,
			String("#define MODE_MULTISAMPLED\n") + DEPTH_CODE,
		};
		const char *names[SHADER_MAX] = { "Select", "Retest", "FitCheck", "FitPick", "Finish", "Depth", "DepthFirst", "DepthMultisampled" };
		for (int i = 0; i < SHADER_MAX; i++) {
			shared->shaders[i] = compile_shader(p_rd, codes[i], String("Terrain3DCluster") + names[i]);
			if (shared->shaders[i].is_valid()) {
				shared->pipelines[i] = p_rd->compute_pipeline_create(shared->shaders[i]);
			}
		}
		Ref<RDSamplerState> state;
		state.instantiate();
		shared->sampler = p_rd->sampler_create(state);
	}
	shared->users++;
}

void Terrain3DClusterGpu::release_shaders(RenderingDevice *p_rd) {
	if (shared && --shared->users == 0) {
		for (const RID &shader : shared->shaders) {
			if (shader.is_valid()) {
				p_rd->free_rid(shader); // Also frees its pipeline
			}
		}
		p_rd->free_rid(shared->sampler);
		delete shared;
		shared = nullptr;
	}
}

bool Terrain3DClusterGpu::has_all_shaders() {
	for (int i = 0; i < SHADER_MAX; i++) {
		if (!get_pipeline(ShaderId(i)).is_valid()) {
			return false;
		}
	}
	return true;
}

RID Terrain3DClusterGpu::get_shader(const ShaderId p_id) {
	return shared ? shared->shaders[p_id] : RID();
}

RID Terrain3DClusterGpu::get_pipeline(const ShaderId p_id) {
	return shared ? shared->pipelines[p_id] : RID();
}

RID Terrain3DClusterGpu::get_nearest_sampler() {
	return shared ? shared->sampler : RID();
}

RID Terrain3DClusterGpu::create_uniform_set(RenderingDevice *p_rd, const RID &p_shader, const int p_set, const std::vector<RID> &p_buffers) {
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

void Terrain3DClusterGpu::free_rids(const std::vector<RID> &p_rids) {
	RenderingDevice *rd = RS->get_rendering_device();
	for (const RID &rid : p_rids) {
		if (rd && rid.is_valid()) {
			rd->free_rid(rid);
		}
	}
}

void Terrain3DClusterGpu::write_rows(const Transform3D &p_transform, float *r_rows) {
	for (int row = 0; row < 3; row++) {
		for (int column = 0; column < 3; column++) {
			r_rows[row * 4 + column] = float(p_transform.basis.rows[row][column]);
		}
		r_rows[row * 4 + 3] = float(p_transform.origin[row]);
	}
}

void Terrain3DClusterGpu::set_timestamps_enabled(const bool p_enabled) {
	timestamps_enabled = p_enabled;
}

void Terrain3DClusterGpu::add_timestamp(RenderingDevice *p_rd, const char *p_name) {
	if (timestamps_enabled) {
		p_rd->capture_timestamp(p_name);
	}
}
