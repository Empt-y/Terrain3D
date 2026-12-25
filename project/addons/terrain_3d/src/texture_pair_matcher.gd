# Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.
# Matches albedo texture files to their normal map sibling by filename convention
extends RefCounted
class_name Terrain3DTexturePairMatcher

# Role tokens are matched as whole underscore-delimited segments, wherever they occur in the
# filename -- e.g. both "rock_albedo.png" (role at the end) and "rock_packed_albedo_height.png"
# (role in the middle, followed by extra channel info) are recognized.
const ALBEDO_KEYWORDS: PackedStringArray = [
	"albedo", "alb", "basecolor", "diffuse", "diff", "color", "col",
]
const NORMAL_KEYWORDS: PackedStringArray = [ "normal", "nrm", "norm", "n", "nml" ]

# Matches the extensions accepted by channel_packer_dragdrop.gd
const IMAGE_EXTENSIONS: PackedStringArray = [
	"png", "bmp", "exr", "hdr", "jpg", "jpeg", "tga", "svg", "webp", "ktx", "dds",
]


# Splits a filename stem into lowercase underscore-delimited segments, normalizing the
# two-segment "base_color" spelling to the single token "basecolor" first.
static func _segments(p_stem: String) -> PackedStringArray:
	var normalized: String = p_stem.to_lower().replace("base_color", "basecolor")
	return normalized.split("_")


# Returns the index of the first segment matching a keyword in p_keywords, or -1.
static func _find_role_index(p_segments: PackedStringArray, p_keywords: PackedStringArray) -> int:
	for i in p_segments.size():
		if p_keywords.has(p_segments[i]):
			return i
	return -1


# Returns true if any segment of p_path's filename matches a keyword in p_keywords.
static func _has_role(p_path: String, p_keywords: PackedStringArray) -> bool:
	return _find_role_index(_segments(p_path.get_file().get_basename()), p_keywords) != -1


# Returns a directory+prefix key with the role token and everything after it stripped, so that
# "dir/rock_packed_albedo_height" and "dir/rock_packed_normal_roughness" both normalize to
# "dir/rock_packed". Files with no recognized role token return their full stem unchanged.
static func _base_key(p_path: String) -> String:
	var dir: String = p_path.get_base_dir()
	var segments: PackedStringArray = _segments(p_path.get_file().get_basename())
	var role_index: int = _find_role_index(segments, ALBEDO_KEYWORDS)
	if role_index == -1:
		role_index = _find_role_index(segments, NORMAL_KEYWORDS)
	if role_index == -1:
		return dir.path_join("_".join(segments))
	return dir.path_join("_".join(segments.slice(0, role_index)))


# Given an absolute/res:// path to an albedo image, looks in the same directory for a sibling
# file that shares its base key and carries a normal-map role token. Returns the sibling path,
# or "" if none is found.
static func find_normal_sibling(p_albedo_path: String) -> String:
	var dir_path: String = p_albedo_path.get_base_dir()
	var dir: DirAccess = DirAccess.open(dir_path)
	if not dir:
		return ""

	var target_key: String = _base_key(p_albedo_path)
	dir.list_dir_begin()
	var file_name: String = dir.get_next()
	while file_name != "":
		if not dir.current_is_dir() and IMAGE_EXTENSIONS.has(file_name.get_extension().to_lower()):
			var candidate_path: String = dir_path.path_join(file_name)
			if candidate_path != p_albedo_path \
					and _base_key(candidate_path) == target_key \
					and _has_role(candidate_path, NORMAL_KEYWORDS):
				dir.list_dir_end()
				return candidate_path
		file_name = dir.get_next()
	dir.list_dir_end()
	return ""


# Adds a file to the albedo or normal side of a list of { "albedo": String, "normal": String }, where
# either may be empty. It joins the first row that has a match and lacks this side, otherwise a new row.
# The side is never changed based on the filename.
static func add_to_rows(p_rows: Array[Dictionary], p_side: String, p_file: String) -> void:
	var other_side: String = "normal" if p_side == "albedo" else "albedo"
	for row: Dictionary in p_rows:
		if row[p_side] == p_file:
			return
	for row: Dictionary in p_rows:
		if row[p_side] == "" and row[other_side] != "" and _base_key(row[other_side]) == _base_key(p_file):
			row[p_side] = p_file
			return
	var new_row: Dictionary = { "albedo": "", "normal": "" }
	new_row[p_side] = p_file
	p_rows.push_back(new_row)


# Returns a texture asset, or null if the albedo file isn't a texture
static func create_asset(p_albedo_path: String, p_normal_path: String) -> Terrain3DTextureAsset:
	var albedo: Texture2D = load(p_albedo_path) as Texture2D
	if not albedo:
		return null
	var ta := Terrain3DTextureAsset.new()
	ta.set_albedo_texture(albedo)
	if p_normal_path:
		var normal: Texture2D = load(p_normal_path) as Texture2D
		if normal:
			ta.set_normal_texture(normal)
	return ta
