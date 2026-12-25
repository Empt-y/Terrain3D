# Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.
# Preview for the terrain generation dialog. Drag to orbit, scroll to zoom
@tool
extends SubViewportContainer

@onready var pivot_yaw: Node3D = $SubViewport/CameraPivotYaw
@onready var pivot_pitch: Node3D = $SubViewport/CameraPivotYaw/CameraPivotPitch
@onready var camera: Camera3D = $SubViewport/CameraPivotYaw/CameraPivotPitch/PreviewCamera3D


func _gui_input(p_event: InputEvent) -> void:
	if p_event is InputEventMouseButton and p_event.is_pressed():
		if p_event.button_index == MOUSE_BUTTON_WHEEL_UP:
			camera.position.z = maxf(camera.position.z * 0.9, 0.2)
		elif p_event.button_index == MOUSE_BUTTON_WHEEL_DOWN:
			camera.position.z = minf(camera.position.z * 1.1, 5.0)
	elif p_event is InputEventMouseMotion and \
			p_event.button_mask & (MOUSE_BUTTON_MASK_LEFT | MOUSE_BUTTON_MASK_MIDDLE):
		pivot_yaw.rotate_y(-p_event.relative.x * 0.01)
		pivot_pitch.rotation.x = clampf(pivot_pitch.rotation.x - p_event.relative.y * 0.01, -PI * 0.5, 0.0)
