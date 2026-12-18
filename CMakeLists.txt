cmake_minimum_required(VERSION 3.13)
project(meshcore_sdr CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_CXX_FLAGS_RELEASE "-O2")
# Neither MeshCore nor this port uses exceptions or RTTI: leaving out their tables keeps the
# firmware image (fixed flash budget) smaller.
add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions> $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "arm")
  # Zynq-7000: Cortex-A9 with NEON
  add_compile_options(-mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -ffast-math)
endif()

set(LORADSP_SRC src/dsp/fft.cpp src/dsp/lora_codec.cpp src/dsp/lora_modem.cpp)
add_library(loradsp STATIC ${LORADSP_SRC})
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
set(RWCRYPTO_SRC
  ${CRYPTO_DIR}/Crypto.cpp ${CRYPTO_DIR}/Hash.cpp ${CRYPTO_DIR}/SHA256.cpp ${CRYPTO_DIR}/SHA512.cpp
  ${CRYPTO_DIR}/AES128.cpp ${CRYPTO_DIR}/AES192.cpp ${CRYPTO_DIR}/AES256.cpp ${CRYPTO_DIR}/AESCommon.cpp
  ${CRYPTO_DIR}/BlockCipher.cpp ${CRYPTO_DIR}/Ed25519.cpp ${CRYPTO_DIR}/Curve25519.cpp
  ${CRYPTO_DIR}/BigNumberUtil.cpp)

# The LoRa DSP, MeshCore's ed25519 and the rweather Crypto library, as every program uses them.
# The crypto is built for size (the firmware image has a fixed flash budget); the DSP for speed.
add_library(meshcore-sdr-core STATIC ${LORADSP_SRC} ${ED25519_SRC} ${RWCRYPTO_SRC} src/port/CryptoRNG.cpp)
set_source_files_properties(${ED25519_SRC} ${RWCRYPTO_SRC} PROPERTIES COMPILE_OPTIONS "-Os")
target_compile_options(meshcore-sdr-core PRIVATE -ffunction-sections -fdata-sections)
target_include_directories(meshcore-sdr-core PUBLIC src ${MESHCORE_DIR}/lib/ed25519 ${CRYPTO_DIR} ${CMAKE_SOURCE_DIR}/src/port)

string(TIMESTAMP MESHCORE_SDR_BUILD_DATE "%d %b %Y")
set(MESHCORE_DEFS FIRMWARE_BUILD_DATE="${MESHCORE_SDR_BUILD_DATE}")

set(MC ${MESHCORE_DIR})
set(MC_CORE_SRC
  ${MC}/src/Dispatcher.cpp ${MC}/src/Identity.cpp ${MC}/src/Mesh.cpp ${MC}/src/Packet.cpp ${MC}/src/Utils.cpp
  ${MC}/src/helpers/CommonCLI.cpp ${MC}/src/helpers/ClientACL.cpp ${MC}/src/helpers/IdentityStore.cpp
  ${MC}/src/helpers/AdvertDataHelpers.cpp ${MC}/src/helpers/TxtDataHelpers.cpp ${MC}/src/helpers/RegionMap.cpp
  ${MC}/src/helpers/TransportKeyStore.cpp ${MC}/src/helpers/StaticPoolPacketManager.cpp
  ${MC}/src/helpers/ConfigSerializer.cpp ${MC}/src/helpers/DynamicConfigSerializer.cpp
  ${MC}/src/helpers/CommonGpsPrefs.cpp ${MC}/src/helpers/CommonRadioPrefs.cpp)
set(PORT_SRC src/port/LinuxPlatform.cpp src/port/target.cpp)
set(CONTROL_SRC src/control/ControlChannel.cpp src/control/Observer.cpp src/control/NodeDb.cpp)

# libad9361 (ADI): loads the FIR the AD9361 needs for sample rates below ~2.08 MSPS.
find_library(AD9361_LIBRARY ad9361)
find_path(AD9361_INCLUDE_DIR ad9361.h)
if(AD9361_LIBRARY AND AD9361_INCLUDE_DIR)
  message(STATUS "libad9361: ${AD9361_LIBRARY}")
else()
  message(WARNING "libad9361 not found: sample rates below 2.08 MSPS need a FIR loaded by the firmware")
endif()

# MQTT control/status for the Tezuka dashboard (libmosquitto). Optional: without it the
# programs still offer their CLI on a localhost TCP socket.
find_path(MOSQUITTO_INCLUDE_DIR mosquitto.h)
find_library(MOSQUITTO_LIBRARY mosquitto)
option(MESHCORE_SDR_MQTT "Build MQTT support" ON)
set(HAVE_MQTT OFF)
if(MESHCORE_SDR_MQTT AND MOSQUITTO_INCLUDE_DIR AND MOSQUITTO_LIBRARY)
  message(STATUS "MQTT: ${MOSQUITTO_LIBRARY}")
  set(HAVE_MQTT ON)
