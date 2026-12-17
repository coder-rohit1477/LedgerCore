# Opt-in line and branch coverage build (GCC or Clang, gcov format):
#   cmake -S . -B build-coverage -DCMAKE_BUILD_TYPE=Debug -DLEDGERCORE_COVERAGE=ON
#   cmake --build build-coverage && ctest --test-dir build-coverage
#   gcovr --root . --filter 'src/' build-coverage
#
# OFF by default, so normal builds are unaffected. Applied directory-wide,
# like the sanitizers, so every executable links the gcov runtime; the
# report is filtered to src/ afterwards. -O0 keeps line attribution exact.
# Code that runs only in a process a test SIGKILLs is not counted: a killed
# process never writes its .gcda files.
option(LEDGERCORE_COVERAGE "Build with gcov coverage instrumentation" OFF)

if (LEDGERCORE_COVERAGE)
    if (MSVC)
        message(FATAL_ERROR "LEDGERCORE_COVERAGE requires GCC or Clang")
    endif()
    if (LEDGERCORE_SANITIZE OR LEDGERCORE_SANITIZE_THREAD)
        message(FATAL_ERROR "LEDGERCORE_COVERAGE cannot be combined with a sanitizer build")
    endif()

    # Atomic counters: the concurrency tests update them from many threads,
    # and plain counters race (gcov then reports negative counts).
    add_compile_options(--coverage -fprofile-update=atomic -O0 -g)
    add_link_options(--coverage)
endif()
