set(_kernel_tests "${UNDOS_ROOT}/kernel/tests")
add_executable(KernelApiTests ${_kernel_tests}/static_identifier_test.cpp ${_kernel_tests}/device_type_test.cpp panic.cpp)
add_executable(ResourceArbiterTests ${_kernel_tests}/resource_arbiter_test.cpp panic.cpp
        ../../../kernel/Source/src/kerror.cpp)
add_executable(IsaPnpTests ../../../drivers/tests/isa_pnp_resource_test.cpp panic.cpp
        ../../../kernel/Source/src/kerror.cpp)
add_executable(InputQueueTests ${_kernel_tests}/input_queue_test.cpp panic.cpp)
add_executable(LoaderInitTests ${_kernel_tests}/elf_init_test.cpp panic.cpp
        ../../../kernel/Source/src/kerror.cpp)

target_include_directories(InputQueueTests PRIVATE ../../../kernel/Components/Input/src)
target_include_directories(LoaderInitTests PRIVATE
        ../../../kernel/Components/Loader/src)

foreach(_kernel_test KernelApiTests ResourceArbiterTests IsaPnpTests InputQueueTests LoaderInitTests)
    target_compile_options(${_kernel_test} PRIVATE -include new)
    target_link_libraries(${_kernel_test} PRIVATE libkcpp KernelHeaders undos_warnings Catch2::Catch2WithMain)
    catch_discover_tests(${_kernel_test} PROPERTIES LABELS kernel)
endforeach()
