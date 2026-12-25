shader_type spatial;
#include "surface.gdshaderinc"

void fragment() {
	vec3 n = normalize(NORMAL);
	ALBEDO = surface_albedo(normalize((INV_VIEW_MATRIX * vec4(n, 0.0)).xyz));
	ROUGHNESS = SURFACE_ROUGHNESS;
}
