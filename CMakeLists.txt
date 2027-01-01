cmake_minimum_required(VERSION 3.24)
project(enet_cpp LANGUAGES C CXX)

include(FetchContent)
FetchContent_Declare(enet
    GIT_REPOSITORY https://github.com/lsalzman/enet.git
    GIT_TAG        v1.3.18 # .github/upstream-check.sh reads and bumps this line
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none # only downloads; added below, where EXCLUDE_FROM_ALL can be given
)
FetchContent_MakeAvailable(enet)
add_subdirectory(${enet_SOURCE_DIR} ${enet_BINARY_DIR} EXCLUDE_FROM_ALL) # also leaves out its install rules
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    # ENet shifts ones into the sign bit in many places. Every compiler does what it expects, but the UBSan job of CI
    # would stop there. No effect without a sanitizer.
    target_compile_options(enet PRIVATE -fno-sanitize=shift-base)
endif()

# C++17 stand-ins for std::expected and std::span (header-only; the header picks std:: when it can).
# SOURCE_SUBDIR points nowhere on purpose: we only need their headers, not their CMake projects.
FetchContent_Declare(tl_expected
    GIT_REPOSITORY https://github.com/TartanLlama/expected.git
    GIT_TAG        v1.3.1
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
FetchContent_Declare(span_lite
    GIT_REPOSITORY https://github.com/martinmoene/span-lite.git
    GIT_TAG        v0.11.0
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
FetchContent_MakeAvailable(tl_expected span_lite)

include(GNUInstallDirs)
add_library(enet_cpp INTERFACE)
add_library(enet_cpp::enet_cpp ALIAS enet_cpp) # same name as after find_package
target_include_directories(enet_cpp INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${enet_SOURCE_DIR}/include> # upstream sets it only for its own files
    $<BUILD_INTERFACE:${tl_expected_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${span_lite_SOURCE_DIR}/include>
    # enet_cpp/ first: our enet/ and stand-ins win over other copies in the same prefix
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/enet_cpp>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(enet_cpp INTERFACE enet)
if(WIN32)
    target_link_libraries(enet_cpp INTERFACE ws2_32 winmm) # upstream names them for MinGW only
endif()
target_compile_features(enet_cpp INTERFACE cxx_std_17)

# cmake --install, then find_package(enet_cpp CONFIG) + enet_cpp::enet_cpp.
install(FILES include/enet.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
# The C headers, the library and the stand-ins in subdirectories, so they never overwrite another
# package's copy of the same files.
install(DIRECTORY ${enet_SOURCE_DIR}/include/enet DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/enet_cpp)
install(FILES ${tl_expected_SOURCE_DIR}/include/tl/expected.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/enet_cpp/tl)
install(FILES ${span_lite_SOURCE_DIR}/include/nonstd/span.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/enet_cpp/nonstd)
install(TARGETS enet_cpp enet EXPORT enet_cpp-targets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}/enet_cpp)
install(EXPORT enet_cpp-targets NAMESPACE enet_cpp:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/enet_cpp)
install(FILES cmake/enet_cpp-config.cmake DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/enet_cpp)

enable_testing()
add_executable(enet_test test/enet_test.cpp)
target_link_libraries(enet_test PRIVATE enet_cpp)
add_test(NAME enet_test COMMAND enet_test)
