cmake_minimum_required(VERSION 3.16)
project(RdkCompositeInputIpc VERSION 1.0.0 LANGUAGES CXX)
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "CompositeInput IPC requires Linux")
endif()
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
set(THREADS_PREFER_PTHREAD_FLAG TRUE)
find_package(Threads REQUIRED)
add_library(rdk_compositeinput_ipc SHARED
    client.cpp server.cpp protocol.cpp shared_pool.cpp status.cpp media_session.cpp playback.cpp
    producer.cpp)
add_library(RdkCompositeInputIpc::rdk_compositeinput_ipc ALIAS rdk_compositeinput_ipc)
target_compile_features(rdk_compositeinput_ipc PUBLIC cxx_std_17)
target_compile_definitions(rdk_compositeinput_ipc PRIVATE _GNU_SOURCE)
target_compile_options(rdk_compositeinput_ipc PRIVATE -Wall -Wextra -Wpedantic)
target_include_directories(rdk_compositeinput_ipc PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/compositeinput-ipc>)
target_link_libraries(rdk_compositeinput_ipc PUBLIC Threads::Threads)
set_target_properties(rdk_compositeinput_ipc PROPERTIES
    VERSION ${PROJECT_VERSION} SOVERSION 1 POSITION_INDEPENDENT_CODE ON)
install(TARGETS rdk_compositeinput_ipc EXPORT RdkCompositeInputIpcTargets
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/compositeinput-ipc)
install(EXPORT RdkCompositeInputIpcTargets NAMESPACE RdkCompositeInputIpc::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/RdkCompositeInputIpc)
configure_package_config_file(cmake/RdkCompositeInputIpcConfig.cmake.in
    "${CMAKE_CURRENT_BINARY_DIR}/RdkCompositeInputIpcConfig.cmake"
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/RdkCompositeInputIpc)
write_basic_package_version_file("${CMAKE_CURRENT_BINARY_DIR}/RdkCompositeInputIpcConfigVersion.cmake"
    VERSION ${PROJECT_VERSION} COMPATIBILITY SameMajorVersion)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/RdkCompositeInputIpcConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/RdkCompositeInputIpcConfigVersion.cmake"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/RdkCompositeInputIpc)
option(COMPOSITEINPUT_IPC_BUILD_TESTS "Build standalone preparation tests" OFF)
if(COMPOSITEINPUT_IPC_BUILD_TESTS)
    enable_testing()
    add_executable(compositeinput_wire_test tests/wire.cpp)
    target_link_libraries(compositeinput_wire_test PRIVATE rdk_compositeinput_ipc)
    add_test(NAME compositeinput_wire COMMAND compositeinput_wire_test)
    set_tests_properties(compositeinput_wire PROPERTIES TIMEOUT 10)
    add_executable(compositeinput_preparation_test tests/preparation.cpp)
    target_link_libraries(compositeinput_preparation_test PRIVATE rdk_compositeinput_ipc)
    foreach(suite security budgets revisions configuration)
        add_test(NAME compositeinput_${suite} COMMAND compositeinput_preparation_test ${suite})
        set_tests_properties(compositeinput_${suite} PROPERTIES TIMEOUT 30)
    endforeach()
    add_executable(compositeinput_producer_test tests/producer.cpp)
    target_link_libraries(compositeinput_producer_test PRIVATE rdk_compositeinput_ipc)
    foreach(suite timing recovery backpressure isolation quarantine)
        add_test(NAME compositeinput_producer_${suite} COMMAND compositeinput_producer_test ${suite})
        set_tests_properties(compositeinput_producer_${suite} PROPERTIES TIMEOUT 15)
    endforeach()
endif()
