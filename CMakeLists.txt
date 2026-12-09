cmake_minimum_required(VERSION 3.18)
project(nds_kv_client LANGUAGES CXX VERSION 0.1.0)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

option(BUILD_UNIT_TESTS "Build nds_kv_client unit tests." ON)
option(WARNINGS_AS_ERRORS "Treat compiler warnings as errors." OFF)

# Path to libndskv.so. It is not needed until NDSKvClient starts calling the NDS::* API
# declared in third_party/ndskv/nds_interface.h; leave empty to build the library standalone.
set(NDS_KV_LIB "" CACHE FILEPATH "Path to libndskv.so used by NDSKvClient")

# Directory holding nds_interface.h. Defaults to the vendored copy that is kept byte-identical
# to the libndskv wrapper project; point it at the deployment SDK to compile against the header
# that ships with libndskv.so.
set(NDS_KV_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ndskv"
    CACHE PATH "Directory containing nds_interface.h")
if(NOT EXISTS ${NDS_KV_INCLUDE_DIR}/nds_interface.h)
    message(FATAL_ERROR "nds_interface.h not found in NDS_KV_INCLUDE_DIR: ${NDS_KV_INCLUDE_DIR}")
endif()

set(NDS_KV_CLIENT_PUBLIC_FLAGS "")
set(NDS_KV_CLIENT_PRIVATE_FLAGS -Wall -Wextra)
if(WARNINGS_AS_ERRORS)
    list(APPEND NDS_KV_CLIENT_PRIVATE_FLAGS -Werror)
endif()

file(GLOB_RECURSE NDS_KV_CLIENT_SOURCES CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/src/*.cc
)

add_library(nds_kv_client SHARED ${NDS_KV_CLIENT_SOURCES})

target_include_directories(nds_kv_client
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE
        # Third-party implementation details: not installed, not visible to consumers.
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/xxhash
        ${NDS_KV_INCLUDE_DIR}
)

# xxHash is consumed as a single-header library in inline mode (see draft.md). The macro stays
# PRIVATE so it cannot leak into consumers that ship their own xxhash.h.
target_compile_definitions(nds_kv_client PRIVATE XXH_INLINE_ALL)

target_compile_options(nds_kv_client
    PRIVATE ${NDS_KV_CLIENT_PRIVATE_FLAGS}
)

if(NDS_KV_CLIENT_PUBLIC_FLAGS)
    target_compile_options(nds_kv_client PUBLIC ${NDS_KV_CLIENT_PUBLIC_FLAGS})
endif()

if(NDS_KV_LIB)
    if(NOT EXISTS ${NDS_KV_LIB})
        message(FATAL_ERROR "NDS_KV_LIB does not exist: ${NDS_KV_LIB}")
    endif()
    target_link_libraries(nds_kv_client PRIVATE ${NDS_KV_LIB})
    set_target_properties(nds_kv_client PROPERTIES INSTALL_RPATH "$ORIGIN")
endif()

if(BUILD_UNIT_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

install(TARGETS nds_kv_client LIBRARY DESTINATION lib)
install(DIRECTORY include/ DESTINATION include)