else()
  message(STATUS "MQTT: disabled (libmosquitto not found)")
endif()

# Settings every program here shares: MeshCore + port include paths, the forced config header,
# and the optional libraries.
function(meshcore_sdr_common target)
  target_compile_definitions(${target} PRIVATE ${MESHCORE_DEFS})
  target_include_directories(${target} PRIVATE src/port src ${MC}/src)
  target_compile_options(${target} PRIVATE -Wno-narrowing -include ${CMAKE_SOURCE_DIR}/src/port/libresdr_config.h)
  target_link_libraries(${target} meshcore-sdr-core pthread)
  # Drop unused code: the firmware image has a fixed flash (QSPI) budget.
  target_compile_options(${target} PRIVATE -ffunction-sections -fdata-sections)
  target_link_options(${target} PRIVATE -Wl,--gc-sections)
  if(HAVE_MQTT)
    target_compile_definitions(${target} PRIVATE MESHCORE_SDR_MQTT)
    target_include_directories(${target} PRIVATE ${MOSQUITTO_INCLUDE_DIR})
    target_link_libraries(${target} ${MOSQUITTO_LIBRARY})
  endif()
endfunction()

# The AD9361 itself: for the modem service and the stand-alone repeater.
function(meshcore_sdr_uses_ad9361 target)
  target_sources(${target} PRIVATE src/radio/SDRRadio.cpp src/sdr/SdrDevice.cpp)
  target_link_libraries(${target} iio)
  if(AD9361_LIBRARY AND AD9361_INCLUDE_DIR)
    target_compile_definitions(${target} PRIVATE HAVE_LIBAD9361=1)
    target_include_directories(${target} PRIVATE ${AD9361_INCLUDE_DIR})
    target_link_libraries(${target} ${AD9361_LIBRARY})
  endif()
endfunction()

# ---------------------------------------------------------------------------
# meshcore-sdr-modem: owns the radio and shares it with the MeshCore apps (KISS over TCP)
# ---------------------------------------------------------------------------
add_executable(meshcore-sdr-modem src/modem/modem_main.cpp src/port/LinuxPlatform.cpp)
# Its control code (KISS server, MQTT, radio driver logic) for size; the per-sample work is in
# the DSP library and SdrDevice, which stay optimised for speed.
set_source_files_properties(src/modem/modem_main.cpp src/radio/SDRRadio.cpp src/port/LinuxPlatform.cpp
  PROPERTIES COMPILE_OPTIONS "-Os")
meshcore_sdr_common(meshcore-sdr-modem)
meshcore_sdr_uses_ad9361(meshcore-sdr-modem)

# ---------------------------------------------------------------------------
# What every app on the modem shares, compiled once: MeshCore's core and helpers, the Linux
# port, and KissRadio (the mesh::Radio that talks to the modem). None of it depends on an
# app's own settings.
# ---------------------------------------------------------------------------
add_library(meshcore-sdr-kiss STATIC ${MC_CORE_SRC} ${PORT_SRC} src/radio/KissRadio.cpp)
meshcore_sdr_common(meshcore-sdr-kiss)
target_compile_definitions(meshcore-sdr-kiss PUBLIC MESHCORE_SDR_KISS=1)
target_compile_options(meshcore-sdr-kiss PRIVATE -Os)

# ---------------------------------------------------------------------------
# MeshCore simple_repeater: on the shared modem (meshcore-sdr-repeater) or driving the
# AD9361 alone (meshcore-sdr-repeater-direct, the pre-modem design, kept as a fallback)
# ---------------------------------------------------------------------------
set(REPEATER_APP_SRC src/app/repeater_main.cpp ${CONTROL_SRC}
  ${MC}/examples/simple_repeater/MyMesh.cpp ${MC}/examples/simple_repeater/main.cpp)

add_executable(meshcore-sdr-repeater ${REPEATER_APP_SRC})
meshcore_sdr_common(meshcore-sdr-repeater)
target_link_libraries(meshcore-sdr-repeater meshcore-sdr-kiss)
target_include_directories(meshcore-sdr-repeater PRIVATE ${MC}/examples/simple_repeater)

