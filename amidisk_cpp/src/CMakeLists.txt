add_library(libamidisk STATIC
    blkdev/blkdev.cpp
    blkdev/image_file.cpp
    blkdev/vhd.cpp
    blkdev/part_blkdev.cpp
    blkdev/overlay.cpp
    blkdev/bulk_cache.cpp
    rdb/blocks.cpp
    rdb/rdisk.cpp
    rdb/rescue.cpp
    fs/util.cpp
    fs/ffs.cpp
    fs/pfs3.cpp
    fs/sfs.cpp
    fs/sfs_check.cpp
    fs/ngfs.cpp
    fs/ngfs_check.cpp
    archives/tar.cpp
    archives/base.cpp
    archives/inflate.cpp
    archives/lha.cpp
    archives/rar.cpp
    archives/sevenz.cpp
    archives/zip.cpp
    image.cpp
    cli_util.cpp
    commands.cpp
    md5.cpp
    safety.cpp
    output.cpp
)

target_include_directories(libamidisk PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(libamidisk PUBLIC CLI11::CLI11 nlohmann_json::nlohmann_json)

# Layered volumes (doc/layered-volumes-design.md)
add_library(libamicompose STATIC
    compose/descriptor.cpp
    compose/union.cpp
    compose/build.cpp
    compose/sidecar.cpp
    compose/cache.cpp
    compose/session.cpp
    compose/writeback.cpp
    compose/c_api.cpp
)
target_link_libraries(libamicompose PUBLIC libamidisk)
target_compile_definitions(libamicompose PRIVATE
    AMIDISK_DATA_DIR="${PROJECT_SOURCE_DIR}/../data")

add_executable(amidisk main.cpp compose/compose_cli.cpp)
target_compile_definitions(amidisk PRIVATE AMIDISK_VERSION="${PROJECT_VERSION}")
if(MSVC)
  target_sources(amidisk PRIVATE utf8.manifest)
endif()
target_link_libraries(amidisk PRIVATE libamicompose libamidisk)
