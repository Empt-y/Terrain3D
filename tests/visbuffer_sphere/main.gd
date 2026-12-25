# Can Godot light a surface that only exists in a fragment shader?
#
# Interactive: 1 real mesh, 2 full-screen triangle, 3 triangle without LIGHT_VERTEX, Left/Right change case.
# Measured:    godot --path . -- --measure     (writes PNGs to out/ and prints a table)
#              add --case=taa to run only cases starting with that name
extends Node3D

enum Variant_ { REAL, FAKE, CONTROL }

const CENTER := Vector3(0.0, 0.9, 0.0) # Radius 1, so it also intersects the floor
const CASES := ["ambient", "directional", "directional_shadow", "omni_shadow", "spot_shadow",
	"fog", "volumetric_fog", "decal", "reflection_probe", "ssao", "ssr", "sdfgi", "msaa", "everything", "taa_still", "taa_moving"]

var cam := Camera3D.new()
var env := Environment.new()
var sun := DirectionalLight3D.new()
var omni := OmniLight3D.new()
var spot := SpotLight3D.new()
var decal := Decal.new()
var probe := ReflectionProbe.new()
var real := MeshInstance3D.new()
var fake := MeshInstance3D.new()
var caster := MeshInstance3D.new()
var fake_mat := ShaderMaterial.new()
var case_id := 0
var variant := Variant_.REAL


func _ready() -> void:
	_build_scene()
	_apply_case(CASES[0])
	_apply_variant(Variant_.REAL)
	if "--measure" in OS.get_cmdline_user_args():
		await _measure()
		get_tree().quit()


func _box(pos: Vector3, size: Vector3, color: Color) -> void:
	var m := MeshInstance3D.new()
	var b := BoxMesh.new()
	b.size = size
	var mat := StandardMaterial3D.new()
	mat.albedo_color = color
	mat.roughness = 0.3
	b.material = mat
	m.mesh = b
	m.position = pos
	add_child(m)


func _build_scene() -> void:
	_box(Vector3(0, -0.1, 0), Vector3(12, 0.2, 12), Color(0.5, 0.5, 0.5))
	_box(Vector3(0.75, 0.4, 1.5), Vector3(0.3, 0.8, 0.3), Color(0.2, 0.5, 0.8)) # In front of the sphere
	_box(Vector3(-1.1, 2.2, 1.1), Vector3(0.25, 0.25, 1.6), Color(0.3, 0.7, 0.3)) # Shadows the sphere
	_box(Vector3(1.6, 1.0, -0.8), Vector3(0.4, 2.0, 0.4), Color(0.8, 0.2, 0.2))

	var sphere := SphereMesh.new()
	sphere.radial_segments = 256
	sphere.rings = 128
	real.mesh = sphere
	sphere.radius = 1.0
	sphere.height = 2.0
	real.position = CENTER
	var real_mat := ShaderMaterial.new()
	real_mat.shader = load("res://real_sphere.gdshader")
	real.material_override = real_mat
	add_child(real)

	# The triangle can't cast a useful shadow, so a shadow-only mesh does it.
	caster.mesh = sphere
	caster.position = CENTER
	caster.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_SHADOWS_ONLY
	add_child(caster)

	var arrays := []
	arrays.resize(Mesh.ARRAY_MAX)
	arrays[Mesh.ARRAY_VERTEX] = PackedVector3Array([Vector3(-1, -1, 0), Vector3(-1, 3, 0), Vector3(3, -1, 0)])
	arrays[Mesh.ARRAY_NORMAL] = PackedVector3Array([Vector3.BACK, Vector3.BACK, Vector3.BACK])
	var tri := ArrayMesh.new()
	tri.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays)
	fake.mesh = tri
	# Bounds of what it draws, so Godot pairs it with the right lights, decals and probes.
	fake.custom_aabb = AABB(CENTER - Vector3.ONE, Vector3.ONE * 2.0)
	fake.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	fake_mat.shader = load("res://fake_sphere.gdshader")
	fake_mat.set_shader_parameter("sphere_center", CENTER)
	fake.material_override = fake_mat
	add_child(fake)

	sun.rotation_degrees = Vector3(-50, -40, 0)
	add_child(sun)
	omni.position = Vector3(-2.0, 2.6, 2.0)
	omni.omni_range = 8.0
	omni.light_energy = 4.0
	omni.light_color = Color(1.0, 0.8, 0.6)
	add_child(omni)
	spot.position = Vector3(-2.5, 3.5, 2.5)
	spot.spot_range = 10.0
	spot.spot_angle = 30.0
	spot.light_energy = 10.0
	add_child(spot)
	spot.look_at(CENTER)

	var img := Image.create(16, 16, false, Image.FORMAT_RGBA8)
	img.fill(Color(0.1, 0.2, 0.9))
	decal.texture_albedo = ImageTexture.create_from_image(img)
	decal.size = Vector3(0.8, 4.0, 0.8)
	decal.position = Vector3(-0.2, 2.0, 0.4)
	add_child(decal)
	probe.size = Vector3(8, 6, 8)
	probe.position = Vector3(0, 2, 0)
	probe.cull_mask = 1
	add_child(probe)

	var sky := Sky.new()
	sky.sky_material = ProceduralSkyMaterial.new()
	env.sky = sky
	env.background_mode = Environment.BG_SKY
	env.fog_density = 0.08
	env.volumetric_fog_density = 0.08
	var we := WorldEnvironment.new()
	we.environment = env
	add_child(we)
	_place_camera(0.0)
	add_child(cam)


