// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

// This compute shader picks which clusters of each instance to draw, and writes one MultiMesh instance for each
// It writes two lists: clusters the camera sees, and clusters that cast shadows. They are separate so clusters the
// camera can't see may be left out of the first, but still cast shadows
// It runs once for each surface, for every combination of cluster (x) and instance (y)
// The rule must match Terrain3DClusterMesh::_select()

R"(
#version 450

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

struct Cluster {
	uint first_triangle;
	uint triangle_count;
	int group; // Group it is simplified with
	int refined_group; // Finer group it was simplified from, or -1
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

layout(set = 0, binding = 0, std430) restrict readonly buffer Clusters { Cluster clusters[]; };
layout(set = 0, binding = 1, std430) restrict readonly buffer Groups { Group groups[]; };
layout(set = 0, binding = 2, std430) restrict readonly buffer Instances { Instance instances[]; };
layout(set = 0, binding = 3, std430) restrict buffer Counts { uint counts[]; }; // For each surface: clusters, triangles, clusters in shadows, triangles in shadows

layout(set = 1, binding = 0, std430) restrict writeonly buffer Draws { Draw draws[]; };
layout(set = 2, binding = 0, std430) restrict writeonly buffer ShadowDraws { Draw shadow_draws[]; };

layout(push_constant, std430) uniform Params {
	vec3 camera;
	float error_per_distance;
	uint first_cluster;
	uint cluster_count;
	uint first_instance;
	uint surface;
	uint max_draws; // If 0, this list isn't needed
	uint max_shadow_draws;
	float error; // Allowed at any distance
	uint debug_colors; // Terrain3DClusterMesh::DebugColors
	float range_end; // Furthest distance to draw at, or 0 for no limit
	float shadow_range_begin;
	float shadow_range_end;
	uint pad0;
} params;

// All clusters in a group must get the same answer, or cracks would open. So precise stops the compiler from
// calculating this differently in different places
bool is_good_enough(const int p_group, const vec3 p_camera, const float p_error, const float p_base_error) {
	const Group group = groups[p_group];
	precise vec3 offset = p_camera - group.sphere.xyz;
	precise float distance_squared = offset.x * offset.x + offset.y * offset.y + offset.z * offset.z;
	precise float edge_distance = max(sqrt(distance_squared) - group.sphere.w, 0.0);
	precise float allowed = edge_distance * p_error + p_base_error;
	return group.error >= 0.0 && group.error <= allowed;
}

void main() {
	if (gl_GlobalInvocationID.x >= params.cluster_count) {
		return;
	}
	const uint instance_id = params.first_instance + gl_GlobalInvocationID.y;
	const uint cluster_id = params.first_cluster + gl_GlobalInvocationID.x;
	const Cluster cluster = clusters[cluster_id];
	const Instance instance = instances[instance_id];

	// Matches how Godot applies the visibility range of an instance
	const float range_distance = distance(params.camera, instance.center.xyz);
	const bool is_visible = params.max_draws > 0 && (params.range_end <= 0.0 || range_distance <= params.range_end);
	const bool casts_shadow = params.max_shadow_draws > 0 && range_distance >= params.shadow_range_begin && (params.shadow_range_end <= 0.0 || range_distance <= params.shadow_range_end);
	if (!is_visible && !casts_shadow) {
		return;
	}

	const vec4 world_camera = vec4(params.camera, 1.0);
	precise vec3 camera = vec3(dot(instance.inverse[0], world_camera), dot(instance.inverse[1], world_camera), dot(instance.inverse[2], world_camera));
	precise float error = params.error_per_distance * instance.center.w;
	precise float base_error = params.error * instance.base_error_scale;
	if (is_good_enough(cluster.group, camera, error, base_error)) {
		return; // The simplified version will be drawn instead
	}
	if (cluster.refined_group >= 0 && !is_good_enough(cluster.refined_group, camera, error, base_error)) {
		return; // The finer version will be drawn instead
	}

	float debug_color = float(cluster_id);
	if (params.debug_colors == 2) {
		debug_color = float(cluster.group);
	} else if (params.debug_colors == 3) {
		debug_color = groups[cluster.group].level;
	}
	Draw draw;
	draw.transform = instance.transform;
	draw.color = instance.color;
	draw.custom = vec4(float(cluster.first_triangle), float(cluster.triangle_count), float(instance_id), debug_color);

	// If there is no space left, the CPU will see it in the counts, and warn about it
	const uint count_index = params.surface * 4;
	if (is_visible) {
		atomicAdd(counts[count_index + 1], cluster.triangle_count);
		const uint index = atomicAdd(counts[count_index], 1);
		if (index < params.max_draws) {
			draws[index] = draw;
		}
	}
	if (casts_shadow) {
		atomicAdd(counts[count_index + 3], cluster.triangle_count);
		const uint index = atomicAdd(counts[count_index + 2], 1);
		if (index < params.max_shadow_draws) {
			shadow_draws[index] = draw;
		}
	}
}
)"
