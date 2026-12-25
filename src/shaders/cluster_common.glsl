// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

// Shared by the compute shaders that pick clusters: cluster_select.glsl and cluster_retest.glsl
// Structs match the ones in terrain_3d_cluster_renderer.cpp

R"(
layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

struct Cluster {
	uint first_triangle;
	uint triangle_count;
	int group; // Group it is simplified with
	int refined_group; // Finer group it was simplified from, or -1
	vec4 sphere; // Center, radius
};

struct Group {
	vec4 sphere; // Center, radius
	float error; // Of the simplified version, or -1 if there is none
	float level; // Level of detail from 0 to 1
	float pad0;
	float pad1;
};

struct Instance {
	vec4 transform[3]; // Rows
	vec4 inverse[3];
	vec4 center; // Of the area that is hidden together when too far from the camera, error scale
	vec4 color;
	float base_error_scale;
	float pad0;
	float pad1;
	float pad2;
};

struct Draw { // One instance in a MultiMesh with colors and custom data
	vec4 transform[3];
	vec4 color;
	vec4 custom; // First triangle, triangle count, instance, debug color
};

const uint STEPS = 8; // How much detail can be left out if there isn't enough space. Also in cluster_fit.glsl

struct Counts { // Of one surface
	uint clusters; // The camera sees
	uint triangles;
	uint shadow_clusters;
	uint shadow_triangles;
	uint late_clusters; // Added by cluster_retest.glsl
	uint late_triangles;
	uint rejected; // Hidden last frame, so must be tested again
	uint wanted; // Clusters that are needed for full detail, if there wasn't enough space
	uint shadow_wanted;
	uint step; // Index in STEP_SCALES
	uint shadow_step;
	uint pad0;
	uint histogram[STEPS]; // Clusters needed at each step
	uint shadow_histogram[STEPS];
};

const uint CULL_FRUSTUM = 1;
const uint CULL_OCCLUSION = 2;
const uint CULL_ORTHOGONAL = 4; // The depth is from a camera without perspective

layout(set = 0, binding = 0, std430) restrict readonly buffer Clusters { Cluster clusters[]; };
layout(set = 0, binding = 1, std430) restrict readonly buffer Groups { Group groups[]; };
layout(set = 0, binding = 2, std430) restrict readonly buffer Instances { Instance instances[]; };
layout(set = 0, binding = 3, std430) restrict buffer CountsBuffer { Counts counts[]; };
layout(set = 0, binding = 4, std430) restrict readonly buffer Culling {
	vec4 planes[5]; // Of the camera, facing inwards. Left, right, bottom, top, far
	// The rest is for the camera that rendered the depth
	vec4 view[3]; // Rows
	vec4 projection; // Columns 0 and 1: x scale, y scale. Column 2: x, y
	vec4 projection_offset; // Column 3: x, y. Depth: column 2, column 3
	vec2 depth_size; // In pixels
	float near;
	float margin; // For rounding errors
	uint flags;
	uint depth_levels;
	uint light_count;
	uint pad0;
	uvec4 depth_offsets[4]; // Where each level starts
	vec4 lights[32]; // Local. Lowest and highest corner of what each reaches. For params.shadow_error in cluster_select.glsl
} culling;
layout(set = 0, binding = 5, std430) restrict readonly buffer DepthPyramid { float depth_pyramid[]; }; // From cluster_depth.glsl

// Spheres become ellipsoids when an instance is stretched. This gives their exact distance to a plane, which also
// works if it is sheared or mirrored
bool is_in_frustum(const vec4 p_sphere, const Instance p_instance) {
	for (int i = 0; i < 5; i++) {
		const vec4 plane = culling.planes[i];
		const vec4 local = plane.x * p_instance.transform[0] + plane.y * p_instance.transform[1] + plane.z * p_instance.transform[2];
		if (dot(local.xyz, p_sphere.xyz) + local.w + plane.w < -p_sphere.w * length(local.xyz) - culling.margin) {
			return false;
		}
	}
	return true;
}

