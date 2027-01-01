// Host tests for kernel/object.cpp over kernel/physical_memory.cpp: pool
// exhaustion and full reclamation for every object pool, refcounting
// (retain/try_retain/release_if_not_last/release), anonymous/external/file
// sections with cache keys and zero page/VFS leaks, and port queue/cleanup.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

#include "boot/boot_info.hpp"
#include "kernel/console.hpp"
#include "kernel/heap.hpp"
#include "kernel/lock_rank.hpp"
#include "kernel/object.hpp"
#include "kernel/physical_memory.hpp"
#include "kernel/process_detail.hpp"
#include "kernel/spinlock.hpp"
#include "kernel/vfs.hpp"
#include "kernel/vmm.hpp"

namespace {

int g_checks = 0;
uint64_t g_hhdm = 0;
int g_vfs_retains = 0;
int g_vfs_releases = 0;
std::map<vfs::Vnode*, std::vector<uint8_t>> g_vnode_data;
std::map<const vfs::Vnode*, const vfs::Vnode*> g_vnode_parent;

void check(bool ok, const char* why) {
    ++g_checks;
    if (!ok) {
        std::fprintf(stderr, "object-table-test: FAIL %s\n", why);
        std::exit(1);
    }
}

} // namespace

namespace arch {
bool g_lock_spin_pause = false;
uint64_t save_and_disable_interrupts() { return 0; }
void restore_interrupts(uint64_t) {}
} // namespace arch

namespace lock_rank {
void check_acquire(Rank) {}
void note_held(Rank) {}
void note_released(Rank) {}
void report_unheld(Rank, const char*) { std::exit(1); }
void assert_held(Rank, const char*) {}
} // namespace lock_rank

namespace console {
void printf(const char*, ...) {}
} // namespace console

namespace heap {
void* allocate(size_t size, size_t) { return std::malloc(size); }
void free(void* p) { std::free(p); }
} // namespace heap

namespace vm {
uint64_t* physical_to_virtual(uint64_t phys) {
    return reinterpret_cast<uint64_t*>(phys + g_hhdm);
}
} // namespace vm

namespace process {
namespace detail {
uint64_t lock_scheduler() { return 0; }
void unlock_scheduler(uint64_t) {}
} // namespace detail
} // namespace process

namespace vfs {
void retain(Vnode&) { ++g_vfs_retains; }
void release(Vnode&) { ++g_vfs_releases; }
const Vnode* parent_of(const Vnode& node) {
    auto it = g_vnode_parent.find(&node);
    return it == g_vnode_parent.end() ? nullptr : it->second;
}
Transfer read(Vnode& node, uint64_t offset, void* destination, size_t size) {
    auto it = g_vnode_data.find(&node);
    if (it == g_vnode_data.end()) {
        return {0, false};
    }
    const auto& data = it->second;
    if (offset >= data.size()) {
        return {0, true};
    }
    const size_t avail = data.size() - static_cast<size_t>(offset);
    const size_t n = size < avail ? size : avail;
    std::memcpy(destination, data.data() + offset, n);
    return {n, true};
}
} // namespace vfs

