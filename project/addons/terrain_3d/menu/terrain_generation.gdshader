// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.
// Preview for the terrain generation dialog. The terrain is scaled to 1 unit wide
shader_type spatial;

render_mode cull_disabled;

uniform sampler2D noise : filter_linear, repeat_disable;
uniform float height_scale = 0.1; // Relative to the terrain width

float get_height(vec2 uv) {
	return texture(noise, uv).r * height_scale;
}

void vertex() {
	const float OFS = 1. / 256.;
	VERTEX.y = get_height(UV);
	NORMAL = normalize(vec3(
			get_height(UV - vec2(OFS, 0.)) - get_height(UV + vec2(OFS, 0.)),
			2. * OFS,
			get_height(UV - vec2(0., OFS)) - get_height(UV + vec2(0., OFS))));
}

void fragment() {
	ALBEDO = vec3(.8);
	ROUGHNESS = 1.;
}
