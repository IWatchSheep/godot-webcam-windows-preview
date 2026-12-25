extends SceneTree
## Offline checks using only the built-in test pattern. Never lists or opens a camera.
## With a real renderer it also checks the colour effects and saves a screenshot when asked:
##   godot --path godot --script res://tests/run_tests.gd -- <folder for screenshots>

const TIMEOUT_MS := 8000
# Centres of the white, green, red and blue bars, with their exact converted colours.
const BARS := {40: [255, 255, 255], 280: [0, 255, 1], 440: [254, 0, 0], 520: [0, 0, 255]}

var _failures := 0


func _initialize() -> void:
	_run.call_deferred()


func check(condition: bool, what: String) -> void:
	print(("[PASS] " if condition else "[FAIL] ") + what)
	if not condition:
		_failures += 1


func wait_for(condition: Callable) -> bool:
	var deadline := Time.get_ticks_msec() + TIMEOUT_MS
	while not condition.call():
		if Time.get_ticks_msec() > deadline:
			return false
		await process_frame
	return true


func close(color: Color, expected: Array, tolerance: int = 0) -> bool:
	return absi(color.r8 - expected[0]) <= tolerance and absi(color.g8 - expected[1]) <= tolerance \
		and absi(color.b8 - expected[2]) <= tolerance


func _run() -> void:
	await _test_extension()
	await _test_scene()
	print("Godot tests finished with %d failure(s)." % _failures)
	quit(0 if _failures == 0 else 1)


func _test_extension() -> void:
	var capture := WebcamCapture.new()
	check(capture.get_status().state == "idle", "capture is idle at first")
	check(not capture.start(0), "start without a device list is refused")
	check(capture.get_last_error() != "", "the refusal has a message")
	check(capture.refresh_devices(false), "the device list can be requested")
	check(await wait_for(func() -> bool: return capture.get_catalog().state == "ready"),
		"the device list arrives")
	check(capture.get_catalog().devices == ["Test pattern (no camera)"], "only the test pattern is listed")
	check(not capture.start(0, {"matrix": "wrong"}), "an unknown option is refused")
	check(not capture.start(0, {"assume_progresive": true}), "a misspelled option name is refused")
	check(capture.get_last_error() != "", "the misspelled name has a message")

	for round_number in 2:
		check(capture.start(0, {"matrix": "bt601"}), "the test pattern starts")
		var images: Array[Image] = []
		check(await wait_for(func() -> bool:
			var image := capture.take_image()
			if image != null:
				images.append(image)
			return images.size() >= 5), "frames keep arriving")
		var image: Image = images[-1]
		check(image.get_size() == Vector2i(640, 480), "the frame size is 640x480")
		var exact := true
		for x: int in BARS:
			exact = exact and close(image.get_pixel(x, 100), BARS[x])
		check(exact, "the bar colours are exact")
		var status := capture.get_status()
		check(status.state == "running" and status.freshness == "fresh", "the status is running and fresh")
		check(status.format.matrix_origin == "chosen", "a chosen matrix is reported as chosen")
		capture.stop()
		check(await wait_for(func() -> bool: return capture.get_status().state == "idle"),
			"capture stops cleanly")
		check(capture.take_image() == null, "no old frame is available after stop")

	# Dropping a running capture must not freeze or crash the game.
	capture.start(0)
	await wait_for(func() -> bool: return capture.get_status().state == "running")
	var before := Time.get_ticks_msec()
	capture = null
	check(Time.get_ticks_msec() - before < 200, "releasing a running capture does not block")


func _test_scene() -> void:
	var main: Control = load("res://demo/main.tscn").instantiate()
	root.add_child(main)
	var preview: WebcamPreview = main.preview
	check(await wait_for(func() -> bool: return preview._devices.item_count == 1),
		"at launch the panel lists only the test pattern")
	check(preview.capture.get_status().state == "idle", "launching the demo starts nothing")
	preview._start.pressed.emit()
	check(await wait_for(func() -> bool: return preview.view.texture != null), "Start shows a picture")
	if DisplayServer.get_name() != "headless":
		await _test_effects(main, preview)
	preview._stop.pressed.emit()
	check(preview.view.texture == null, "Stop removes the picture at once")
	check(await wait_for(func() -> bool: return preview.capture.get_status().state == "idle"),
		"the panel returns to idle")
	_test_device_choice(preview)
	main.queue_free()
	await process_frame


## Uses made-up names only. Nothing here is started.
func _test_device_choice(preview: WebcamPreview) -> void:
	var devices := preview._devices
	preview._show_devices(["Camera 1", "Camera 2", "Test pattern"])
	check(devices.selected == 0, "the first camera is chosen when cameras first appear")
	devices.select(1)
	preview._show_devices(["Camera 1", "Camera 2", "Test pattern"])
	check(devices.selected == 1, "listing again keeps the chosen camera")
	preview._show_devices(["Camera 0", "Camera 1", "Camera 2", "Test pattern"])
	check(devices.selected == 2, "the choice follows the camera's name")
	preview._show_devices(["Test pattern"])
	preview._show_devices(["Camera 1", "Camera 2", "Test pattern"])
	check(devices.selected == 1, "the choice survives a failed listing")
	preview._show_devices(["Same", "Same", "Test pattern"])
	devices.select(1)
	preview._show_devices(["Same", "Same", "Test pattern"])
	check(devices.selected == 1, "two cameras with one name are not mixed up")


func _test_effects(main: Control, preview: WebcamPreview) -> void:
	var folder := OS.get_cmdline_user_args()
	for effect in 3:
		main.set_effect(effect)
		for i in 3:
			await process_frame
		await RenderingServer.frame_post_draw
		var screen := root.get_texture().get_image()
		var area := preview.view.get_global_rect()
		var scale := minf(area.size.x / 640.0, area.size.y / 480.0)
		var origin := area.get_center() - Vector2(640, 480) * scale / 2.0
		var correct := true
		for x: int in BARS:
			var expected: Array = BARS[x].duplicate()
			var high: int = expected.max()
			var low: int = expected.min()
			for channel in 3:
				if effect == 1:
					expected[channel] = 255 - expected[channel]
				elif effect == 2:
					expected[channel] += 255 - high - low
			correct = correct and close(
				screen.get_pixelv(Vector2i(origin + Vector2(x, 100) * scale)), expected, 1)
		check(correct, "effect %d shows the right colours on screen" % effect)
		if not folder.is_empty():
			screen.save_png(folder[0].path_join("effect_%d.png" % effect))
