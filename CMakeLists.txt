cmake_minimum_required(VERSION 3.13)
project(meshcore_sdr CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_CXX_FLAGS_RELEASE "-O2")
if(CMAKE_SYSTEM_PROCESSOR MATCHES "arm")
  # Zynq-7000: Cortex-A9 with NEON
  add_compile_options(-mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -ffast-math)
endif()

add_library(loradsp STATIC
  src/dsp/fft.cpp
  src/dsp/lora_codec.cpp
  src/dsp/lora_modem.cpp)
target_include_directories(loradsp PUBLIC src)

add_executable(loratool tools/loratool.cpp)
target_link_libraries(loratool loradsp)

# test tool: signed MeshCore advert generator (uses MeshCore's bundled ed25519)
set(MESHCORE_DIR ${CMAKE_SOURCE_DIR}/third_party/MeshCore CACHE PATH "MeshCore source tree")
file(GLOB ED25519_SRC ${MESHCORE_DIR}/lib/ed25519/*.c)
add_library(ed25519 STATIC ${ED25519_SRC})
target_include_directories(ed25519 PUBLIC ${MESHCORE_DIR}/lib/ed25519)
add_executable(mkadvert tools/mkadvert.cpp)
target_link_libraries(mkadvert ed25519)

# ---------------------------------------------------------------------------
# MeshCore repeater on the SDR
# ---------------------------------------------------------------------------
set(CRYPTO_DIR ${CMAKE_SOURCE_DIR}/third_party/Crypto-src/libraries/Crypto CACHE PATH "rweather Crypto library")
add_library(rwcrypto STATIC
  ${CRYPTO_DIR}/Crypto.cpp ${CRYPTO_DIR}/Hash.cpp ${CRYPTO_DIR}/SHA256.cpp ${CRYPTO_DIR}/SHA512.cpp
  ${CRYPTO_DIR}/AES128.cpp ${CRYPTO_DIR}/AES192.cpp ${CRYPTO_DIR}/AES256.cpp ${CRYPTO_DIR}/AESCommon.cpp
  ${CRYPTO_DIR}/BlockCipher.cpp ${CRYPTO_DIR}/Ed25519.cpp ${CRYPTO_DIR}/Curve25519.cpp
  ${CRYPTO_DIR}/BigNumberUtil.cpp)
target_include_directories(rwcrypto PUBLIC ${CRYPTO_DIR} ${CMAKE_SOURCE_DIR}/src/port)

string(TIMESTAMP MESHCORE_SDR_BUILD_DATE "%d %b %Y")
set(MESHCORE_DEFS FIRMWARE_BUILD_DATE="${MESHCORE_SDR_BUILD_DATE}")

set(MC ${MESHCORE_DIR})
add_executable(meshcore-sdr-repeater
  src/app/repeater_main.cpp
  src/port/LinuxPlatform.cpp
  src/port/target.cpp
  src/port/CryptoRNG.cpp
  src/radio/SDRRadio.cpp
  src/sdr/SdrDevice.cpp
  src/control/ControlChannel.cpp
  src/control/Observer.cpp
  src/control/NodeDb.cpp
  ${MC}/src/Dispatcher.cpp ${MC}/src/Identity.cpp ${MC}/src/Mesh.cpp ${MC}/src/Packet.cpp ${MC}/src/Utils.cpp
  ${MC}/src/helpers/CommonCLI.cpp ${MC}/src/helpers/ClientACL.cpp ${MC}/src/helpers/IdentityStore.cpp
  ${MC}/src/helpers/AdvertDataHelpers.cpp ${MC}/src/helpers/TxtDataHelpers.cpp ${MC}/src/helpers/RegionMap.cpp
  ${MC}/src/helpers/TransportKeyStore.cpp ${MC}/src/helpers/StaticPoolPacketManager.cpp
  ${MC}/src/helpers/ConfigSerializer.cpp ${MC}/src/helpers/DynamicConfigSerializer.cpp
  ${MC}/src/helpers/CommonGpsPrefs.cpp ${MC}/src/helpers/CommonRadioPrefs.cpp
  ${MC}/examples/simple_repeater/MyMesh.cpp
  ${MC}/examples/simple_repeater/main.cpp)
target_compile_definitions(meshcore-sdr-repeater PRIVATE ${MESHCORE_DEFS})
target_include_directories(meshcore-sdr-repeater PRIVATE
  src/port src ${MC}/src ${MC}/examples/simple_repeater)
target_compile_options(meshcore-sdr-repeater PRIVATE -Wno-narrowing -include ${CMAKE_SOURCE_DIR}/src/port/libresdr_config.h)
target_link_libraries(meshcore-sdr-repeater loradsp rwcrypto ed25519 iio pthread)
# libad9361 (ADI): loads the FIR the AD9361 needs for sample rates below ~2.08 MSPS.
find_library(AD9361_LIBRARY ad9361)
find_path(AD9361_INCLUDE_DIR ad9361.h)
if(AD9361_LIBRARY AND AD9361_INCLUDE_DIR)
  target_compile_definitions(meshcore-sdr-repeater PRIVATE HAVE_LIBAD9361=1)
  target_include_directories(meshcore-sdr-repeater PRIVATE ${AD9361_INCLUDE_DIR})
  target_link_libraries(meshcore-sdr-repeater ${AD9361_LIBRARY})
  message(STATUS "libad9361: ${AD9361_LIBRARY}")
else()
  message(WARNING "libad9361 not found: sample rates below 2.08 MSPS need a FIR loaded by the firmware")
endif()

# MQTT control/status for the Tezuka dashboard (libmosquitto). Optional: without it the
# repeater still offers the CLI on a localhost TCP socket.
find_path(MOSQUITTO_INCLUDE_DIR mosquitto.h)
find_library(MOSQUITTO_LIBRARY mosquitto)
option(MESHCORE_SDR_MQTT "Build MQTT support" ON)
if(MESHCORE_SDR_MQTT AND MOSQUITTO_INCLUDE_DIR AND MOSQUITTO_LIBRARY)
  message(STATUS "MQTT: ${MOSQUITTO_LIBRARY}")
  target_compile_definitions(meshcore-sdr-repeater PRIVATE MESHCORE_SDR_MQTT)
  target_include_directories(meshcore-sdr-repeater PRIVATE ${MOSQUITTO_INCLUDE_DIR})
  target_link_libraries(meshcore-sdr-repeater ${MOSQUITTO_LIBRARY})
else()
  message(STATUS "MQTT: disabled (libmosquitto not found)")
endif()

install(TARGETS meshcore-sdr-repeater RUNTIME DESTINATION bin)

# ltecal: measure/correct the AD9361 XO against LTE base stations (Tezuka Calibrate page)
add_executable(ltecal tools/ltecal.cpp src/sdr/SdrDevice.cpp)
target_include_directories(ltecal PRIVATE src)
target_link_libraries(ltecal loradsp iio)
if(AD9361_LIBRARY AND AD9361_INCLUDE_DIR)
  target_compile_definitions(ltecal PRIVATE HAVE_LIBAD9361=1)
  target_include_directories(ltecal PRIVATE ${AD9361_INCLUDE_DIR})
  target_link_libraries(ltecal ${AD9361_LIBRARY})
endif()
