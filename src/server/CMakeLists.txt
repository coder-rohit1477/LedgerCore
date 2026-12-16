include(FetchContent)

# Use the downloaded archives' timestamps policy of newer CMake (quiet).
if (POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()

# Two header-only libraries, each pinned to a release by SHA-256, so a
# build can never silently pick up different code. Only their headers are
# used: SOURCE_SUBDIR names no CMake project, so neither one's own build
# (cpp-httplib's probes for OpenSSL, zlib, brotli) runs.
FetchContent_Declare(ledgercore_httplib
    URL https://github.com/yhirose/cpp-httplib/archive/refs/tags/v0.70.0.tar.gz
    URL_HASH SHA256=8692d235059c79e96967688f172e9db0ae3a3aebceeeadbe8606f28418775a48
    SOURCE_SUBDIR headers-only
)
FetchContent_Declare(ledgercore_json
    URL https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz
    URL_HASH SHA256=42f6e95cad6ec532fd372391373363b62a14af6d771056dbfc86160e6dfff7aa
    SOURCE_SUBDIR headers-only
)
FetchContent_MakeAvailable(ledgercore_httplib ledgercore_json)

# SYSTEM: their headers are held to their own standards, not to this
# project's warnings-as-errors and clang-tidy gates.
add_library(ledgercore_third_party_httplib INTERFACE)
target_include_directories(ledgercore_third_party_httplib SYSTEM INTERFACE ${ledgercore_httplib_SOURCE_DIR})
find_package(Threads REQUIRED)
target_link_libraries(ledgercore_third_party_httplib INTERFACE Threads::Threads $<$<BOOL:${WIN32}>:ws2_32>)

add_library(ledgercore_third_party_json INTERFACE)
target_include_directories(ledgercore_third_party_json SYSTEM INTERFACE ${ledgercore_json_SOURCE_DIR}/single_include)

# The API (protocol-independent, unit-tested without sockets) and its
# HTTP server.
add_library(ledgercore_server_logic STATIC
    src/Api.cpp
    src/Server.cpp
)

target_include_directories(ledgercore_server_logic
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(ledgercore_server_logic
    PUBLIC
        ledgercore_service
        ledgercore_trialbalance
    PRIVATE
        ledgercore_textinput
        ledgercore_third_party_httplib
        ledgercore_third_party_json
)

ledgercore_target_warnings(ledgercore_server_logic)

add_executable(ledgercore_server
    src/main.cpp
)

set_target_properties(ledgercore_server PROPERTIES OUTPUT_NAME ledgercore-server)

target_link_libraries(ledgercore_server
    PRIVATE
        ledgercore_server_logic
        ledgercore_warnings
)

install(TARGETS ledgercore_server RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
