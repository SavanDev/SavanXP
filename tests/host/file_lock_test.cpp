// Host tests for byte-range file locks (kernel/file_lock.cpp): POSIX process
// locks (split/trim/merge/query/EDEADLK), SUN open-file locks (non-reentrant,
// exact unlock), cross-policy conflicts, FIFO waiter grant, table exhaustion
// with atomic split refusal, and zero-leak cleanup on close/destroy/exit.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "abi/savanxp_abi.h"
#include "kernel/file_lock.hpp"
#include "kernel/object.hpp"
#include "kernel/process.hpp"
#include "kernel/process_detail.hpp"

namespace {

int g_checks = 0;

void check(bool ok, const char* why) {
    ++g_checks;
    if (!ok) {
        std::fprintf(stderr, "file-lock-test: FAIL %s\n", why);
        std::exit(1);
    }
}

std::vector<process::Thread*> g_waiters;
struct WakeRecord {
    process::Thread* thread;
    int result;
};
std::vector<WakeRecord> g_woken;

void reset_waiters() {
    g_waiters.clear();
    g_woken.clear();
}

int last_wake_result(const process::Thread& thread) {
    for (auto it = g_woken.rbegin(); it != g_woken.rend(); ++it) {
        if (it->thread == &thread) {
            return it->result;
        }
    }
    return -999999;
}

vfs::Vnode g_node_a = {};
vfs::Vnode g_node_b = {};
vfs::Vnode g_node_c = {};

process::Process make_proc(uint32_t pid) {
    process::Process p = {};
    p.pid = pid;
    return p;
}

process::Thread make_thread(uint32_t tid, process::Process& proc) {
    process::Thread t = {};
    t.tid = tid;
    t.process = &proc;
    t.wait_reason = process::WaitReason::none;
    return t;
}

object::IoObject make_file(vfs::Vnode* node) {
    object::IoObject io = {};
    io.header.type = object::Type::io;
    io.in_use = true;
    io.kind = process::HandleKind::vnode;
    io.node = node;
    return io;
}

} // namespace

namespace object {
IoObject* as_io(Header* header) {
    if (header == nullptr || header->type != Type::io) {
        return nullptr;
    }
    return reinterpret_cast<IoObject*>(header);
}
} // namespace object

namespace process {
namespace detail {

int park_on_file_lock(Thread& self, const file_lock::Request& request) {
    self.wait_reason = WaitReason::file_lock;
    self.lock_request = request;
    g_waiters.push_back(&self);
    return kBlockedResult;
}

Thread* file_lock_waiter_after(uint64_t ticket) {
    Thread* best = nullptr;
    for (Thread* t : g_waiters) {
        if (t->wait_reason == WaitReason::file_lock && t->lock_request.ticket > ticket) {
            if (best == nullptr || t->lock_request.ticket < best->lock_request.ticket) {
                best = t;
            }
        }
    }
    return best;
}

int complete_blocked_wait(Thread& thread, int result) {
    thread.wait_reason = WaitReason::none;
    for (auto it = g_waiters.begin(); it != g_waiters.end(); ++it) {
        if (*it == &thread) {
            g_waiters.erase(it);
            break;
        }
    }
    g_woken.push_back({&thread, result});
    return result;
}

} // namespace detail
} // namespace process

