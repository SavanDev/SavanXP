#pragma once

#include <stddef.h>
#include <stdint.h>

namespace device { struct Device; }

namespace object { struct IoObject; }
namespace process { struct Process; struct Thread; }

namespace pty {

void initialize();
using TerminalSignal = void (*)(uint32_t session, uint32_t group, unsigned signal);
using TerminalAccess = int (*)(process::Process&, uint32_t session, uint32_t foreground, bool write);
using TerminalHangup = void (*)(uint32_t session, uint32_t foreground);
void register_terminal_events(TerminalSignal signal, TerminalAccess access, TerminalHangup hangup);
bool is_device(const device::Device* driver);
// Opened slave/session association. A hung-up or recycled pair is not a tty.
bool claim_terminal(uint64_t state, uint32_t session, uint32_t group);
bool controlling_path(uint32_t session, char path[12]);
int foreground(uint64_t state, uint32_t session);
int set_foreground(uint64_t state, uint32_t session, uint32_t group);
uint32_t session_of(uint64_t state);
bool readable(uint64_t state);
bool writable(uint64_t state);
bool hungup(uint64_t state);
int transfer(process::Thread&, uint64_t fd, object::IoObject&, uint64_t buffer, size_t count, bool write, bool may_block = true);
void recheck(process::Thread&);
// POSIX/SUN /dev basename; an exact "pts/" followed by a canonical index.
bool is_slave_name(const char* name);

} // namespace pty
