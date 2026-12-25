// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

// This compute shader runs after clusters were picked, and tells the GPU how many to draw

R"(
layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;

layout(set = 0, binding = 0, std430) restrict readonly buffer Counts { uint counts[]; };
layout(set = 0, binding = 1, std430) restrict buffer Command { uint command[]; }; // Vertex count, instance count, ...

layout(push_constant, std430) uniform Params {
	uint count_index;
	uint max_draws;
	uint is_dispatch; // Command is for cluster_retest.glsl instead
	uint command_index;
} params;

void main() {
	const uint count = min(counts[params.count_index], params.max_draws);
	if (params.is_dispatch != 0) {
		command[params.command_index] = (count + 63) / 64;
		command[params.command_index + 1] = 1;
		command[params.command_index + 2] = 1;
	} else {
		command[1] = count;
	}
}
)"
