# Text-to-domain translations shared by the front ends (the CLI and the
# server), so both accept exactly the same dates, amounts, and account
# types. Internal: not part of the installed package.
add_library(ledgercore_textinput STATIC
    src/TextInput.cpp
)

target_include_directories(ledgercore_textinput
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

# persistence: the supported date range is the snapshot format's.
target_link_libraries(ledgercore_textinput
    PUBLIC
        ledgercore_domain
        ledgercore_persistence
)

set_target_properties(ledgercore_textinput PROPERTIES DEBUG_POSTFIX "d")
ledgercore_target_warnings(ledgercore_textinput)
