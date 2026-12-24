#pragma once

#include <filesystem>

namespace ezy::frontend {

struct AppOptions {
    // Draw every screen with sample data into this folder, one PNG each, and leave.
    std::filesystem::path capture;
    // Take orders from this file with a virtual pad (app_script.cpp), and use this folder instead
    // of the user's.
    std::filesystem::path script, folder;
};

// The interface: the library, the games and their menus. Returns the process's exit code.
int run_app(const AppOptions& options);

}  // namespace ezy::frontend
