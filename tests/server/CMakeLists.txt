add_executable(ledgercore_server_tests
    ApiTest.cpp
    ServerTest.cpp
)

target_link_libraries(ledgercore_server_tests
    PRIVATE
        ledgercore_server_logic
        ledgercore_third_party_httplib
        ledgercore_third_party_json
        ledgercore_test_support
        GTest::gtest_main
        ledgercore_warnings
)

gtest_discover_tests(ledgercore_server_tests)