namespace {

void test_validation_and_basics() {
    auto pa = make_proc(10);
    auto pb = make_proc(20);
    auto ta = make_thread(100, pa);
    auto tb = make_thread(200, pb);
    auto fa = make_file(&g_node_a);
    auto f_null = make_file(nullptr);

    check(file_lock::posix_set(ta, g_node_a, file_lock::Kind::exclusive, 10, 5, false) == -SX_EINVAL,
          "posix first > last rejected");
    check(file_lock::open_file_lock(ta, f_null, file_lock::Kind::shared, 0, 10, false) == -SX_EINVAL,
          "open_file null node rejected");
    check(file_lock::open_file_lock(ta, fa, file_lock::Kind::unlock, 0, 10, false) == -SX_EINVAL,
          "open_file unlock kind rejected");
    check(file_lock::open_file_lock(ta, fa, file_lock::Kind::exclusive, 10, 9, false) == -SX_EINVAL,
          "open_file first > last rejected");
    check(file_lock::open_file_unlock(fa, 0, 10) == -SX_ENOENT,
          "open_file_unlock missing range returns ENOENT");

    // Shared vs exclusive, adjacency, and kToEnd.
    check(file_lock::posix_set(ta, g_node_a, file_lock::Kind::shared, 0, 9, false) == 0, "A shared [0,9]");
    check(file_lock::posix_set(tb, g_node_a, file_lock::Kind::shared, 0, 9, false) == 0, "B shared [0,9]");
    check(file_lock::posix_set(tb, g_node_a, file_lock::Kind::exclusive, 10, 19, false) == 0,
          "adjacent [10,19] does not conflict with [0,9]");
    check(file_lock::posix_set(ta, g_node_a, file_lock::Kind::exclusive, 10, 10, false) == -SX_EAGAIN,
          "boundary byte 10 conflicts");
    check(file_lock::posix_set(ta, g_node_a, file_lock::Kind::exclusive, 20, file_lock::kToEnd, false) == 0,
          "lock to kToEnd succeeds");
    check(file_lock::posix_set(tb, g_node_a, file_lock::Kind::shared, 1000000, 1000001, false) == -SX_EAGAIN,
          "lock past start of kToEnd conflicts");

    file_lock::process_ended(pa);
    file_lock::process_ended(pb);
    check(file_lock::held_count() == 0, "validation_and_basics leaks no slots");
}

void test_posix_split_trim_merge_query() {
    auto pa = make_proc(11);
    auto pb = make_proc(21);
    auto ta = make_thread(110, pa);
    file_lock::Holder holder = {};

    // Split in the middle by unlock.
    check(file_lock::posix_set(ta, g_node_a, file_lock::Kind::exclusive, 0, 100, false) == 0, "A excl [0,100]");
    check(file_lock::held_count() == 1, "one lock held");
    check(file_lock::posix_set(ta, g_node_a, file_lock::Kind::unlock, 20, 40, false) == 0, "unlock [20,40]");
    check(file_lock::held_count() == 2, "unlock split into 2 locks");

    check(!file_lock::posix_query(pa, g_node_a, file_lock::Kind::exclusive, 0, 100, holder),
          "own locks never block posix_query");
    check(!file_lock::posix_query(pb, g_node_a, file_lock::Kind::exclusive, 20, 40, holder),
          "unlocked hole [20,40] is free");
    check(file_lock::posix_query(pb, g_node_a, file_lock::Kind::shared, 0, 19, holder) &&
              holder.kind == file_lock::Kind::exclusive && holder.first == 0 && holder.last == 19 &&
              holder.pid == 11,
          "left split [0,19] reported accurately");
    check(file_lock::posix_query(pb, g_node_a, file_lock::Kind::shared, 41, 100, holder) &&
              holder.kind == file_lock::Kind::exclusive && holder.first == 41 && holder.last == 100 &&
              holder.pid == 11,
          "right split [41,100] reported accurately");

    // Re-lock the hole with the same kind -> merges all three back into 1 slot.
    check(file_lock::posix_set(ta, g_node_a, file_lock::Kind::exclusive, 20, 40, false) == 0, "fill hole");
    check(file_lock::held_count() == 1, "adjacent same-kind locks merged into 1 slot");

    // Trim both ends.
    check(file_lock::posix_set(ta, g_node_a, file_lock::Kind::unlock, 0, 9, false) == 0, "trim start");
    check(file_lock::posix_set(ta, g_node_a, file_lock::Kind::unlock, 91, 100, false) == 0, "trim end");
    check(file_lock::posix_query(pb, g_node_a, file_lock::Kind::shared, 0, 100, holder) &&
              holder.first == 10 && holder.last == 90,
          "trimmed range is [10,90]");

    // Shared vs shared query reports no conflict.
    check(file_lock::posix_set(ta, g_node_a, file_lock::Kind::shared, 10, 90, false) == 0, "downgrade to shared");
    check(!file_lock::posix_query(pb, g_node_a, file_lock::Kind::shared, 10, 90, holder),
          "shared does not block shared");
    check(file_lock::posix_query(pb, g_node_a, file_lock::Kind::exclusive, 10, 90, holder),
          "shared blocks exclusive");

    file_lock::process_ended(pa);
    check(file_lock::held_count() == 0, "posix_split_trim_merge_query leaks no slots");
}

void test_sun_and_cross_policy() {
    auto pa = make_proc(12);
    auto pb = make_proc(22);
    auto ta = make_thread(120, pa);
    auto tb = make_thread(220, pb);
    auto fa = make_file(&g_node_a);
    auto fb = make_file(&g_node_a);

    // SUN locks are non-reentrant even on the same IoObject.
    check(file_lock::open_file_lock(ta, fa, file_lock::Kind::exclusive, 0, 31, false) == 0, "SUN lock [0,31]");
    check(file_lock::open_file_lock(ta, fa, file_lock::Kind::exclusive, 0, 31, false) == -SX_EAGAIN,
          "SUN lock is non-reentrant on same IoObject");
    check(file_lock::open_file_lock(ta, fa, file_lock::Kind::shared, 16, 20, false) == -SX_EAGAIN,
          "SUN shared blocked by same IoObject exclusive");
    check(file_lock::open_file_unlock(fa, 0, 15) == -SX_ENOENT, "SUN unlock requires exact range");

    // Cross-policy conflict: POSIX sees SUN lock.
    check(file_lock::posix_set(tb, g_node_a, file_lock::Kind::exclusive, 10, 20, false) == -SX_EAGAIN,
          "POSIX blocked by SUN lock");
    check(file_lock::open_file_lock(tb, fb, file_lock::Kind::shared, 32, 63, false) == 0,
          "SUN shared [32,63]");
    check(file_lock::open_file_unlock(fa, 0, 31) == 0, "exact SUN unlock succeeds");

    // handle_dropped on POSIX must not touch SUN locks.
    check(file_lock::posix_set(ta, g_node_a, file_lock::Kind::exclusive, 0, 10, false) == 0, "POSIX [0,10]");
    file_lock::handle_dropped(pa, &fa.header);
    check(file_lock::held_count() == 1, "handle_dropped releases POSIX lock while preserving SUN lock");

    // open_file_destroyed releases only that IoObject's SUN locks.
    file_lock::open_file_destroyed(fa);
    check(file_lock::held_count() == 1, "destroying unrelated IoObject leaves fb's lock");
    file_lock::open_file_destroyed(fb);
    check(file_lock::held_count() == 0, "sun_and_cross_policy leaks no slots");
}

void test_waiter_fifo_and_downgrade() {
    reset_waiters();
    auto pa = make_proc(13);
    auto pb = make_proc(23);
    auto pc = make_proc(33);
    auto ta = make_thread(130, pa);
    auto tb = make_thread(230, pb);
    auto tc = make_thread(330, pc);

    check(file_lock::posix_set(ta, g_node_a, file_lock::Kind::exclusive, 0, 10, false) == 0, "A excl [0,10]");
    check(file_lock::posix_set(tb, g_node_a, file_lock::Kind::shared, 0, 10, true) == process::kBlockedResult,
          "B parks for shared");
    check(file_lock::posix_set(tc, g_node_a, file_lock::Kind::shared, 0, 10, true) == process::kBlockedResult,
          "C parks for shared");

    // Downgrading A from exclusive to shared must wake both B and C in FIFO order.
    check(file_lock::posix_set(ta, g_node_a, file_lock::Kind::shared, 0, 10, false) == 0, "A downgrades");
    check(g_woken.size() == 2, "both shared waiters woken on downgrade");
    check(g_woken[0].thread == &tb && g_woken[0].result == 0, "B woken first with 0");
    check(g_woken[1].thread == &tc && g_woken[1].result == 0, "C woken second with 0");
    check(file_lock::held_count() == 3, "all three shared locks installed");

    file_lock::process_ended(pa);
    file_lock::process_ended(pb);
    file_lock::process_ended(pc);
    check(file_lock::held_count() == 0, "waiter_fifo_and_downgrade leaks no slots");
}

void test_deadlock_detection() {
    reset_waiters();
    auto pa = make_proc(14);
    auto pb = make_proc(24);
    auto pc = make_proc(34);
    auto ta = make_thread(140, pa);
    auto tb = make_thread(240, pb);
    auto tc = make_thread(340, pc);

    // 2-process cycle: A holds X, B holds Y, A waits on Y, B tries to wait on X.
    check(file_lock::posix_set(ta, g_node_a, file_lock::Kind::exclusive, 0, 1, false) == 0, "A holds X");
    check(file_lock::posix_set(tb, g_node_b, file_lock::Kind::exclusive, 0, 1, false) == 0, "B holds Y");
    check(file_lock::posix_set(ta, g_node_b, file_lock::Kind::exclusive, 0, 1, true) == process::kBlockedResult,
          "A waits on Y (no cycle yet)");
    check(file_lock::posix_set(tb, g_node_a, file_lock::Kind::exclusive, 0, 1, true) == -SX_EDEADLK,
          "2-process cycle detected as EDEADLK");

    // 3-process cycle: A waits on B (Y), B waits on C (Z), C tries to wait on A (X).
    check(file_lock::posix_set(tc, g_node_c, file_lock::Kind::exclusive, 0, 1, false) == 0, "C holds Z");
    check(file_lock::posix_set(tb, g_node_c, file_lock::Kind::exclusive, 0, 1, true) == process::kBlockedResult,
          "B waits on Z (no cycle yet)");
    check(file_lock::posix_set(tc, g_node_a, file_lock::Kind::exclusive, 0, 1, true) == -SX_EDEADLK,
          "3-process cycle detected as EDEADLK");

    // Ending C releases Z, waking B on Z, then ending B releases Y, waking A on Y.
    file_lock::process_ended(pc);
    check(last_wake_result(tb) == 0, "B granted Z when C ended");
    file_lock::process_ended(pb);
    check(last_wake_result(ta) == 0, "A granted Y when B ended");
    file_lock::process_ended(pa);
    check(file_lock::held_count() == 0, "deadlock_detection leaks no slots");
}

void test_table_exhaustion_and_atomic_split() {
    auto pa = make_proc(15);
    auto pb = make_proc(25);
    auto ta = make_thread(150, pa);
    file_lock::Holder holder = {};

    // Fill all kMaxLocks slots with non-adjacent 1-byte ranges (even indices).
    for (size_t i = 0; i < file_lock::kMaxLocks; ++i) {
        const uint64_t pos = static_cast<uint64_t>(i * 4);
        check(file_lock::posix_set(ta, g_node_a, file_lock::Kind::exclusive, pos, pos + 2, false) == 0,
              "fill lock table");
    }
    check(file_lock::held_count() == file_lock::kMaxLocks, "table exactly full");

    // 129th lock is cleanly refused with ENOLCK.
    check(file_lock::posix_set(ta, g_node_b, file_lock::Kind::exclusive, 0, 1, false) == -SX_ENOLCK,
          "table full returns ENOLCK");

    // Splitting lock [0, 2] in the middle needs 1 extra slot -> must refuse atomically.
    check(file_lock::posix_set(ta, g_node_a, file_lock::Kind::unlock, 1, 1, false) == -SX_ENOLCK,
          "split unlock refused when table is full");
    check(file_lock::held_count() == file_lock::kMaxLocks, "refused split leaves count unchanged");
    check(file_lock::posix_query(pb, g_node_a, file_lock::Kind::shared, 0, 2, holder) &&
              holder.first == 0 && holder.last == 2,
          "refused split leaves original lock intact");

    file_lock::process_ended(pa);
    check(file_lock::held_count() == 0, "table_exhaustion_and_atomic_split leaks no slots");
}

} // namespace

int main() {
    test_validation_and_basics();
    test_posix_split_trim_merge_query();
    test_sun_and_cross_policy();
    test_waiter_fifo_and_downgrade();
    test_deadlock_detection();
    test_table_exhaustion_and_atomic_split();
    std::printf("file-lock-test: PASS (%d checks)\n", g_checks);
    return 0;
}
