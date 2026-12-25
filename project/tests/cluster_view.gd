# Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.
# Shows how Terrain3DClusterMesh picks a level of detail for each part of a mesh.
# Terrain3DClusterRenderer does the same on the GPU, which is much faster. Turn off GPU to use the CPU instead.
#
# Run it with: godot --path project res://tests/cluster_view.tscn
#
# Things to try:
# - Fly up to a rock. The clusters nearest to you split into smaller ones.
# - Turn the colors off and drag the error slider. Below about 1 pixel, changes are hard to see.
# - Turn on Freeze, then fly around to see what was chosen for the previous position.
extends Node3D

const CACHE_FILE := "user://cluster_view_rock.res"
const ROCK_SUBDIVISIONS := 180 # Per side of a cube. The rock has 12 * (this + 1)^2 triangles

const COLOR_MODES := {
	"Clusters": Terrain3DClusterMesh.COLORS_CLUSTERS,
	"Groups (change level together)": Terrain3DClusterMesh.COLORS_GROUPS,
	"Levels (red is finest)": Terrain3DClusterMesh.COLORS_LEVELS,
	"Off": Terrain3DClusterMesh.COLORS_NONE,
}

var clusters: Terrain3DClusterMesh
var rocks: Array[MeshInstance3D]
var selections: Array[PackedInt32Array]
var build_thread := Thread.new()
var camera_speed := 5.0
var renderer: Terrain3DClusterRenderer # Draws all rocks on the GPU
var material := StandardMaterial3D.new()

@onready var camera: Camera3D = $Camera3D
@onready var stats: Label = %Stats
@onready var error_label: Label = %ErrorLabel
@onready var error_slider: HSlider = %ErrorSlider
@onready var color_mode: OptionButton = %ColorMode
@onready var gpu: CheckButton = %Gpu
@onready var freeze: CheckButton = %Freeze
@onready var wireframe: CheckButton = %Wireframe


func _ready() -> void:
	RenderingServer.set_debug_generate_wireframes(true) # Must be set before making meshes
	material.vertex_color_use_as_albedo = true
	material.vertex_color_is_srgb = true
	material.roughness = 0.9
	for title: String in COLOR_MODES:
		color_mode.add_item(title)
	color_mode.item_selected.connect(func(index: int) -> void:
		selections.clear() # Makes the meshes again
		var is_off: bool = COLOR_MODES.values()[index] == Terrain3DClusterMesh.COLORS_NONE
		material.albedo_color = Color(0.45, 0.43, 0.4) if is_off else Color.WHITE
		_update_mode())
	gpu.disabled = not Terrain3DClusterRenderer.is_supported()
	gpu.button_pressed = not gpu.disabled
	gpu.toggled.connect(func(_on: bool) -> void: _update_mode())
	wireframe.toggled.connect(func(on: bool) -> void:
		get_viewport().debug_draw = Viewport.DEBUG_DRAW_WIREFRAME if on else Viewport.DEBUG_DRAW_DISABLED)
	stats.text = "Building clusters. This takes a few seconds the first time..."
	build_thread.start(_load_clusters)


func _exit_tree() -> void:
	if build_thread.is_started():
		build_thread.wait_to_finish()


# Runs on a thread
func _load_clusters() -> Terrain3DClusterMesh:
	if ResourceLoader.exists(CACHE_FILE):
		var cached := ResourceLoader.load(CACHE_FILE) as Terrain3DClusterMesh
		if cached and cached.is_built():
			return cached
	var built := Terrain3DClusterMesh.new()
	if built.build(_make_rock()) == OK:
		ResourceSaver.save(built, CACHE_FILE, ResourceSaver.FLAG_COMPRESS)
	return built


# A detailed rock, made by pushing the surface of a ball in and out with noise
func _make_rock() -> ArrayMesh:
	var box := BoxMesh.new()
	box.subdivide_width = ROCK_SUBDIVISIONS
	box.subdivide_height = ROCK_SUBDIVISIONS
	box.subdivide_depth = ROCK_SUBDIVISIONS
	var shape := FastNoiseLite.new()
	shape.seed = 3
	shape.frequency = 0.55
	shape.fractal_octaves = 2
	var ridges := FastNoiseLite.new()
	ridges.seed = 7
	ridges.frequency = 1.1
	ridges.fractal_type = FastNoiseLite.FRACTAL_RIDGED
	ridges.fractal_octaves = 6
	var box_arrays := box.get_mesh_arrays()
	var vertices: PackedVector3Array = box_arrays[Mesh.ARRAY_VERTEX]
	for i in vertices.size():
		var direction := vertices[i].normalized()
		var radius := 1.0 + 0.45 * shape.get_noise_3dv(direction) + 0.13 * ridges.get_noise_3dv(direction)
		vertices[i] = direction * radius * Vector3(2.4, 1.6, 2.0)
	var arrays := []
	arrays.resize(Mesh.ARRAY_MAX)
	arrays[Mesh.ARRAY_VERTEX] = vertices
	arrays[Mesh.ARRAY_INDEX] = box_arrays[Mesh.ARRAY_INDEX]
	var tool := SurfaceTool.new()
	tool.create_from_arrays(arrays)
	tool.generate_normals()
	return tool.commit()


