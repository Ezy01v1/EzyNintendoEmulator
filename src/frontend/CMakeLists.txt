add_executable(ezyemu main.cpp debugger.cpp chip8_system.cpp gameboy_system.cpp gba_system.cpp n64_system.cpp gamecube_system.cpp gpu_screen.cpp host_priority.cpp)
target_link_libraries(ezyemu PRIVATE ezy_chip8 ezy_gb ezy_gba ezy_n64 ezy_gc ezy_gc_d3d11 SDL3::SDL3 imgui ezy_warnings)