func _place_camera(x: float) -> void:
	cam.look_at_from_position(Vector3(x, 1.7, 4.0), Vector3(x, 0.8, 0.0))


func _apply_case(c: String) -> void:
	var all := c == "everything"
	sun.visible = c in ["directional", "directional_shadow", "fog", "volumetric_fog", "decal", "sdfgi", "msaa", "taa_still", "taa_moving"] or all
	sun.shadow_enabled = c != "directional"
	omni.visible = c == "omni_shadow" or all
	omni.shadow_enabled = true
	spot.visible = c == "spot_shadow" or all
	spot.shadow_enabled = true
	decal.visible = c == "decal" or all
	probe.visible = c == "reflection_probe" or all
	env.fog_enabled = c == "fog" or all
	env.volumetric_fog_enabled = c == "volumetric_fog"
	env.ssao_enabled = c == "ssao" or all
	env.ssr_enabled = c == "ssr"
	env.sdfgi_enabled = c == "sdfgi"
	get_viewport().msaa_3d = Viewport.MSAA_4X if c == "msaa" else Viewport.MSAA_DISABLED
	get_viewport().use_taa = c.begins_with("taa")
	_place_camera(0.0)


func _apply_variant(v: Variant_) -> void:
	variant = v
	real.visible = v == Variant_.REAL
	fake.visible = v != Variant_.REAL
	caster.visible = v != Variant_.REAL
	fake_mat.set_shader_parameter("use_light_vertex", v != Variant_.CONTROL)
	get_window().title = "%s | %s" % [CASES[case_id], Variant_.keys()[v]]


func _unhandled_key_input(e: InputEvent) -> void:
	if not e.is_pressed():
		return
	match e.keycode:
		KEY_1: _apply_variant(Variant_.REAL)
		KEY_2: _apply_variant(Variant_.FAKE)
		KEY_3: _apply_variant(Variant_.CONTROL)
		KEY_LEFT, KEY_RIGHT:
			case_id = posmod(case_id + (1 if e.keycode == KEY_RIGHT else -1), CASES.size())
			_apply_case(CASES[case_id])
			_apply_variant(variant)


