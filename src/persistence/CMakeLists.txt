add_library(ledgercore_persistence STATIC
    src/DataDirectory.cpp
    src/DurableFile.cpp
    src/PlatformFile.cpp
    src/SessionStore.cpp
    src/WalFormat.cpp
    src/WriteAheadLog.cpp
)

target_include_directories(ledgercore_persistence
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

# DataDirectory's reader/writer lock (std::shared_mutex) may need the
# platform thread library.
find_package(Threads REQUIRED)

target_link_libraries(ledgercore_persistence
    PUBLIC
        Threads::Threads
        ledgercore_domain
        ledgercore_ledger
        ledgercore_posting
        ledgercore_computed
)

ledgercore_target_warnings(ledgercore_persistence)
