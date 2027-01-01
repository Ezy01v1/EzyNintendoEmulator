add_executable(ezy_gc_tests test_main.cpp test_gekko_integer.cpp test_gekko_jit.cpp test_thp.cpp test_gekko_system.cpp test_gekko_fpu.cpp
                            test_gekko_paired.cpp test_idle_loop.cpp test_disc_boot.cpp test_memory.cpp test_scheduler.cpp test_pi_vi.cpp
                            test_di.cpp test_si_exi.cpp test_memory_card.cpp test_dsp_ai.cpp test_dsp_ax.cpp test_dsp_zelda_mixer.cpp test_gx_fifo.cpp test_gx_state.cpp test_vertex_loader.cpp test_efb_copy.cpp test_transform.cpp test_primitives.cpp
                            test_texture_decode.cpp test_wiimote.cpp test_wii.cpp test_texture_pack.cpp test_pixel_key.cpp test_efb_encode.cpp test_runner.cpp)
target_link_libraries(ezy_gc_tests PRIVATE ezy_gc doctest::doctest ezy_warnings)
# The runner's run loop (gc_run.hpp) is header-only, tested here as the runner uses it.
target_include_directories(ezy_gc_tests PRIVATE ${PROJECT_SOURCE_DIR}/tools/gc_runner)
# Lets doctest print std::string_view on MSVC (it otherwise forward-declares std::ostream).
target_compile_definitions(ezy_gc_tests PRIVATE DOCTEST_CONFIG_USE_STD_HEADERS)
add_test(NAME ezy_gc_tests COMMAND ezy_gc_tests)
set_tests_properties(ezy_gc_tests PROPERTIES TIMEOUT 240)
