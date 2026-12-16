include(FetchContent)

FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG v1.14.0
)

# Windows: keep GoogleTest's runtime library choice consistent with this project.
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
# GoogleTest is a test-only dependency: never install it with LedgerCore,
# and skip GMock, which the tests do not use.
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)

FetchContent_MakeAvailable(googletest)

include(GoogleTest)

# Test-only platform helpers (tests/support/TestPlatform.h): process ids and
# temporary directories on Windows and POSIX.
add_library(ledgercore_test_support INTERFACE)
target_include_directories(ledgercore_test_support INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/support)

add_executable(ledgercore_smoke_tests
    smoke_test.cpp
)

target_link_libraries(ledgercore_smoke_tests
    PRIVATE
        GTest::gtest_main
        ledgercore_warnings
)

gtest_discover_tests(ledgercore_smoke_tests)

add_subdirectory(domain)
add_subdirectory(ledger)
add_subdirectory(posting)
add_subdirectory(trialbalance)
add_subdirectory(formula)
add_subdirectory(computed)
add_subdirectory(reporting)
add_subdirectory(closing)
add_subdirectory(journalquery)
add_subdirectory(persistence)
add_subdirectory(exceptionsafety)
add_subdirectory(service)
if (LEDGERCORE_BUILD_SERVER)
    add_subdirectory(server)
endif()
add_subdirectory(cli)

# Package tests need the install rules, which exist only with
# LEDGERCORE_INSTALL.
if (LEDGERCORE_INSTALL)
    add_subdirectory(package)
endif()
