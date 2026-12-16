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

# The real executable as a supervisor sees it -- exit codes, SIGTERM, a
# log failure, SIGKILL under load. POSIX only (fork/exec, signals,
# RLIMIT_FSIZE).
if (NOT WIN32)
    add_executable(ledgercore_server_process_tests
        ServerProcessTest.cpp
    )

    target_link_libraries(ledgercore_server_process_tests
        PRIVATE
            ledgercore_third_party_httplib
            ledgercore_third_party_json
            ledgercore_test_support
            GTest::gtest_main
            ledgercore_warnings
    )

    target_compile_definitions(ledgercore_server_process_tests
        PRIVATE
            LEDGERCORE_SERVER_PATH="$<TARGET_FILE:ledgercore_server>"
    )

    add_dependencies(ledgercore_server_process_tests ledgercore_server)

    gtest_discover_tests(ledgercore_server_process_tests)
endif()
