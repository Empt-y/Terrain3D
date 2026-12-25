// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

// The plain material of Terrain3DClusterRenderer, which can also show how the clusters were made. The code in
// cluster_fetch.glsl goes before this

R"(
uniform vec4 albedo : source_color = vec4(1.0);
uniform float roughness : hint_range(0.0, 1.0) = 0.9;
uniform int debug_colors = 0; // Terrain3DClusterMesh.DebugColors

// Matches Terrain3DClusterMesh::_get_debug_color()
vec3 get_debug_color(float value) {
	vec3 hsv;
	if (debug_colors == 3) {
		hsv = vec3(0.67 * value, 0.75, 0.95);
	} else {
		int id = int(value);
		hsv = vec3(fract(value * 0.61803398875), 0.45 + 0.15 * float(id % 3), 0.7 + 0.15 * float(id / 3 % 3));
	}
	vec3 rgb = clamp(abs(fract(hsv.x + vec3(1.0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0) - 1.0, 0.0, 1.0);
	rgb = hsv.z * mix(vec3(1.0), rgb, hsv.y);
	return mix(pow((rgb + 0.055) / 1.055, vec3(2.4)), rgb / 12.92, lessThan(rgb, vec3(0.04045)));
}

void vertex() {
	ivec2 texel = get_cluster_texel(VERTEX_ID, INSTANCE_CUSTOM);
	vec4 vertex = texelFetch(_cluster_vertices, texel, 0);
	vec4 attributes = texelFetch(_cluster_attributes, texel, 0);
	VERTEX = vertex.xyz;
	NORMAL = unpack_cluster_normal(vertex.w);
	UV = attributes.xy;
	if (debug_colors == 0) {
		COLOR *= unpack_cluster_color(attributes.zw);
	} else {
		COLOR = vec4(get_debug_color(INSTANCE_CUSTOM.w), 1.0);
	}
}

void fragment() {
	ALBEDO = albedo.rgb * COLOR.rgb;
	ROUGHNESS = roughness;
}
)"
