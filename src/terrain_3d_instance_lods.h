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

constexpr int MAX_VIEWERS = 16;

struct GpuViewer { // Matches instance_lods.glsl
	float position[4];
	float planes[2][4][4];
};
static_assert(sizeof(GpuViewer) == 144);

struct GpuParams { // Matches instance_lods.glsl
	float origin[3];
	float range_begin;
	float mesh_center[3];
	float range_end;
	uint32_t instance_count;
	uint32_t surface_count;
	uint32_t capacity;
	uint32_t viewer_mask;
	float mesh_radius;
	uint32_t culling;
	uint32_t padding[2];
};
static_assert(sizeof(GpuParams) == 64);

bool is_supported();
void acquire(); // Compiled by the first user, and freed by the last
void release();
// p_multimeshes has the source and drawn MultiMesh for each GpuParams in p_params. p_viewers has up to MAX_VIEWERS
void dispatch(const TypedArray<RID> &p_multimeshes, const PackedByteArray &p_params, const PackedByteArray &p_viewers);
void free_multimesh(const RID &p_multimesh); // For indirect ones
// Waits for the GPU, so is slow. Returns the MultiMesh instances that were picked, as 16 floats each
PackedFloat32Array read_drawn(const RID &p_multimesh);

// Godot can't pick its automatic mesh LODs for indirect draws, so they are drawn as meshes of their own
struct MeshLevel {
	real_t edge_length = 0.f; // Godot uses the level when this is small enough on screen
	RID mesh; // Free with RS->free_rid()
};
// Returns the automatic LODs of a mesh, from the most to the least detailed, without the full mesh. Reads the mesh back
// from the GPU, so is slow
LocalVector<MeshLevel> create_mesh_levels(const RID &p_mesh, const int p_surface_count);

} // namespace Terrain3DInstanceLods

#endif // TERRAIN3D_INSTANCE_LODS_H
