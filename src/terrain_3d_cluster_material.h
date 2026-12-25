// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#ifndef TERRAIN3D_CLUSTER_MATERIAL_H
#define TERRAIN3D_CLUSTER_MATERIAL_H

#include "constants.h"

/* Makes shaders that look like a StandardMaterial3D or ORMMaterial3D, but draw clusters.
 *
 * Clusters read their vertices from textures, so they need their own vertex shader. Godot doesn't give extensions the
 * shader code it makes for a StandardMaterial3D, so the parts used by opaque materials are written again here. They
 * must look the same as BaseMaterial3D::_update_shader() in Godot. Anything else is refused, not approximated.
 */

namespace Terrain3DClusterMaterial {

// Why clusters can't be drawn with this material, or nullptr if they can
const char *get_problem(const Ref<Material> &p_material);

// Changes whenever the shader code would
uint64_t get_code_key(const BaseMaterial3D *p_material);
String get_code(const BaseMaterial3D *p_material);
// Copies colors, textures and so on. Only changes values that are different, so can be called every frame
void copy_parameters(const BaseMaterial3D *p_from, const Ref<ShaderMaterial> &p_to, const bool p_copy_priority = true);

// A minimal shader for casting shadows
String get_shadow_code(const BaseMaterial3D::CullMode p_cull_mode);

} // namespace Terrain3DClusterMaterial

#endif // TERRAIN3D_CLUSTER_MATERIAL_H
