# Frontend pieces that need no window or audio device (no SDL).
add_executable(ezy_frontend_tests test_time_stretch.cpp test_library.cpp test_settings.cpp test_ui_input.cpp test_picture.cpp test_cover_art.cpp
    ${PROJECT_SOURCE_DIR}/src/frontend/library.cpp
    ${PROJECT_SOURCE_DIR}/src/frontend/settings.cpp
    ${PROJECT_SOURCE_DIR}/src/frontend/ui_input.cpp
    ${PROJECT_SOURCE_DIR}/src/frontend/cover_art.cpp)
target_include_directories(ezy_frontend_tests PRIVATE ${PROJECT_SOURCE_DIR}/src/frontend)
target_link_libraries(ezy_frontend_tests PRIVATE doctest::doctest_with_main ezy_warnings)
if(WIN32)
    target_sources(ezy_frontend_tests PRIVATE ${PROJECT_SOURCE_DIR}/src/frontend/picture.cpp)
    target_link_libraries(ezy_frontend_tests PRIVATE windowscodecs ole32 winhttp)
elseif(APPLE)
    target_sources(ezy_frontend_tests PRIVATE ${PROJECT_SOURCE_DIR}/src/frontend/picture_mac.cpp ${PROJECT_SOURCE_DIR}/src/frontend/cover_download_mac.cpp)
    target_link_libraries(ezy_frontend_tests PRIVATE "-framework CoreFoundation" "-framework CoreGraphics" "-framework ImageIO" ${CMAKE_OSX_SYSROOT}/usr/lib/libcurl.tbd)
endif()
target_compile_definitions(ezy_frontend_tests PRIVATE DOCTEST_CONFIG_USE_STD_HEADERS)
add_test(NAME ezy_frontend_tests COMMAND ezy_frontend_tests)
