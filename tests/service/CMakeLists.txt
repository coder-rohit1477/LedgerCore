add_executable(ledgercore_service_tests
    LedgerServiceTest.cpp
)

find_package(Threads REQUIRED)

target_link_libraries(ledgercore_service_tests
    PRIVATE
        ledgercore_service
        ledgercore_test_support
        Threads::Threads
        GTest::gtest_main
        ledgercore_warnings
)

gtest_discover_tests(ledgercore_service_tests)
