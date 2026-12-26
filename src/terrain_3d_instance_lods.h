// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#ifndef TERRAIN3D_INSTANCE_LODS_H
#define TERRAIN3D_INSTANCE_LODS_H

#include "constants.h"

/* Runs the compute shader that picks a LOD for every instance, see instance_lods.glsl. Used by Terrain3DInstancer.
 *
 * All instances of a mesh in a region are in one source MultiMesh, which isn't drawn. Each LOD has a MultiMesh with an
 * indirect draw command, and the shader copies the instances within the LOD's range to it. So the meshes and materials
 * are drawn as they are, and the CPU never needs to know what was picked.
 *
 * Can be called on any thread. Needs a RenderingDevice, so doesn't work in the Compatibility renderer.
 */

namespace Terrain3DInstanceLods {

struct GpuParams { // Matches instance_lods.glsl
	float camera[3];
	float range_begin;
	float mesh_center[3];
	float range_end;
	float frustum[4][4];
	uint32_t instance_count;
	uint32_t surface_count;
	float mesh_radius;
	uint32_t use_frustum;
};
static_assert(sizeof(GpuParams) == 112);

bool is_supported();
void acquire(); // Compiled by the first user, and freed by the last
void release();
// p_multimeshes has the source and drawn MultiMesh for each GpuParams in p_params
void dispatch(const TypedArray<RID> &p_multimeshes, const PackedByteArray &p_params);
void free_multimesh(const RID &p_multimesh); // For indirect ones
// Waits for the GPU, so is slow. Returns the MultiMesh instances that were picked, as 16 floats each
PackedFloat32Array read_drawn(const RID &p_multimesh);

} // namespace Terrain3DInstanceLods

#endif // TERRAIN3D_INSTANCE_LODS_H
