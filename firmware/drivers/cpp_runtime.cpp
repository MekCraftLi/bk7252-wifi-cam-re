#include <cstddef>

extern "C" void __cxa_pure_virtual() {
    for (;;) {
    }
}

extern "C" void __cxa_deleted_virtual() {
    for (;;) {
    }
}

/* Satisfy virtual destructor deleting-dtor references under -nostdlib
 * without pulling in libstdc++. We do not heap-delete polymorphic objects. */
void operator delete(void*) noexcept {}
void operator delete(void*, std::size_t) noexcept {}
