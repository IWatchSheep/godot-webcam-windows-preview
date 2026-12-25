# Godot Webcam Preview for Windows

Shows a live webcam picture inside Godot 4.8 on Windows. It is a C++ extension with a ready-made preview panel, plus a small demo with colour effects.

- Lists your cameras and starts or stops the one you choose
- Reads YUY2, NV12, MJPEG and RGB32 video through Windows Media Foundation
- Recovers when a camera is unplugged, so you can plug it back in and start again
- Has a built-in test pattern, so you can try it without a camera
- Never saves or sends pictures, and does not use the microphone

The camera stays off until you press **Start**.

## What you need

- Windows 11, 64-bit
- [Godot 4.8](https://godotengine.org/download/windows/) (standard version)

## Download it ready-built

Get the ZIP from the [latest release](https://github.com/IWatchSheep/godot-webcam-windows-preview/releases/latest), extract it, and go to [Run the demo](#run-the-demo). Choose the file ending in `windows-x64.zip`. The green **Code** button and the "Source code" files do not include the built extension. The files are not digitally signed, so Windows may show a warning.

## Build it yourself

You only need this if you want to change the C++ code. You also need:

- Visual Studio with the **Desktop development with C++** tools
- [CMake](https://cmake.org/download/) 3.20 or newer, [Git](https://git-scm.com/) and [Python 3](https://www.python.org/)

Open PowerShell in the project folder and run:

```powershell
git init third_party/godot-cpp
git -C third_party/godot-cpp fetch --depth 1 https://github.com/godotengine/godot-cpp.git 7d69bf214ce5f4bd2a75ce9047f606bdd536e679
git -C third_party/godot-cpp checkout FETCH_HEAD

cmake -S . -B build -A x64 -DWEBCAM_BUILD_WINDOWS_BACKEND=ON -DWEBCAM_BUILD_GODOT_EXTENSION=ON
cmake --build build --config Release --parallel
```

## Run the demo

Double-click `run_webcam_demo.bat`. It expects Godot at `C:\Godot\Godot_v4.8-stable_win64.exe`. If yours is somewhere else, set the `GODOT` environment variable to its full path, or edit that line in the file.

Use this file for the first run, not the Godot editor. Godot 4.8 can crash the first time it finds a new extension, and the file works around that.

1. Press **Start** to see the test pattern.
2. For your webcam, press **Stop**, then **Find cameras**. Choose your camera and press **Start**.

## If there is no picture

| What you see | What to do |
|---|---|
| A message about interlaced video | Tick **Assume progressive** and press **Start** again. Some webcams mark normal video as interlaced by mistake |
| The camera is busy or will not start | Close other programs that use it, such as Windows Camera |
| Black looks grey, or dark areas lose detail | Press **Stop** and try another **Range** |
| Skin or other colours look slightly wrong | Press **Stop** and try another **Matrix** |

## Use it in your own project

Copy `godot/addons/webcam_interface` into your project's `addons` folder, including the built `bin` folder.

**Before you open the project in Godot**, add this line to `.godot/extension_list.cfg` in your project. Create the folder and file if they do not exist, and keep any lines already there:

```text
res://addons/webcam_interface/webcam_interface.gdextension
```

Without it, Godot 4.8 can crash the first time it finds the new extension. This is a Godot bug that also happens with an extension that does nothing. If it does crash, open the project again and it should work.

Then add `webcam_preview.tscn` to a scene, or use the `WebcamCapture` class yourself:

```gdscript
extends TextureRect

var capture := WebcamCapture.new()
var started := false
var next_try := 0

func _process(_delta: float) -> void:
	if not started:
		find_and_start()
	var image := capture.take_image()  # null when there is no new picture
	if image != null:
		texture = ImageTexture.create_from_image(image)

func find_and_start() -> void:
	var catalog := capture.get_catalog()
	if catalog.state == "in_progress":
		return
	if catalog.devices.size() > 1:  # the last entry is always the test pattern
		started = capture.start(0, {"assume_progressive": true})
	elif Time.get_ticks_msec() >= next_try:
		next_try = Time.get_ticks_msec() + 1000
		capture.refresh_devices(true)  # true lists real cameras; false lists only the test pattern

func _exit_tree() -> void:
	capture.stop()
```

This short example starts the first camera by itself, and looks again every second until it finds one. In a real program, let people choose when their camera turns on.

## Good to know

- Tested on one PC with one USB webcam (640x480, YUY2, 30 fps). NV12 and MJPEG were tested with generated video files, and RGB32 with simulated frames, not with real cameras.
- It prefers 640x480. If the camera does not offer it, it picks another size.
- The camera stays on while the panel is hidden or the game is paused. Call `stop()` on the `WebcamCapture` object, or `stop_capture()` on the panel, to turn it off.
- One camera at a time. No sound, recording or deinterlacing.
- Works in an exported (standalone) Windows game, tested with the demo and the same webcam. Godot puts `webcam_interface.dll` next to the game, so keep them together. Godot does not copy `THIRD_PARTY_NOTICES.txt` when it exports, so add that file yourself before you share the game.
- Speed has not been measured or tuned yet.

See [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md) for how it works and how to run the tests.

## Licence

This project is released into the public domain under [The Unlicense](LICENSE). You can use, change, share and sell it freely, and you do not have to give credit.

The built extension also includes code from [godot-cpp](https://github.com/godotengine/godot-cpp), which uses the MIT licence. Keep [THIRD_PARTY_NOTICES.txt](godot/addons/webcam_interface/THIRD_PARTY_NOTICES.txt) with any copy of the built extension.
