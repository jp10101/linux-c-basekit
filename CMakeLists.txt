cmake_minimum_required(VERSION 3.20)

project(
    linux_c_basekit
    VERSION 0.3.0
    DESCRIPTION "Interview-ready Linux C building blocks"
    LANGUAGES C
)

include(CTest)
include(CMakePackageConfigHelpers)
include(GNUInstallDirs)

find_package(Threads REQUIRED)

option(LCB_BUILD_TESTS "Build tests" ${BUILD_TESTING})
option(LCB_BUILD_EXAMPLES "Build examples" ON)
option(LCB_BUILD_BENCHMARKS "Build reproducible performance benchmarks" OFF)
option(LCB_ENABLE_COVERAGE "Enable GCC/Clang coverage instrumentation" OFF)
option(LCB_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

add_library(
    linux_c_basekit
    STATIC
    src/fd.c
    src/frame.c
    src/io.c
    src/lock_diag.c
    src/net.c
    src/queue.c
    src/ring_buffer.c
    src/safe_size.c
    src/waker.c
)
add_library(lcb::basekit ALIAS linux_c_basekit)

target_include_directories(
    linux_c_basekit
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)
target_compile_features(linux_c_basekit PUBLIC c_std_11)
set_target_properties(
    linux_c_basekit
    PROPERTIES
        C_EXTENSIONS OFF
        POSITION_INDEPENDENT_CODE ON
        VERSION ${PROJECT_VERSION}
        SOVERSION ${PROJECT_VERSION_MAJOR}
)
target_compile_definitions(linux_c_basekit PRIVATE _GNU_SOURCE)
target_compile_options(
    linux_c_basekit
    PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Wconversion
        -Wshadow
        -Wstrict-prototypes
        -Wmissing-prototypes
)
target_link_libraries(linux_c_basekit PUBLIC Threads::Threads)

if(LCB_ENABLE_COVERAGE)
    target_compile_options(linux_c_basekit PRIVATE --coverage -O0 -g)
    target_link_options(linux_c_basekit PUBLIC --coverage)
endif()

if(LCB_ENABLE_SANITIZERS)
    target_compile_options(linux_c_basekit PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(linux_c_basekit PUBLIC -fsanitize=address,undefined)
endif()

if(LCB_BUILD_TESTS)
    add_subdirectory(tests)
endif()

if(LCB_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()

if(LCB_BUILD_BENCHMARKS)
    add_subdirectory(benchmarks)
endif()

install(
    TARGETS linux_c_basekit
    EXPORT linux-c-basekit-targets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(
    EXPORT linux-c-basekit-targets
    FILE linux-c-basekit-targets.cmake
    NAMESPACE lcb::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/linux-c-basekit
)

configure_package_config_file(
    cmake/linux-c-basekit-config.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/linux-c-basekit-config.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/linux-c-basekit
)
write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/linux-c-basekit-config-version.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)
install(
    FILES
        ${CMAKE_CURRENT_BINARY_DIR}/linux-c-basekit-config.cmake
        ${CMAKE_CURRENT_BINARY_DIR}/linux-c-basekit-config-version.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/linux-c-basekit
)
