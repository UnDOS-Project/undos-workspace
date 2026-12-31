set(_kstd_tests "${UNDOS_ROOT}/kernel/KStd/tests")
add_executable(KStdTests
        ${_kstd_tests}/str_test.cpp
        ${_kstd_tests}/array_test.cpp
        ${_kstd_tests}/vector_test.cpp
        ${_kstd_tests}/list_test.cpp
        ${_kstd_tests}/map_test.cpp
        ${_kstd_tests}/expected_test.cpp
        ${_kstd_tests}/error_code_test.cpp
        ${_kstd_tests}/unique_ptr_test.cpp
        ${_kstd_tests}/unique_lock_test.cpp
        ${_kstd_tests}/format_test.cpp
        panic.cpp)
target_compile_options(KStdTests PRIVATE -include new)
target_link_libraries(KStdTests PRIVATE libkcpp undos_warnings Catch2::Catch2WithMain)
catch_discover_tests(KStdTests PROPERTIES LABELS kstd)
