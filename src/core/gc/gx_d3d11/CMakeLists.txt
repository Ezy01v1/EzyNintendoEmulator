# The GX on Direct3D 11. Kept out of ezy_gc so the core never depends on Direct3D; only the
# runner, the frontend and ezy_gc_d3d11_tests link it.
add_library(ezy_gc_d3d11 STATIC d3d11_backend.cpp png_file.cpp hlsl_gen.cpp shader_cache.cpp shader_compiler.cpp)
target_link_libraries(ezy_gc_d3d11 PUBLIC ezy_gc PRIVATE d3d11 dxgi d3dcompiler ole32 windowscodecs ezy_warnings)
target_compile_definitions(ezy_gc_d3d11 PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
