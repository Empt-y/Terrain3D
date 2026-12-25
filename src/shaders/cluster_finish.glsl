// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

// This compute shader runs after cluster_select.glsl, and tells the GPU how many clusters to draw

R"(
#version 450

layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;

layout(set = 0, binding = 0, std430) restrict readonly buffer Counts { uint counts[]; };
layout(set = 0, binding = 1, std430) restrict buffer Command { uint command[]; }; // Vertex count, instance count, ...

layout(push_constant, std430) uniform Params {
	uint count_index;
	uint max_draws;
	uint pad0;
	uint pad1;
} params;

void main() {
	command[1] = min(counts[params.count_index], params.max_draws);
}
)"
