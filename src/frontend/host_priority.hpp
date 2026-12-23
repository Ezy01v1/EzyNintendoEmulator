#pragma once

namespace ezy::frontend {

// Asks the system to run this process before ordinary ones. A machine emulated on several
// threads misses its field when any one of them waits for a browser's turn to end.
void raise_process_priority();

}  // namespace ezy::frontend
