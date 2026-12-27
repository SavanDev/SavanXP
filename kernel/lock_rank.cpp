#include "kernel/lock_rank.hpp"

#include "arch/cpu.hpp"
#include "kernel/panic.hpp"

namespace lock_rank {
namespace {

// The ranks each core holds, by arch::cpu_index(). Only that core writes or
// reads its word, always with interrupts off (every lock is taken with IF=0),
// so nothing else can run on the core in between.
uint32_t g_held[arch::kMaxCpus] = {};

// Set once a violation is reported: the panic that follows must not find
// another one on its way down.
bool g_failed = false;

uint32_t* held_word() {
    const uint32_t index = arch::cpu_index();
    return index < arch::kMaxCpus ? &g_held[index] : nullptr;
}

void append_text(char* out, size_t capacity, size_t& used, const char* text) {
    if (text == nullptr) {
        return;
    }
    while (*text != '\0' && used + 1 < capacity) {
        out[used++] = *text++;
    }
    out[used] = '\0';
}

void append_uint(char* out, size_t capacity, size_t& used, uint32_t value) {
    char digits[16];
    size_t count = 0;
    do {
        digits[count++] = static_cast<char>('0' + (value % 10u));
        value /= 10u;
    } while (value != 0u && count < sizeof(digits));
    while (count > 0 && used + 1 < capacity) {
        out[used++] = digits[--count];
    }
    out[used] = '\0';
}

} // namespace

void check_acquire(Rank rank) {
    if (__atomic_load_n(&g_failed, __ATOMIC_ACQUIRE)) {
        return;
    }
    const uint32_t* held = held_word();
    if (held == nullptr) {
        return;
    }
    const Rank blocking = conflict(*held, rank);
    if (blocking == Rank::count) {
        return;
    }
    __atomic_store_n(&g_failed, true, __ATOMIC_RELEASE);
    // Format into a stack buffer and go straight to panic() so stop_other_cores
    // runs before any console output (never deadlock on g_console_lock).
    char message[160] = {};
    size_t used = 0;
    append_text(message, sizeof(message), used, "lock order: ");
    append_text(message, sizeof(message), used, name(rank));
    append_text(message, sizeof(message), used, " taken while holding ");
    append_text(message, sizeof(message), used, name(blocking));
    append_text(message, sizeof(message), used, " on cpu ");
    append_uint(message, sizeof(message), used, arch::cpu_index());
    panic(message);
}

void note_held(Rank rank) {
    if (uint32_t* held = held_word()) {
        *held |= bit(rank);
    }
}

void note_released(Rank rank) {
    if (uint32_t* held = held_word()) {
        *held &= ~bit(rank);
    }
}

uint32_t held_here() {
    const uint32_t* held = held_word();
    return held != nullptr ? *held : 0;
}

bool is_held_here(Rank rank) {
    return is_held(held_here(), rank);
}

void report_unheld(Rank rank, const char* where) {
    if (__atomic_load_n(&g_failed, __ATOMIC_ACQUIRE)) {
        return;
    }
    __atomic_store_n(&g_failed, true, __ATOMIC_RELEASE);
    char message[160] = {};
    size_t used = 0;
    append_text(message, sizeof(message), used, "lock ownership: ");
    append_text(message, sizeof(message), used, name(rank));
    append_text(message, sizeof(message), used, " not held on cpu ");
    append_uint(message, sizeof(message), used, arch::cpu_index());
    if (where != nullptr) {
        append_text(message, sizeof(message), used, " at ");
        append_text(message, sizeof(message), used, where);
    }
    panic(message);
}

void assert_held(Rank rank, const char* where) {
    if (__atomic_load_n(&g_failed, __ATOMIC_ACQUIRE)) {
        return;
    }
    if (is_held_here(rank)) {
        return;
    }
    report_unheld(rank, where);
}

} // namespace lock_rank
