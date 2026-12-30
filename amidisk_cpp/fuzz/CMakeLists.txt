# Fuzzers: cmake -DAMIDISK_FUZZ=ON.
#   clang: -DCMAKE_CXX_FLAGS="-fsanitize=fuzzer-no-link,address,undefined"
#   MSVC:  -DCMAKE_CXX_FLAGS="/EHsc /fsanitize=address /fsanitize=fuzzer", build the fuzz_* targets only
# -DAMIDISK_FUZZ_REPLAY=ON builds the same targets as plain corpus runners
# (for valgrind or compilers without libFuzzer).
option(AMIDISK_FUZZ_REPLAY "Build fuzz targets as corpus replay programs" OFF)

foreach(name fs image input container)
    add_executable(fuzz_${name} fuzz_${name}.cpp)
    target_link_libraries(fuzz_${name} PRIVATE libamidisk)
    if(AMIDISK_FUZZ_REPLAY)
        target_sources(fuzz_${name} PRIVATE replay_main.cpp)
    elseif(NOT MSVC)
        target_link_options(fuzz_${name} PRIVATE -fsanitize=fuzzer)
    endif()
endforeach()
