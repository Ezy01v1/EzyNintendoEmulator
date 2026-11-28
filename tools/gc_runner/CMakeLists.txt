add_executable(ezy_gc_runner main.cpp)
target_link_libraries(ezy_gc_runner PRIVATE ezy_gc ezy_gc_d3d11 ezy_warnings)
