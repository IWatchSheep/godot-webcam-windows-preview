# Development

## How it works

```text
Camera -> Media Foundation -> C++ colour conversion -> newest-frame slot -> Godot panel -> optional colour effect
```

| Folder | What it holds |
|---|---|
| `src/`, `include/` | Capture, colour conversion and frame handling in C++20. The core parts do not need Windows or Godot |
| `extension/` | The `WebcamCapture` class that Godot sees |
| `godot/addons/webcam_interface/` | The reusable preview panel. It does not change colours |
| `godot/demo/` | The demo, with its colour effects in a shader |
| `tests/`, `godot/tests/` | C++ and Godot tests |

Rules the code follows:

- Camera work runs on its own threads, so the game does not wait for the camera while it runs.
- Only the newest frame is kept. A slow game skips frames and does not build up a queue.
- Windows is asked for the camera's own video format. The project converts the colours itself, so the result is the same on every PC.
- A session counts as stopped only when Windows has released the camera. If that never happens, the status line names the step that is stuck.
- On exit, Godot waits up to 5 seconds for the camera to close.

## `WebcamCapture`

| Method | What it does |
|---|---|
| `refresh_devices(include_cameras)` | Starts listing cameras. The test pattern is always included |
| `get_catalog()` | Returns `state`, `message` and `devices` |
| `start(device_index, options)` | Starts a camera. Returns `false` if it cannot |
| `stop()` | Stops the camera without waiting |
| `get_status()` | Returns the state, message, picture freshness and video format |
| `take_image()` | Returns the newest `Image`, or `null` if there is nothing new |
| `get_last_sequence()` | Returns the number of the last frame taken |
| `get_last_error()` | Explains why the last call failed |

Options for `start`: `matrix` (`auto`, `bt601`, `bt709`), `range` (`auto`, `limited`, `full`), `smooth_chroma` (on by default) and `assume_progressive` (off by default).

## Tests

The tests use generated pictures and videos. They never list or open a real camera.

Build the project as described in the [README](../README.md), then run the C++ tests:

```powershell
ctest --test-dir build -C Release -j 3 --output-on-failure
```

Run the Godot tests:

```powershell
$godot = "C:\Godot\Godot_v4.8-stable_win64_console.exe"
New-Item -ItemType Directory -Force godot/.godot | Out-Null
Set-Content godot/.godot/extension_list.cfg "res://addons/webcam_interface/webcam_interface.gdextension"
& $godot --headless --path godot --import
& $godot --headless --path godot --script res://tests/run_tests.gd
```

Leave out `--headless` in the last command to check the colour effects in a real window as well.

Keep the `extension_list.cfg` step on a fresh copy. Without it, Godot 4.8 can crash on the first import.

To build only the portable core, leave out both `-DWEBCAM_...` options. After editing `extension/build_profile.json`, delete the `build` folder, because the Godot bindings are generated only once.

## Tested with

Windows 11, Godot 4.8, Visual Studio 2026 (MSVC 14.52), Windows SDK 10.0.26100, CMake 4.5 and Python 3.15.
