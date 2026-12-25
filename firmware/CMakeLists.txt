cmake_minimum_required(VERSION 3.20)
project(bk7252n_freertos C CXX ASM)

if(NOT DEFINED BK_SDK_DIR)
  set(BK_SDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/bk_freertos_sdk_full")
endif()
get_filename_component(BK_SDK_DIR "${BK_SDK_DIR}" ABSOLUTE)

if(NOT EXISTS "${BK_SDK_DIR}/config/sys_config.h")
  message(FATAL_ERROR "Missing ${BK_SDK_DIR}/config/sys_config.h")
endif()

if(NOT DEFINED BK_FW_VERSION)
  set(BK_FW_VERSION "0.6.10")
endif()

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/sdk_sources.cmake")

set(BK_CPU_FLAGS -mcpu=arm968e-s -march=armv5te -mlittle-endian -mthumb-interwork)
set(BK_WARN_FLAGS
  -Wall -Wno-error -Wno-format -Wno-unknown-pragmas
  -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable
  -Wno-implicit-function-declaration -Wno-int-conversion -Wno-incompatible-pointer-types
  -Wno-pointer-sign -Wno-discarded-qualifiers -Wno-missing-braces -Wno-return-type
)
set(BK_C_FLAGS
  ${BK_CPU_FLAGS} -mthumb -Os -std=gnu99
  -ffunction-sections -fdata-sections -fno-common -fsigned-char -fno-strict-aliasing
  ${BK_WARN_FLAGS}
)
set(BK_CXX_FLAGS
  ${BK_CPU_FLAGS} -mthumb -Os -std=c++17
  -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-use-cxa-atexit
  -ffunction-sections -fdata-sections -fno-common -fsigned-char -fno-strict-aliasing
  -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
)
set(BK_OS_FLAGS
  ${BK_CPU_FLAGS} -marm -Os -std=gnu99
  -ffunction-sections -fdata-sections -fno-common -fsigned-char -fno-strict-aliasing
  ${BK_WARN_FLAGS}
)

# --- Beken SDK C Core ---
add_library(bk_core STATIC ${BK_SRC_CORE})
target_include_directories(bk_core SYSTEM PRIVATE ${BK_INCLUDE_DIRS})
target_compile_options(bk_core PRIVATE ${BK_C_FLAGS})
target_compile_definitions(bk_core PRIVATE
  CFG_OS_FREERTOS=1
  WIFI_BLE_COEXIST
  WOLFSSL_BEKEN
  "MBEDTLS_CONFIG_FILE=\"tls_config.h\""
  "SDK_COMMIT_ID=\"\""
)

# --- FreeRTOS Kernel (ARM mode) ---
add_library(bk_os STATIC ${BK_SRC_OS})
target_include_directories(bk_os SYSTEM PRIVATE ${BK_INCLUDE_DIRS})
target_compile_options(bk_os PRIVATE ${BK_OS_FLAGS})
target_compile_definitions(bk_os PRIVATE
  CFG_OS_FREERTOS=1
  "OSK_COMMIT_ID=\"\""
)

# --- Layered C++17 Firmware ---
set(BK_CPP_SRCS
  core/rpc_codec.cpp
  services/config_service.cpp
  services/boot_guard.cpp
  services/log_service.cpp
  services/ota_service.cpp
  services/auth_service.cpp
  services/monitor_service.cpp
  services/camera_service.cpp
  services/http_push.cpp
  protocol/rpc_stream_rx.cpp
  protocol/rpc_dispatcher.cpp
  protocol/transport_uart1.cpp
  protocol/transport_net.cpp
  drivers/cpp_runtime.cpp
  drivers/flash_driver.cpp
  drivers/fault_hook.cpp
  drivers/gpio_driver.cpp
  drivers/saradc_driver.cpp
  drivers/i2c1_driver.cpp
  drivers/gc0312_driver.cpp
  drivers/camera_capture.cpp
  drivers/fat32_fs.cpp
  drivers/sdio_storage.cpp
  drivers/wifi_driver.cpp
  drivers/power_driver.cpp
  app/app_main.cpp
)

add_executable(bk7252n_app ${BK_CPP_SRCS} ${BK_SRC_ASM})
target_include_directories(bk7252n_app PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}"
)
target_include_directories(bk7252n_app SYSTEM PRIVATE ${BK_INCLUDE_DIRS})

foreach(src ${BK_CPP_SRCS})
  set_source_files_properties(${src} PROPERTIES COMPILE_OPTIONS "${BK_CXX_FLAGS}")
endforeach()

set_source_files_properties(${BK_SRC_ASM} PROPERTIES
  COMPILE_OPTIONS "-g;-marm;-mthumb-interwork;-mcpu=arm968e-s;-march=armv5te"
)

