// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#include "terrain_3d_cluster_material.h"

using Mat = BaseMaterial3D;

namespace {

const char *FETCH_CODE =
#include "shaders/cluster_fetch.glsl"
		;

const char *CULL_MODES[] = { "cull_back", "cull_front", "cull_disabled" };

const BaseMaterial3D *to_base(const Ref<Material> &p_material) {
	return Object::cast_to<BaseMaterial3D>(p_material.ptr());
}

bool uses_uv2(const BaseMaterial3D *p_mat) {
	return (p_mat->get_feature(Mat::FEATURE_AMBIENT_OCCLUSION) && p_mat->get_flag(Mat::FLAG_AO_ON_UV2)) ||
			(p_mat->get_feature(Mat::FEATURE_EMISSION) && p_mat->get_flag(Mat::FLAG_EMISSION_ON_UV2));
}

bool uses_tangents(const BaseMaterial3D *p_mat) {
	// Triplanar materials make their own. Godot adds tangents to all surfaces with normals
	return !p_mat->get_flag(Mat::FLAG_UV1_USE_TRIPLANAR) && !p_mat->get_flag(Mat::FLAG_UV2_USE_TRIPLANAR) &&
			(p_mat->get_feature(Mat::FEATURE_NORMAL_MAPPING) || p_mat->get_feature(Mat::FEATURE_BENT_NORMAL_MAPPING) ||
					p_mat->get_feature(Mat::FEATURE_ANISOTROPY));
}

String get_filter(const BaseMaterial3D *p_mat) {
	const char *filters[] = { "filter_nearest", "filter_linear", "filter_nearest_mipmap", "filter_linear_mipmap",
		"filter_nearest_mipmap_anisotropic", "filter_linear_mipmap_anisotropic" };
	return String(filters[CLAMP(int(p_mat->get_texture_filter()), 0, 5)]) +
			(p_mat->get_flag(Mat::FLAG_USE_TEXTURE_REPEAT) ? ", repeat_enable" : ", repeat_disable");
}

Vector4 get_channel(const BaseMaterial3D::TextureChannel p_channel) {
	switch (p_channel) {
		case Mat::TEXTURE_CHANNEL_RED:
			return Vector4(1.f, 0.f, 0.f, 0.f);
		case Mat::TEXTURE_CHANNEL_GREEN:
			return Vector4(0.f, 1.f, 0.f, 0.f);
		case Mat::TEXTURE_CHANNEL_BLUE:
			return Vector4(0.f, 0.f, 1.f, 0.f);
		case Mat::TEXTURE_CHANNEL_ALPHA:
			return Vector4(0.f, 0.f, 0.f, 1.f);
		default:
			return Vector4(0.333333f, 0.333333f, 0.333333f, 0.f);
	}
}

// Reads a texture as mapped on this UV set
String sample(const BaseMaterial3D *p_mat, const String &p_texture, const bool p_uv2 = false) {
	const String uv = p_uv2 ? "uv2" : "uv1";
	if (p_mat->get_flag(p_uv2 ? Mat::FLAG_UV2_USE_TRIPLANAR : Mat::FLAG_UV1_USE_TRIPLANAR)) {
		return "triplanar_texture(" + p_texture + ", " + uv + "_power_normal, " + uv + "_triplanar_pos)";
	}
	return "texture(" + p_texture + (p_uv2 ? ", UV2)" : ", UV)");
}

String get_vertex_code(const BaseMaterial3D *p_mat) {
	const bool triplanar1 = p_mat->get_flag(Mat::FLAG_UV1_USE_TRIPLANAR);
	const bool triplanar2 = p_mat->get_flag(Mat::FLAG_UV2_USE_TRIPLANAR);
	String code = R"(
void vertex() {
	ivec2 texel = get_cluster_texel(VERTEX_ID, INSTANCE_CUSTOM);
	vec4 vertex = texelFetch(_cluster_vertices, texel, 0);
	vec4 attributes = texelFetch(_cluster_attributes, texel, 0);
	VERTEX = vertex.xyz;
	NORMAL = unpack_cluster_normal(vertex.w);
	UV = attributes.xy;
	COLOR *= unpack_cluster_color(attributes.zw);
)";
	if (uses_uv2(p_mat) || uses_tangents(p_mat)) {
		code += "	vec4 extras = texelFetch(_cluster_extras, texel, 0);\n";
	}
	if (uses_uv2(p_mat)) {
		code += "	UV2 = extras.xy;\n";
	}
	if (uses_tangents(p_mat)) {
		code += R"(	vec4 tangent = unpack_cluster_tangent(extras.z);
	TANGENT = tangent.xyz;
	BINORMAL = cross(NORMAL, tangent.xyz) * tangent.w;
)";
	}
	if (p_mat->get_flag(Mat::FLAG_SRGB_VERTEX_COLOR)) {
		code += R"(	COLOR.rgb = mix(
			pow((COLOR.rgb + vec3(0.055)) * (1.0 / (1.0 + 0.055)), vec3(2.4)),
			COLOR.rgb * (1.0 / 12.92),
			lessThan(COLOR.rgb, vec3(0.04045)));
)";
	}
	if (!triplanar1) {
		code += "	UV = UV * uv1_scale.xy + uv1_offset.xy;\n";
	}
	if (p_mat->get_detail_uv() == Mat::DETAIL_UV_2 && !triplanar2) {
		code += "	UV2 = UV2 * uv2_scale.xy + uv2_offset.xy;\n"; // Godot ignores the scale otherwise
	}
	if (triplanar1 || triplanar2) {
		const bool world = p_mat->get_flag(Mat::FLAG_UV1_USE_WORLD_TRIPLANAR);
		code += world ? "	vec3 normal = MODEL_NORMAL_MATRIX * NORMAL;\n" : "	vec3 normal = NORMAL;\n";
		code += R"(	TANGENT = vec3(0.0, 0.0, -1.0) * abs(normal.x);
	TANGENT += vec3(1.0, 0.0, 0.0) * abs(normal.y);
	TANGENT += vec3(1.0, 0.0, 0.0) * abs(normal.z);
	BINORMAL = vec3(0.0, 1.0, 0.0) * abs(normal.x);
	BINORMAL += vec3(0.0, 0.0, -1.0) * abs(normal.y);
	BINORMAL += vec3(0.0, 1.0, 0.0) * abs(normal.z);
)";
		code += world ? R"(	TANGENT = inverse(MODEL_NORMAL_MATRIX) * normalize(TANGENT);
	BINORMAL = inverse(MODEL_NORMAL_MATRIX) * normalize(BINORMAL);
)"
					  : R"(	TANGENT = normalize(TANGENT);
	BINORMAL = normalize(BINORMAL);
)";
	}
	if (triplanar1) {
		code += p_mat->get_flag(Mat::FLAG_UV1_USE_WORLD_TRIPLANAR) ? R"(	uv1_power_normal = pow(abs(normal), vec3(uv1_blend_sharpness));
	uv1_triplanar_pos = (MODEL_MATRIX * vec4(VERTEX, 1.0)).xyz * uv1_scale + uv1_offset;
)"
																   : R"(	uv1_power_normal = pow(abs(NORMAL), vec3(uv1_blend_sharpness));
	uv1_triplanar_pos = VERTEX * uv1_scale + uv1_offset;
)";
		code += R"(	uv1_power_normal /= dot(uv1_power_normal, vec3(1.0));
	uv1_triplanar_pos *= vec3(1.0, -1.0, 1.0);
)";
	}
	if (triplanar2) {
		code += p_mat->get_flag(Mat::FLAG_UV2_USE_WORLD_TRIPLANAR) ? R"(	uv2_power_normal = pow(abs(mat3(MODEL_MATRIX) * NORMAL), vec3(uv2_blend_sharpness));
	uv2_triplanar_pos = (MODEL_MATRIX * vec4(VERTEX, 1.0)).xyz * uv2_scale + uv2_offset;
)"
																   : R"(	uv2_power_normal = pow(abs(NORMAL), vec3(uv2_blend_sharpness));
	uv2_triplanar_pos = VERTEX * uv2_scale + uv2_offset;
)";
		code += R"(	uv2_power_normal /= dot(uv2_power_normal, vec3(1.0));
	uv2_triplanar_pos *= vec3(1.0, -1.0, 1.0);
)";
	}
	return code + "}\n";
}

