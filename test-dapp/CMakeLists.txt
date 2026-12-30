cmake_minimum_required(VERSION 3.19)
project(orca-test-dapp CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(libe3 REQUIRED)

add_executable(test-dapp src/main.cpp)
add_executable(dapp_test test/dapp_test.cpp)
target_include_directories(dapp_test PRIVATE src)
foreach(target test-dapp dapp_test)
  target_link_libraries(${target} PRIVATE libe3::libe3)
  target_compile_options(${target} PRIVATE -Wall -Wextra)
endforeach()

enable_testing()
foreach(link zmq posix)
  add_test(NAME dapp_test_${link} COMMAND dapp_test $<TARGET_FILE:test-dapp>)
  set_tests_properties(dapp_test_${link} PROPERTIES ENVIRONMENT E3_LINK=${link})
endforeach()
