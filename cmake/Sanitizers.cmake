# Opt-in AddressSanitizer + UndefinedBehaviorSanitizer build:
#   cmake -S . -B build-sanitize -DLEDGERCORE_SANITIZE=ON
#
# OFF by default, so normal builds are completely unaffected. When ON, the
# flags are applied directory-wide (every library, executable, and the
# fetched GoogleTest) rather than through ledgercore_warnings: sanitizer
# runtimes must be linked into the final executables, and mixing
# instrumented and uninstrumented code in one process weakens ASan's
# checks. -fno-sanitize-recover=undefined makes any UB report abort the
# process, so CTest reports it as a failing test instead of a log line.
option(LEDGERCORE_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

if (LEDGERCORE_SANITIZE)
    if (MSVC)
        message(FATAL_ERROR "LEDGERCORE_SANITIZE requires GCC or Clang (ASan+UBSan)")
    endif()

    set(LEDGERCORE_SANITIZER_FLAGS
        -fsanitize=address,undefined
        -fno-sanitize-recover=undefined
        -fno-omit-frame-pointer
    )
    add_compile_options(${LEDGERCORE_SANITIZER_FLAGS} -g)
    add_link_options(-fsanitize=address,undefined)
endif()

# Opt-in ThreadSanitizer build, for the code that is shared between
# threads (persistence::DataDirectory's reader lock, service::LedgerService):
#   cmake -S . -B build-tsan -DLEDGERCORE_SANITIZE_THREAD=ON
#
# A separate option because TSan cannot be combined with ASan. Applied
# directory-wide for the same reason as above. halt_on_error is set at run
# time (TSAN_OPTIONS), so a data race fails the test that hits it.
option(LEDGERCORE_SANITIZE_THREAD "Build with ThreadSanitizer" OFF)

if (LEDGERCORE_SANITIZE_THREAD)
    if (MSVC)
        message(FATAL_ERROR "LEDGERCORE_SANITIZE_THREAD requires GCC or Clang (ThreadSanitizer)")
    endif()
    if (LEDGERCORE_SANITIZE)
        message(FATAL_ERROR "LEDGERCORE_SANITIZE_THREAD cannot be combined with LEDGERCORE_SANITIZE")
    endif()

    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=thread)
endif()
