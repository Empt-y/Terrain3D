// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

// This compute shader picks which clusters of each instance to draw, and writes one MultiMesh instance for each
// It writes two lists: clusters the camera sees, and clusters that cast shadows. Culling only affects the first, as
// things the camera can't see still cast shadows
// Clusters that were hidden last frame go to a third list, which cluster_retest.glsl tests again
// It runs once for each surface, for every combination of cluster (x) and instance (y)
// The rule must match Terrain3DClusterMesh::_select()
// The code in cluster_common.glsl goes before this

R"(
layout(set = 1, binding = 0, std430) restrict writeonly buffer Draws { Draw draws[]; };
layout(set = 1, binding = 1, std430) restrict writeonly buffer Rejected { uvec2 rejected[]; }; // Instance, cluster
layout(set = 2, binding = 0, std430) restrict writeonly buffer ShadowDraws { Draw shadow_draws[]; };

const uint MODE_COUNT = 1; // Only count the clusters needed at each step
const uint MODE_LATE = 2; // Fill the late list with all the camera sees. Clusters hidden by the depth are left out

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
	uint mode;
	float shadow_error; // Instead of error, for shadows. Except near culling.lights, which may show more detail
	float mesh_radius; // Around the origin
	float pad0;
	float pad1;
} params;

// The last allows any error, which leaves the fewest clusters possible
const float STEP_SCALES[STEPS] = { 1.0, 1.5, 2.0, 3.0, 5.0, 10.0, 50.0, 1.0 };

// All clusters in a group must get the same answer, or cracks would open. So precise stops the compiler from
// calculating this differently in different places
bool is_good_enough(const int p_group, const vec3 p_camera, const float p_error, const float p_base_error, const uint p_step) {
	const Group group = groups[p_group];
	precise vec3 offset = p_camera - group.sphere.xyz;
	precise float distance_squared = offset.x * offset.x + offset.y * offset.y + offset.z * offset.z;
	precise float edge_distance = max(sqrt(distance_squared) - group.sphere.w, 0.0);
	precise float allowed = (edge_distance * p_error + p_base_error) * STEP_SCALES[p_step];
	return group.error >= 0.0 && (group.error <= allowed || p_step == STEPS - 1);
}

bool is_picked(const Cluster p_cluster, const vec3 p_camera, const float p_error, const float p_base_error, const uint p_step) {
	if (is_good_enough(p_cluster.group, p_camera, p_error, p_base_error, p_step)) {
		return false; // The simplified version will be drawn instead
	}
	// Otherwise the finer version will be drawn instead
	return p_cluster.refined_group < 0 || is_good_enough(p_cluster.refined_group, p_camera, p_error, p_base_error, p_step);
}

void main() {
	if (gl_GlobalInvocationID.x >= params.cluster_count) {
		return;
	}
	const uint instance_id = params.first_instance + gl_GlobalInvocationID.y;
	const uint cluster_id = params.first_cluster + gl_GlobalInvocationID.x;
	const Instance instance = instances[instance_id];

	// Matches how Godot applies the visibility range of an instance
	const float range_distance = distance(params.camera, instance.center.xyz);
	bool is_visible = params.max_draws > 0 && (params.range_end <= 0.0 || range_distance <= params.range_end);
	const bool casts_shadow = params.max_shadow_draws > 0 && range_distance >= params.shadow_range_begin && (params.shadow_range_end <= 0.0 || range_distance <= params.shadow_range_end);
	const bool use_frustum = (culling.flags & CULL_FRUSTUM) != 0;
	if (!is_visible && !casts_shadow) {
		return;
	}

	const Cluster cluster = clusters[cluster_id];
	const vec4 world_camera = vec4(params.camera, 1.0);
	precise vec3 camera = vec3(dot(instance.inverse[0], world_camera), dot(instance.inverse[1], world_camera), dot(instance.inverse[2], world_camera));
	precise float error = params.error_per_distance * instance.center.w;
	precise float base_error = params.error * instance.base_error_scale;
	const vec3 origin = vec3(instance.transform[0].w, instance.transform[1].w, instance.transform[2].w);
	const float reach = params.mesh_radius / instance.base_error_scale; // Divided by one over the scale
	bool is_near_light = false;
	for (uint i = 0; i < culling.light_count; i++) {
		is_near_light = is_near_light || (all(greaterThanEqual(origin + reach, culling.lights[i * 2].xyz)) && all(lessThanEqual(origin - reach, culling.lights[i * 2 + 1].xyz)));
	}
	precise float shadow_base_error = (is_near_light ? params.error : params.shadow_error) * instance.base_error_scale;

	if ((params.mode & MODE_COUNT) != 0) {
		is_visible = is_visible && (!use_frustum || is_in_frustum(cluster.sphere, instance));
		for (uint i = 0; i < STEPS && (is_visible || casts_shadow); i++) {
			if (is_visible && is_picked(cluster, camera, error, base_error, i)) {
				atomicAdd(counts[params.surface].histogram[i], 1);
			}
			if (casts_shadow && is_picked(cluster, camera, error, shadow_base_error, i)) {
				atomicAdd(counts[params.surface].shadow_histogram[i], 1);
			}
		}
		return;
	}

	// If there was no space left, the CPU will see it in the counts and make more. Until then there is less detail
	is_visible = is_visible && is_picked(cluster, camera, error, base_error, counts[params.surface].step);
	if (is_visible && (!use_frustum || is_in_frustum(cluster.sphere, instance))) {
		const bool is_hidden = (culling.flags & CULL_OCCLUSION) != 0 && is_occluded(cluster.sphere, instance);
		if ((params.mode & MODE_LATE) != 0) {
			if (!is_hidden) {
				atomicAdd(counts[params.surface].late_triangles, cluster.triangle_count);
				const uint index = atomicAdd(counts[params.surface].late_clusters, 1);
				if (index < params.max_draws) {
					draws[index] = make_draw(instance_id, cluster_id, params.debug_colors);
				}
			}
		} else if (is_hidden) {
			const uint index = atomicAdd(counts[params.surface].rejected, 1);
			if (index < params.max_draws) {
				rejected[index] = uvec2(instance_id, cluster_id);
			}
		} else {
			atomicAdd(counts[params.surface].triangles, cluster.triangle_count);
			const uint index = atomicAdd(counts[params.surface].clusters, 1);
			if (index < params.max_draws) {
				draws[index] = make_draw(instance_id, cluster_id, params.debug_colors);
			}
		}
	}
	if (casts_shadow && is_picked(cluster, camera, error, shadow_base_error, counts[params.surface].shadow_step)) {
		atomicAdd(counts[params.surface].shadow_triangles, cluster.triangle_count);
		const uint index = atomicAdd(counts[params.surface].shadow_clusters, 1);
		if (index < params.max_shadow_draws) {
			shadow_draws[index] = make_draw(instance_id, cluster_id, params.debug_colors);
		}
	}
}
)"
