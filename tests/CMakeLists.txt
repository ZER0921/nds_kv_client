find_package(GTest REQUIRED)
include(GoogleTest)

file(GLOB NDS_KV_CLIENT_TEST_SOURCES CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/*.cc
)

add_executable(nds_kv_client_test ${NDS_KV_CLIENT_TEST_SOURCES})

# Tests also exercise internal headers that are not part of the public include/ directory.
target_include_directories(nds_kv_client_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src)

target_link_libraries(nds_kv_client_test
    PRIVATE
        nds_kv_client
        GTest::gtest
        GTest::gtest_main
)

gtest_discover_tests(nds_kv_client_test)