String get_fragment_code(const BaseMaterial3D *p_mat, const bool p_orm) {
	String code;
	if (p_mat->get_flag(Mat::FLAG_UV1_USE_TRIPLANAR) || p_mat->get_flag(Mat::FLAG_UV2_USE_TRIPLANAR)) {
		code += R"(
vec4 triplanar_texture(sampler2D p_sampler, vec3 p_weights, vec3 p_triplanar_pos) {
	vec4 samp = vec4(0.0);
	samp += texture(p_sampler, p_triplanar_pos.xy) * p_weights.z;
	samp += texture(p_sampler, p_triplanar_pos.xz) * p_weights.y;
	samp += texture(p_sampler, p_triplanar_pos.zy * vec2(-1.0, 1.0)) * p_weights.x;
	return samp;
}
)";
	}
	code += "\nvoid fragment() {\n	vec4 albedo_tex = " + sample(p_mat, "texture_albedo") + ";\n";
	if (p_mat->get_flag(Mat::FLAG_ALBEDO_TEXTURE_FORCE_SRGB)) {
		code += R"(	albedo_tex.rgb = mix(
			pow((albedo_tex.rgb + vec3(0.055)) * (1.0 / (1.0 + 0.055)), vec3(2.4)),
			albedo_tex.rgb * (1.0 / 12.92),
			lessThan(albedo_tex.rgb, vec3(0.04045)));
)";
	}
	if (p_mat->get_flag(Mat::FLAG_ALBEDO_FROM_VERTEX_COLOR)) {
		code += "	albedo_tex *= COLOR;\n";
	}
	code += "	ALBEDO = albedo.rgb * albedo_tex.rgb;\n";
	if (p_orm) {
		code += "	vec4 orm_tex = " + sample(p_mat, "texture_orm") + ";\n	ROUGHNESS = orm_tex.g;\n	METALLIC = orm_tex.b;\n";
	} else {
		code += "	METALLIC = dot(" + sample(p_mat, "texture_metallic") + ", metallic_texture_channel) * metallic;\n";
		code += "	SPECULAR = specular;\n";
		code += "	ROUGHNESS = dot(" + sample(p_mat, "texture_roughness") + ", roughness_texture_channel) * roughness;\n";
	}
	if (p_mat->get_feature(Mat::FEATURE_NORMAL_MAPPING)) {
		code += "	NORMAL_MAP = " + sample(p_mat, "texture_normal") + ".rgb;\n	NORMAL_MAP_DEPTH = normal_scale;\n";
	}
	if (p_mat->get_feature(Mat::FEATURE_BENT_NORMAL_MAPPING)) {
		code += "	BENT_NORMAL_MAP = " + sample(p_mat, "texture_bent_normal") + ".rgb;\n";
	}
	if (p_mat->get_feature(Mat::FEATURE_EMISSION)) {
		const char *op = p_mat->get_emission_operator() == Mat::EMISSION_OP_ADD ? "+" : "*";
		code += "	EMISSION = (emission.rgb " + String(op) + " " + sample(p_mat, "texture_emission", p_mat->get_flag(Mat::FLAG_EMISSION_ON_UV2)) + ".rgb) * emission_energy;\n";
	}
	if (p_mat->get_feature(Mat::FEATURE_RIM)) {
		code += "	vec2 rim_tex = " + sample(p_mat, "texture_rim") + ".xy;\n	RIM = rim * rim_tex.x;\n	RIM_TINT = rim_tint * rim_tex.y;\n";
	}
	if (p_mat->get_feature(Mat::FEATURE_CLEARCOAT)) {
		code += "	vec2 clearcoat_tex = " + sample(p_mat, "texture_clearcoat") + ".xy;\n	CLEARCOAT = clearcoat * clearcoat_tex.x;\n	CLEARCOAT_ROUGHNESS = clearcoat_roughness * clearcoat_tex.y;\n";
	}
	if (p_mat->get_feature(Mat::FEATURE_ANISOTROPY)) {
		code += "	vec3 anisotropy_tex = " + sample(p_mat, "texture_flowmap") + ".rga;\n	ANISOTROPY = anisotropy_ratio * anisotropy_tex.b;\n	ANISOTROPY_FLOW = anisotropy_tex.rg * 2.0 - 1.0;\n";
	}
	if (p_mat->get_feature(Mat::FEATURE_AMBIENT_OCCLUSION)) {
		if (p_orm) {
			code += "	AO = orm_tex.r;\n";
		} else {
			code += "	AO = dot(" + sample(p_mat, "texture_ambient_occlusion", p_mat->get_flag(Mat::FLAG_AO_ON_UV2)) + ", ao_texture_channel);\n";
		}
		code += "	AO_LIGHT_AFFECT = ao_light_affect;\n";
	}
	if (p_mat->get_feature(Mat::FEATURE_BACKLIGHT)) {
		code += "	BACKLIGHT = backlight.rgb + " + sample(p_mat, "texture_backlight") + ".rgb;\n";
	}
	return code + "}\n";
}

} // namespace