add_executable(meshcore-sdr-repeater-direct ${REPEATER_APP_SRC} ${PORT_SRC} ${MC_CORE_SRC})
meshcore_sdr_common(meshcore-sdr-repeater-direct)
meshcore_sdr_uses_ad9361(meshcore-sdr-repeater-direct)
target_include_directories(meshcore-sdr-repeater-direct PRIVATE ${MC}/examples/simple_repeater)

# MeshCore's room server as an app on the modem.
add_executable(meshcore-sdr-room src/app/repeater_main.cpp ${CONTROL_SRC}
  ${MC}/examples/simple_room_server/MyMesh.cpp ${MC}/examples/simple_room_server/main.cpp)
meshcore_sdr_common(meshcore-sdr-room)
target_link_libraries(meshcore-sdr-room meshcore-sdr-kiss)
target_compile_definitions(meshcore-sdr-room PRIVATE MESHCORE_SDR_APP_PORT=5040
  MESHCORE_SDR_APP_TOPIC="meshcore/room" MESHCORE_SDR_APP_DATA="/mnt/jffs2/meshcore-room" MESHCORE_SDR_ROLE="room"
  ADVERT_NAME="LibreSDR Room")
target_include_directories(meshcore-sdr-room PRIVATE ${MC}/examples/simple_room_server)

# MeshCore's companion_radio as an app on the modem: the phone/desktop apps connect over TCP
# through MeshCore's Ethernet interface (src/port/helpers/ethernet).
add_executable(meshcore-sdr-companion src/app/companion_main.cpp
  ${MC}/src/helpers/BaseChatMesh.cpp ${MC}/src/helpers/ethernet/SerialEthernetInterface.cpp
  src/port/helpers/ethernet/LinuxEthernetInterface.cpp
  ${MC}/examples/companion_radio/MyMesh.cpp ${MC}/examples/companion_radio/DataStore.cpp
  ${MC}/examples/companion_radio/main.cpp)
meshcore_sdr_common(meshcore-sdr-companion)
target_link_libraries(meshcore-sdr-companion meshcore-sdr-kiss)
# densaugeo/base64 1.4.0 (MIT, one header), as MeshCore's companion builds pull it in
set(BASE64_DIR ${CMAKE_SOURCE_DIR}/third_party/base64/src-1.4.0/src CACHE PATH "densaugeo base64 library")
target_include_directories(meshcore-sdr-companion PRIVATE ${BASE64_DIR})
# SerialEthernetInterface declares isConnected() without defining it (every board's subclass
# overrides it): the unused sections are dropped (meshcore_sdr_common), as the ESP32 builds do,
# so its base vtable goes too.
target_compile_definitions(meshcore-sdr-companion PRIVATE ADVERT_NAME="LibreSDR Companion"
  MAX_GROUP_CHANNELS=40 MAX_CONTACTS=350 OFFLINE_QUEUE_SIZE=256)
# ^ for every source file, as MeshCore's builds pass them (-D): BaseChatMesh.h falls back to 32
#   contacts, companion_radio/MyMesh.h to 100, and the two must agree on the class layout
#   (MeshCore's core, in meshcore-sdr-kiss, does not use them).
target_include_directories(meshcore-sdr-companion PRIVATE ${MC}/examples/companion_radio)

# The MQTT observer as an app of its own on the modem: its own identity, never transmits.
add_executable(meshcore-sdr-observer src/app/observer_main.cpp src/control/Observer.cpp)
meshcore_sdr_common(meshcore-sdr-observer)
target_link_libraries(meshcore-sdr-observer meshcore-sdr-kiss)

install(TARGETS meshcore-sdr-modem meshcore-sdr-repeater meshcore-sdr-repeater-direct meshcore-sdr-observer
  meshcore-sdr-room meshcore-sdr-companion RUNTIME DESTINATION bin)

# ltecal: measure/correct the AD9361 XO against LTE base stations (Tezuka Calibrate page)
add_executable(ltecal tools/ltecal.cpp src/sdr/SdrDevice.cpp)
target_include_directories(ltecal PRIVATE src)
target_link_libraries(ltecal meshcore-sdr-core iio)
if(AD9361_LIBRARY AND AD9361_INCLUDE_DIR)
  target_compile_definitions(ltecal PRIVATE HAVE_LIBAD9361=1)
  target_include_directories(ltecal PRIVATE ${AD9361_INCLUDE_DIR})
  target_link_libraries(ltecal ${AD9361_LIBRARY})
endif()

# The apps are not time-critical (the modem does the signal processing): build them for size.
foreach(t meshcore-sdr-repeater meshcore-sdr-room meshcore-sdr-companion meshcore-sdr-observer)
  target_compile_options(${t} PRIVATE -Os)
endforeach()
