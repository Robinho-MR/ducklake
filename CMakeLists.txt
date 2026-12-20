cmake_minimum_required(VERSION 3.5...3.29)

project(ducklake)

# DuckLake is written against DuckDB's stable C++ API only
# (tools/cpp/duckdb_cpp.hpp): it includes nothing of the engine. It is built
# twice from the same sources: ducklake_extension, a static archive linked into
# the DuckDB binaries, and ducklake_loadable_extension
# (ducklake.duckdb_extension), which routes every engine call through the
# extension vtable. The sources of the engine-internal implementation in src/
# are kept for reference while the port is in progress, and are not built.

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set_extension_version_sources(ducklake)

set(DUCKLAKE_INCLUDE_DIRS ${CMAKE_CURRENT_LIST_DIR}/src/v2/include
                          ${DUCKDB_MODULE_BASE_DIR}/tools/cpp)

set(DUCKLAKE_EXTENSION_FILES
    src/v2/ducklake_v2_catalog.cpp src/v2/ducklake_v2_extension.cpp
    src/v2/ducklake_v2_maintenance.cpp src/v2/ducklake_v2_scan.cpp
    src/v2/ducklake_v2_util.cpp src/v2/ducklake_v2_layout.cpp src/v2/ducklake_v2_inline.cpp)

build_static_extension_capi_unstable(ducklake "" ${DUCKLAKE_EXTENSION_FILES})
target_include_directories(ducklake_extension PRIVATE ${DUCKLAKE_INCLUDE_DIRS})
target_link_libraries(ducklake_extension duckdb_cpp_api)

if(EMSCRIPTEN OR WASM_LOADABLE_EXTENSIONS)
  build_loadable_extension_capi_unstable(
    ducklake "" ${DUCKLAKE_EXTENSION_FILES}
    ${DUCKDB_MODULE_BASE_DIR}/tools/cpp/duckdb_cpp.cpp)
else()
  build_loadable_extension_capi_unstable(ducklake "" ${DUCKLAKE_EXTENSION_FILES})
  target_link_libraries(ducklake_loadable_extension duckdb_cpp_api_loadable)
endif()
target_compile_definitions(ducklake_loadable_extension
                           PRIVATE DUCKDB_CPP_API_LOADABLE)
target_include_directories(ducklake_loadable_extension
                           PRIVATE ${DUCKLAKE_INCLUDE_DIRS})

install(
  TARGETS ducklake_extension
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")
