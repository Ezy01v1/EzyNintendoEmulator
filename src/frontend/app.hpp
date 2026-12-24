#pragma once

#include <filesystem>

namespace ezy::frontend {

struct AppOptions {
    // Draw every screen with sample data into this folder, one PNG each, and leave.
    std::filesystem::path capture;
};

// The interface: the library, the games and their menus. Returns the process's exit code.
int run_app(const AppOptions& options);

}  // namespace ezy::frontend
