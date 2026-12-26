// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

// This compute shader copies the instances that should use one LOD into the MultiMesh that draws it, and their count into
// its indirect draw commands

R"(
#version 450
layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

struct Instance {
	vec4 rows[3];
	vec4 color;
};

layout(set = 0, binding = 0, std430) restrict readonly buffer Source { Instance source[]; };
layout(set = 0, binding = 1, std430) restrict writeonly buffer Drawn { Instance drawn[]; };
layout(set = 0, binding = 2, std430) restrict buffer Commands { uint commands[]; }; // 5 for each surface. The 2nd is the instance count

layout(push_constant, std430) uniform Params { // Matches GpuParams
	vec3 camera; // Everything is relative to the region
	float range_begin;
	vec3 mesh_center;
	float range_end; // 0 is no limit
	vec4 frustum[4]; // Sides only. Normals point outward
	uint instance_count; // 0 to reset the commands
	uint surface_count;
	float mesh_radius;
	uint use_frustum;
} params;

void main() {
	if (params.instance_count == 0) {
		if (gl_GlobalInvocationID.x < params.surface_count) {
			commands[gl_GlobalInvocationID.x * 5 + 1] = 0;
		}
		return;
	}
	const uint id = gl_GlobalInvocationID.x;
	if (id >= params.instance_count) {
		return;
	}
	const Instance instance = source[id];
	const vec4 local_center = vec4(params.mesh_center, 1.0);
	const vec3 center = vec3(dot(instance.rows[0], local_center), dot(instance.rows[1], local_center), dot(instance.rows[2], local_center));
	const float dist = distance(center, params.camera);
	if (dist < params.range_begin || (params.range_end > 0.0 && dist >= params.range_end)) {
		return;
	}
	if (params.use_frustum != 0) {
		// No axis can stretch the mesh by more than the length of all of them
		const float scale = sqrt(dot(instance.rows[0].xyz, instance.rows[0].xyz) + dot(instance.rows[1].xyz, instance.rows[1].xyz) + dot(instance.rows[2].xyz, instance.rows[2].xyz));
		for (int i = 0; i < 4; i++) {
			if (dot(params.frustum[i].xyz, center) - params.frustum[i].w > params.mesh_radius * scale) {
				return;
			}
		}
	}
	const uint slot = atomicAdd(commands[1], 1);
	for (uint i = 1; i < params.surface_count; i++) {
		atomicAdd(commands[i * 5 + 1], 1);
	}
	drawn[slot] = instance;
}
)"
