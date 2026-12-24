add_executable(ezyemu main.cpp debugger.cpp chip8_system.cpp gameboy_system.cpp gba_system.cpp n64_system.cpp gamecube_system.cpp gpu_screen.cpp host_priority.cpp
    library.cpp settings.cpp ui_input.cpp game_session.cpp ui_draw.cpp app.cpp app_settings.cpp app_script.cpp cover_art.cpp)
target_link_libraries(ezyemu PRIVATE ezy_chip8 ezy_gb ezy_gba ezy_n64 ezy_gc SDL3::SDL3 imgui ezy_warnings)
if(WIN32)
    target_sources(ezyemu PRIVATE picture.cpp ezyemu.rc)
    target_link_libraries(ezyemu PRIVATE ezy_gc_d3d11 windowscodecs ole32 winhttp)
elseif(APPLE)
    # No Direct3D 11, so GameCube discs are listed but do not open.
    target_sources(ezyemu PRIVATE picture_mac.cpp cover_download_mac.cpp ezyemu.icns)
    target_link_libraries(ezyemu PRIVATE "-framework CoreFoundation" "-framework CoreGraphics" "-framework ImageIO" ${CMAKE_OSX_SYSROOT}/usr/lib/libcurl.tbd)
    set_source_files_properties(ezyemu.icns PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
    set_target_properties(ezyemu PROPERTIES MACOSX_BUNDLE ON
        MACOSX_BUNDLE_BUNDLE_NAME "EzyNintendo"
        MACOSX_BUNDLE_GUI_IDENTIFIER "ezyemu"
        MACOSX_BUNDLE_ICON_FILE "ezyemu.icns")
endif()