namespace {

void test_pool_exhaustion_and_reclaim() {
    // Event pool.
    std::vector<object::EventObject*> events;
    for (size_t i = 0; i < object::kMaxEventObjects; ++i) {
        auto* e = object::create_event(i % 2 == 0, false);
        check(e != nullptr, "create event within pool");
        events.push_back(e);
    }
    check(object::create_event(false, false) == nullptr, "event pool refuses overflow");
    for (auto* e : events) {
        object::Header* h = &e->header;
        object::retain(h);
        object::release(h);
        check(h == nullptr, "release clears pointer");
    }
    auto* e2 = object::create_event(false, true);
    check(e2 != nullptr, "event pool reclaimed cleanly");
    object::Header* eh = &e2->header;
    object::retain(eh);
    object::release(eh);

    // Timer pool.
    std::vector<object::TimerObject*> timers;
    for (size_t i = 0; i < object::kMaxTimerObjects; ++i) {
        auto* t = object::create_timer(false);
        check(t != nullptr, "create timer within pool");
        timers.push_back(t);
    }
    check(object::create_timer(false) == nullptr, "timer pool refuses overflow");
    for (auto* t : timers) {
        object::Header* h = &t->header;
        object::retain(h);
        object::release(h);
    }
    auto* t2 = object::create_timer(true);
    check(t2 != nullptr, "timer pool reclaimed cleanly");
    object::Header* th = &t2->header;
    object::retain(th);
    object::release(th);

    // Semaphore pool.
    std::vector<object::SemaphoreObject*> sems;
    for (size_t i = 0; i < object::kMaxSemaphoreObjects; ++i) {
        auto* s = object::create_semaphore(1, 4);
        check(s != nullptr, "create semaphore within pool");
        sems.push_back(s);
    }
    check(object::create_semaphore(1, 4) == nullptr, "semaphore pool refuses overflow");
    for (auto* s : sems) {
        object::Header* h = &s->header;
        object::retain(h);
        object::release(h);
    }

    // ThreadObject pool.
    std::vector<object::ThreadObject*> threads;
    for (size_t i = 0; i < object::kMaxThreadObjects; ++i) {
        auto* t = object::create_thread_object(static_cast<uint32_t>(i + 1), 1);
        check(t != nullptr, "create thread object within pool");
        threads.push_back(t);
    }
    check(object::create_thread_object(999, 1) == nullptr, "thread object pool refuses overflow");
    for (auto* t : threads) {
        object::Header* h = &t->header;
        object::retain(h);
        object::release(h);
    }
}

void test_refcounting_primitives() {
    auto* ev = object::create_event(true, false);
    check(ev != nullptr, "event created for refcount test");
    object::Header* h = &ev->header;
    check(h->refcount == 0, "fresh object starts at refcount 0");
    check(!object::try_retain(h), "try_retain fails on refcount 0");

    object::retain(h);
    check(h->refcount == 1, "retain increments to 1");
    check(object::try_retain(h) && h->refcount == 2, "try_retain succeeds on refcount 1");

    object::Header* copy = h;
    check(object::release_if_not_last(copy) && copy == nullptr && h->refcount == 1,
          "release_if_not_last drops non-last ref and clears pointer");
    check(!object::release_if_not_last(h) && h == &ev->header && h->refcount == 1,
          "release_if_not_last keeps pointer when refcount == 1");
    object::release(h);
    check(h == nullptr, "final release clears pointer");
}

void test_sections_and_cache() {
    const uint64_t baseline_pages = memory::free_page_count();

    // Rejections leak nothing. W^X is enforced per view, not per section
    // (docs/kernel/SECTIONS.md), so a read/write/execute section is allowed.
    check(object::create_section(0, object::access_read) == nullptr, "zero-byte section refused");
    check(object::create_section(65ULL << 20, object::access_read) == nullptr, ">64 MiB section refused");
    auto* wx = object::create_section(4096, object::access_write | object::access_execute);
    check(wx != nullptr, "W+X section allowed per SECTIONS.md (W^X is per view)");
    object::Header* wxh = &wx->header;
    object::retain(wxh);
    object::release(wxh);
    check(memory::free_page_count() == baseline_pages, "released W+X section leaks zero pages");

    // Anonymous section allocates and frees physical pages cleanly.
    auto* sec = object::create_section(4 * 4096, object::access_read | object::access_write);
    check(sec != nullptr, "anonymous section created");
    check(memory::free_page_count() < baseline_pages, "section consumed physical pages");
    object::Header* sh = &sec->header;
    object::retain(sh);
    object::release(sh);
    check(memory::free_page_count() == baseline_pages, "anonymous section frees all physical pages");

    // External section: own_pages=false must NOT free; own_pages=true MUST free.
    memory::PageAllocation ext_page = {};
    check(memory::allocate_page(ext_page), "allocate external page");
    const uint64_t after_ext_alloc = memory::free_page_count();
    check(object::create_external_section(ext_page.physical_address, 1,
                                          object::access_execute, false, false) == nullptr,
          "external execute-only section refused");
    auto* stripped = object::create_external_section(ext_page.physical_address, 1,
                                                     object::access_read | object::access_execute, false, false);
    check(stripped != nullptr && stripped->access_mask == object::access_read,
          "external section strips execute permission");
    object::Header* sth = &stripped->header;
    object::retain(sth);
    object::release(sth);
    auto* mmio = object::create_external_section(ext_page.physical_address, 1,
                                                 object::access_read | object::access_write, true, false);
    check(mmio != nullptr, "external non-owned section created");
    object::Header* mh = &mmio->header;
    object::retain(mh);
    object::release(mh);
    check(memory::free_page_count() == after_ext_alloc, "non-owned external section does not free page");

    auto* owned = object::create_external_section(ext_page.physical_address, 1,
                                                  object::access_read | object::access_write, false, true);
    check(owned != nullptr, "external owned section created");
    object::Header* oh = &owned->header;
    object::retain(oh);
    object::release(oh);
    check(memory::free_page_count() == baseline_pages, "owned external section frees page");

    // File-backed section cache keyed by (vnode, offset, length, content_generation).
    vfs::Vnode node = {};
    node.backend = vfs::Backend::volume;
    node.size = 8192;
    node.content_generation = 1;
    std::vector<uint8_t> content(8192, 0x33);
    content[4096] = 0x77;
    g_vnode_data[&node] = content;
    g_vfs_retains = 0;
    g_vfs_releases = 0;

    auto* f1 = object::acquire_file_range_section(node, 0, 4096, object::access_read);
    check(f1 != nullptr, "first file range section created");
    object::Header* fh1 = &f1->header;
    object::retain(fh1);
    auto* f1_hit = object::acquire_file_range_section(node, 0, 4096, object::access_read);
    check(f1_hit == f1, "same range and generation hits cache");
    auto* f2 = object::acquire_file_range_section(node, 4096, 4096, object::access_read);
    check(f2 != nullptr && f2 != f1, "different offset misses cache");
    object::Header* fh2 = &f2->header;
    object::retain(fh2);

    node.content_generation = 2;
    auto* f3 = object::acquire_file_range_section(node, 0, 4096, object::access_read);
    check(f3 != nullptr && f3 != f1, "bumped content_generation misses cache");
    object::Header* fh3 = &f3->header;
    object::retain(fh3);

    object::release(fh1);
    object::release(fh2);
    object::release(fh3);
    check(memory::free_page_count() == baseline_pages, "file sections free all physical pages");
    check(g_vfs_retains == g_vfs_releases, "vfs retain/release balanced to zero");
}

void test_ports() {
    cred::Credentials sys = {};
    std::vector<object::PortObject*> ports;
    for (size_t i = 0; i < object::kMaxPortObjects; ++i) {
        char name[16];
        std::snprintf(name, sizeof(name), "port-%zu", i);
        auto* p = object::create_port(name);
        check(p != nullptr, "create port within pool");
        ports.push_back(p);
    }
    check(object::create_port("extra") == nullptr, "port pool refuses overflow");
    // Release one and test duplicate name refusal + reuse.
    object::Header* first = &ports[0]->header;
    object::retain(first);
    object::release(first);
    check(object::create_port("port-1") == nullptr, "duplicate port name rejected");
    auto* reused = object::create_port("port-0");
    check(reused != nullptr, "closed port name freed and reusable");

    // Enqueue pending connections up to capacity, then close port to drop them cleanly.
    auto* ev = object::create_event(true, false);
    object::Header* evh = &ev->header;
    object::retain(evh);
    uint32_t queued = 0;
    for (size_t i = 0; i < object::kPortPendingCapacity + 2; ++i) {
        object::PortConnection conn = {100 + static_cast<uint32_t>(i), sys, evh, evh};
        object::retain(evh);
        object::retain(evh);
        if (object::port_enqueue(reused, conn)) {
            ++queued;
        } else {
            object::Header* tmp1 = conn.server_read;
            object::Header* tmp2 = conn.server_write;
            object::release(tmp1);
            object::release(tmp2);
        }
    }
    check(queued == object::kPortPendingCapacity, "port pending queue capped at capacity");
    object::Header* rh = &reused->header;
    object::retain(rh);
    object::release(rh); // drops queued references to evh
    check(evh->refcount == 1, "closing port releases all unaccepted pending connection refs");
    object::release(evh);

    for (size_t i = 1; i < ports.size(); ++i) {
        object::Header* h = &ports[i]->header;
        object::retain(h);
        object::release(h);
    }
}

void test_dir_watches() {
    vfs::Vnode root = {};
    root.type = vfs::NodeType::directory;
    vfs::Vnode child = {};
    child.type = vfs::NodeType::directory;
    vfs::Vnode other = {};
    other.type = vfs::NodeType::directory;
    vfs::Vnode file = {};
    file.type = vfs::NodeType::file;
    g_vnode_parent.clear();
    g_vnode_parent[&child] = &root;
    g_vnode_parent[&other] = &root;

    const int retains_before = g_vfs_retains;
    const int releases_before = g_vfs_releases;

    check(object::create_dir_watch(file, vfs::kChangeFileName, false) == nullptr,
          "dir watch rejects non-directory");
    check(object::create_dir_watch(root, 0, false) == nullptr,
          "dir watch rejects empty mask");
    check(g_vfs_retains == retains_before && g_vfs_releases == releases_before,
          "rejected dir watches leave vfs refcounts balanced");

    std::vector<object::DirWatchObject*> watches;
    for (size_t i = 0; i < object::kMaxDirWatchObjects; ++i) {
        auto* w = object::create_dir_watch(root, vfs::kChangeFileName, false);
        check(w != nullptr, "create dir watch within pool");
        watches.push_back(w);
    }
    check(object::create_dir_watch(root, vfs::kChangeFileName, false) == nullptr,
          "dir watch pool refuses overflow");
    check(g_vfs_retains - retains_before == static_cast<int>(object::kMaxDirWatchObjects) + 1 &&
              g_vfs_releases - releases_before == 1,
          "overflowed dir watch releases its retained vnode");
    for (auto* w : watches) {
        object::Header* h = &w->header;
        object::retain(h);
        object::release(h);
    }
    check(g_vfs_retains == g_vfs_releases + (retains_before - releases_before),
          "closing all dir watches releases every retained vnode");

    auto* exact = object::create_dir_watch(root, vfs::kChangeFileName | vfs::kChangeDirName, false);
    auto* sub = object::create_dir_watch(root, vfs::kChangeWrite, true);
    check(exact != nullptr && sub != nullptr, "reclaim dir watch slots");
    object::Header* eh = &exact->header;
    object::Header* sh = &sub->header;
    object::retain(eh);
    object::retain(sh);

    static int signaled_count = 0;
    static object::Header* last_signaled = nullptr;
    signaled_count = 0;
    last_signaled = nullptr;
    auto on_signal = [](object::Header* h) {
        ++signaled_count;
        last_signaled = h;
    };

    // Child write wakes subtree watch only.
    object::notify_directory_change(child, vfs::kChangeWrite, on_signal);
    check(signaled_count == 1 && last_signaled == sh, "subtree watch catches child write");
    check(!object::can_satisfy_wait(eh) && object::can_satisfy_wait(sh),
          "only matching dir watch signaled");
    // Manual-reset: try_acquire_wait leaves it signaled.
    check(object::try_acquire_wait(sh) && object::can_satisfy_wait(sh),
          "dir watch is manual-reset until reset");
    check(object::reset_dir_watch(sub) == vfs::kChangeWrite && !object::can_satisfy_wait(sh),
          "reset_dir_watch returns observed mask and clears signal");

    // Child file-name change does not wake non-subtree root watch.
    signaled_count = 0;
    object::notify_directory_change(child, vfs::kChangeFileName, on_signal);
    check(signaled_count == 0 && !object::can_satisfy_wait(eh),
          "non-subtree watch ignores child directory");

    // Direct root file-name change wakes exact watch.
    object::notify_directory_change(root, vfs::kChangeFileName, on_signal);
    check(signaled_count == 1 && last_signaled == eh && object::can_satisfy_wait(eh),
          "exact watch catches direct directory change");
    check(object::reset_dir_watch(exact) == vfs::kChangeFileName && !object::can_satisfy_wait(eh),
          "reset_dir_watch clears exact watch");

    object::release(eh);
    object::release(sh);
    check(g_vfs_retains == g_vfs_releases + (retains_before - releases_before),
          "dir watch teardown leaves vfs refcounts balanced");
}

} // namespace

int main() {
    constexpr uint64_t kPages = 256;
    constexpr uint64_t kBase = 0x10000000;
    void* ram = std::aligned_alloc(memory::kPageSize, kPages * memory::kPageSize);
    check(ram != nullptr, "host RAM allocated");
    boot::MemoryRegion map[1] = {{kBase, kPages * memory::kPageSize, boot::MemoryRegionType::usable}};
    boot::BootInfo info = {};
    info.hhdm_offset = reinterpret_cast<uint64_t>(ram) - kBase;
    info.memory_map = map;
    info.memory_map_entries = 1;
    g_hhdm = info.hhdm_offset;
    memory::initialize(info);
    check(memory::ready(), "physical memory ready");

    test_pool_exhaustion_and_reclaim();
    test_refcounting_primitives();
    test_sections_and_cache();
    test_ports();
    test_dir_watches();

    std::free(ram);
    std::printf("object-table-test: PASS (%d checks)\n", g_checks);
    return 0;
}
