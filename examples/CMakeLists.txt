add_executable(recorder_pipeline recorder_pipeline.c)
target_link_libraries(recorder_pipeline PRIVATE lcb::basekit Threads::Threads)
target_compile_features(recorder_pipeline PRIVATE c_std_11)
set_target_properties(recorder_pipeline PROPERTIES C_EXTENSIONS OFF)
target_compile_definitions(recorder_pipeline PRIVATE _POSIX_C_SOURCE=200809L)
target_compile_options(
    recorder_pipeline
    PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow
)

add_executable(ring_buffer_pipeline ring_buffer_pipeline.c)
target_link_libraries(ring_buffer_pipeline PRIVATE lcb::basekit Threads::Threads)
target_compile_features(ring_buffer_pipeline PRIVATE c_std_11)
set_target_properties(ring_buffer_pipeline PROPERTIES C_EXTENSIONS OFF)
target_compile_definitions(ring_buffer_pipeline PRIVATE _POSIX_C_SOURCE=200809L)
target_compile_options(
    ring_buffer_pipeline
    PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow
)

add_executable(lock_diagnostics lock_diagnostics.c)
target_link_libraries(lock_diagnostics PRIVATE lcb::basekit Threads::Threads)
target_compile_features(lock_diagnostics PRIVATE c_std_11)
set_target_properties(lock_diagnostics PROPERTIES C_EXTENSIONS OFF)
target_compile_options(
    lock_diagnostics
    PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow
)
target_link_options(lock_diagnostics PRIVATE -rdynamic)
