include(FetchContent)
FetchContent_Declare(
  googletest
  URL https://github.com/google/googletest/archive/03597a01ee50ed33e9dfd640b249b4be3799d395.zip
)
FetchContent_MakeAvailable(googletest)

add_executable(amidisk_tests
    test_blkdev.cpp
    test_containers.cpp
    test_rdb_write.cpp
    test_ffs.cpp
    test_ffs_modify.cpp
    test_ffs_smoke.cpp
    test_ffs_perf_features.cpp
    test_bitmap_flush.cpp
    test_archives.cpp
    test_pfs3_read.cpp
    test_pfs3_write.cpp
    test_sfs_read.cpp test_sfs_write.cpp
    test_engine_common.cpp
    test_sfs0.cpp
    test_sfs2.cpp
    test_ngfs.cpp
    test_ffs_regressions.cpp
    test_threads.cpp
    test_rdb_rescue.cpp
    test_util.cpp
    test_parity_regressions.cpp
    test_compose.cpp
    test_compose_yaml.cpp
    # test_matrix.cpp
    # test_rescue.cpp
    # test_cli.cpp
)

target_link_libraries(amidisk_tests
    PRIVATE
    libamicompose
    libamidisk
    GTest::gtest_main
)

# the Python engines are the reference of the parity tests
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    target_compile_definitions(amidisk_tests PRIVATE
        AMIDISK_PYTHON="${Python3_EXECUTABLE}"
        AMIDISK_PYTHON_SRC="${CMAKE_CURRENT_SOURCE_DIR}/../../amidisk_python/src")
endif()

# per-test scratch folders of the compose tests live in the build tree
target_compile_definitions(amidisk_tests PRIVATE
    AMIDISK_TEST_SCRATCH="${CMAKE_BINARY_DIR}/test-scratch"
    AMIDISK_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/../../data")

include(GoogleTest)
gtest_discover_tests(amidisk_tests)

find_package(Threads REQUIRED)
target_link_libraries(amidisk_tests PRIVATE Threads::Threads)