///////////////////////////
// Public Functions
///////////////////////////

const char *Terrain3DClusterMaterial::get_problem(const Ref<Material> &p_material) {
	if (p_material.is_null()) {
		return "A surface has no material";
	}
	const BaseMaterial3D *mat = to_base(p_material);
	if (!mat) {
		return "Custom shaders are not supported";
	}
	if (mat->get_transparency() != Mat::TRANSPARENCY_DISABLED || mat->get_blend_mode() != Mat::BLEND_MODE_MIX ||
			mat->get_feature(Mat::FEATURE_REFRACTION) || mat->get_flag(Mat::FLAG_USE_SHADOW_TO_OPACITY)) {
		return "Transparent materials are not supported";
	}
	if (mat->get_distance_fade() != Mat::DISTANCE_FADE_DISABLED || mat->is_proximity_fade_enabled()) {
		return "Materials that fade by distance are not supported";
	}
	if (mat->get_next_pass().is_valid()) {
		return "Materials with a next pass are not supported";
	}
	if (mat->get_billboard_mode() != Mat::BILLBOARD_DISABLED || mat->is_grow_enabled() || mat->get_flag(Mat::FLAG_FIXED_SIZE) ||
			mat->get_flag(Mat::FLAG_USE_POINT_SIZE) || mat->get_flag(Mat::FLAG_PARTICLE_TRAILS_MODE) ||
			mat->get_flag(Mat::FLAG_USE_Z_CLIP_SCALE) || mat->get_flag(Mat::FLAG_USE_FOV_OVERRIDE)) {
		return "Materials that move vertices are not supported";
	}
	if (mat->get_shading_mode() == Mat::SHADING_MODE_PER_VERTEX) {
		return "Per vertex shading is not supported";
	}
	if (mat->get_depth_draw_mode() != Mat::DEPTH_DRAW_OPAQUE_ONLY || mat->get_depth_test() != Mat::DEPTH_TEST_DEFAULT ||
			mat->get_flag(Mat::FLAG_DISABLE_DEPTH_TEST) || mat->get_stencil_mode() != Mat::STENCIL_MODE_DISABLED) {
		return "Materials with special depth or stencil settings are not supported";
	}
	if (mat->get_feature(Mat::FEATURE_HEIGHT_MAPPING) || mat->get_feature(Mat::FEATURE_SUBSURFACE_SCATTERING) ||
			mat->get_feature(Mat::FEATURE_SUBSURFACE_TRANSMITTANCE) || mat->get_feature(Mat::FEATURE_DETAIL) ||
			mat->get_flag(Mat::FLAG_ALBEDO_TEXTURE_MSDF)) {
		return "Materials with height, subsurface scattering, detail or MSDF textures are not supported";
	}
	return nullptr;
}

