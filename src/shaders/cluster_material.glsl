// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

// This spatial shader draws the clusters picked by cluster_select.glsl. Each MultiMesh instance is one cluster,
// and the mesh is only a list of empty vertices. The real ones are read from textures

R"(
shader_type spatial;
render_mode diffuse_burley, specular_schlick_ggx; // Like StandardMaterial3D

uniform vec4 albedo : source_color = vec4(1.0);
uniform float roughness : hint_range(0.0, 1.0) = 0.9;
uniform int debug_colors = 0; // Terrain3DClusterMesh.DebugColors

group_uniforms private;
uniform highp sampler2D _cluster_indices : filter_nearest, repeat_disable;
uniform highp sampler2D _cluster_vertices : filter_nearest, repeat_disable; // Position, normal
uniform highp sampler2D _cluster_attributes : filter_nearest, repeat_disable; // UV, color rg, color ba

const int TEXTURE_BITS = 12; // Terrain3DClusterRenderer::TEXTURE_WIDTH is 1 << this

ivec2 to_texel(int index) {
	return ivec2(index & ((1 << TEXTURE_BITS) - 1), index >> TEXTURE_BITS);
}

// Splits a whole number into two values from 0 to 1
vec2 unpack(float value, float steps) {
	float high = floor(value / steps);
	return vec2(value - high * steps, high) / (steps - 1.0);
}

vec3 unpack_normal(float value) {
	vec2 octahedron = unpack(value, 4096.0) * 2.0 - 1.0;
	vec3 normal = vec3(octahedron, 1.0 - abs(octahedron.x) - abs(octahedron.y));
	float fold = max(-normal.z, 0.0);
	normal.x += normal.x >= 0.0 ? -fold : fold;
	normal.y += normal.y >= 0.0 ? -fold : fold;
	return normalize(normal);
}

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
	int triangle = VERTEX_ID / 3;
	int corner = VERTEX_ID % 3;
	if (triangle >= int(INSTANCE_CUSTOM.y)) {
		// Small clusters don't use all triangles. This makes one without a size, so nothing is drawn
		triangle = 0;
		corner = 0;
	}
	int index = (int(INSTANCE_CUSTOM.x) + triangle) * 3 + corner;
	ivec2 texel = to_texel(int(texelFetch(_cluster_indices, to_texel(index), 0).r));
	vec4 vertex = texelFetch(_cluster_vertices, texel, 0);
	vec4 attributes = texelFetch(_cluster_attributes, texel, 0);
	VERTEX = vertex.xyz;
	NORMAL = unpack_normal(vertex.w);
	UV = attributes.xy;
	if (debug_colors == 0) {
		COLOR = vec4(unpack(attributes.z, 256.0), unpack(attributes.w, 256.0));
	} else {
		COLOR = vec4(get_debug_color(INSTANCE_CUSTOM.w), 1.0);
	}
}

void fragment() {
	ALBEDO = albedo.rgb * COLOR.rgb;
	ROUGHNESS = roughness;
}
)"
