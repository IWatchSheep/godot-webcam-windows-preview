extends Control
## Demonstration layer: adds GPU colour effects on top of the neutral webcam preview.

@onready var preview: WebcamPreview = %Preview
@onready var effect_choice: OptionButton = %Effect
@onready var strength: HSlider = %Strength

var _material := ShaderMaterial.new()


func _ready() -> void:
	_material.shader = preload("res://demo/colour_effect.gdshader")
	preview.view.material = _material
	effect_choice.item_selected.connect(set_effect)
	strength.value_changed.connect(func(value: float) -> void:
		_material.set_shader_parameter("strength", value))


func set_effect(index: int) -> void:
	effect_choice.select(index)
	_material.set_shader_parameter("effect", index)
