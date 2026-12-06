#pragma once

namespace device { struct Device; }

namespace pty {

void initialize();
bool is_device(const device::Device* driver);
// POSIX/SUN /dev basename; an exact "pts/" followed by a canonical index.
bool is_slave_name(const char* name);

} // namespace pty
