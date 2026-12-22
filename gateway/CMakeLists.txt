cmake_minimum_required(VERSION 3.19)
project(orca-gateway C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Patched libe3 (see third_party/libe3), installed by the Dockerfile. Nothing links it yet.
find_package(libe3 REQUIRED)

# The E2SM-DAPP codec is generated and never committed.
set(ASN1_DIR ${CMAKE_BINARY_DIR}/asn1)
file(MAKE_DIRECTORY ${ASN1_DIR})
execute_process(
  COMMAND asn1c -no-gen-BER -no-gen-UPER -no-gen-OER -no-gen-JER -no-gen-XER
          -fcompound-names -no-gen-example -findirect-choice -fno-include-deps
          -D ${ASN1_DIR} ${CMAKE_SOURCE_DIR}/asn1/e2sm_dapp_v0_standard.asn
  OUTPUT_QUIET
  COMMAND_ERROR_IS_FATAL ANY)
file(GLOB ASN1_SOURCES ${ASN1_DIR}/*.c)
add_library(e2sm_dapp_asn1 STATIC ${ASN1_SOURCES})
target_include_directories(e2sm_dapp_asn1 SYSTEM PUBLIC ${ASN1_DIR})

add_library(e2sm_dapp_definition STATIC src/e2sm_dapp_definition.cpp)
target_include_directories(e2sm_dapp_definition PUBLIC src)
target_link_libraries(e2sm_dapp_definition PUBLIC e2sm_dapp_asn1)

add_executable(gateway src/main.cpp src/e2_client.cpp)
target_link_libraries(gateway PRIVATE e2sm_dapp_definition)

add_executable(gateway_test test/gateway_test.cpp)
target_link_libraries(gateway_test PRIVATE e2sm_dapp_definition)

foreach(target e2sm_dapp_definition gateway gateway_test)
  target_compile_options(${target} PRIVATE -Wall -Wextra)
endforeach()

enable_testing()
add_test(NAME gateway_test COMMAND gateway_test $<TARGET_FILE:gateway>)
