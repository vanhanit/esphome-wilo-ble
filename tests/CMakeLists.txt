cmake_minimum_required(VERSION 3.16)
project(wilo_ble_tests CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(COMPONENT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../components/wilo_ble)

enable_testing()

function(wilo_test name)
  add_executable(${name} ${name}.cpp ${ARGN})
  target_include_directories(${name} PRIVATE ${COMPONENT_DIR} ${CMAKE_CURRENT_SOURCE_DIR})
  target_compile_options(${name} PRIVATE -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer)
  target_link_options(${name} PRIVATE -fsanitize=address,undefined)
  add_test(NAME ${name} COMMAND ${name})
endfunction()

wilo_test(test_protocol ${COMPONENT_DIR}/wilo_protocol.cpp)
wilo_test(test_session ${COMPONENT_DIR}/wilo_session.cpp ${COMPONENT_DIR}/wilo_protocol.cpp)
wilo_test(test_stored_pin ${COMPONENT_DIR}/wilo_protocol.cpp)
wilo_test(test_faults ${COMPONENT_DIR}/wilo_protocol.cpp)
