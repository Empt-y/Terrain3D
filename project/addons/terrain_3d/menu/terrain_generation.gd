# Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.
# Terrain Generation for Terrain3D
extends Node

const DialogUtil: Script = preload("res://addons/terrain_3d/src/dialog_util.gd")
const TERRAIN_GENERATION: String = "res://addons/terrain_3d/menu/terrain_generation.tscn"
const PREVIEW_SIZE: int = 256

var plugin: EditorPlugin
var dialog: ConfirmationDialog
var height_slider: HSlider
var frequency_slider: HSlider
var octaves_spin_box: SpinBox
var seed_spin_box: SpinBox
var region_count_spin_box: SpinBox
var region_size_option_button: OptionButton
var preview_material: ShaderMaterial
var preview_texture: NoiseTexture2D


func generate_terrain_popup() -> void:
	var terrain: Terrain3D = plugin.terrain
	if not terrain:
		push_error("Not connected terrain. Click the Terrain3D node first")
		return
	if terrain.dev_mode == Terrain3D.READ_ONLY:
		push_error("Terrain3D is in read only mode")
		return
	if terrain.is_streaming_active():
		push_error("Disable editor streaming before generating terrain, as all regions are replaced")
		return
	dialog = load(TERRAIN_GENERATION).instantiate()
	dialog.set_translation_domain(get_translation_domain())
	dialog.hide()
	
	# Nodes
	height_slider = dialog.get_node("%HeightSlider")
	frequency_slider = dialog.get_node("%FrequencySlider")
	octaves_spin_box = dialog.get_node("%OctavesSpinBox")
	seed_spin_box = dialog.get_node("%SeedSpinBox")
	region_count_spin_box = dialog.get_node("%RegionCountSpinBox")
	region_size_option_button = dialog.get_node("%RegionSizeOptionButton")
	preview_material = dialog.get_node("%MeshInstance3D").mesh.material
	preview_texture = NoiseTexture2D.new()
	preview_texture.width = PREVIEW_SIZE
	preview_texture.height = PREVIEW_SIZE
	preview_texture.normalize = false # As generated
	preview_material.set_shader_parameter("noise", preview_texture)
	
	# Signals
	for control: Range in [ height_slider, frequency_slider, octaves_spin_box, seed_spin_box, region_count_spin_box ]:
		control.value_changed.connect(_on_setting_changed)
	var size_id: int = region_size_option_button.get_item_index(terrain.region_size)
	if size_id >= 0:
		region_size_option_button.select(size_id)
	region_size_option_button.item_selected.connect(_on_setting_changed)
	dialog.confirmed.connect(_on_confirmed)
	dialog.canceled.connect(_on_close_requested)
	_on_setting_changed(0)
	
	# Popup
	EditorInterface.popup_dialog_centered(dialog)


func _on_close_requested() -> void:
	DialogUtil.free_dialog(dialog)
	dialog = null


func _on_confirmed() -> void:
	var terrain: Terrain3D = plugin.terrain
	var noise: FastNoiseLite = _create_noise()
	var height: float = height_slider.value
	var regions: int = int(region_count_spin_box.value)
	var region_size: int = region_size_option_button.get_selected_id()
	_on_close_requested()
	if not terrain:
		return
	var count: int = terrain.data.get_region_count()
	if count == 0:
		generate(terrain, noise, height, regions, region_size)
		return
	
	var confirm := ConfirmationDialog.new()
	confirm.title = "Replace Terrain"
	confirm.ok_button_text = "Delete and Generate"
	confirm.dialog_text = tr("This deletes all %d regions of this terrain, including their sculpting, painting, and " + \
		"meshes, and clears the undo history of this scene.\n\nThe files in %s are replaced when you save the " + \
		"scene. Until then, reload the scene without saving to restore them.") % \
		[ count, terrain.data_directory if terrain.data_directory else "the data directory" ]
	confirm.dialog_autowrap = true
	confirm.set_translation_domain(get_translation_domain())
	confirm.min_size = Vector2i(500, 200) * EditorInterface.get_editor_scale()
	confirm.confirmed.connect(func():
		if is_instance_valid(terrain):
			generate(terrain, noise, height, regions, region_size)
		DialogUtil.free_dialog(confirm))
	confirm.canceled.connect(DialogUtil.free_dialog.bind(confirm))
	EditorInterface.popup_dialog_centered(confirm)


func _on_setting_changed(_value: float) -> void:
	# The preview has fewer pixels, so sample them further apart
	var width: float = region_count_spin_box.value * region_size_option_button.get_selected_id()
	var noise: FastNoiseLite = _create_noise()
	noise.frequency *= width / PREVIEW_SIZE
	var start: float = _get_first_region(int(region_count_spin_box.value)) / region_count_spin_box.value * PREVIEW_SIZE
	noise.offset = Vector3(start, start, 0.0)
	preview_texture.noise = noise
	preview_material.set_shader_parameter("height_scale", height_slider.value / width)
	height_slider.tooltip_text = "%.0fm" % height_slider.value
	frequency_slider.tooltip_text = str(frequency_slider.value)


func _create_noise() -> FastNoiseLite:
	var noise := FastNoiseLite.new()
	noise.seed = int(seed_spin_box.value)
	noise.frequency = frequency_slider.value
	noise.fractal_octaves = int(octaves_spin_box.value)
	return noise


# Centers the regions on the origin, or the closest to it for odd numbers
func _get_first_region(p_regions: int) -> int:
	return -(p_regions / 2)


## Replaces all regions with a square of p_regions * p_regions, with heights from 0 to p_height
func generate(p_terrain: Terrain3D, p_noise: Noise, p_height: float, p_regions: int, p_region_size: int) -> void:
	var data: Terrain3DData = p_terrain.data
	for region: Terrain3DRegion in data.get_regions_active():
		data.remove_region(region, false)
	data.update_maps(Terrain3DRegion.TYPE_MAX, true, false)
	p_terrain.instancer.update_mmis(-1, Vector2i.MAX, true)
	data.change_region_size(p_region_size)
	
	# Sample noise directly, as noise images only have 256 heights
	var first: int = _get_first_region(p_regions)
	var images: Array[Image]
	images.resize(p_regions * p_regions)
	var create_image: Callable = func(p_index: int) -> void:
		var origin: Vector2i = Vector2i(first + p_index % p_regions, first + p_index / p_regions) * p_region_size
		var heights := PackedFloat32Array()
		heights.resize(p_region_size * p_region_size)
		var i: int = 0
		for y in range(origin.y, origin.y + p_region_size):
			for x in range(origin.x, origin.x + p_region_size):
				heights[i] = p_noise.get_noise_2d(x, y) * 0.5 + 0.5
				i += 1
		images[p_index] = Image.create_from_data(p_region_size, p_region_size, false, Image.FORMAT_RF, heights.to_byte_array())
	WorkerThreadPool.wait_for_group_task_completion(WorkerThreadPool.add_group_task(create_image, images.size()))
	for i in images.size():
		var loc := Vector2i(first + i % p_regions, first + i / p_regions)
		data.import_images([ images[i], null, null ], data.vgrid_to_world(loc * p_region_size), 0.0, p_height)
	
	# Previous edits apply to regions that no longer exist
	var undo_redo: EditorUndoRedoManager = plugin.get_undo_redo()
	undo_redo.clear_history(undo_redo.get_object_history_id(p_terrain))
	EditorInterface.mark_scene_as_unsaved()
	print("Terrain3D generated %d regions" % (p_regions * p_regions))
