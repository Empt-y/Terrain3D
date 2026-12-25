// Shared by both spheres, so any difference comes from how they are drawn.
vec3 surface_albedo(vec3 n) {
	vec2 uv = vec2(atan(n.z, n.x) / TAU, acos(clamp(n.y, -1.0, 1.0)) / PI);
	vec2 c = floor(uv * vec2(16.0, 8.0));
	return mix(vec3(0.75, 0.3, 0.15), vec3(0.8, 0.75, 0.65), mod(c.x + c.y, 2.0));
}
const float SURFACE_ROUGHNESS = 0.35;
