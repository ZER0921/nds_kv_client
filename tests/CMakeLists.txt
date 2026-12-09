find_package(GTest REQUIRED)
include(GoogleTest)

file(GLOB NDS_KV_CLIENT_TEST_SOURCES CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/*.cc
)

add_executable(nds_kv_client_test ${NDS_KV_CLIENT_TEST_SOURCES})

target_link_libraries(nds_kv_client_test
    PRIVATE
        nds_kv_client
        GTest::gtest
        GTest::gtest_main
)

gtest_discover_tests(nds_kv_client_test)
