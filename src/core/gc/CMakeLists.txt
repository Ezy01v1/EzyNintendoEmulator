add_library(ezy_gc STATIC gekko/gekko.cpp gekko/gekko_integer.cpp gekko/gekko_fpu.cpp gekko/gekko_paired.cpp gekko/gekko_jit.cpp gekko/known_code.cpp gekko/thp.cpp gekko/thp_transform.cpp gekko/gekko_video.cpp
            disc.cpp dol.cpp hle_boot.cpp guest_ram.cpp memory.cpp idle_loop.cpp scheduler.cpp pi.cpp mi.cpp vi.cpp di.cpp si.cpp exi.cpp memory_card.cpp card_file.cpp ipl_font.cpp ai.cpp dsp.cpp dsp_ax.cpp dsp_zelda.cpp dsp_zelda_mixer.cpp
            gx_vertex.cpp gx_fifo.cpp gx/gx_state.cpp gx/vertex_loader.cpp gx/null_backend.cpp gx/efb_copy.cpp gx/deferred_copies.cpp gx/host_access.cpp gx/transform.cpp gx/primitives.cpp gx/draw_state.cpp
            gx/texture_decode.cpp gx/xxh64.cpp gx/texture_pack.cpp gx/texture_cache.cpp gx/pixel_key.cpp gx/efb_encode.cpp gamecube.cpp
            wii/aes.cpp wii/hollywood.cpp wii/ios.cpp wii/nand.cpp wii/bluetooth.cpp wii/wiimote.cpp wii/wii_boot.cpp wii/dsp_ax_wii.cpp)
target_include_directories(ezy_gc PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_link_libraries(ezy_gc PRIVATE ezy_jit ezy_warnings)
target_sources(ezy_gc PRIVATE gekko/gekko_dispatch.cpp)
if(EZY_N64_CPU_JIT AND EZY_HOST_X64 AND WIN32)
    target_link_libraries(ezy_gc PRIVATE asmjit::asmjit)
endif()
# Runs only where the processor has it (jit::host_has_fma()).
if(MSVC)
    set_source_files_properties(gekko/thp_transform.cpp PROPERTIES COMPILE_OPTIONS /arch:AVX)
endif()
