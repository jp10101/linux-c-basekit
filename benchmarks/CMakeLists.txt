add_executable(lock_diag_benchmark lock_diag_benchmark.c)
target_link_libraries(lock_diag_benchmark PRIVATE lcb::basekit Threads::Threads)
target_compile_features(lock_diag_benchmark PRIVATE c_std_11)
set_target_properties(lock_diag_benchmark PROPERTIES C_EXTENSIONS OFF)
target_compile_definitions(lock_diag_benchmark PRIVATE _GNU_SOURCE)
target_compile_options(
    lock_diag_benchmark
    PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow
)

if(LCB_BUILD_TESTS)
    add_test(
        NAME lock_diag_benchmark_smoke
        COMMAND lock_diag_benchmark 1000 2 1
    )
    set_tests_properties(lock_diag_benchmark_smoke PROPERTIES TIMEOUT 20)
    add_test(
        NAME lock_diag_benchmark_rejects_zero_iterations
        COMMAND lock_diag_benchmark 0 2 1
    )
    set_tests_properties(
        lock_diag_benchmark_rejects_zero_iterations
        PROPERTIES
            TIMEOUT 20
            WILL_FAIL TRUE
    )
endif()
