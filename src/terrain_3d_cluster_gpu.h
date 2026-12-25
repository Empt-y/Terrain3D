// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#ifndef TERRAIN3D_CLUSTER_GPU_H
#define TERRAIN3D_CLUSTER_GPU_H

#include <vector>

#include "constants.h"

// Compute shaders and helpers shared by Terrain3DClusterRenderer and Terrain3DClusterCuller. Functions that use the
// RenderingDevice may only be called on the render thread

namespace Terrain3DClusterGpu {

enum ShaderId {
	SHADER_SELECT,
	SHADER_RETEST,
	SHADER_FIT_CHECK,
	SHADER_FIT_PICK,
	SHADER_FINISH,
	SHADER_DEPTH, // The next level of the pyramid
	SHADER_DEPTH_FIRST, // From the depth buffer
	SHADER_DEPTH_MULTISAMPLED,
	SHADER_MAX,
};

// Compiled by the first user, and freed by the last
void acquire_shaders(RenderingDevice *p_rd);
void release_shaders(RenderingDevice *p_rd);
bool has_all_shaders();
RID get_shader(const ShaderId p_id);
RID get_pipeline(const ShaderId p_id); // Null if it failed to compile
RID get_nearest_sampler();

RID create_uniform_set(RenderingDevice *p_rd, const RID &p_shader, const int p_set, const std::vector<RID> &p_buffers); // Of storage buffers
void free_rids(const std::vector<RID> &p_rids);
void write_rows(const Transform3D &p_transform, float *r_rows);
// Marks a point in time for RenderingDevice::get_captured_timestamp_name(), if enabled
void set_timestamps_enabled(const bool p_enabled);
void add_timestamp(RenderingDevice *p_rd, const char *p_name);

template <typename T>
PackedByteArray to_bytes(const T *p_data, const size_t p_count) {
	PackedByteArray bytes;
	bytes.resize(p_count * sizeof(T));
	if (p_count > 0) {
		memcpy(bytes.ptrw(), p_data, bytes.size());
	}
	return bytes;
}

} // namespace Terrain3DClusterGpu

#endif // TERRAIN3D_CLUSTER_GPU_H
