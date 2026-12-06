#pragma once

#include <stddef.h>
#include <stdint.h>

namespace device { struct Device; }

namespace object { struct IoObject; }
namespace process { struct Thread; }

namespace pty {

void initialize();
bool is_device(const device::Device* driver);
bool readable(uint64_t state);
bool writable(uint64_t state);
bool hungup(uint64_t state);
int transfer(process::Thread&, uint64_t fd, object::IoObject&, uint64_t buffer, size_t count, bool write, bool may_block = true);
void recheck(process::Thread&);
// POSIX/SUN /dev basename; an exact "pts/" followed by a canonical index.
bool is_slave_name(const char* name);

} // namespace pty
