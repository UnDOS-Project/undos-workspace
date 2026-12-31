add_executable(SoftFloatTests ../../../userspace-base/CRT/tests/softfloat_test.cpp ../../../userspace-base/CRT/softfloat.c)
target_link_libraries(SoftFloatTests PRIVATE Catch2::Catch2WithMain)
catch_discover_tests(SoftFloatTests)

add_executable(SoftFloatMathTests ../../../userspace-base/CRT/tests/softfloat_math_test.cpp
        ../../../userspace-base/CRT/tests/softfloat_math_test_support.c
        ../../../userspace-base/CRT/libc/math.c)
target_include_directories(SoftFloatMathTests PRIVATE
        $<$<COMPILE_LANGUAGE:C>:${CMAKE_CURRENT_SOURCE_DIR}/../../../userspace-base/CRT/libc/include>)
target_compile_options(SoftFloatMathTests PRIVATE -fno-builtin)
target_link_libraries(SoftFloatMathTests PRIVATE Catch2::Catch2WithMain)
catch_discover_tests(SoftFloatMathTests)

add_executable(ApplicationAbiTests application_abi_test.cpp)
target_link_libraries(ApplicationAbiTests PRIVATE KernelUserlandShared Catch2::Catch2WithMain)
catch_discover_tests(ApplicationAbiTests PROPERTIES LABELS "abi;crt")

add_executable(Multiboot2InfoTests multiboot2_info_test.cpp
        ../../../boot/Stage15/multiboot2.c)
target_include_directories(Multiboot2InfoTests PRIVATE ../../../boot/Stage15)
target_link_libraries(Multiboot2InfoTests PRIVATE Catch2::Catch2WithMain)
catch_discover_tests(Multiboot2InfoTests PROPERTIES LABELS "boot;multiboot2")

if (UNDOS_SDK_TESTS_ONLY)
    include(sdk_tests.cmake)
    return()
endif ()

include(kstd_tests.cmake)
include(driver_tests.cmake)
include(kernel_unit_tests.cmake)