// Compares the closest point of a box around the ellipsoid with the furthest depth in the area it covers on screen.
// Depth is reversed, so closer is larger. If in doubt, it isn't hidden
bool is_occluded(const vec4 p_sphere, const Instance p_instance) {
	vec3 center, extents;
	for (int i = 0; i < 3; i++) {
		const vec4 row = culling.view[i];
		const vec4 local = row.x * p_instance.transform[0] + row.y * p_instance.transform[1] + row.z * p_instance.transform[2];
		center[i] = dot(local.xyz, p_sphere.xyz) + local.w + row.w;
		extents[i] = p_sphere.w * length(local.xyz) + culling.margin;
	}
	const float closest = -center.z - extents.z;
	const float furthest = -center.z + extents.z;
	if (!(closest > culling.near)) {
		return false; // Also if not a number
	}
	vec2 low = center.xy - extents.xy;
	vec2 high = center.xy + extents.xy;
	float depth = culling.projection_offset.z * -closest + culling.projection_offset.w;
	if ((culling.flags & CULL_ORTHOGONAL) != 0) {
		low = culling.projection.xy * low + culling.projection_offset.xy;
		high = culling.projection.xy * high + culling.projection_offset.xy;
	} else {
		low /= mix(vec2(furthest), vec2(closest), lessThan(low, vec2(0.0)));
		high /= mix(vec2(furthest), vec2(closest), greaterThan(high, vec2(0.0)));
		low = culling.projection.xy * low - culling.projection.zw;
		high = culling.projection.xy * high - culling.projection.zw;
		depth /= closest;
	}
	// The scale of y is negative, as rows start at the top. One more pixel on all sides, for how triangles are rounded
	const vec2 pixel_low = (min(low, high) * 0.5 + 0.5) * culling.depth_size - 1.0;
	const vec2 pixel_high = (max(low, high) * 0.5 + 0.5) * culling.depth_size + 1.0;
	if (any(lessThan(pixel_high, vec2(0.0))) || any(greaterThanEqual(pixel_low, culling.depth_size))) {
		return false; // Off screen, so nothing is known
	}
	const ivec2 last = ivec2(culling.depth_size) - 1;
	const ivec2 from = ivec2(clamp(pixel_low, vec2(0.0), vec2(last)));
	const ivec2 to = ivec2(clamp(pixel_high, vec2(0.0), vec2(last)));

	// Level 0 has half the size of the screen. Use the first level where at most 4x4 values cover the area
	const int size = max(to.x - from.x, to.y - from.y);
	int level = 0;
	while ((size >> (level + 1)) > 2 && level < int(culling.depth_levels) - 1) {
		level++;
	}
	const int shift = level + 1;
	const int width = (int(culling.depth_size.x) + (1 << shift) - 1) >> shift;
	const int offset = int(culling.depth_offsets[level / 4][level % 4]);
	float furthest_depth = 1.0;
	for (int y = from.y >> shift; y <= to.y >> shift; y++) {
		for (int x = from.x >> shift; x <= to.x >> shift; x++) {
			furthest_depth = min(furthest_depth, depth_pyramid[offset + y * width + x]);
		}
	}
	return depth < furthest_depth * 0.99999;
}

Draw make_draw(const uint p_instance, const uint p_cluster, const uint p_debug_colors) {
	const Cluster cluster = clusters[p_cluster];
	const Instance instance = instances[p_instance];
	float debug_color = float(p_cluster);
	if (p_debug_colors == 2) {
		debug_color = float(cluster.group);
	} else if (p_debug_colors == 3) {
		debug_color = groups[cluster.group].level;
	}
	Draw draw;
	draw.transform = instance.transform;
	draw.color = instance.color;
	draw.custom = vec4(float(cluster.first_triangle), float(cluster.triangle_count), float(p_instance), debug_color);
	return draw;
}
)"
