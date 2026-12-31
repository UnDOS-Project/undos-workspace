set(_driver_tests "${UNDOS_ROOT}/drivers/tests")
add_executable(AtaPrdTests ${_driver_tests}/ata_prd_rules_test.cpp panic.cpp)
add_executable(IsaDmaTests ${_driver_tests}/isa_dma_rules_test.cpp)
add_executable(Es1887Tests ${_driver_tests}/es1887_rules_test.cpp)
add_executable(FloppyFormatTests ${_driver_tests}/fdc_format_test.cpp)
add_executable(PcmciaCisTests ${_driver_tests}/pcmcia_cis_test.cpp)
add_executable(CirrusTimingTests ${_driver_tests}/cirrus_timing_test.cpp)
add_executable(FatNameTests ${_driver_tests}/fat_short_name_test.cpp ${_driver_tests}/fat_long_name_test.cpp panic.cpp
    ../../../kernel/Source/src/kerror.cpp)
add_executable(Ps2Tests ${_driver_tests}/input_scancode_test.cpp ${_driver_tests}/mouse_packet_test.cpp ${_driver_tests}/ps2_byte_ring_test.cpp panic.cpp)
add_executable(GameportTests ${_driver_tests}/gamepad_state_test.cpp panic.cpp)

foreach(_driver_test
        AtaPrdTests IsaDmaTests Es1887Tests FloppyFormatTests PcmciaCisTests
        CirrusTimingTests FatNameTests Ps2Tests GameportTests)
    target_compile_options(${_driver_test} PRIVATE -include new)
    target_link_libraries(${_driver_test} PRIVATE libkcpp undos_warnings Catch2::Catch2WithMain)
    catch_discover_tests(${_driver_test} PROPERTIES LABELS "driver;${_driver_test}")
endforeach()

target_link_libraries(FatNameTests PRIVATE KernelHeaders)

foreach(_input_test Ps2Tests GameportTests)
    target_include_directories(${_input_test} PRIVATE
        ../../../kernel/Components/Input/include
        ../../../drivers/input_hid
        ../../../drivers/input_i8042
        ../../../drivers/input_gameport)
    target_link_libraries(${_input_test} PRIVATE KernelHeaders)
endforeach()
