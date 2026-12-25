// Kept apart from the Godot headers because windows.h defines conflicting macros.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

// Keeps this DLL loaded until the process ends, so a late camera callback never runs freed code.
bool pin_extension_module() noexcept {
    static int anchor{};
    HMODULE module{};
    return GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
        reinterpret_cast<LPCWSTR>(&anchor), &module) != FALSE;
}
