
#include <__fwd/panic.hpp>
#include <stdio.h>
#include <stdlib.h>

#if !defined(UNDOS_TEST_PRODUCTION_KONSOLE)
extern "C" [[noreturn]] void KE_RUNTIME_Panic(const char* msg) noexcept {
    fprintf(stderr, "PANIC: %s\n", msg);
    abort();
}
#endif
