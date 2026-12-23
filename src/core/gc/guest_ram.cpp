#include "gc/guest_ram.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace ezy::gc {

GuestRam::GuestRam(std::size_t bytes) {
#ifdef _WIN32
    if (const auto section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                                static_cast<DWORD>(bytes), nullptr)) {
        auto* first = MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, bytes);
        auto* second = first ? MapViewOfFile(section, FILE_MAP_READ, 0, 0, bytes) : nullptr;
        CloseHandle(section);  // the views keep it
        if (second) {
            bytes_ = {static_cast<std::uint8_t*>(first), bytes};
            alias_ = {static_cast<const std::uint8_t*>(second), bytes};
            return;
        }
        if (first) UnmapViewOfFile(first);
    }
#endif
    heap_.resize(bytes);
    bytes_ = heap_;
#ifndef _WIN32
    alias_ = heap_;  // nothing protects pages here
#endif
}

GuestRam::~GuestRam() {
#ifdef _WIN32
    if (!alias_.empty()) {
        UnmapViewOfFile(alias_.data());
        UnmapViewOfFile(bytes_.data());
    }
#endif
}

}  // namespace ezy::gc