target_compile_definitions(bk7252n_app PRIVATE
  CFG_OS_FREERTOS=1
  WIFI_BLE_COEXIST
  "SDK_COMMIT_ID=\"\""
  "BK_FW_VERSION=\"${BK_FW_VERSION}\""
)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/base/local_wifi_cfg.h")
  target_compile_definitions(bk7252n_app PRIVATE BK_HAS_LOCAL_WIFI_CFG=1)
endif()

set(BK_LDS_IN "${BK_SDK_DIR}/build/bk7252n_bsp.lds")
set(BK_LDS_OUT "${CMAKE_CURRENT_BINARY_DIR}/bk7252n_bsp.lds")
add_custom_command(
  OUTPUT "${BK_LDS_OUT}"
  COMMAND "${CMAKE_C_COMPILER}" -E -x c -P
          "-I${BK_SDK_DIR}/config" "-I${BK_SDK_DIR}/beken378/common"
          "${BK_LDS_IN}" -o "${BK_LDS_OUT}"
  DEPENDS "${BK_LDS_IN}" "${BK_SDK_DIR}/config/sys_config.h"
  VERBATIM
)
add_custom_target(bk7252n_lds DEPENDS "${BK_LDS_OUT}")
add_dependencies(bk7252n_app bk7252n_lds)

set(BK_PREBUILT_LIBS
  "${BK_SDK_DIR}/beken378/lib/librwnx_bk7252n.a"
  "${BK_SDK_DIR}/beken378/lib/libble_bk7252n.a"
  "${BK_SDK_DIR}/beken378/lib/libcal_bk7252n.a"
  "${BK_SDK_DIR}/beken378/lib/libsupplicant_bk7252n.a"
  "${BK_SDK_DIR}/beken378/lib/libuart_debug_bk7252n.a"
  "${BK_SDK_DIR}/beken378/lib/librf_test_bk7252n.a"
  "${BK_SDK_DIR}/beken378/lib/librf_use_bk7252n.a"
  "${BK_SDK_DIR}/beken378/lib/libsensor.a"
  "${BK_SDK_DIR}/beken378/lib/libbk_aware.a"
  "${BK_SDK_DIR}/beken378/lib/libbk_player.a"
  "${BK_SDK_DIR}/beken378/lib/libcodec_helix.a"
  "${BK_SDK_DIR}/beken378/func/airkiss/libairkiss.a"
)

set(BK_WRAP_FLAGS
  -Wl,-wrap,malloc -Wl,-wrap,_malloc_r -Wl,-wrap,free -Wl,-wrap,_free_r
  -Wl,-wrap,zalloc -Wl,-wrap,calloc -Wl,-wrap,realloc -Wl,-wrap,_realloc_r
  -Wl,-wrap,printf -Wl,-wrap,vsnprintf -Wl,-wrap,snprintf -Wl,-wrap,sprintf
  -Wl,-wrap,puts -Wl,-wrap,strnlen -Wl,-wrap,__assert_func
  -Wl,-wrap,strtod -Wl,-wrap,qsort -Wl,-wrap,sscanf -Wl,-wrap,__errno
  -Wl,-wrap,rand -Wl,-wrap,srand -Wl,-wrap,strtol -Wl,-wrap,strtoul
  -Wl,-wrap,strtoll -Wl,-wrap,strtoull -Wl,-wrap,pow -Wl,-wrap,exp -Wl,-wrap,log
  -Wl,-wrap,ble_entry
  -Wl,-wrap,bk_printf
  -Wl,-wrap,bk_trap_udef -Wl,-wrap,bk_trap_pabt -Wl,-wrap,bk_trap_dabt
)

target_link_options(bk7252n_app PRIVATE
  -mcpu=arm968e-s -march=armv5te -marm -mthumb-interwork -nostdlib
  -Wl,--gc-sections
  "-Wl,-Map=${CMAKE_CURRENT_BINARY_DIR}/bk7252n_app.map"
  "-T${BK_LDS_OUT}"
  ${BK_WRAP_FLAGS}
)

target_link_libraries(bk7252n_app PRIVATE
  -Wl,--start-group
  bk_core
  bk_os
  ${BK_PREBUILT_LIBS}
  -lg_nano
  -Wl,--end-group
)

set_target_properties(bk7252n_app PROPERTIES SUFFIX ".elf")

add_custom_command(TARGET bk7252n_app POST_BUILD
  COMMAND "${CMAKE_OBJCOPY}" -O binary
          "$<TARGET_FILE:bk7252n_app>"
          "${CMAKE_CURRENT_BINARY_DIR}/bk7252n_app.bin"
  COMMAND "${CMAKE_SIZE}" "$<TARGET_FILE:bk7252n_app>"
  VERBATIM
)