func _capture(c: String, v: Variant_) -> Image:
	_apply_variant(v)
	# Same TAA jitter phase for every capture.
	while Engine.get_frames_drawn() % 16 != 0:
		await get_tree().process_frame
	var frames := 64 if c in ["sdfgi", "volumetric_fog", "reflection_probe", "everything", "taa_still"] else 16
	for i in frames:
		if c == "taa_moving":
			_place_camera((i - frames + 1) * 0.03)
		await RenderingServer.frame_post_draw
	var img := get_viewport().get_texture().get_image()
	img.convert(Image.FORMAT_RGB8)
	return img


# 0 = outside the silhouette, 1 = edge band (ignored, except it is counted), 2 = inside
func _regions(size: Vector2i) -> PackedByteArray:
	var r := PackedByteArray()
	r.resize(size.x * size.y)
	for y in size.y:
		for x in size.x:
			var p := Vector2(x + 0.5, y + 0.5)
			var o := cam.project_ray_origin(p)
			var d := (CENTER - o).cross(cam.project_ray_normal(p)).length()
			r[y * size.x + x] = 2 if d < 0.98 else (1 if d < 1.02 else 0)
	return r


# Returns mean and share of pixels off by more than 8/255, for [outside, edge, inside]
func _diff(a: Image, b: Image, regions: PackedByteArray) -> Array:
	var da := a.get_data()
	var db := b.get_data()
	var sum := [0.0, 0.0, 0.0]
	var bad := [0, 0, 0]
	var n := [0, 0, 0]
	for i in regions.size():
		var k := i * 3
		var d := maxi(absi(da[k] - db[k]), maxi(absi(da[k + 1] - db[k + 1]), absi(da[k + 2] - db[k + 2])))
		var g := regions[i]
		sum[g] += d
		n[g] += 1
		if d > 8:
			bad[g] += 1
	var out := []
	for g in 3:
		out.append([sum[g] / n[g], 100.0 * bad[g] / n[g]])
	return out


func _measure() -> void:
	DisplayServer.window_set_vsync_mode(DisplayServer.VSYNC_DISABLED)
	var dir := "res://out/%s" % RenderingServer.get_current_rendering_driver_name()
	DirAccess.make_dir_recursive_absolute(ProjectSettings.globalize_path(dir))
	print("%s, %s" % [RenderingServer.get_video_adapter_name(), RenderingServer.get_current_rendering_driver_name()])
	print("mean difference (0-255) / % of pixels off by more than 8, against the real mesh")
	print("%-20s %-16s %-16s %-16s %-16s %-16s" % ["case", "repeat inside", "fake inside", "fake edge", "fake outside", "no LIGHT_VERTEX"])
	for i in 30:
		await get_tree().process_frame
	var only := ""
	for arg in OS.get_cmdline_user_args():
		if arg.begins_with("--case="):
			only = arg.trim_prefix("--case=")
	for c in CASES:
		if only != "" and not c.begins_with(only):
			continue
		case_id = CASES.find(c)
		_apply_case(c)
		var a: Image = await _capture(c, Variant_.REAL)
		var a2: Image = await _capture(c, Variant_.REAL)
		var f: Image = await _capture(c, Variant_.FAKE)
		var k: Image = await _capture(c, Variant_.CONTROL)
		var regions := _regions(a.get_size())
		var dn := _diff(a, a2, regions)
		var df := _diff(a, f, regions)
		var dk := _diff(a, k, regions)
		var cell := func(p: Array) -> String: return "%.2f / %.1f%%" % p
		print("%-20s %-16s %-16s %-16s %-16s %-16s" % [c, cell.call(dn[2]), cell.call(df[2]), cell.call(df[1]), cell.call(df[0]), cell.call(dk[2])])
		a.save_png("%s/%s_real.png" % [dir, c])
		f.save_png("%s/%s_fake.png" % [dir, c])
		k.save_png("%s/%s_control.png" % [dir, c])
