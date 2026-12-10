# Host (Linux) build of the portable firmware components, for unit tests
# and for running the node logic against a real Go usb-bridge node.
#
#   cmake -S firmware/esp32/host -B build-host -G Ninja -DIDF_PATH=$IDF_PATH
#   cmake --build build-host && ctest --test-dir build-host
#
# mbedTLS comes from the ESP-IDF tree, so the host build uses the same
# library version as the firmware.
cmake_minimum_required(VERSION 3.16)
project(usbbridge_esp32_host C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
add_compile_definitions(_GNU_SOURCE)

if(NOT IDF_PATH)
  set(IDF_PATH $ENV{IDF_PATH})
endif()
if(NOT EXISTS "${IDF_PATH}/components/mbedtls/mbedtls/CMakeLists.txt")
  message(FATAL_ERROR "set IDF_PATH to an ESP-IDF checkout (for its mbedTLS)")
endif()

option(UB_SANITIZE "build with AddressSanitizer and UBSan" ON)

set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(GEN_FILES OFF CACHE BOOL "" FORCE)
set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
set(MBEDTLS_USER_CONFIG_FILE "${CMAKE_CURRENT_SOURCE_DIR}/mbedtls_user_config.h" CACHE FILEPATH "" FORCE)
add_subdirectory(${IDF_PATH}/components/mbedtls/mbedtls mbedtls EXCLUDE_FROM_ALL)

find_package(Threads REQUIRED)

set(C ${CMAKE_CURRENT_SOURCE_DIR}/../components)
set(UB_WARN -Wall -Wextra -Werror -Wno-unused-parameter)
if(UB_SANITIZE)
  set(UB_SAN -fsanitize=address,undefined -fno-omit-frame-pointer)
endif()

function(ub_target t)
  target_compile_options(${t} PRIVATE ${UB_WARN} ${UB_SAN})
  target_link_options(${t} PRIVATE ${UB_SAN})
endfunction()

add_library(ubproto STATIC
  ${C}/ubproto/ub_usbip.c ${C}/ubproto/ub_session.c ${C}/ubproto/ub_json.c
  ${C}/ubproto/ub_wire.c ${C}/ubproto/ub_log.c ${C}/ubproto/ub_throttle.c)
target_include_directories(ubproto PUBLIC ${C}/ubproto/include)
target_link_libraries(ubproto PUBLIC Threads::Threads)
ub_target(ubproto)

add_library(ubfake STATIC ${C}/ubfake/ub_fake_cdc.c)
target_include_directories(ubfake PUBLIC ${C}/ubfake/include)
target_link_libraries(ubfake PUBLIC ubproto)
ub_target(ubfake)

add_library(ubpair STATIC ${C}/ubpair/ub_identity.c ${C}/ubpair/ub_tls.c ${C}/ubpair/ub_codes.c)
target_include_directories(ubpair PUBLIC ${C}/ubpair/include)
target_link_libraries(ubpair PUBLIC ubproto mbedtls mbedx509 mbedcrypto)
ub_target(ubpair)

add_library(ubserial STATIC ${C}/ubserial/ub_serial.c ${C}/ubserial/ub_rfc2217.c)
target_include_directories(ubserial PUBLIC ${C}/ubserial/include)
target_link_libraries(ubserial PUBLIC ubproto)
ub_target(ubserial)

add_library(ubnode STATIC ${C}/ubnode/ub_node.c)
target_include_directories(ubnode PUBLIC ${C}/ubnode/include)
target_link_libraries(ubnode PUBLIC ubpair ubproto ubserial)
ub_target(ubnode)

# Only the portable part of the web component (password hashes).
add_library(ubwebpw STATIC ${C}/ubweb/ub_pwhash.c)
target_include_directories(ubwebpw PUBLIC ${C}/ubweb/include)
target_link_libraries(ubwebpw PUBLIC ubpair)
ub_target(ubwebpw)

add_executable(test_ubproto tests/test_ubproto.c)
target_link_libraries(test_ubproto ubproto ubfake)
ub_target(test_ubproto)

add_executable(test_ubpair tests/test_ubpair.c)
target_link_libraries(test_ubpair ubnode ubpair ubwebpw)
ub_target(test_ubpair)

add_executable(test_ubserial tests/test_ubserial.c)
target_link_libraries(test_ubserial ubserial ubfake)
ub_target(test_ubserial)

add_executable(ubnode_host ubnode_host.c)
target_link_libraries(ubnode_host ubnode ubfake)
ub_target(ubnode_host)

enable_testing()
set(VEC ${CMAKE_CURRENT_SOURCE_DIR}/tests/go_vectors.txt)
add_test(NAME ubproto COMMAND test_ubproto ${VEC})
add_test(NAME ubpair COMMAND test_ubpair ${VEC})
add_test(NAME ubserial COMMAND test_ubserial)
