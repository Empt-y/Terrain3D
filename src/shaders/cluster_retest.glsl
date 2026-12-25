// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

// This compute shader runs in the middle of rendering a frame, when all opaque objects are in the depth buffer. It
// tests the clusters that were hidden last frame again, and adds the ones that aren't hidden anymore to the late list
// The code in cluster_common.glsl goes before this

R"(
layout(set = 1, binding = 0, std430) restrict writeonly buffer Draws { Draw draws[]; };
layout(set = 1, binding = 1, std430) restrict readonly buffer Rejected { uvec2 rejected[]; }; // Instance, cluster

layout(push_constant, std430) uniform Params {
	uint surface;
	uint max_draws;
	uint debug_colors;
	uint pad0;
} params;

void main() {
	if (gl_GlobalInvocationID.x >= min(counts[params.surface].rejected, params.max_draws)) {
		return;
	}
	const uvec2 id = rejected[gl_GlobalInvocationID.x];
	const Cluster cluster = clusters[id.y];
	if (is_occluded(cluster.sphere, instances[id.x])) {
		return;
	}
	atomicAdd(counts[params.surface].late_triangles, cluster.triangle_count);
	// The space for this list is never smaller than for rejected clusters
	draws[atomicAdd(counts[params.surface].late_clusters, 1)] = make_draw(id.x, id.y, params.debug_colors);
}
)"
