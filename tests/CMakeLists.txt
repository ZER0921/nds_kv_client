find_package(GTest REQUIRED)
include(GoogleTest)

set(NDS_KV_CLIENT_TEST_SOURCES
    kv_client_config_test.cc
    kv_namespace_hash_test.cc
)

# The in-memory libndskv backend is only available with NDS_KV_BACKEND=memory.
if(NDS_KV_BACKEND STREQUAL "memory")
    list(APPEND NDS_KV_CLIENT_TEST_SOURCES
        nds_memory_test.cc
        nds_kv_client_test.cc
    )
endif()

add_executable(nds_kv_client_test ${NDS_KV_CLIENT_TEST_SOURCES})

# Tests also exercise internal headers that are not part of the public include/ directory.
target_include_directories(nds_kv_client_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src)

target_link_libraries(nds_kv_client_test
    PRIVATE
        nds_kv_client
        nds_kv_backend
        GTest::gtest
        GTest::gtest_main
)

gtest_discover_tests(nds_kv_client_test)
