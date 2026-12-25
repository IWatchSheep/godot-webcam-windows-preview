cmake_minimum_required(VERSION 3.20)

project(godot_webcam_interface_core VERSION 0.1.0 LANGUAGES CXX)

include(CTest)

option(WEBCAM_BUILD_WINDOWS_BACKEND "Build the opt-in Windows Media Foundation backend" OFF)
option(WEBCAM_BUILD_GODOT_EXTENSION "Build the opt-in Godot 4.8 extension (needs the backend)" OFF)
set(WEBCAM_GODOT_CPP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/godot-cpp" CACHE PATH
    "Checkout of the pinned godot-cpp revision")

if(WEBCAM_BUILD_GODOT_EXTENSION)
    if(NOT WEBCAM_BUILD_WINDOWS_BACKEND)
        message(FATAL_ERROR "WEBCAM_BUILD_GODOT_EXTENSION requires WEBCAM_BUILD_WINDOWS_BACKEND.")
    endif()
    if(NOT EXISTS "${WEBCAM_GODOT_CPP_DIR}/CMakeLists.txt")
        message(FATAL_ERROR "godot-cpp was not found. See README.md for the pinned revision.")
    endif()
    set(GODOTCPP_API_VERSION "4.8" CACHE STRING "Godot API version")
    set(GODOTCPP_TARGET "template_debug" CACHE STRING "godot-cpp target")
    set(GODOTCPP_BUILD_PROFILE "${CMAKE_CURRENT_SOURCE_DIR}/extension/build_profile.json" CACHE PATH
        "Godot classes to bind")
    # The backend uses exceptions internally, and all linked code must agree on that.
    set(GODOTCPP_DISABLE_EXCEPTIONS OFF CACHE BOOL "Disable exceptions in godot-cpp")
    # godot-cpp also selects the static C++ runtime here, before the project's own targets.
    add_subdirectory("${WEBCAM_GODOT_CPP_DIR}" godot-cpp EXCLUDE_FROM_ALL)
endif()

add_library(webcam_core
    src/frame.cpp
    src/freshness.cpp
    src/latest_frame_mailbox.cpp
    src/synthetic_frame_source.cpp
)

