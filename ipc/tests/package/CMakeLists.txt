cmake_minimum_required(VERSION 3.16)
project(CompositeIpcPackageSmoke LANGUAGES CXX)
find_package(RdkCompositeInputIpc 1 CONFIG REQUIRED)
add_executable(composite_ipc_package_smoke ../wire.cpp)
target_link_libraries(composite_ipc_package_smoke PRIVATE
    RdkCompositeInputIpc::rdk_compositeinput_ipc)
enable_testing()
add_test(NAME installed_package_status COMMAND composite_ipc_package_smoke)
set_tests_properties(installed_package_status PROPERTIES TIMEOUT 10)
