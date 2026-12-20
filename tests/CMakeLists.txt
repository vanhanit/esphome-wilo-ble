cmake_minimum_required(VERSION 3.16)
project(wilo_ble_tests CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(COMPONENT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../components/wilo_ble)

add_executable(test_protocol test_protocol.cpp ${COMPONENT_DIR}/wilo_protocol.cpp)
target_include_directories(test_protocol PRIVATE ${COMPONENT_DIR})
target_compile_options(test_protocol PRIVATE -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer)
target_link_options(test_protocol PRIVATE -fsanitize=address,undefined)

enable_testing()
add_test(NAME protocol COMMAND test_protocol)
