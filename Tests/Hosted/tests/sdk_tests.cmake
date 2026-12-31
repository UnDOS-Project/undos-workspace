
add_library(SDKGuiHosted STATIC
    ../../../userspace-base/SDK/GUI/windows.c
    ../../../userspace-base/SDK/GUI/windows_core.c
    ../../../userspace-base/SDK/GUI/windows_message.c
    ../../../userspace-base/SDK/GUI/windows_paint.c
    ../../../userspace-base/SDK/GUI/gdi.c
    ../../../userspace-base/SDK/GUI/bitmap.c
    ../../../userspace-base/SDK/GUI/resource.c
    ../../../userspace-base/SDK/GUI/menu.c
    ../../../userspace-base/SDK/GUI/windows_tree.c
    ../../../userspace-base/SDK/GUI/input.c
    ../../../userspace-base/SDK/GUI/mdi.c
    ../../../userspace-base/SDK/GUI/file.c
    ../../../userspace-base/SDK/GUI/shell.c
    ../../../userspace-base/SDK/GUI/kernel32_string.c
    ../../../userspace-base/SDK/GUI/kernel32_thread.c
    ../../../userspace-base/SDK/GUI/user32_helpers.c
    ../../../userspace-base/SDK/GUI/dialog.c
    ../../../userspace-base/SDK/GUI/controls/common.c
    ../../../userspace-base/SDK/GUI/controls/button.c
    ../../../userspace-base/SDK/GUI/controls/static.c
    ../../../userspace-base/SDK/GUI/controls/edit.c
    ../../../userspace-base/SDK/GUI/controls/listbox.c
    ../../../userspace-base/SDK/GUI/controls/scrollbar.c
    ../../../userspace-base/SDK/GUI/utf8.c
    ../../../userspace-base/SDK/GUI/ui.c)
target_include_directories(SDKGuiHosted PUBLIC
    ../../../userspace-base/SDK/GUI/include ../../../userspace-base/SDK/GUI ../../../userspace-base/CRT/include)
target_compile_definitions(SDKGuiHosted PRIVATE UNDOSGUI_TESTING)
set_target_properties(SDKGuiHosted PROPERTIES
    C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(SDKGuiHosted PRIVATE
    $<$<COMPILE_LANGUAGE:C>:-Wall;-Wextra;-Werror>)
target_link_libraries(SDKGuiHosted PUBLIC KernelUserlandShared)

add_executable(SDKGuiTests
    ../../../userspace-base/SDK/tests/sdk_gui_test.cpp
    ../../../userspace-base/SDK/tests/sdk_invalidation_test.cpp)
target_link_libraries(SDKGuiTests PRIVATE SDKGuiHosted Catch2::Catch2WithMain)
catch_discover_tests(SDKGuiTests PROPERTIES LABELS sdk)

if (NOT UNDOS_SDK_TESTS_ONLY)
    add_executable(FileManagerResourceTests
        filemanager_resource_test.cpp ../../../userspace-apps/FileManager/undos/resources.c)
    target_include_directories(FileManagerResourceTests PRIVATE ../../../userspace-base/SDK/tests)
    target_link_libraries(FileManagerResourceTests PRIVATE SDKGuiHosted Catch2::Catch2WithMain)
    catch_discover_tests(FileManagerResourceTests PROPERTIES LABELS "application;integration")
endif ()

# UnDOS::Audio ring rules (header-only, shared with AUDIOEN.ELF).
add_executable(AudioRingTests ../../../userspace-base/SDK/tests/audio_ring_test.cpp)
target_include_directories(AudioRingTests PRIVATE ../../../userspace-base/SDK/Audio/include)
target_link_libraries(AudioRingTests PRIVATE Catch2::Catch2WithMain)
catch_discover_tests(AudioRingTests PROPERTIES LABELS sdk)

if (NOT UNDOS_SDK_TESTS_ONLY)
    # AUDIOEN.ELF mixer (HAL-free: conversion, resampling, volume, saturation).
    add_executable(AudioMixerTests audio_mixer_test.cpp ../../../userspace-apps/AudioEngine/mixer.cpp)
    target_include_directories(AudioMixerTests PRIVATE ../../../userspace-base/SDK/Audio/include)
    target_link_libraries(AudioMixerTests PRIVATE Catch2::Catch2WithMain)
    catch_discover_tests(AudioMixerTests PROPERTIES LABELS application)
endif ()
