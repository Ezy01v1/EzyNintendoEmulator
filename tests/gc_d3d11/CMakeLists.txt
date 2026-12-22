# The Direct3D 11 GX backend, always on WARP.
add_executable(ezy_gc_d3d11_tests test_d3d11_backend.cpp test_d3d11_draw.cpp test_d3d11_texture.cpp test_d3d11_tev.cpp test_d3d11_copy.cpp test_d3d11_indirect.cpp test_deferred_copies.cpp test_shader_cache.cpp)
target_link_libraries(ezy_gc_d3d11_tests PRIVATE ezy_gc_d3d11 ezy_gc doctest::doctest_with_main ezy_warnings)
target_compile_definitions(ezy_gc_d3d11_tests PRIVATE DOCTEST_CONFIG_USE_STD_HEADERS)
add_test(NAME ezy_gc_d3d11_tests COMMAND ezy_gc_d3d11_tests)
set_tests_properties(ezy_gc_d3d11_tests PROPERTIES TIMEOUT 120)
