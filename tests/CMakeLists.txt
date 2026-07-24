function(lcb_add_test name)
    add_executable(${name} ${ARGN})
    target_link_libraries(${name} PRIVATE lcb::basekit Threads::Threads)
    target_compile_features(${name} PRIVATE c_std_11)
    target_compile_options(
        ${name}
        PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow
    )
    if(LCB_ENABLE_COVERAGE)
        target_compile_options(${name} PRIVATE --coverage -O0 -g)
        target_link_options(${name} PRIVATE --coverage)
    endif()
    if(LCB_ENABLE_SANITIZERS)
        target_compile_options(${name} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(${name} PRIVATE -fsanitize=address,undefined)
    endif()
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES TIMEOUT 10)
endfunction()

lcb_add_test(test_safe_size test_safe_size.c)
lcb_add_test(test_frame test_frame.c)
lcb_add_test(test_queue test_queue.c)
lcb_add_test(test_fd_waker test_fd_waker.c)
lcb_add_test(test_io test_io.c)
target_link_options(
    test_io
    PRIVATE
        -Wl,--wrap=write
        -Wl,--wrap=pwrite
        -Wl,--wrap=read
)
lcb_add_test(test_net test_net.c)
target_link_options(test_net PRIVATE -Wl,--wrap=send)
lcb_add_test(test_ring_buffer test_ring_buffer.c)
lcb_add_test(test_lock_diag test_lock_diag.c)
target_link_options(test_lock_diag PRIVATE -rdynamic)
