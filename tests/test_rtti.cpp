/* The guest's RTTI singletons and libc `__dynamic_cast`.
 *
 * Two measured defects are pinned here.
 *
 * 1. The guest imports the three `__cxxabiv1::__*_class_type_info` vtables and four
 *    standard type_info objects as *data* (STT_OBJECT) from libc.prx, and this
 *    runtime had bound none of them: each slot kept the loader's 16-byte call thunk,
 *    so a type_info object's vptr was code bytes. `p2_hle_lookup_data` now answers
 *    with the host's object, and the first check is that the served vtable is the
 *    one the host's own type_info objects point at, address point included (+16):
 *    that is the value the guest's own static initialiser will store.
 *
 * 2. libc `__dynamic_cast` (NID 0x84C01EF93592F664) was not registered at all, so
 *    every guest cast answered 0. The measured caller is the front end's message post
 *    at 0x403363c0. The cast is exercised here through the real export table with
 *    host objects of the same Itanium ABI: a successful upcast must return the Base
 *    subobject, and an unrelated destination must return NULL.
 */
/* modules.h is a C header without `extern "C"` guards, and this test is C++ so the
 * host's own RTTI can be used; the runtime's entry points keep C linkage. */
extern "C" {
#include "runtime/modules.h"
}

#include <cstdio>
#include <cstring>
#include <typeinfo>

static int failures;

static void check(int cond, const char *what)
{
    if (!cond) {
        std::printf("FAIL %s\n", what);
        failures++;
    }
}

struct Base {
    int a;
    virtual ~Base() = default;
};

struct Derived : Base {
    int b;
};

struct Unrelated {
    int c;
    virtual ~Unrelated() = default;
};

int main()
{
    /* The three RTTI vtables. The guest's code stores `&_ZTV...E + 16`, so the served
     * symbol must be the start of the same vtable the host's type_info objects use. */
    uint64_t class_vtable = 0, si_vtable = 0, vmi_vtable = 0;
    check(p2_hle_lookup_data("libc", 0x6F257E1569409C1Eull, &class_vtable),
          "__class_type_info vtable is served");
    check(p2_hle_lookup_data("libc", 0xA59F565DC0A53CEFull, &si_vtable),
          "__si_class_type_info vtable is served");
    check(p2_hle_lookup_data("libc", 0xF41C9131DA3BCB08ull, &vmi_vtable),
          "__vmi_class_type_info vtable is served");

    /* Derived has a single public base, so its type_info is an __si_class_type_info
     * and its vptr is that vtable's address point. */
    const void *derived_vptr = *(const void *const *)&typeid(Derived);
    check(derived_vptr == (const void *)(uintptr_t)(si_vtable + 16),
          "the served __si_class_type_info vtable is the address point typeid() uses");
    const void *base_vptr = *(const void *const *)&typeid(Base);
    check(base_vptr == (const void *)(uintptr_t)(class_vtable + 16),
          "the served __class_type_info vtable is the address point typeid() uses");
    check(vmi_vtable != 0 && vmi_vtable != class_vtable, "the vmi vtable is a distinct object");

    /* The type_info singletons: the object the slot receives is the type_info itself,
     * so its name() must read the standard mangled name. */
    struct {
        uint64_t nid;
        const char *name;
    } type_infos[] = {
        {0x9F6931F8E985522Bull, "St9exception"},
        {0x0F01F781D6D87D9Aull, "St9bad_alloc"},
        {0x0490A05BDFCEC4B0ull, "St8ios_base"},
        {0xB010938C593B1A2Eull, "NSt8ios_base7failureE"},
    };
    for (size_t i = 0; i < sizeof(type_infos) / sizeof(type_infos[0]); i++) {
        uint64_t object = 0;
        check(p2_hle_lookup_data("libc", type_infos[i].nid, &object),
              "standard type_info object is served");
        if (!object)
            continue;
        /* type_info is {vptr, const char *name} on both sides of the boundary. */
        const char *name = *(const char *const *)(uintptr_t)(object + 8);
        check(name && std::strcmp(name, type_infos[i].name) == 0,
              "the served type_info names the standard class");
    }

    /* __dynamic_cast through the export table, exactly as the guest's stub calls it. */
    const p2_hle_export *cast = p2_hle_lookup("libc", 0x84C01EF93592F664ull);
    check(cast != nullptr, "__dynamic_cast is registered");
    if (!cast) {
        std::printf("%d failure(s)\n", failures);
        return failures ? 1 : 0;
    }

    /* The form the guest uses, and the form the compiler emits for
     * `dynamic_cast<Derived*>(base_ptr)`: source is the Base subobject, src_type is
     * Base, dst_type is Derived, offset -1 (the ABI's "unknown"). */
    Derived derived;
    Base unrelated_base;
    Unrelated unrelated;
    Base *as_base = &derived;
    uint64_t down = cast->fn((uint64_t)(uintptr_t)(void *)as_base,
                             (uint64_t)(uintptr_t)(const void *)&typeid(Base),
                             (uint64_t)(uintptr_t)(const void *)&typeid(Derived),
                             (uint64_t)-1, 0, 0);
    check(down == (uint64_t)(uintptr_t)(void *)&derived,
          "__dynamic_cast recovers the Derived object behind a Base pointer");

    uint64_t plain = cast->fn((uint64_t)(uintptr_t)(void *)&unrelated_base,
                              (uint64_t)(uintptr_t)(const void *)&typeid(Base),
                              (uint64_t)(uintptr_t)(const void *)&typeid(Derived),
                              (uint64_t)-1, 0, 0);
    check(plain == 0, "__dynamic_cast refuses a Base object that is not a Derived");

    uint64_t side = cast->fn((uint64_t)(uintptr_t)(void *)&unrelated,
                             (uint64_t)(uintptr_t)(const void *)&typeid(Unrelated),
                             (uint64_t)(uintptr_t)(const void *)&typeid(Base),
                             (uint64_t)-1, 0, 0);
    check(side == 0, "__dynamic_cast refuses an unrelated class");

    uint64_t null_src = cast->fn(0, (uint64_t)(uintptr_t)(const void *)&typeid(Derived),
                                 (uint64_t)(uintptr_t)(const void *)&typeid(Base),
                                 (uint64_t)-1, 0, 0);
    check(null_src == 0, "a null source pointer is a null cast, not a fault");

    std::printf("%s (%d failure(s))\n", failures ? "FAILED" : "ok", failures);
    return failures ? 1 : 0;
}