target_include_directories(webcam_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_compile_features(webcam_core PUBLIC cxx_std_20)
set_target_properties(webcam_core PROPERTIES CXX_EXTENSIONS OFF)

if(MSVC)
    target_compile_options(webcam_core PRIVATE /W4 /WX)
else()
    target_compile_options(webcam_core PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()

add_library(webcam_color
    src/capture_mode.cpp
    src/color_format.cpp
    src/yuv_convert.cpp
)
target_link_libraries(webcam_color PUBLIC webcam_core)
set_target_properties(webcam_color PROPERTIES CXX_EXTENSIONS OFF)

if(MSVC)
    target_compile_options(webcam_color PRIVATE /W4 /WX /permissive- /EHsc)
else()
    target_compile_options(webcam_color PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()

if(WEBCAM_BUILD_WINDOWS_BACKEND)
    if(NOT WIN32)
        message(FATAL_ERROR "WEBCAM_BUILD_WINDOWS_BACKEND requires Windows.")
    endif()

    add_library(webcam_windows_backend
        src/media_foundation_format.cpp
        src/preview_platform.cpp
        src/windows_backend.cpp
        src/windows_media_foundation.cpp
    )
    target_include_directories(webcam_windows_backend
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    )
    target_link_libraries(webcam_windows_backend
        PUBLIC webcam_core webcam_color
        PRIVATE Mf Mfplat Mfreadwrite Mfuuid Ole32
    )
    target_compile_features(webcam_windows_backend PUBLIC cxx_std_20)
    set_target_properties(webcam_windows_backend PROPERTIES CXX_EXTENSIONS OFF)

    if(MSVC)
        target_compile_options(webcam_windows_backend PRIVATE /W4 /WX /permissive- /EHsc)
    else()
        target_compile_options(webcam_windows_backend PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()

    if(WEBCAM_BUILD_GODOT_EXTENSION)
        add_library(webcam_godot SHARED
            extension/module_pin.cpp
            extension/register_types.cpp
            extension/webcam_capture.cpp
        )
        target_link_libraries(webcam_godot PRIVATE webcam_windows_backend godot::cpp)
        target_compile_features(webcam_godot PRIVATE cxx_std_20)
        target_compile_options(webcam_godot PRIVATE /EHsc)
        set_target_properties(webcam_godot PROPERTIES
            CXX_EXTENSIONS OFF
            OUTPUT_NAME webcam_interface
            RUNTIME_OUTPUT_DIRECTORY
                "$<1:${CMAKE_CURRENT_SOURCE_DIR}/godot/addons/webcam_interface/bin>"
        )
    endif()

    if(BUILD_TESTING)
        find_package(Threads REQUIRED)

        # Each case runs in its own process, so CTest reports a hang by name.
        function(webcam_add_backend_tests target source)
            add_executable(${target} ${source})
            target_include_directories(${target} PRIVATE src)
            target_link_libraries(${target} PRIVATE
                webcam_windows_backend Threads::Threads Mfplat Mfuuid Ole32)
            target_compile_features(${target} PRIVATE cxx_std_20)
            set_target_properties(${target} PROPERTIES CXX_EXTENSIONS OFF)
            if(MSVC)
                target_compile_options(${target} PRIVATE /W4 /WX /permissive- /EHsc)
            else()
                target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Werror)
            endif()
            foreach(case IN LISTS ARGN)
                add_test(NAME ${case} COMMAND ${target} ${case})
                set_tests_properties(${case} PROPERTIES TIMEOUT 20)
            endforeach()
            add_test(NAME ${target}.registration
                COMMAND ${target} --check-registered ${ARGN})
        endfunction()

        webcam_add_backend_tests(webcam_windows_backend_tests
            tests/windows_backend_tests.cpp
            TC64.CatalogSyntheticWorker
            TC74.StartupFailureCleanup
            TC67.CallbackAndSynchronousFailures
            TC68.GapsAndFreshness
            TC70.AggregateBufferPreflight
            TC71.LockedFrameBoundsAndUnlock
            TC72.StopWithPendingRead
            TC74.PartialInitializationShutdown
            TC75.ReadLeaseAndFinalRelease
            TC77.StopDuringStarting
            TC78.AdmittedReadStopRace
            TC80.FlagsAndMediaChanges
            TC81.StaleSessionIsolation
            TC82.EarlyCallbackAndFailure
            TC85.DuplicateReadCallback
            TC86.EarlyOnFlush
            TC79.DestructionBarrier
            TC76.ThreadOwnership
            TC67.ErrorFlagBlocksFlush
            TC88.FlushAdmittedBeforeError
            TC73.MissingOnFlush
            TC87.FailedAndDuplicateFlush
            TC85.UnsolicitedCallbacks
            TC80.WrongStreamAndUnknownFlag
            TC75.FlushAndEventLeases
            TC75.FailedEvent
            TC74.CleanupFailures
            TC77.ExceptionsAndRetry
            TC64.AsynchronousEnumeration
            TC64.EnumerationFailureAndDestruction
            PATTERN.PreviewPlatform
            PATTERN.WithoutCameras
            PATTERN.StopRace
            TC68.SnapshotClock
        )
        webcam_add_backend_tests(webcam_media_foundation_adapter_tests
            tests/media_foundation_adapter_tests.cpp
            MF.TC64.EnumerationOwnership
            MF.TC65.StreamSelectionAndIndex
            MF.TC66.UnsupportedOutput
            MF.TC69.BorrowedAndOwnedReferences
            MF.TC71.BufferLayouts
            MF.TC92.MultipleBuffers
            MF.TC93.UnlockFailure
            MF.TC74.ReaderCreationFailure
            MF.TC74.SourceShutdownFailure
            MF.TC74.UnpluggedCamera
            MF.TC76.MfShutdownFailure
            MF.TC76.OwnerThread
            MF.TC76.WaitsForEarlierCapture
            MF.TC109.YuvFrames
            MF.TC100.DeclaredStride
            MF.TC104.ModeOrder
            MF.TC105.MjpegOutputs
            MF.TC106.TypeChange
            MF.TC107.InterlacePolicy
            MF.TC103.MetadataMapping
        )
        # Real Media Foundation reader and MJPEG decoder on generated files. No camera calls.
        webcam_add_backend_tests(webcam_media_file_tests
            tests/media_file_tests.cpp
            FILE.Yuy2
            FILE.Nv12
            FILE.Mjpeg
            FILE.AmbiguousScan
        )
        target_link_libraries(webcam_media_file_tests PRIVATE Mf Mfreadwrite Windowscodecs)
    endif()
endif()

if(BUILD_TESTING)
    find_package(Threads REQUIRED)

    add_executable(webcam_core_tests tests/test_main.cpp)
    target_link_libraries(webcam_core_tests PRIVATE webcam_core Threads::Threads)
    target_compile_features(webcam_core_tests PRIVATE cxx_std_20)
    set_target_properties(webcam_core_tests PROPERTIES CXX_EXTENSIONS OFF)

    if(MSVC)
        target_compile_options(webcam_core_tests PRIVATE /W4 /WX)
    else()
        target_compile_options(webcam_core_tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()

    add_test(NAME webcam_core_tests COMMAND webcam_core_tests)

    set(WEBCAM_YUV_TEST_CASES
        YUV.TC94.GreyLevels
        YUV.TC95.ExhaustiveMatrix
        YUV.TC96.Yuy2Vectors
        YUV.TC97.Nv12Vectors
        YUV.TC98.SwappedOrder
        YUV.TC99.Padding
        YUV.TC100.InvalidLayouts
        YUV.TC101.Nv12Geometry
        YUV.TC102.GuardedEdges
        YUV.TC103.MetadataPolicy
        YUV.TC112.Interpolation
        YUV.TC113.IndependentSiting
        YUV.TC114.TotalInputLimit
        YUV.TC115.PlaneOverlap
        YUV.TC104.ModeOrder
        YUV.TC107.ScanClasses
    )
    add_executable(webcam_yuv_tests tests/yuv_convert_tests.cpp)
    target_include_directories(webcam_yuv_tests PRIVATE src)
    target_link_libraries(webcam_yuv_tests PRIVATE webcam_color)
    set_target_properties(webcam_yuv_tests PROPERTIES CXX_EXTENSIONS OFF)
    if(MSVC)
        target_compile_options(webcam_yuv_tests PRIVATE /W4 /WX /permissive- /EHsc)
    else()
        target_compile_options(webcam_yuv_tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()
    foreach(case IN LISTS WEBCAM_YUV_TEST_CASES)
        add_test(NAME ${case} COMMAND webcam_yuv_tests ${case})
        set_tests_properties(${case} PROPERTIES TIMEOUT 60)
    endforeach()
    add_test(NAME webcam_yuv_tests.registration
        COMMAND webcam_yuv_tests --check-registered ${WEBCAM_YUV_TEST_CASES})
endif()