func _process(delta: float) -> void:
	_move_camera(delta)
	error_label.text = "Error allowed: %.2f pixels" % error_slider.value
	if not clusters:
		if build_thread.is_started() and not build_thread.is_alive():
			clusters = build_thread.wait_to_finish()
			_place_rocks()
		return
	_update_rocks()


# A row of rocks leading away from the camera
func _place_rocks() -> void:
	for i in 6:
		var rock := MeshInstance3D.new()
		rock.material_override = material
		rock.position = Vector3(i * 6.0, 0.0, i * -9.0)
		rock.rotation.y = i * 1.3
		add_child(rock)
		rocks.push_back(rock)
	if Terrain3DClusterRenderer.is_supported():
		renderer = Terrain3DClusterRenderer.new()
		renderer.scenario = get_world_3d().scenario
		renderer.cluster_mesh = clusters
		var transforms: Array[Transform3D]
		for rock in rocks:
			transforms.push_back(rock.global_transform)
		renderer.instances = transforms
	_update_mode()


func _update_mode() -> void:
	if not renderer:
		return
	renderer.visible = gpu.button_pressed
	renderer.debug_colors = COLOR_MODES.values()[color_mode.selected]
	renderer.get_material().set_shader_parameter("albedo", material.albedo_color)
	for rock in rocks:
		rock.visible = not gpu.button_pressed


func _update_rocks() -> void:
	if gpu.button_pressed:
		_update_gpu()
	else:
		_update_cpu()


# How large the allowed error is 1m from the camera
func _get_error() -> float:
	var viewport_height := get_viewport().get_visible_rect().size.y
	return error_slider.value * 2.0 * tan(deg_to_rad(camera.fov) / 2.0) / viewport_height


func _update_gpu() -> void:
	var start := Time.get_ticks_usec()
	if not freeze.button_pressed:
		renderer.update(camera.global_position, _get_error())
	var time := Time.get_ticks_usec() - start
	_show_stats(renderer.get_drawn_triangle_count(), renderer.get_drawn_cluster_count(), "CPU time: %.2f ms" % (time / 1000.0))


func _update_cpu() -> void:
	var select_time := 0
	var mesh_time := 0
	var triangles := 0
	var cluster_count := 0
	if selections.is_empty():
		selections.resize(rocks.size())
	var error := _get_error()
	for i in rocks.size():
		var rock := rocks[i]
		var selection := selections[i]
		if not freeze.button_pressed or selection.is_empty():
			var start := Time.get_ticks_usec()
			var camera_position := rock.global_transform.affine_inverse() * camera.global_position
			selection = clusters.select_clusters_from(camera_position, error)
			select_time += Time.get_ticks_usec() - start
		if selection != selections[i]:
			var start := Time.get_ticks_usec()
			rock.mesh = clusters.create_debug_mesh(selection, COLOR_MODES.values()[color_mode.selected])
			selections[i] = selection
			mesh_time += Time.get_ticks_usec() - start
		triangles += clusters.get_triangle_count(selection)
		cluster_count += selection.size()
	_show_stats(triangles, cluster_count, "Selecting: %.2f ms\nUpdating meshes: %.1f ms" % [select_time / 1000.0, mesh_time / 1000.0])


func _show_stats(triangles: int, cluster_count: int, times: String) -> void:
	var total := clusters.get_level_triangle_count(0) * rocks.size()
	stats.text = "Triangles: %s of %s (%.1f%%)\nClusters: %d\n%s\n%d fps" % [
		_group_digits(triangles), _group_digits(total), 100.0 * triangles / total, cluster_count,
		times, Engine.get_frames_per_second()]


func _group_digits(value: int) -> String:
	var text := str(value)
	for i in range(text.length() - 3, 0, -3):
		text = text.insert(i, ",")
	return text


func _move_camera(delta: float) -> void:
	var direction := Vector3(
		float(Input.is_physical_key_pressed(KEY_D)) - float(Input.is_physical_key_pressed(KEY_A)),
		float(Input.is_physical_key_pressed(KEY_E)) - float(Input.is_physical_key_pressed(KEY_Q)),
		float(Input.is_physical_key_pressed(KEY_S)) - float(Input.is_physical_key_pressed(KEY_W)))
	camera.translate_object_local(direction.normalized() * camera_speed * delta)


func _unhandled_input(event: InputEvent) -> void:
	if event is InputEventMouseButton:
		if event.button_index == MOUSE_BUTTON_RIGHT:
			Input.mouse_mode = Input.MOUSE_MODE_CAPTURED if event.pressed else Input.MOUSE_MODE_VISIBLE
		elif event.pressed and event.button_index == MOUSE_BUTTON_WHEEL_UP:
			camera_speed = minf(camera_speed * 1.2, 100.0)
		elif event.pressed and event.button_index == MOUSE_BUTTON_WHEEL_DOWN:
			camera_speed = maxf(camera_speed / 1.2, 0.1)
	elif event is InputEventMouseMotion and Input.mouse_mode == Input.MOUSE_MODE_CAPTURED:
		camera.rotation.y -= event.relative.x * 0.003
		camera.rotation.x = clampf(camera.rotation.x - event.relative.y * 0.003, -1.55, 1.55)
