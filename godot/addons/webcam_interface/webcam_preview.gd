class_name WebcamPreview
extends Control
## Colour-neutral camera preview. The camera starts only when Start is pressed.

const MATRIX_CHOICES: Array[String] = ["auto", "bt601", "bt709"]
const RANGE_CHOICES: Array[String] = ["auto", "limited", "full"]

@onready var view: TextureRect = %View
@onready var _devices: OptionButton = %Devices
@onready var _find: Button = %Find
@onready var _start: Button = %Start
@onready var _stop: Button = %Stop
@onready var _matrix: OptionButton = %Matrix
@onready var _range: OptionButton = %Range
@onready var _assume_progressive: CheckBox = %AssumeProgressive
@onready var _smooth: CheckBox = %Smooth
@onready var _signal_text: Label = %SignalText
@onready var _status: Label = %Status
@onready var _format: Label = %Format

var capture := WebcamCapture.new()
var _texture: ImageTexture
var _waiting_for_devices := false
var _notice := ""
var _last_choice := ""
var _last_index := -1


func _ready() -> void:
	_find.pressed.connect(find_devices.bind(true))
	_start.pressed.connect(start_capture)
	_stop.pressed.connect(stop_capture)
	# At launch only the built-in test pattern is listed. Windows is not asked for cameras.
	find_devices(false)


func _exit_tree() -> void:
	capture.stop()


func find_devices(include_cameras: bool) -> void:
	_notice = ""
	if capture.refresh_devices(include_cameras):
		_waiting_for_devices = true
	else:
		_notice = capture.get_last_error()


func start_capture() -> void:
	_notice = ""
	_clear_picture()
	var options := {
		"matrix": MATRIX_CHOICES[_matrix.selected],
		"range": RANGE_CHOICES[_range.selected],
		"assume_progressive": _assume_progressive.button_pressed,
		"smooth_chroma": _smooth.button_pressed,
	}
	if not capture.start(_devices.selected, options):
		_notice = capture.get_last_error()


func stop_capture() -> void:
	capture.stop()
	_clear_picture()


func _process(_delta: float) -> void:
	if _waiting_for_devices:
		_update_devices()
	var status := capture.get_status()
	_update_picture(status)
	_update_labels(status)


func _update_devices() -> void:
	var catalog := capture.get_catalog()
	if catalog.state == "in_progress":
		return
	_waiting_for_devices = false
	_show_devices(catalog.devices)
	# The test pattern can be ready even though the cameras could not be listed.
	if catalog.state == "failed" or catalog.message != "":
		_notice = "Could not list cameras. " + str(catalog.message)


## Fills the list and keeps the earlier choice if that device is still there.
func _show_devices(names: Array) -> void:
	# A list with only the test pattern offered no choice, so there is nothing to remember.
	if _devices.item_count > 1 and _devices.selected >= 0:
		_last_index = _devices.selected
		_last_choice = _devices.get_item_text(_last_index)
	_devices.clear()
	for device_name: String in names:
		_devices.add_item(device_name)
	# Two cameras can share a name, so the same place in the list is tried first.
	var index := names.find(_last_choice, maxi(_last_index, 0))
	if index != _last_index:
		index = names.find(_last_choice)
	if index >= 0:
		_devices.select(index)


func _update_picture(status: Dictionary) -> void:
	var image := capture.take_image()
	if status.state != "running" or status.freshness != "fresh":
		# Never leave an old picture on screen as if it were live.
		_clear_picture()
		return
	if image == null:
		return
	if _texture == null or Vector2i(_texture.get_size()) != image.get_size():
		_texture = ImageTexture.create_from_image(image)
	else:
		_texture.update(image)
	view.texture = _texture


func _clear_picture() -> void:
	view.texture = null


func _update_labels(status: Dictionary) -> void:
	var busy: bool = status.state in ["starting", "running", "stopping"]
	_find.disabled = busy or _waiting_for_devices
	_start.disabled = busy or _waiting_for_devices or _devices.item_count == 0
	_stop.disabled = not status.state in ["starting", "running"]
	for control: BaseButton in [_devices, _matrix, _range, _assume_progressive, _smooth]:
		control.disabled = busy

	var text: String = "Status: " + str(status.state).capitalize()
	if status.state == "error" or status.message != "":
		text += " - " + str(status.message)
	if _notice != "":
		text += "\n" + _notice
	_status.text = text

	_signal_text.visible = view.texture == null
	match [status.state, status.get("freshness", "")]:
		["running", "stale"]:
			_signal_text.text = "No signal for %.1f seconds" % (status.frame_age_ms / 1000.0)
		["running", "no_frame"]:
			_signal_text.text = "No frame received"
		["running", _], ["starting", _]:
			_signal_text.text = "Waiting for the first frame"
		["idle", _]:
			if _devices.item_count > 1:
				_signal_text.text = "Camera is off\n\nChoose a camera in the list, then press Start."
			else:
				_signal_text.text = "Camera is off\n\nPress Start to see the test pattern.\nFor your webcam: press Find cameras, choose it in the list, then press Start."
		["stopping", _]:
			_signal_text.text = "Stopping the camera"
		["error", _]:
			_signal_text.text = "No picture. The reason is shown below."
		_:
			_signal_text.text = "Camera is off"
	_format.text = _describe_format(status.get("format", {}))


func _describe_format(format: Dictionary) -> String:
	if format.is_empty():
		return ""
	var rate := "unknown rate"
	if format.frames_per_second > 0.0:
		rate = "%.2f fps" % format.frames_per_second
	var text := "%d x %d, %s, %s" % [format.width, format.height, rate, format.camera_format]
	if format.delivered_format != format.camera_format:
		text += " decoded to " + format.delivered_format
	if format.has("matrix"):
		text += "\nColour: %s (%s), %s range (%s)" % [
			format.matrix, format.matrix_origin, format.range, format.range_origin]
	if format.progressive_assumed:
		text += "\nAssume progressive is on: interlace marks on frames are ignored"
	return text
