#include "gc/idle_loop.hpp"

#include <unordered_set>

namespace ezy::gc {

bool MemoryWatch::restored() const {
    if (!changed_) return true;
    // The first write to each byte knows what was there.
    std::unordered_set<const std::uint8_t*> seen;
    for (const auto& w : writes_)
        for (unsigned i = 0; i < w.bytes; ++i)
            if (seen.insert(w.at + i).second && w.at[i] != w.before[i]) return false;
    return true;
}

}  // namespace ezy::gc
