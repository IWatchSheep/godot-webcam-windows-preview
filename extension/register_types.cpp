#include "webcam_capture.hpp"

#include <gdextension_interface.h>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/core/error_macros.hpp>
#include <godot_cpp/godot.hpp>

bool pin_extension_module() noexcept;

namespace {

void initialize_webcam(godot::ModuleInitializationLevel level) {
    if (level != godot::MODULE_INITIALIZATION_LEVEL_SCENE) {
        return;
    }
    ERR_FAIL_COND_MSG(!pin_extension_module(), "Webcam extension could not be kept loaded safely.");
    GDREGISTER_CLASS(WebcamCapture);
}

void terminate_webcam(godot::ModuleInitializationLevel level) {
    if (level == godot::MODULE_INITIALIZATION_LEVEL_SCENE) {
        WebcamCapture::finish_retired_services();
    }
}

} // namespace

extern "C" GDExtensionBool GDE_EXPORT webcam_interface_init(
    GDExtensionInterfaceGetProcAddress get_proc_address,
    GDExtensionClassLibraryPtr library,
    GDExtensionInitialization* initialization) {
    godot::GDExtensionBinding::InitObject init(get_proc_address, library, initialization);
    init.register_initializer(initialize_webcam);
    init.register_terminator(terminate_webcam);
    init.set_minimum_library_initialization_level(godot::MODULE_INITIALIZATION_LEVEL_SCENE);
    return init.init();
}
