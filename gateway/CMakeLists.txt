cmake_minimum_required(VERSION 3.19)
project(orca-gateway C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Patched libe3 (see third_party/libe3), installed by the Dockerfile.
find_package(libe3 REQUIRED)
find_package(CURL REQUIRED)
find_package(nlohmann_json REQUIRED)
find_package(OpenSSL REQUIRED)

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

# libe3 carries its own ASN.1 codec with the same runtime symbols but other asn1c options, so other struct layouts. Merge
# the encoder with its codec into one object that exports only the encoder, so both fit in one binary.
add_library(e2sm_dapp_encoder OBJECT src/e2sm_dapp_definition.cpp)
target_link_libraries(e2sm_dapp_encoder PRIVATE e2sm_dapp_asn1)
set(ISOLATED ${CMAKE_BINARY_DIR}/e2sm_dapp_isolated.o)
add_custom_command(
  OUTPUT ${ISOLATED}
  COMMAND ${CMAKE_LINKER} -r --force-group-allocation -o ${ISOLATED} $<TARGET_OBJECTS:e2sm_dapp_encoder>
          $<TARGET_FILE:e2sm_dapp_asn1>
  COMMAND ${CMAKE_OBJCOPY} --wildcard --keep-global-symbol=*encode_e2sm_dapp_ran_function_definition* ${ISOLATED}
  DEPENDS e2sm_dapp_encoder $<TARGET_OBJECTS:e2sm_dapp_encoder> e2sm_dapp_asn1
  COMMAND_EXPAND_LISTS)
add_library(e2sm_dapp_definition STATIC ${ISOLATED})
set_target_properties(e2sm_dapp_definition PROPERTIES LINKER_LANGUAGE CXX)
target_include_directories(e2sm_dapp_definition PUBLIC src)

add_library(hook_client STATIC src/hook_client.cpp)
target_include_directories(hook_client PUBLIC src)
target_link_libraries(hook_client PUBLIC e2sm_dapp_definition)

add_library(core STATIC src/core.cpp)
target_include_directories(core PUBLIC src)
target_link_libraries(core PUBLIC e2sm_dapp_definition)

add_library(kube STATIC src/kube.cpp)
target_include_directories(kube PUBLIC src)
target_link_libraries(kube PUBLIC core PRIVATE CURL::libcurl nlohmann_json::nlohmann_json)

add_executable(gateway src/main.cpp src/e3_server.cpp src/sha256.cpp)
target_link_libraries(gateway PRIVATE hook_client core kube libe3::libe3 OpenSSL::Crypto)

add_executable(gateway_test test/gateway_test.cpp)
# It decodes definitions with the plain codec, so it must not link libe3.
target_link_libraries(gateway_test PRIVATE hook_client e2sm_dapp_asn1 nlohmann_json::nlohmann_json pthread)

add_executable(e3_test test/e3_test.cpp)
target_link_libraries(e3_test PRIVATE e2sm_dapp_definition libe3::libe3 nlohmann_json::nlohmann_json)

add_executable(core_test test/core_test.cpp)
target_link_libraries(core_test PRIVATE core)

add_executable(kube_test test/kube_test.cpp)
target_link_libraries(kube_test PRIVATE kube nlohmann_json::nlohmann_json pthread)

foreach(target e2sm_dapp_encoder hook_client core kube gateway gateway_test core_test kube_test e3_test)
  target_compile_options(${target} PRIVATE -Wall -Wextra)
endforeach()

enable_testing()
add_test(NAME gateway_test COMMAND gateway_test $<TARGET_FILE:gateway>)
add_test(NAME core_test COMMAND core_test)
add_test(NAME kube_test COMMAND kube_test)
foreach(link zmq posix)
  add_test(NAME e3_test_${link} COMMAND e3_test $<TARGET_FILE:gateway>)
  set_tests_properties(e3_test_${link} PROPERTIES ENVIRONMENT GATEWAY_E3_LINK=${link} RUN_SERIAL TRUE)
endforeach()
