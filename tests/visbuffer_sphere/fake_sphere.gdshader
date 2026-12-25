// Stands in for a visibility buffer resolve pass: a full-screen triangle whose fragments
// recover a surface that was never rasterized. Here the "visibility buffer" is a ray test.
shader_type spatial;
render_mode skip_vertex_transform, cull_disabled;
#include "surface.gdshaderinc"

uniform vec3 sphere_center;
uniform float sphere_radius = 1.0;
uniform bool use_light_vertex = true;

void vertex() {
	// Oversized clip-space corners. w = 1 makes interpolation linear in screen space.
	// Shift by the TAA jitter, which Godot subtracts again when it computes motion vectors.
	vec2 ndc = VERTEX.xy * 1.1 - PROJECTION_MATRIX[2].xy;
	POSITION = vec4(ndc, 1.0, 1.0);
	// Keep VERTEX on each pixel's view ray, as Godot derives the view direction from it.
	vec4 v = INV_PROJECTION_MATRIX * vec4(ndc, 0.5, 1.0);
	v.xyz /= v.w;
	VERTEX = v.xyz / -v.z;
}

void fragment() {
	vec3 dir = normalize(VERTEX);
	vec3 center = (VIEW_MATRIX * vec4(sphere_center, 1.0)).xyz;
	float b = dot(dir, center);
	float disc = b * b - dot(center, center) + sphere_radius * sphere_radius;
	if (disc < 0.0) {
		discard;
	}
	vec3 pos = dir * (b - sqrt(disc));
	vec3 n = (pos - center) / sphere_radius;

	vec4 clip = PROJECTION_MATRIX * vec4(pos, 1.0);
	DEPTH = clip.z / clip.w;
	if (use_light_vertex) {
		LIGHT_VERTEX = pos;
	}
	NORMAL = n;
	ALBEDO = surface_albedo(normalize((INV_VIEW_MATRIX * vec4(n, 0.0)).xyz));
	ROUGHNESS = SURFACE_ROUGHNESS;
}