add_test(NAME libc_streams
        COMMAND ${PYTHON3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../../../userspace-base/SDK/tests/check-libc.py
            --cc ${CMAKE_C_COMPILER} --cxx ${CMAKE_CXX_COMPILER})

add_test(NAME krecv_protocol
        COMMAND ${PYTHON3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/check-krecv.py
            --cc ${CMAKE_C_COMPILER} --cxx ${CMAKE_CXX_COMPILER})

add_executable(screenshot_test screenshot_test.cpp)
target_include_directories(screenshot_test PRIVATE screenshot_mock)
add_test(NAME screenshot_test COMMAND screenshot_test)

add_test(NAME syscall_idl
        COMMAND ${PYTHON3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../../../undos-abi/tests/test_idlgen.py)

set(_validate_dispatch "${CMAKE_CURRENT_BINARY_DIR}/generated_validate_dispatch.inc")
set(_commit_dispatch "${CMAKE_CURRENT_BINARY_DIR}/generated_commit_dispatch.inc")
set(_task_snapshot_dispatch "${CMAKE_CURRENT_BINARY_DIR}/generated_task_snapshot_dispatch.inc")
set(_kernel_log_snapshot_dispatch "${CMAKE_CURRENT_BINARY_DIR}/generated_kernel_log_snapshot_dispatch.inc")
set(_invalidate_rect_dispatch "${CMAKE_CURRENT_BINARY_DIR}/generated_invalidate_rect_dispatch.inc")
set(_targets_dispatch "${CMAKE_CURRENT_BINARY_DIR}/generated_targets_dispatch.inc")
set(_borrowed_access_dispatches)
foreach(_pair "CreateRegion_V1:create_region" "GetInfo_V1:get_info")
    string(REPLACE ":" ";" _parts "${_pair}")
    list(GET _parts 0 _name)
    list(GET _parts 1 _file)
    set(_output "${CMAKE_CURRENT_BINARY_DIR}/generated_${_file}_dispatch.inc")
    add_custom_command(OUTPUT "${_output}"
            COMMAND ${PYTHON3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/../extract_dispatch.py"
                "${UNDOS_SYSCALL_KERNEL_DIR}/handler_syscall.cpp" "${_name}" "${_output}"
            DEPENDS undos-syscalls-gen "${UNDOS_SYSCALL_KERNEL_DIR}/handler_syscall.cpp"
                "${CMAKE_CURRENT_SOURCE_DIR}/../extract_dispatch.py")
    list(APPEND _borrowed_access_dispatches "${_output}")
endforeach()
set(_enumeration_dispatches)
foreach(_name EnumVideoPresentSourceModes EnumVideoPresentTargetModes EnumVideoPresentPaths)
    set(_output "${CMAKE_CURRENT_BINARY_DIR}/generated_${_name}_dispatch.inc")
    add_custom_command(OUTPUT "${_output}"
            COMMAND ${PYTHON3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/../extract_dispatch.py"
                "${UNDOS_SYSCALL_KERNEL_DIR}/handler_syscall.cpp" "${_name}_V1" "${_output}"
            DEPENDS undos-syscalls-gen "${UNDOS_SYSCALL_KERNEL_DIR}/handler_syscall.cpp"
                "${CMAKE_CURRENT_SOURCE_DIR}/../extract_dispatch.py")
    list(APPEND _enumeration_dispatches "${_output}")
endforeach()
add_custom_command(OUTPUT "${_targets_dispatch}"
        COMMAND ${PYTHON3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/../extract_dispatch.py"
            "${UNDOS_SYSCALL_KERNEL_DIR}/handler_syscall.cpp"
            EnumVideoPresentTargets_V1 "${_targets_dispatch}"
        DEPENDS undos-syscalls-gen "${UNDOS_SYSCALL_KERNEL_DIR}/handler_syscall.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/../extract_dispatch.py")
add_custom_command(OUTPUT "${_commit_dispatch}"
        COMMAND ${PYTHON3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/../extract_dispatch.py"
            "${UNDOS_SYSCALL_KERNEL_DIR}/handler_syscall.cpp"
            CommitVideoPresentTopology_V1 "${_commit_dispatch}"
        DEPENDS undos-syscalls-gen "${UNDOS_SYSCALL_KERNEL_DIR}/handler_syscall.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/../extract_dispatch.py")
add_custom_command(OUTPUT "${_validate_dispatch}"
        COMMAND ${PYTHON3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/../extract_dispatch.py"
            "${UNDOS_SYSCALL_KERNEL_DIR}/handler_syscall.cpp"
            ValidateVideoPresentTopology_V1 "${_validate_dispatch}"
        DEPENDS undos-syscalls-gen "${UNDOS_SYSCALL_KERNEL_DIR}/handler_syscall.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/../extract_dispatch.py")
add_custom_command(OUTPUT "${_task_snapshot_dispatch}"
        COMMAND ${PYTHON3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/../extract_dispatch.py"
            "${UNDOS_SYSCALL_KERNEL_DIR}/handler_syscall.cpp"
            GetTaskSnapshot_V1 "${_task_snapshot_dispatch}"
        DEPENDS undos-syscalls-gen "${UNDOS_SYSCALL_KERNEL_DIR}/handler_syscall.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/../extract_dispatch.py")
add_custom_command(OUTPUT "${_kernel_log_snapshot_dispatch}"
        COMMAND ${PYTHON3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/../extract_dispatch.py"
            "${UNDOS_SYSCALL_KERNEL_DIR}/handler_syscall.cpp"
            GetKernelLogSnapshot_V1 "${_kernel_log_snapshot_dispatch}"
        DEPENDS undos-syscalls-gen "${UNDOS_SYSCALL_KERNEL_DIR}/handler_syscall.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/../extract_dispatch.py")
add_custom_command(OUTPUT "${_invalidate_rect_dispatch}"
        COMMAND ${PYTHON3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/../extract_dispatch.py"
            "${UNDOS_SYSCALL_KERNEL_DIR}/handler_syscall.cpp"
            InvalidateRect_V1 "${_invalidate_rect_dispatch}"
        DEPENDS undos-syscalls-gen "${UNDOS_SYSCALL_KERNEL_DIR}/handler_syscall.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/../extract_dispatch.py")

add_executable(KernelTests
        ${_enumeration_dispatches}
        ${_borrowed_access_dispatches}
        "${_targets_dispatch}"
        "${_validate_dispatch}"
        "${_commit_dispatch}"
        "${_task_snapshot_dispatch}"
        "${_kernel_log_snapshot_dispatch}"
        "${_invalidate_rect_dispatch}"
        kernel_error_test.cpp
        export_table_test.cpp
        panic.cpp
        volume_manager_test.cpp
        volmgr_stack_test.cpp
        volmgr_superfloppy_test.cpp
        root_volume_selector_test.cpp
        mini_fat16_test.cpp
        scheduler_test.cpp
        cpu_context_test.cpp
        wait_test.cpp
        ipc_event_test.cpp
        ipc_section_test.cpp
        ipc_message_queue_test.cpp
        ipc_port_test.cpp
        ipc_handle_transfer_test.cpp
        timer_queue_test.cpp
        dma_manager_test.cpp
        pci_dma_test.cpp
        v86_pic_test.cpp
        v86_root_test.cpp
        power_tree_test.cpp
        power_notify_test.cpp
        production_wait_path.cpp
        arena_wait_test.cpp
        progman_test.cpp
        task_manager_scheduler_production_test.cpp
        ../../../kernel/Components/Executive/src/scheduler/SchedulerSwitch.cpp
        invalidate_rect_dispatch_test.cpp
        user_cursor_test.cpp
        standard_handles_test.cpp

        font_corpus_test.cpp
        font_glyph_test.cpp
        font_raster_test.cpp
        font_face_test.cpp
        font_scaler_test.cpp
        font_vm_test.cpp
        ../../../kernel/Components/GFX/src/gfx/font/scaler.cpp
        ../../../kernel/Components/GFX/src/gfx/font/glyph.cpp
        ../../../kernel/Components/GFX/src/gfx/font/raster.cpp
        ../../../kernel/Components/GFX/src/gfx/font/face.cpp
        ../../../kernel/Components/GFX/src/gfx/font/realization.cpp
        ../../../kernel/Components/GFX/src/gfx/font/default_font.cpp
        ../../../kernel/Components/GFX/src/gfx/font/text.cpp
        ../../../kernel/Components/GFX/src/gfx/font/font_system.cpp
        ../../../kernel/Components/GFX/src/gfx/font/ui_font.cpp
        ../../../kernel/Components/GFX/src/gfx/fill.cpp
        ../../../kernel/Components/GFX/src/gfx/screen.cpp
        ../../../kernel/Components/GFX/src/gfx/font/vm.cpp
        ../../../kernel/Components/GFX/src/gfx/font/vm_executor.cpp
        ../../../kernel/Components/GFX/src/gfx/font/vm_points.cpp
        ../../../kernel/Components/GFX/src/gfx/font/vm_hints.cpp
        ../../../userspace-apps/Fontloader/decoder.cpp
        ../../../userspace-apps/Fontloader/pcf_decoder.cpp
        fontloader_heap_stubs.cpp
        percpu_test.cpp
        hid_parser_test.cpp
        ../../../drivers/input_hid/hid_parser.cpp
        ../../../drivers/input_hid/hid_decoder.cpp
        dispatch_interrupt_test.cpp
        dpc_queue_test.cpp
        event_broadcaster_test.cpp

        kernel_host_stubs.cpp
        kernel_host_vmm_stubs.cpp
        ../../../kernel/Components/Executive/src/object_manager.cpp
        ../../../kernel/Components/Executive/src/process_object.cpp
        ../../../kernel/Components/Executive/src/ipc/event.cpp
        ../../../kernel/Components/Executive/src/ipc/syscalls_event.cpp
        ../../../kernel/Components/Executive/src/ipc/section.cpp
        ../../../kernel/Components/Executive/src/ipc/syscalls_section.cpp
        ../../../kernel/Components/Executive/src/ipc/port.cpp
        ../../../kernel/Components/Executive/src/ipc/syscalls_port.cpp
        ../../../kernel/Components/Executive/src/ipc/handle_transfer.cpp
        ../../../kernel/Components/Executive/src/ipc/syscalls_handle.cpp
        ../../../kernel/Components/Initial/src/initial/root_volume_selector.cpp
        ../../../kernel/Components/Initial/src/initial/mini_fat16.cpp
        ../../../kernel/Components/Initial/src/initial/boot_device_vfs.cpp
        ../../../kernel/Source/src/kerror.cpp
        kernel_log_store_test_support.cpp
        ../../../kernel/Source/src/konsole.cpp
        ../../../kernel/Source/src/syscalls/Debug.cpp
        ../../../kernel/Components/Executive/src/process_notify.cpp
        ../../../kernel/Source/src/syscalls/KErrorToSysReturnCode.cpp
        ../../../kernel/Components/IO/src/io.cpp
        ../../../kernel/Components/IO/src/io_async.cpp
        ../../../kernel/Components/IO/src/device_producers.cpp
        ../../../kernel/Components/IO/src/device_topology.cpp
        ../../../kernel/Components/IO/src/io_object.cpp
        ../../../kernel/Components/IO/src/dma_manager.cpp
        ../../../drivers/bus_pci/pci_dma.cpp
        ../../../drivers/serial_uart/serial.cpp
        ../../../drivers/serial_uart/uart_io.cpp
        ../../../drivers/disk_ata/ata_io.cpp
        ../../../drivers/volmgr/volmgr_volume.cpp
        ../../../kernel/Components/IO/src/vfs_mount.cpp
        ../../../kernel/Components/IO/src/vfs_file.cpp
        ../../../kernel/Components/IO/src/vfs_operations.cpp
        ../../../kernel/Components/IO/src/vfs_sync.cpp
        ../../../kernel/Components/IO/src/vfs_file_ops.cpp
        ../../../kernel/Components/Executive/src/vmm.cpp
        ../../../kernel/Components/Executive/src/vmm_heap.cpp
        ../../../kernel/Components/Executive/src/vmm_region.cpp
        ../../../kernel/Components/Executive/src/vmm_borrowed.cpp
        ../../../kernel/Components/Executive/src/vmm_user_copy.cpp
        ../../../kernel/Components/Executive/src/vmm_fault.cpp
        ../../../kernel/Components/Executive/src/task_stats.cpp
        ../../../kernel/Components/Executive/src/percpu.cpp
        ../../../kernel/Components/Executive/src/smp.cpp
        ../../../kernel/Components/Executive/src/scheduler/CpuContext.cpp
        ../../../kernel/Components/Executive/src/wait_interface.cpp
        ../../../kernel/Components/Executive/src/memory/Allocator.cpp
        ../../../kernel/Components/Executive/src/memory/Cache.cpp
        ../../../kernel/Components/Executive/src/memory/Layout.cpp
        ../../../kernel/Components/Executive/src/memory/Slab.cpp
        ../../../kernel/Components/Executive/src/memory/Storage.cpp
        ../../../kernel/Components/PnP/src/configuration_manager.cpp
        ../../../kernel/Components/PnP/src/configuration_manager_io.cpp
        ../../../kernel/Components/Executive/src/event_broadcaster.cpp
        ../../../kernel/Components/PnP/src/pnp_binding.cpp
        ../../../kernel/Components/PnP/src/pnp_root_probe.cpp
        ../../../kernel/Components/PnP/src/pnp_device_state.cpp
        ../../../kernel/Components/PnP/src/pnp_device_removal.cpp
        ../../../kernel/Components/Power/src/power_tree.cpp
        ../../../kernel/Components/Power/src/power_notify.cpp
        ../../../kernel/Components/GFX/src/gfx/gfx_management.cpp
        ../../../kernel/Components/GFX/src/gfx/gfx_software_fallback.cpp
        ../../../kernel/Components/GFX/src/gfx/gfx_dc_table.cpp
        ../../../kernel/Components/GFX/src/gfx/process_state.cpp
        ../../../kernel/Components/GFX/src/gfx/font/font_resources.cpp
        ../../../kernel/Components/GFX/src/gfx/monitor_config.cpp
        ../../../kernel/Components/TTY/src/tty/tty.cpp
        ../../../kernel/Components/TTY/src/tty/tty_device.cpp
        ../../../kernel/Components/TTY/src/tty/tty_stream.cpp
        ../../../kernel/Components/TTY/src/syscalls/TTY.cpp
        ../../../kernel/Components/User/src/user/window.cpp
        ../../../kernel/Components/User/src/user/menu.cpp
        ../../../kernel/Components/User/src/user/msgqueue.cpp
        ../../../kernel/Components/User/src/user/paint.cpp
        ../../../kernel/Components/User/src/user/palette.cpp
        ../../../kernel/Components/User/src/user/nonclient.cpp
        ../../../kernel/Components/User/src/user/rawinput.cpp
        ../../../kernel/Components/User/src/syscalls/User.cpp
        ../../../kernel/Components/GFX/src/syscalls/GFX.cpp

        object_manager_test.cpp
        subsystem_object_test.cpp
        configuration_manager_test.cpp
        gfx_bitmap_test.cpp
        gfx_dc_isolation_test.cpp
        kernel_log_store_test.cpp
        time_snapshot_test.cpp
        console_mirror_test.cpp
        kernel_log_snapshot_dispatch_test.cpp
        console_ownership_test.cpp
        pnp_start_test.cpp
        pnp_worker_removal_test.cpp
        gfx_wd90c24_grant_test.cpp
        gfx_mode_transaction_test.cpp
        smp_ap_admission_test.cpp
        tty_test.cpp
        io_object_test.cpp
        io_detach_child_test.cpp

        ../../../drivers/disk_fake/fake_disk_file_backend.cpp
        disk_fake_test.cpp
        ../../../drivers/disk_ata/ata_dma.cpp
        ../../../drivers/disk_ata/ata_dma_selftest.cpp
        ata_read_test.cpp

        vfs_test.cpp
        vmm_user_copy_test.cpp
        vmm_borrowed_test.cpp
        borrowed_access_dispatch_test.cpp

)

set_source_files_properties(../../../drivers/serial_uart/serial.cpp
        PROPERTIES COMPILE_DEFINITIONS "DriverEntry=SerialTestDriverEntry")

target_include_directories(KernelTests PRIVATE ../../../kernel/Source/src ../../../kernel/Components/GFX/src ../../../kernel/Components/User/src ../../../kernel/Components/GFX/include ../../../kernel/Components/User/include ../../../kernel/Components/Initial/src ../../../kernel/Components/Initial/include ../../../kernel/Components/Input/src ../../../kernel/Components/Input/include ../../../kernel/Components/TTY/include ../../../kernel/Components/PnP/src ../../../kernel/Components/PnP/include ../../../kernel/Components/Power/src ../../../kernel/Components/Loader/src ../../../kernel/Components/Loader/include ../../../kernel/Components/Executive/src ../../../kernel/Components/Executive/include ../../../kernel/Components/IO/src ../../../kernel/Components/IO/include ../../../drivers/disk_fake
        ../../../drivers/volmgr
        "${CMAKE_CURRENT_BINARY_DIR}"
        ../../../userspace-base/SDK/GUI/include
        ../../../userspace-apps/Fontloader ../../../userspace-base/CRT/include
        ../../../drivers/input_hid ../../../drivers/input_i8042 ../../../drivers/input_gameport)

# object_manager.cpp/io.cpp/VFS sources already work around the hosted
# placement-new visibility gap via stdkrn.hpp; the VMM sources and memory/*.cpp
# instead include libkcpp's freestanding-only new.hpp, so give the whole
# target the same fix used for the driver modules below.
target_compile_options(KernelTests PRIVATE -include new)

target_link_libraries(KernelTests PRIVATE libkcpp KernelHeaders undos_warnings)
target_link_libraries(KernelTests PRIVATE undos_font_resource)
target_link_libraries(KernelTests PRIVATE KernelSyscallDispatch)
target_link_libraries(KernelTests PRIVATE Catch2::Catch2WithMain)

set(_font_corpus "#pragma once\n#include <stdint.h>\nnamespace font_fixture {\n")
foreach (_font SourceSans3-Regular SourceSans3-Bold SourceCodePro-Regular)
    set(_font_path "${CMAKE_CURRENT_SOURCE_DIR}/../fixtures/fonts/${_font}.ttf")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_font_path}")
    file(READ "${_font_path}" _font_bytes HEX)
    string(REGEX REPLACE "(..)" "0x\\1," _font_bytes "${_font_bytes}")
    string(REPLACE "-" "_" _font_symbol "${_font}")
    string(APPEND _font_corpus "inline constexpr uint8_t ${_font_symbol}[] = {${_font_bytes}};\n")
endforeach ()
string(APPEND _font_corpus "}\n")
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/font_corpus.hpp" CONTENT "${_font_corpus}")
target_include_directories(KernelTests PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")

# The real fs_fat/volmgr driver sources define their own `extern "C" DriverEntry`,
# which would collide if linked directly into KernelTests alongside each other.
# Instead, build each as a standalone loadable module (mirroring how the real
# kernel loads drivers as separate ELF images) and dlopen() it from the
# end-to-end integration test. KE_OB_*/KE_IO_*/KE_VFS_* symbols are left
# unresolved at link time and are looked up dynamically against KernelTests'
# own symbol table when the module is loaded, so both share the same
# process-wide object manager / VFS state.
add_library(fake_fs_fat_driver MODULE
        ../../../drivers/fs_fat/fat.cpp
        ../../../drivers/fs_fat/fat_volume.cpp)
target_link_libraries(fake_fs_fat_driver PRIVATE libkcpp KernelHeaders undos_warnings)
target_link_options(fake_fs_fat_driver PRIVATE -undefined dynamic_lookup)
# Same hosted-build placement-new visibility issue as stdkrn.hpp: these driver
# sources use placement new via headers that don't pull in <new> themselves.
target_compile_options(fake_fs_fat_driver PRIVATE -include new)
# The project sets CMAKE_CXX_VISIBILITY_PRESET hidden globally, which would
# hide DriverEntry from dlsym(); override it back to default for this module.
set_target_properties(fake_fs_fat_driver PROPERTIES CXX_VISIBILITY_PRESET default)

add_library(fake_volmgr_driver MODULE
        ../../../drivers/volmgr/volmgr.cpp
        ../../../drivers/volmgr/volmgr_volume.cpp)
target_link_libraries(fake_volmgr_driver PRIVATE libkcpp KernelHeaders undos_warnings)
target_link_options(fake_volmgr_driver PRIVATE -undefined dynamic_lookup)
target_compile_options(fake_volmgr_driver PRIVATE -include new)
set_target_properties(fake_volmgr_driver PROPERTIES CXX_VISIBILITY_PRESET default)

target_compile_definitions(KernelTests PRIVATE
        UNDOS_TEST_PRODUCTION_KONSOLE
        UNDOS_TTY_TESTING
        UNDOS_TOPOLOGY_TEST_HOOKS
        UNDOS_KE_MALLOC_TEST_HOOKS
        UNDOS_TASK_STATS_TEST_HOOKS
        FS_FAT_DRIVER_PATH="$<TARGET_FILE:fake_fs_fat_driver>"
        VOLMGR_DRIVER_PATH="$<TARGET_FILE:fake_volmgr_driver>")
target_link_libraries(KernelTests PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
add_dependencies(KernelTests fake_fs_fat_driver fake_volmgr_driver)

catch_discover_tests(KernelTests)

add_executable(TaskManagerTests ../../../userspace-apps/TaskManager/tests/task_manager_model_test.cpp)
target_link_libraries(TaskManagerTests PRIVATE KernelUserlandShared Catch2::Catch2WithMain)
catch_discover_tests(TaskManagerTests PROPERTIES LABELS application)

add_executable(AccountingTests ../../../kernel/tests/accounting_test.cpp)
target_compile_options(AccountingTests PRIVATE -include new)
target_link_libraries(AccountingTests PRIVATE libkcpp KernelHeaders undos_warnings Catch2::Catch2WithMain)
catch_discover_tests(AccountingTests PROPERTIES LABELS kernel)

add_executable(ProcessStartupTests ../../../kernel/tests/process_startup_test.cpp
        ../../../kernel/Source/src/kerror.cpp)
target_include_directories(ProcessStartupTests PRIVATE ../../../kernel/Components/Executive/src)
target_compile_options(ProcessStartupTests PRIVATE -include new)
target_link_libraries(ProcessStartupTests PRIVATE libkcpp KernelHeaders undos_warnings Catch2::Catch2WithMain)
catch_discover_tests(ProcessStartupTests PROPERTIES LABELS kernel)

add_executable(InitFontConfigTests font_config_test.cpp
        ../../../kernel/Source/src/kerror.cpp)
target_include_directories(InitFontConfigTests PRIVATE ../../../kernel/Components/Executive/src)
target_compile_options(InitFontConfigTests PRIVATE -include new)
target_link_libraries(InitFontConfigTests PRIVATE libkcpp KernelHeaders KernelUserlandShared undos_warnings Catch2::Catch2WithMain)
catch_discover_tests(InitFontConfigTests PROPERTIES LABELS "application;integration")

add_executable(FontLoaderTests font_loader_test.cpp fontloader_heap_stubs.cpp panic.cpp
        ../../../userspace-apps/Fontloader/decoder.cpp
        ../../../userspace-apps/Fontloader/pcf_decoder.cpp)
target_include_directories(FontLoaderTests PRIVATE ../../../userspace-apps/Fontloader ../../../userspace-base/CRT/include)
target_compile_options(FontLoaderTests PRIVATE -include new)
target_link_libraries(FontLoaderTests PRIVATE libkcpp undos_font_resource undos_warnings Catch2::Catch2WithMain)
catch_discover_tests(FontLoaderTests PROPERTIES LABELS application)


add_executable(KernelPrintTests konsole_test.cpp)
include(sdk_tests.cmake)
target_compile_options(KernelPrintTests PRIVATE -include new)
target_link_libraries(KernelPrintTests PRIVATE libkcpp KernelHeaders undos_warnings Catch2::Catch2WithMain)
catch_discover_tests(KernelPrintTests)


add_executable(SerialUartTests serial_uart_test.cpp ../../../kernel/Source/src/kerror.cpp
        ../../../drivers/serial_uart/uart_io.cpp)
target_compile_options(SerialUartTests PRIVATE -include new)
target_link_libraries(SerialUartTests PRIVATE libkcpp KernelHeaders undos_warnings Catch2::Catch2WithMain)
catch_discover_tests(SerialUartTests)

add_executable(ApmTests apm_test.cpp)
target_link_libraries(ApmTests PRIVATE libkcpp KernelHeaders undos_warnings Catch2::Catch2WithMain)
catch_discover_tests(ApmTests)

add_executable(PmmPinTests pmm_pin_test.cpp ../../../kernel-hal-x86-old/pmm.cpp)
target_compile_options(PmmPinTests PRIVATE -include new)
target_link_libraries(PmmPinTests PRIVATE libkcpp KernelHeaders undos_warnings Catch2::Catch2WithMain Threads::Threads)
catch_discover_tests(PmmPinTests)

add_executable(BiosBootDeviceTests bios_bootdev_test.cpp ../../../kernel-hal-x86-old/bootdev.cpp)
target_compile_options(BiosBootDeviceTests PRIVATE -include new)
target_link_libraries(BiosBootDeviceTests PRIVATE libkcpp KernelHeaders undos_warnings Catch2::Catch2WithMain Threads::Threads)
catch_discover_tests(BiosBootDeviceTests)

add_executable(GrubDirectTests
        grub_direct_loader_test.cpp
        ../../../Boot/GrubDirect/core/loader_core.c
        ../../../Boot/GrubDirect/core/cpu_profile.c)
target_include_directories(GrubDirectTests PRIVATE ../../../Boot/GrubDirect/core)
target_link_libraries(GrubDirectTests PRIVATE Catch2::Catch2WithMain)
add_test(NAME GrubDirectTests COMMAND GrubDirectTests "[boot][grub-direct]")

add_executable(AtomicCmpxchgTests atomic_cmpxchg_test.cpp)
target_compile_definitions(AtomicCmpxchgTests PRIVATE
        UNDOS_ATOMIC_CMPXCHG_TEST_HOOKS)
if (APPLE AND CMAKE_SYSTEM_PROCESSOR STREQUAL "arm64")
    set_target_properties(AtomicCmpxchgTests PROPERTIES OSX_ARCHITECTURES x86_64)
endif ()
add_test(NAME AtomicCmpxchgTests COMMAND AtomicCmpxchgTests)
set_tests_properties(AtomicCmpxchgTests PROPERTIES TIMEOUT 15)

add_test(NAME process_startup_trampoline
        COMMAND ${PYTHON3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/process_startup_trampoline_test.py
        --build-dir ${CMAKE_BINARY_DIR})