uint64_t Terrain3DClusterMaterial::get_code_key(const BaseMaterial3D *p_mat) {
	uint64_t key = Object::cast_to<ORMMaterial3D>(p_mat) != nullptr ? 1 : 0;
	const auto add = [&key](const int p_value, const int p_bits) { key = (key << p_bits) | uint64_t(p_value); };
	for (const Mat::Flags flag : { Mat::FLAG_ALBEDO_FROM_VERTEX_COLOR, Mat::FLAG_SRGB_VERTEX_COLOR, Mat::FLAG_UV1_USE_TRIPLANAR,
				 Mat::FLAG_UV2_USE_TRIPLANAR, Mat::FLAG_UV1_USE_WORLD_TRIPLANAR, Mat::FLAG_UV2_USE_WORLD_TRIPLANAR, Mat::FLAG_AO_ON_UV2,
				 Mat::FLAG_EMISSION_ON_UV2, Mat::FLAG_ALBEDO_TEXTURE_FORCE_SRGB, Mat::FLAG_DONT_RECEIVE_SHADOWS,
				 Mat::FLAG_DISABLE_AMBIENT_LIGHT, Mat::FLAG_USE_TEXTURE_REPEAT, Mat::FLAG_DISABLE_FOG, Mat::FLAG_DISABLE_SPECULAR_OCCLUSION }) {
		add(p_mat->get_flag(flag), 1);
	}
	for (const Mat::Feature feature : { Mat::FEATURE_EMISSION, Mat::FEATURE_NORMAL_MAPPING, Mat::FEATURE_RIM, Mat::FEATURE_CLEARCOAT,
				 Mat::FEATURE_ANISOTROPY, Mat::FEATURE_AMBIENT_OCCLUSION, Mat::FEATURE_BACKLIGHT, Mat::FEATURE_BENT_NORMAL_MAPPING }) {
		add(p_mat->get_feature(feature), 1);
	}
	add(p_mat->get_texture_filter(), 3);
	add(p_mat->get_cull_mode(), 2);
	add(p_mat->get_diffuse_mode(), 2);
	add(p_mat->get_specular_mode(), 2);
	add(p_mat->get_shading_mode(), 2);
	add(p_mat->get_emission_operator(), 1);
	add(p_mat->get_detail_uv(), 1);
	add(p_mat->get_roughness_texture_channel(), 3);
	return key;
}

