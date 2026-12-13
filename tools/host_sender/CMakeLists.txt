# Host (macOS/Linux) build of the AirPlay sender core, for testing against
# real receivers without flashing the ESP32. Uses the mbedTLS sources that ship
# with ESP-IDF so the crypto is the same library as on the device.
#
#   cmake -S tools/host_sender -B build/host_sender && cmake --build build/host_sender
#   build/host_sender/ap_send <homepod-ip> [seconds] [volume%] [file.mp3|.flac|.wav|.raw]
cmake_minimum_required(VERSION 3.16)
project(ap_host_sender C)

set(CMAKE_C_STANDARD 11)

if(NOT MBEDTLS_DIR)
  set(MBEDTLS_DIR "$ENV{HOME}/.platformio/packages/framework-espidf/components/mbedtls/mbedtls")
endif()
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
add_subdirectory(${MBEDTLS_DIR} mbedtls EXCLUDE_FROM_ALL)

set(CORE ${CMAKE_CURRENT_SOURCE_DIR}/../../firmware/components/airplay_sender)
file(GLOB CORE_SRCS ${CORE}/src/*.c)
set(DECODE ${CMAKE_CURRENT_SOURCE_DIR}/../../firmware/components/audio_decode)
set(DECODE_SRCS ${DECODE}/src/audio_file.c ${DECODE}/src/audio_meta.c ${DECODE}/src/dr_impl.c)
set_source_files_properties(${DECODE}/src/dr_impl.c PROPERTIES COMPILE_OPTIONS "-w")

# ALAC encoder (Apple's, vendored): a static library shared by the targets.
set(ALAC ${CMAKE_CURRENT_SOURCE_DIR}/../../firmware/components/alac_enc)
set(ALAC_THIRD ${ALAC}/third_party/alac/ag_enc.c ${ALAC}/third_party/alac/dp_enc.c
    ${ALAC}/third_party/alac/matrix_enc.c ${ALAC}/third_party/alac/ALACBitUtilities.c)
add_library(alac_enc STATIC ${ALAC}/src/alac_enc.c ${ALAC_THIRD})
target_include_directories(alac_enc PUBLIC ${ALAC}/include PRIVATE ${ALAC}/third_party/alac)
target_compile_options(alac_enc PRIVATE -O2)
set_source_files_properties(${ALAC_THIRD} PROPERTIES COMPILE_OPTIONS "-w")

add_executable(ap_send main.c ${CORE_SRCS} ${DECODE_SRCS})
target_include_directories(ap_send PRIVATE ${CORE}/include ${CORE}/src
                           ${DECODE}/include ${DECODE}/third_party)
target_compile_options(ap_send PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(ap_send PRIVATE alac_enc mbedcrypto m)
# Hold and withhold experiments (AP_HOLD, AP_WITHHOLD; see main.c).
target_compile_definitions(ap_send PRIVATE AP_SENDER_PROBE)

# Transmit queue and keep-alive test (fake ENOMEM bursts, loopback only). It
# includes airplay_sender.c and ap_conn.c itself to reach the internals and
# hook their sends.
set(TEST_SRCS ${CORE_SRCS})
list(FILTER TEST_SRCS EXCLUDE REGEX "(airplay_sender|ap_conn)\\.c$")
add_executable(ap_sender_test sender_test.c ${TEST_SRCS})
target_include_directories(ap_sender_test PRIVATE ${CORE}/include ${CORE}/src)
target_compile_options(ap_sender_test PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(ap_sender_test PRIVATE alac_enc mbedcrypto m)

# ALAC encoder: CAF output for a decode round trip (alac_roundtrip.sh) and
# decoder-free size checks (alac_test check).
add_executable(alac_test alac_test.c)
target_compile_options(alac_test PRIVATE -Wall -Wextra -O2)
target_link_libraries(alac_test PRIVATE alac_enc)
