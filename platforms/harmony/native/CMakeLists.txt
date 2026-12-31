cmake_minimum_required(VERSION 3.16)
project(ftcore LANGUAGES C CXX)
if(NOT CMAKE_SYSTEM_NAME STREQUAL "OHOS" OR NOT OHOS_ARCH STREQUAL "arm64-v8a")
    message(FATAL_ERROR "Build only for HarmonyOS arm64")
endif()
get_filename_component(ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../.." ABSOLUTE)
set(SQLITE_DIR "${ROOT}/.work/sqlite/sqlite-amalgamation-3500400")
add_library(ftcore SHARED napi.cpp "${ROOT}/src/api/file_transfer.cpp"
    "${ROOT}/src/adapters/sqlite/task_store.cpp" "${SQLITE_DIR}/sqlite3.c")
target_include_directories(ftcore PRIVATE "${ROOT}/src" "${ROOT}/include" "${SQLITE_DIR}")
target_compile_features(ftcore PRIVATE cxx_std_17)
target_compile_definitions(ftcore PRIVATE SQLITE_OMIT_LOAD_EXTENSION SQLITE_THREADSAFE=1)
target_compile_options(ftcore PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wextra;-fexceptions>)
set_target_properties(ftcore PROPERTIES C_VISIBILITY_PRESET hidden CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)
target_link_libraries(ftcore PRIVATE libace_napi.z.so)
target_link_options(ftcore PRIVATE -Wl,--no-undefined -Wl,--exclude-libs,ALL
    "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/exports.map")
set_property(TARGET ftcore APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/exports.map")
