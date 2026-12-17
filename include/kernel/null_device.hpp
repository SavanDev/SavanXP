#pragma once

namespace null_device {

// /dev/null: every write is accepted whole and discarded; every read is the
// end of the file.
void initialize();
bool ready();

} // namespace null_device
