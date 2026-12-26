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

struct Viewer { // A camera or reflection probe
	vec4 position;
	vec4 planes[2][4]; // To cull what is seen, and what casts shadows. Normals point outward, or are 0 if unused
};
layout(set = 0, binding = 3, std430) restrict readonly buffer Viewers { Viewer viewers[]; };

layout(push_constant, std430) uniform Params { // Matches GpuParams
	vec3 origin; // Of the region. Relative to the same point as the viewers
	float range_begin;
	vec3 mesh_center;
	float range_end; // 0 is no limit
	uint instance_count; // 0 to reset the commands
	uint surface_count;
	uint capacity; // Of drawn
	uint viewer_mask;
	float mesh_radius;
	uint culling; // 0 is off, or 1 + the index in Viewer.planes
	uvec2 padding;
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
	const vec3 center = params.origin + vec3(dot(instance.rows[0], local_center), dot(instance.rows[1], local_center), dot(instance.rows[2], local_center));
	// No axis can stretch the mesh by more than the length of all of them
	const float radius = params.mesh_radius * sqrt(dot(instance.rows[0].xyz, instance.rows[0].xyz) + dot(instance.rows[1].xyz, instance.rows[1].xyz) + dot(instance.rows[2].xyz, instance.rows[2].xyz));
	float dist = 1e30; // To the nearest viewer
	bool is_seen = false;
	for (uint v = 0; (params.viewer_mask >> v) != 0; v++) {
		if ((params.viewer_mask & (1u << v)) == 0) {
			continue;
		}
		dist = min(dist, distance(center, viewers[v].position.xyz));
		bool inside = true;
		for (int i = 0; i < 4 && params.culling != 0; i++) {
			const vec4 plane = viewers[v].planes[params.culling - 1][i];
			inside = inside && dot(plane.xyz, center) - plane.w <= radius;
		}
		is_seen = is_seen || inside;
	}
	if (!is_seen || dist < params.range_begin || (params.range_end > 0.0 && dist >= params.range_end)) {
		return;
	}
	const uint slot = atomicAdd(commands[1], 1);
	if (slot >= params.capacity) { // Shouldn't happen, but would write past the end
		atomicAdd(commands[1], -1);
		return;
	}
	for (uint i = 1; i < params.surface_count; i++) {
		atomicAdd(commands[i * 5 + 1], 1);
	}
	drawn[slot] = instance;
}
)"
