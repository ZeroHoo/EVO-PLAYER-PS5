// SPDX-License-Identifier: GPL-3.0-or-later
// Process-global emulated TLS for libevo_lsfg.so (adapted from ps5-vicefx/native/m3b3/emutls_simple.cpp).
// Keeps ps5vk/libpsbc/libc++ emutls slots independent of PS5 per-thread pthread keys
// and ensures libevo_lsfg.so has zero PT_TLS program headers (required by evo_elf_loader).

#include <cstdint>
#include <cstdlib>
#include <cstring>

extern "C" {

#define EVO_LSFG_EMUTLS_MAX_SLOTS 128

struct evo_emutls_control {
    uint64_t size;
    uint64_t align;
    union {
        uintptr_t index;
        void *address;
    } object;
    void *value;
};

static void *g_emutls_slots[EVO_LSFG_EMUTLS_MAX_SLOTS];
static uint64_t g_emutls_slot_count;
static volatile char g_emutls_lock;

void *__emutls_get_address(void *control)
{
    auto *c = static_cast<evo_emutls_control *>(control);

    uintptr_t index = __atomic_load_n(&c->object.index, __ATOMIC_ACQUIRE);
    if (index == 0) {
        while (__atomic_test_and_set(&g_emutls_lock, __ATOMIC_ACQUIRE)) {}
        index = c->object.index;
        if (index == 0) {
            if (g_emutls_slot_count >= EVO_LSFG_EMUTLS_MAX_SLOTS) {
                __atomic_clear(&g_emutls_lock, __ATOMIC_RELEASE);
                abort();
            }
            index = ++g_emutls_slot_count;
            __atomic_store_n(&c->object.index, index, __ATOMIC_RELEASE);
        }
        __atomic_clear(&g_emutls_lock, __ATOMIC_RELEASE);
    }

    void *p = __atomic_load_n(&g_emutls_slots[index - 1], __ATOMIC_ACQUIRE);
    if (p == nullptr) {
        while (__atomic_test_and_set(&g_emutls_lock, __ATOMIC_ACQUIRE)) {}
        p = g_emutls_slots[index - 1];
        if (p == nullptr) {
            uint64_t size = c->size ? c->size : 1;
            uint64_t align = c->align;
            if (align < sizeof(void *))
                align = sizeof(void *);
            if ((align & (align - 1)) != 0)
                align = 16;
            void *raw = std::malloc(static_cast<size_t>(size + align));
            if (raw == nullptr) {
                __atomic_clear(&g_emutls_lock, __ATOMIC_RELEASE);
                abort();
            }
            p = reinterpret_cast<void *>((reinterpret_cast<uintptr_t>(raw) + align - 1) & ~(align - 1));
            if (c->value)
                std::memcpy(p, c->value, static_cast<size_t>(size));
            else
                std::memset(p, 0, static_cast<size_t>(size));
            __atomic_store_n(&g_emutls_slots[index - 1], p, __ATOMIC_RELEASE);
        }
        __atomic_clear(&g_emutls_lock, __ATOMIC_RELEASE);
    }
    return p;
}

} /* extern "C" */
