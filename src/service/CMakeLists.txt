# The thread-safe service layer the network server is built on. Internal
# for now -- like the CLI, it is not part of the installed package until
# its API settles.
add_library(ledgercore_service STATIC
    src/LedgerService.cpp
)

target_include_directories(ledgercore_service
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_link_libraries(ledgercore_service
    PUBLIC
        ledgercore_persistence
        ledgercore_closing
)

set_target_properties(ledgercore_service PROPERTIES DEBUG_POSTFIX "d")
ledgercore_target_warnings(ledgercore_service)