String Terrain3DClusterMaterial::get_code(const BaseMaterial3D *p_mat) {
	const char *diffuse_modes[] = { "diffuse_burley", "diffuse_lambert", "diffuse_lambert_wrap", "diffuse_toon" };
	const char *specular_modes[] = { "specular_schlick_ggx", "specular_toon", "specular_disabled" };
	const char *roughness_hints[] = { "r", "g", "b", "a", "gray" };
	const bool orm = Object::cast_to<ORMMaterial3D>(p_mat) != nullptr;
	const bool triplanar1 = p_mat->get_flag(Mat::FLAG_UV1_USE_TRIPLANAR);
	const bool triplanar2 = p_mat->get_flag(Mat::FLAG_UV2_USE_TRIPLANAR);

	String code = "shader_type spatial;\nrender_mode blend_mix, depth_draw_opaque, ";
	code += String(CULL_MODES[CLAMP(int(p_mat->get_cull_mode()), 0, 2)]) + ", ";
	code += String(diffuse_modes[CLAMP(int(p_mat->get_diffuse_mode()), 0, 3)]) + ", ";
	code += specular_modes[CLAMP(int(p_mat->get_specular_mode()), 0, 2)];
	code += p_mat->get_shading_mode() == Mat::SHADING_MODE_UNSHADED ? ", unshaded" : "";
	code += p_mat->get_flag(Mat::FLAG_DONT_RECEIVE_SHADOWS) ? ", shadows_disabled" : "";
	code += p_mat->get_flag(Mat::FLAG_DISABLE_AMBIENT_LIGHT) ? ", ambient_light_disabled" : "";
	code += p_mat->get_flag(Mat::FLAG_DISABLE_FOG) ? ", fog_disabled" : "";
	code += p_mat->get_flag(Mat::FLAG_DISABLE_SPECULAR_OCCLUSION) ? ", specular_occlusion_disabled" : "";
	code += ";\n" + String(FETCH_CODE);

	const String filter = ", " + get_filter(p_mat) + ";\n";
	code += "\nuniform vec4 albedo : source_color;\nuniform sampler2D texture_albedo : source_color" + filter;
	code += "uniform vec3 uv1_scale;\nuniform vec3 uv1_offset;\nuniform vec3 uv2_scale;\nuniform vec3 uv2_offset;\n";
	if (orm) {
		code += "uniform sampler2D texture_orm : hint_roughness_g" + filter;
	} else {
		code += "uniform float roughness;\nuniform float specular;\nuniform float metallic;\nuniform vec4 metallic_texture_channel;\nuniform vec4 roughness_texture_channel;\n";
		code += "uniform sampler2D texture_metallic : hint_default_white" + filter;
		code += "uniform sampler2D texture_roughness : hint_roughness_" + String(roughness_hints[CLAMP(int(p_mat->get_roughness_texture_channel()), 0, 4)]) + filter;
	}
	if (p_mat->get_feature(Mat::FEATURE_EMISSION)) {
		code += "uniform vec4 emission : source_color;\nuniform float emission_energy;\nuniform sampler2D texture_emission : source_color, hint_default_black" + filter;
	}
	if (p_mat->get_feature(Mat::FEATURE_NORMAL_MAPPING)) {
		code += "uniform float normal_scale;\nuniform sampler2D texture_normal : hint_roughness_normal" + filter;
	}
	if (p_mat->get_feature(Mat::FEATURE_BENT_NORMAL_MAPPING)) {
		code += "uniform sampler2D texture_bent_normal : hint_roughness_normal" + filter;
	}
	if (p_mat->get_feature(Mat::FEATURE_RIM)) {
		code += "uniform float rim;\nuniform float rim_tint;\nuniform sampler2D texture_rim : hint_default_white" + filter;
	}
	if (p_mat->get_feature(Mat::FEATURE_CLEARCOAT)) {
		code += "uniform float clearcoat;\nuniform float clearcoat_roughness;\nuniform sampler2D texture_clearcoat : hint_default_white" + filter;
	}
	if (p_mat->get_feature(Mat::FEATURE_ANISOTROPY)) {
		code += "uniform float anisotropy_ratio;\nuniform sampler2D texture_flowmap : hint_anisotropy" + filter;
	}
	if (p_mat->get_feature(Mat::FEATURE_AMBIENT_OCCLUSION)) {
		code += "uniform float ao_light_affect;\nuniform vec4 ao_texture_channel;\nuniform sampler2D texture_ambient_occlusion : hint_default_white" + filter;
	}
	if (p_mat->get_feature(Mat::FEATURE_BACKLIGHT)) {
		code += "uniform vec4 backlight : source_color;\nuniform sampler2D texture_backlight : hint_default_black" + filter;
	}
	if (triplanar1) {
		code += "uniform float uv1_blend_sharpness;\nvarying vec3 uv1_triplanar_pos;\nvarying vec3 uv1_power_normal;\n";
	}
	if (triplanar2) {
		code += "uniform float uv2_blend_sharpness;\nvarying vec3 uv2_triplanar_pos;\nvarying vec3 uv2_power_normal;\n";
	}
	return code + get_vertex_code(p_mat) + get_fragment_code(p_mat, orm);
}

