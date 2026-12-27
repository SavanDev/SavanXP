#include "kernel/subsystem.hpp"

#include "kernel/process.hpp"

namespace subsystem {
namespace {

Dispatcher g_table[static_cast<size_t>(Id::count)] = {};
Dispatcher g_trap_table[static_cast<size_t>(Id::count)] = {};
size_t g_state_size[static_cast<size_t>(Id::count)] = {};
size_t g_thread_state_size[static_cast<size_t>(Id::count)] = {};
WaitRecheck g_wait_recheck[static_cast<size_t>(Id::count)] = {};
StorageFree g_storage_free[static_cast<size_t>(Id::count)] = {};
UnlockedDispatcher g_unlocked[static_cast<size_t>(Id::count)] = {};
ThreadTick g_thread_tick[static_cast<size_t>(Id::count)] = {};
UserResume g_user_resume[static_cast<size_t>(Id::count)] = {};
StateHook g_state_copied[static_cast<size_t>(Id::count)] = {};
StateHook g_state_released[static_cast<size_t>(Id::count)] = {};
ChildEvent g_child_event[static_cast<size_t>(Id::count)] = {};
ProcessGroup g_process_group[static_cast<size_t>(Id::count)] = {};
StartDirectory g_start_directory[static_cast<size_t>(Id::count)] = {};

} // namespace

void reset() {
    for (auto& entry : g_table) {
        entry = nullptr;
    }
    for (auto& entry : g_trap_table) {
        entry = nullptr;
    }
    for (auto& bytes : g_state_size) {
        bytes = 0;
    }
    for (auto& bytes : g_thread_state_size) {
        bytes = 0;
    }
    for (auto& hook : g_wait_recheck) {
        hook = nullptr;
    }
    for (auto& hook : g_storage_free) {
        hook = nullptr;
    }
    for (auto& hook : g_unlocked) {
        hook = nullptr;
    }
    for (size_t index = 0; index < static_cast<size_t>(Id::count); ++index) {
        g_state_copied[index] = nullptr;
        g_state_released[index] = nullptr;
        g_start_directory[index] = nullptr;
        g_thread_tick[index] = nullptr;
        g_user_resume[index] = nullptr;
        g_child_event[index] = nullptr;
        g_process_group[index] = nullptr;
    }
}

// Per-process private state sizing, registered by the subsystem itself.
size_t registered_state_size(Id id) {
    const auto index = static_cast<size_t>(id);
    if (index >= static_cast<size_t>(Id::count)) {
        return 0;
    }
    return g_state_size[index];
}

bool register_dispatcher(Id id, Dispatcher fn) {
    const auto index = static_cast<size_t>(id);
    if (index >= static_cast<size_t>(Id::count)) {
        return false;
    }
    g_table[index] = fn;
    return true;
}

Dispatcher dispatcher_for(Id id) {
    const auto index = static_cast<size_t>(id);
    if (index >= static_cast<size_t>(Id::count)) {
        return nullptr;
    }
    return g_table[index];
}

void register_process_state_size(Id id, size_t bytes) {
    const auto index = static_cast<size_t>(id);
    if (index >= static_cast<size_t>(Id::count)) {
        return;
    }
    g_state_size[index] = bytes;
}

size_t process_state_size(Id id) {
    const auto index = static_cast<size_t>(id);
    if (index >= static_cast<size_t>(Id::count)) {
        return 0;
    }
    return g_state_size[index];
}

void register_process_state_hooks(Id id, StateHook copied, StateHook released) {
    const auto index = static_cast<size_t>(id);
    if (index >= static_cast<size_t>(Id::count)) {
        return;
    }
    g_state_copied[index] = copied;
    g_state_released[index] = released;
}

void process_state_copied(Id id, process::Process& proc) {
    const auto index = static_cast<size_t>(id);
    if (index < static_cast<size_t>(Id::count) && g_state_copied[index] != nullptr) {
        g_state_copied[index](proc);
    }
}

void process_state_released(Id id, process::Process& proc) {
    const auto index = static_cast<size_t>(id);
    if (index < static_cast<size_t>(Id::count) && g_state_released[index] != nullptr) {
        g_state_released[index](proc);
    }
}

void register_start_directory(Id id, StartDirectory hook) {
    const auto index = static_cast<size_t>(id);
    if (index >= static_cast<size_t>(Id::count)) {
        return;
    }
    g_start_directory[index] = hook;
}

int set_start_directory(Id id, process::Process& proc, const char* path) {
    const auto index = static_cast<size_t>(id);
    if (index >= static_cast<size_t>(Id::count) || g_start_directory[index] == nullptr) {
        return 0;
    }
    return g_start_directory[index](proc, path);
}

void register_thread_state_size(Id id, size_t bytes) {
    const auto index = static_cast<size_t>(id);
    if (index >= static_cast<size_t>(Id::count)) {
        return;
    }
    g_thread_state_size[index] = bytes;
}

size_t thread_state_size(Id id) {
    const auto index = static_cast<size_t>(id);
    if (index >= static_cast<size_t>(Id::count)) {
        return 0;
    }
    return g_thread_state_size[index];
}

void register_wait_recheck(Id id, WaitRecheck fn) {
    const auto index = static_cast<size_t>(id);
    if (index >= static_cast<size_t>(Id::count)) {
        return;
    }
    g_wait_recheck[index] = fn;
}

void recheck_parked_thread(process::Thread& thread, uint64_t now_ms, bool honour_deadline) {
    const auto index = static_cast<size_t>(thread.process->subsystem_id);
    if (index >= static_cast<size_t>(Id::count)) {
        return;
    }
    const WaitRecheck hook = g_wait_recheck[index];
    if (hook != nullptr) {
        hook(thread, now_ms, honour_deadline);
    }
}

void register_user_events(Id id, ThreadTick tick, UserResume resume) {
    const auto index = static_cast<size_t>(id);
    if (index < static_cast<size_t>(Id::count)) {
        g_thread_tick[index] = tick;
        g_user_resume[index] = resume;
    }
}

void tick_thread(process::Thread& thread, uint64_t now_ms) {
    const auto index = static_cast<size_t>(thread.process->subsystem_id);
    if (index < static_cast<size_t>(Id::count) && g_thread_tick[index] != nullptr)
        g_thread_tick[index](thread, now_ms);
}

void prepare_user_resume(process::Thread& thread, process::SavedContext& context) {
    const auto index = static_cast<size_t>(thread.process->subsystem_id);
    if (index < static_cast<size_t>(Id::count) && g_user_resume[index] != nullptr)
        g_user_resume[index](thread, context);
}

bool has_user_resume(Id id) {
    const auto index = static_cast<size_t>(id);
    return index < static_cast<size_t>(Id::count) && g_user_resume[index] != nullptr;
}

void register_child_events(Id id, ChildEvent fn) {
    const auto index = static_cast<size_t>(id);
    if (index < static_cast<size_t>(Id::count)) g_child_event[index] = fn;
}
void register_process_groups(Id id, ProcessGroup fn) {
    const auto index = static_cast<size_t>(id);
    if (index < static_cast<size_t>(Id::count)) g_process_group[index] = fn;
}
uint32_t process_group(const process::Process& proc) {
    const auto index = static_cast<size_t>(proc.subsystem_id);
    return index < static_cast<size_t>(Id::count) && g_process_group[index] ? g_process_group[index](proc) : 0;
}
void notify_child_event(process::Process& parent, process::Process& child, bool exited) {
    const auto index = static_cast<size_t>(parent.subsystem_id);
    if (index < static_cast<size_t>(Id::count) && g_child_event[index]) g_child_event[index](parent, child, exited);
}

void register_storage_free(Id id, StorageFree fn) {
    const auto index = static_cast<size_t>(id);
    if (index >= static_cast<size_t>(Id::count)) {
        return;
    }
    g_storage_free[index] = fn;
}

bool runs_without_storage(Id id, process::Process& proc, const process::SavedContext& context) {
    const auto index = static_cast<size_t>(id);
    if (index >= static_cast<size_t>(Id::count) || g_storage_free[index] == nullptr) {
        return false;
    }
    return g_storage_free[index](proc, context);
}

void register_unlocked_dispatcher(Id id, UnlockedDispatcher fn) {
    const auto index = static_cast<size_t>(id);
    if (index >= static_cast<size_t>(Id::count)) {
        return;
    }
    g_unlocked[index] = fn;
}

bool dispatch_unlocked(Id id, process::Thread& caller, process::SavedContext* context,
                       process::SavedContext*& out_context) {
    const auto index = static_cast<size_t>(id);
    if (index >= static_cast<size_t>(Id::count) || g_unlocked[index] == nullptr) {
        return false;
    }
    return g_unlocked[index](caller, context, out_context);
}

void register_trap_dispatcher(Id id, Dispatcher fn) {
    const auto index = static_cast<size_t>(id);
    if (index >= static_cast<size_t>(Id::count)) {
        return;
    }
    g_trap_table[index] = fn;
}

Dispatcher trap_dispatcher_for(Id id) {
    const auto index = static_cast<size_t>(id);
    if (index >= static_cast<size_t>(Id::count)) {
        return nullptr;
    }
    return g_trap_table[index];
}

process::SavedContext* dispatch(Id id, process::SavedContext* context) {
    Dispatcher fn = dispatcher_for(id);
    return fn != nullptr ? fn(context) : context;
}

} // namespace subsystem
