// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

// This compute shader handles lists without enough space for the clusters that are needed. Leaving some out would show
// holes, so all are picked again with less detail, until the CPU has made more space
// - MODE_CHECK runs after cluster_select.glsl, and makes the next dispatches of it do nothing if there was enough space
// - MODE_PICK runs after they have counted how many clusters each step needs, and picks the first that fits

R"(
layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;

const uint STEPS = 8;
const uint COUNTS = 28; // Members of Counts in cluster_common.glsl, before the histograms: 12
const uint CLUSTERS = 0, TRIANGLES = 1, SHADOW_CLUSTERS = 2, SHADOW_TRIANGLES = 3, LATE_CLUSTERS = 4, LATE_TRIANGLES = 5;
const uint REJECTED = 6, WANTED = 7, SHADOW_WANTED = 8, STEP = 9, SHADOW_STEP = 10, HISTOGRAM = 12, SHADOW_HISTOGRAM = 20;

layout(set = 0, binding = 0, std430) restrict buffer Counts { uint counts[]; };
#ifdef MODE_CHECK
layout(set = 0, binding = 1, std430) restrict writeonly buffer Commands { uint commands[]; };
#endif

layout(push_constant, std430) uniform Params {
	uint surface;
	uint max_draws;
	uint max_shadow_draws;
	uint is_late; // Fits the late list instead of the visible list
	uint groups; // Workgroups for the clusters of the surface
	uint instance_count;
	uint max_groups;
	uint first_command;
} params;

uint pick_step(const uint p_histogram, const uint p_max) {
	uint i = 0;
	while (i < STEPS - 1 && counts[p_histogram + i] > p_max) {
		i++;
	}
	return i;
}

void main() {
	const uint base = params.surface * COUNTS;
#ifdef MODE_CHECK
	const uint wanted = params.is_late != 0 ? counts[base + LATE_CLUSTERS] : counts[base + CLUSTERS] + counts[base + REJECTED];
	const bool is_full = wanted > params.max_draws || counts[base + SHADOW_CLUSTERS] > params.max_shadow_draws;
	for (uint first = 0, i = params.first_command; first < params.instance_count; first += params.max_groups, i += 3) {
		commands[i] = is_full ? params.groups : 0;
		commands[i + 1] = is_full ? min(params.instance_count - first, params.max_groups) : 0;
		commands[i + 2] = is_full ? 1 : 0;
	}
	if (!is_full) {
		return;
	}
	counts[base + WANTED] = max(wanted, counts[base + WANTED]);
	if (params.is_late != 0) {
		counts[base + LATE_CLUSTERS] = 0;
		counts[base + LATE_TRIANGLES] = 0;
	} else {
		counts[base + SHADOW_WANTED] = counts[base + SHADOW_CLUSTERS];
		for (uint i = CLUSTERS; i <= REJECTED; i++) {
			counts[base + i] = 0;
		}
	}
	for (uint i = HISTOGRAM; i < COUNTS; i++) {
		counts[base + i] = 0;
	}
#else
	// If nothing was counted this stays at the first step
	counts[base + STEP] = max(counts[base + STEP], pick_step(base + HISTOGRAM, params.max_draws));
	if (params.is_late == 0) {
		counts[base + SHADOW_STEP] = pick_step(base + SHADOW_HISTOGRAM, params.max_shadow_draws);
	}
#endif
}
)"