void Terrain3DClusterMaterial::copy_parameters(const BaseMaterial3D *p_from, const Ref<ShaderMaterial> &p_to, const bool p_copy_priority) {
	const auto set = [&p_to](const StringName &p_name, const Variant &p_value) {
		if (p_to->get_shader_parameter(p_name) != p_value) {
			p_to->set_shader_parameter(p_name, p_value);
		}
	};
	const auto set_texture = [&](const StringName &p_name, const Mat::TextureParam p_param) {
		const Ref<Texture2D> texture = p_from->get_texture(p_param);
		set(p_name, texture.is_valid() ? Variant(texture) : Variant());
	};
	if (p_copy_priority && p_to->get_render_priority() != p_from->get_render_priority()) {
		p_to->set_render_priority(p_from->get_render_priority());
	}
	set("albedo", p_from->get_albedo());
	set_texture("texture_albedo", Mat::TEXTURE_ALBEDO);
	set("uv1_scale", p_from->get_uv1_scale());
	set("uv1_offset", p_from->get_uv1_offset());
	set("uv2_scale", p_from->get_uv2_scale());
	set("uv2_offset", p_from->get_uv2_offset());
	if (Object::cast_to<ORMMaterial3D>(p_from)) {
		set_texture("texture_orm", Mat::TEXTURE_ORM);
	} else {
		set("roughness", p_from->get_roughness());
		set("specular", p_from->get_specular());
		set("metallic", p_from->get_metallic());
		set("metallic_texture_channel", get_channel(p_from->get_metallic_texture_channel()));
		set("roughness_texture_channel", get_channel(p_from->get_roughness_texture_channel()));
		set_texture("texture_metallic", Mat::TEXTURE_METALLIC);
		set_texture("texture_roughness", Mat::TEXTURE_ROUGHNESS);
	}
	if (p_from->get_feature(Mat::FEATURE_EMISSION)) {
		static const bool physical_units = bool(ProjectSettings::get_singleton()->get_setting("rendering/lights_and_shadows/use_physical_light_units", false));
		set("emission", p_from->get_emission());
		set("emission_energy", p_from->get_emission_energy_multiplier() * (physical_units ? p_from->get_emission_intensity() : 1.f));
		set_texture("texture_emission", Mat::TEXTURE_EMISSION);
	}
	if (p_from->get_feature(Mat::FEATURE_NORMAL_MAPPING)) {
		set("normal_scale", p_from->get_normal_scale());
		set_texture("texture_normal", Mat::TEXTURE_NORMAL);
	}
	if (p_from->get_feature(Mat::FEATURE_BENT_NORMAL_MAPPING)) {
		set_texture("texture_bent_normal", Mat::TEXTURE_BENT_NORMAL);
	}
	if (p_from->get_feature(Mat::FEATURE_RIM)) {
		set("rim", p_from->get_rim());
		set("rim_tint", p_from->get_rim_tint());
		set_texture("texture_rim", Mat::TEXTURE_RIM);
	}
	if (p_from->get_feature(Mat::FEATURE_CLEARCOAT)) {
		set("clearcoat", p_from->get_clearcoat());
		set("clearcoat_roughness", p_from->get_clearcoat_roughness());
		set_texture("texture_clearcoat", Mat::TEXTURE_CLEARCOAT);
	}
	if (p_from->get_feature(Mat::FEATURE_ANISOTROPY)) {
		set("anisotropy_ratio", p_from->get_anisotropy());
		set_texture("texture_flowmap", Mat::TEXTURE_FLOWMAP);
	}
	if (p_from->get_feature(Mat::FEATURE_AMBIENT_OCCLUSION)) {
		set("ao_light_affect", p_from->get_ao_light_affect());
		set("ao_texture_channel", get_channel(p_from->get_ao_texture_channel()));
		set_texture("texture_ambient_occlusion", Mat::TEXTURE_AMBIENT_OCCLUSION);
	}
	if (p_from->get_feature(Mat::FEATURE_BACKLIGHT)) {
		set("backlight", p_from->get_backlight());
		set_texture("texture_backlight", Mat::TEXTURE_BACKLIGHT);
	}
	if (p_from->get_flag(Mat::FLAG_UV1_USE_TRIPLANAR)) {
		set("uv1_blend_sharpness", p_from->get_uv1_triplanar_blend_sharpness());
	}
	if (p_from->get_flag(Mat::FLAG_UV2_USE_TRIPLANAR)) {
		set("uv2_blend_sharpness", p_from->get_uv2_triplanar_blend_sharpness());
	}
}

String Terrain3DClusterMaterial::get_shadow_code(const BaseMaterial3D::CullMode p_cull_mode) {
	return "shader_type spatial;\nrender_mode unshaded, " + String(CULL_MODES[CLAMP(int(p_cull_mode), 0, 2)]) + ";\n" + String(FETCH_CODE) + R"(
void vertex() {
	VERTEX = texelFetch(_cluster_vertices, get_cluster_texel(VERTEX_ID, INSTANCE_CUSTOM), 0).xyz;
}
)";
}
