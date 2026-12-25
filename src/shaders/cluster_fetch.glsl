// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

// Shared by all spatial shaders that draw the clusters picked by cluster_select.glsl. Each MultiMesh instance is one
// cluster, and the mesh is only a list of empty vertices. The real ones are read from textures

R"(
group_uniforms private;
uniform highp sampler2D _cluster_indices : filter_nearest, repeat_disable;
uniform highp sampler2D _cluster_vertices : filter_nearest, repeat_disable; // Position, normal
uniform highp sampler2D _cluster_attributes : filter_nearest, repeat_disable; // UV, color rg, color ba
uniform highp sampler2D _cluster_extras : filter_nearest, repeat_disable; // UV2, tangent
group_uniforms;

const int CLUSTER_TEXTURE_BITS = 12; // Terrain3DClusterRenderer::TEXTURE_WIDTH is 1 << this

ivec2 cluster_to_texel(int index) {
	return ivec2(index & ((1 << CLUSTER_TEXTURE_BITS) - 1), index >> CLUSTER_TEXTURE_BITS);
}

// Where to read a vertex, from VERTEX_ID and INSTANCE_CUSTOM
ivec2 get_cluster_texel(int vertex_id, vec4 custom) {
	int triangle = vertex_id / 3;
	int corner = vertex_id % 3;
	if (triangle >= int(custom.y)) {
		// Small clusters don't use all triangles. This makes one without a size, so nothing is drawn
		triangle = 0;
		corner = 0;
	}
	int index = (int(custom.x) + triangle) * 3 + corner;
	return cluster_to_texel(int(texelFetch(_cluster_indices, cluster_to_texel(index), 0).r));
}

// Splits a whole number into two values from 0 to 1
vec2 unpack_cluster_pair(float value, float steps) {
	float high = floor(value / steps);
	return vec2(value - high * steps, high) / (steps - 1.0);
}

vec3 unpack_cluster_normal(float value) {
	vec2 octahedron = unpack_cluster_pair(value, 4096.0) * 2.0 - 1.0;
	vec3 normal = vec3(octahedron, 1.0 - abs(octahedron.x) - abs(octahedron.y));
	float fold = max(-normal.z, 0.0);
	normal.x += normal.x >= 0.0 ? -fold : fold;
	normal.y += normal.y >= 0.0 ? -fold : fold;
	return normalize(normal);
}

vec4 unpack_cluster_color(vec2 value) {
	return vec4(unpack_cluster_pair(value.x, 256.0), unpack_cluster_pair(value.y, 256.0));
}

// The sign of the value is the direction of the binormal
vec4 unpack_cluster_tangent(float value) {
	return vec4(unpack_cluster_normal(abs(value) - 1.0), sign(value));
}
)"
