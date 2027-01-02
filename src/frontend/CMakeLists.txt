add_executable(ezyemu main.cpp debugger.cpp chip8_system.cpp gameboy_system.cpp gba_system.cpp n64_system.cpp gamecube_system.cpp wii_input.cpp phone_remote.cpp gpu_screen.cpp host_priority.cpp
    library.cpp settings.cpp ui_input.cpp picture.cpp game_session.cpp ui_draw.cpp app.cpp app_settings.cpp app_script.cpp cover_art.cpp ezyemu.rc)
if(MSVC)
    target_sources(ezyemu PRIVATE ezyemu.manifest)
endif()
target_link_libraries(ezyemu PRIVATE ezy_chip8 ezy_gb ezy_gba ezy_n64 ezy_gc ezy_gc_d3d11 SDL3::SDL3 imgui ezy_warnings windowscodecs ole32 winhttp ws2_32)
