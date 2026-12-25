// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

// This compute shader makes a pyramid of the depth buffer. Each value is the furthest depth of 2x2 pixels, or of 2x2
// values of the level before. Sizes are rounded up, so the last row and column cover the rest of the screen
// Depth is reversed, so further is smaller

R"(
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0, std430) restrict buffer DepthPyramid { float depth_pyramid[]; };
#ifdef MODE_MULTISAMPLED
layout(set = 1, binding = 0) uniform sampler2DMS source_depth;
#elif defined(MODE_FIRST)
layout(set = 1, binding = 0) uniform sampler2D source_depth;
#endif

layout(push_constant, std430) uniform Params {
	ivec2 source_size;
	int source_offset;
	int offset;
	int samples;
	int pad0;
	int pad1;
	int pad2;
} params;

float get_depth(const ivec2 p_position) {
#ifdef MODE_MULTISAMPLED
	// Godot resolves depth to the average of all samples, which can hide something behind the edge of an object
	float depth = 1.0;
	for (int i = 0; i < params.samples; i++) {
		depth = min(depth, texelFetch(source_depth, p_position, i).r);
	}
	return depth;
#elif defined(MODE_FIRST)
	return texelFetch(source_depth, p_position, 0).r;
#else
	return depth_pyramid[params.source_offset + p_position.y * params.source_size.x + p_position.x];
#endif
}

void main() {
	const ivec2 size = (params.source_size + 1) / 2;
	const ivec2 position = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(position, size))) {
		return;
	}
	const ivec2 from = position * 2;
	const ivec2 to = min(from + 1, params.source_size - 1);
	const float top = min(get_depth(from), get_depth(ivec2(to.x, from.y)));
	const float bottom = min(get_depth(ivec2(from.x, to.y)), get_depth(to));
	depth_pyramid[params.offset + position.y * size.x + position.x] = min(top, bottom);
}
)"
