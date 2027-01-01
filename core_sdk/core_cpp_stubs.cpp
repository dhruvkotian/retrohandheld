/*
 * Minimal C++ runtime support for freestanding loadable cores.
 * Compiled only for cores that contain C++ sources.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

void *operator new(size_t size)
{
    void *p = malloc(size ? size : 1);
    if (p == 0) abort();
    return p;
}

void *operator new[](size_t size)
{
    void *p = malloc(size ? size : 1);
    if (p == 0) abort();
    return p;
}

void operator delete(void *ptr) noexcept { if (ptr) free(ptr); }
void operator delete[](void *ptr) noexcept { if (ptr) free(ptr); }
void operator delete(void *ptr, size_t) noexcept { if (ptr) free(ptr); }
void operator delete[](void *ptr, size_t) noexcept { if (ptr) free(ptr); }

extern "C" {

void __cxa_pure_virtual(void) { abort(); }

int __cxa_atexit(void (*fn)(void *), void *arg, void *dso)
{
    (void)fn; (void)arg; (void)dso;
    return 0;
}

int atexit(void (*fn)(void))
{
    (void)fn;
    return 0;
}

int __cxa_guard_acquire(uint64_t *guard)
{
    return (*(volatile unsigned char *)guard == 0) ? 1 : 0;
}

void __cxa_guard_release(uint64_t *guard)
{
    *(volatile unsigned char *)guard = 1;
}

void __cxa_guard_abort(uint64_t *guard)
{
    (void)guard;
}

void *__dso_handle = 0;

typedef void (*vec_ctor_t)(void *);
typedef void (*vec_dtor_t)(void *);

void *__cxa_vec_ctor(void *addr, size_t count, size_t elt_size,
                     vec_ctor_t ctor, vec_dtor_t dtor)
{
    (void)dtor;
    char *p = (char *)addr;
    for (size_t i = 0; i < count; i++)
        if (ctor) ctor(p + i * elt_size);
    return addr;
}

void __cxa_vec_dtor(void *addr, size_t count, size_t elt_size,
                    vec_dtor_t dtor)
{
    char *p = (char *)addr;
    for (size_t i = count; i > 0; i--)
        if (dtor) dtor(p + (i - 1) * elt_size);
}

void __cxa_vec_cleanup(void *addr, size_t count, size_t elt_size,
                       vec_dtor_t dtor)
{
    __cxa_vec_dtor(addr, count, elt_size, dtor);
}

}
