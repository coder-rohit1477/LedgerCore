# ledgercore_reporting is linked (not ledgercore_trialbalance directly) --
# reporting already PUBLIC-links trialbalance, and ledgercore_persistence
# already PUBLIC-links domain/ledger/posting/computed (which itself
# PUBLIC-links formula). Linking either transitively-available target again
# directly here would just reintroduce the "ignoring duplicate libraries"
# redundancy already fixed once in the CLI's own CMakeLists.txt.
add_executable(ledgercore_persistence_tests
    ChangeRecordTest.cpp
    DataDirectoryTest.cpp
    DurableFileTest.cpp
    SessionStoreTest.cpp
    TimestampConversionTest.cpp
    WalFormatTest.cpp
    WriteAheadLogTest.cpp
)

# TimestampConversionTest, DurableFileTest, and WalFormatTest exercise persistence-internal
# headers (src/persistence/src/), which are not installed.
target_include_directories(ledgercore_persistence_tests
    PRIVATE
        ${PROJECT_SOURCE_DIR}/src/persistence/src
)

target_link_libraries(ledgercore_persistence_tests
    PRIVATE
        ledgercore_persistence
        ledgercore_closing
        ledgercore_reporting
        ledgercore_journalquery
        ledgercore_test_support
        GTest::gtest_main
        ledgercore_warnings
)

gtest_discover_tests(ledgercore_persistence_tests)
