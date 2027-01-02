# AIC8800 RTOS driver (https://gitee.com/btd-405/aic8800_rtos_driver) as an ESP-IDF component for ESP32-P4.
#   vendor/        the driver as a git submodule, unmodified
#   esp-idf.patch  changes to its platform layer, marked [PLATFORM], applied to copies in the build directory
#   esp_idf/       SDIO, power and public API for ESP-IDF
set(vendor "${CMAKE_CURRENT_LIST_DIR}/vendor")
set(patched "${CMAKE_CURRENT_BINARY_DIR}/vendor_patched")
set(ours "${CMAKE_CURRENT_LIST_DIR}/esp_idf")

if(NOT EXISTS "${vendor}/host/driver")
    message(FATAL_ERROR "components/aic8800/vendor is empty. Run: git submodule update --init")
endif()
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    include("${CMAKE_CURRENT_LIST_DIR}/patch_vendor.cmake")
    patch_vendor("${vendor}" "${patched}")
endif()

set(aic_vendor_srcs
    "${patched}/platform/fmac/userconfig.c"
    "${patched}/platform/netif/netif_port.c"
    "${patched}/platform/rtos/rtos_freertos.c"
    "${patched}/platform/wifi/wifi_port.c"
    "${vendor}/platform/fmac/aic_chip_desc_port.c"
    "${vendor}/platform/fmac/aic_fw_port.c"
    "${vendor}/platform/wifi/wifi_port_ap.c"
    "${vendor}/platform/wifi/wifi_port_sta.c"
    "${vendor}/platform/wifi/wifi_port_mon.c"
    "${vendor}/platform/wifi/wifi_port_wps.c"
    "${vendor}/platform/wifi/wifi_port_p2p.c"
    "${vendor}/platform/wifi/wifi_port_cmd.c"
    "${vendor}/platform/bt/aic_bt_host.c"
    "${vendor}/platform/platform_init.c")

idf_component_register(
    SRCS ${aic_vendor_srcs}
        "${ours}/sdio_port_idf.c"
        "${ours}/plat_port_idf.c"
        "${ours}/aic8800_idf.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS
        "${ours}" "${vendor}/platform/fmac" "${vendor}/platform/wifi" "${vendor}/platform/netif"
        "${vendor}/platform/rtos" "${vendor}/platform/bt" "${vendor}/platform/uapapi/inc" "${vendor}/port/inc"
        "${vendor}/host/driver/drv_api/inc" "${vendor}/host/driver/drv_wifi" "${vendor}/host/driver/utils/inc"
    PRIV_REQUIRES esp_driver_sdmmc sdmmc esp_driver_gpio esp_timer lwip esp_netif esp_event esp_mm
)

if(CMAKE_BUILD_EARLY_EXPANSION)
    return()
endif()

# Same macros as aic_cfg.mk with AIC_CHIP_MODEL=D80N_U02C, SDIO, P2P=0, BT=0, RX_NOCOPY=1
set(aic_common_defs CONFIG_SDIO_SUPPORT CONFIG_NO_WPA_MSG CONFIG_RX_NOCOPY PLATFORM_NO_FILE)
# Aligns the driver's receive buffers for DMA, so they are filled without a bounce copy
list(APPEND aic_common_defs SYS_CACHE_LINE_SIZE=${CONFIG_CACHE_L2_CACHE_LINE_SIZE})

# ---- host: vendor core as its own library, so its headers stay away from ESP-IDF's ----
include("${CMAKE_CURRENT_LIST_DIR}/wpa_srcs.cmake")
set(drv "${vendor}/host/driver")
set(wpa "${vendor}/host/thirdparty/wpa_supplicant")
set(tls "${vendor}/host/thirdparty/mbedtls_v3_6_2")
file(GLOB aic_drv_srcs
    "${drv}/utils/src/*.c" "${drv}/layer_common/src/*.c" "${drv}/drv_api/src/*.c" "${drv}/drv_fhost/*.c"
    "${drv}/drv_macif/*.c" "${drv}/drv_wifi/*.c" "${drv}/drv_wlan/*.c")
list(REMOVE_ITEM aic_drv_srcs "${drv}/drv_api/src/bt_api.c")
list(TRANSFORM AIC_WPA_SRCS PREPEND "${wpa}/")

add_library(aic8800_host STATIC ${aic_drv_srcs} ${AIC_WPA_SRCS}
    "${ours}/aic8800_host_ext.c")
target_compile_definitions(aic8800_host PRIVATE ${aic_common_defs}
    CONFIG_SOCK_RTOS_AL WPA_CTRL_IFACE_PORT=9877 CONFIG_MBEDTLS_V3
    AICWF_GIT_HASH=\"c82bc45\" AICWF_GIT_DATE=\"20261229\"
    # The ROM linker script assigns these names to ROM code, which would silently replace the vendor's functions
    MD5Init=aic_MD5Init MD5Update=aic_MD5Update MD5Final=aic_MD5Final md5_vector=aic_md5_vector)
target_include_directories(aic8800_host PRIVATE
    ${drv}/drv_api/inc ${vendor}/port/inc ${drv}/utils/inc ${drv}/layer_common/inc ${drv}/drv_fhost
    ${drv}/drv_macif ${drv}/drv_wifi ${drv}/drv_wlan ${drv}/drv_bt ${tls}/port/include ${tls}/include
    ${wpa}/wpa_supplicant ${wpa}/src ${wpa}/src/utils ${wpa}/src/common ${wpa}/src/drivers ${wpa}/src/crypto
    ${wpa}/src/ap ${wpa}/src/p2p ${wpa}/src/rsn_supp ${wpa}/src/eap_common ${wpa}/src/eap_peer
    ${wpa}/src/eap_server ${wpa}/src/eapol_auth ${wpa}/src/eapol_supp ${wpa}/src/l2_packet ${wpa}/src/tls
    ${wpa}/src/wps)
# The vendor code relies on implicit declarations and loose pointer types, which GCC 14 rejects
target_compile_options(aic8800_host PRIVATE -std=gnu99 -fsigned-char -w
    -Wno-implicit-function-declaration -Wno-incompatible-pointer-types -Wno-int-conversion)

# ---- crypto: vendor mbedTLS subset, symbols are prefixed aic_mbedtls_ ----
file(GLOB aic_tls_srcs "${vendor}/host/thirdparty/aic_mbedtls_crypto/*.c")
add_library(aic8800_crypto STATIC ${aic_tls_srcs})
target_compile_definitions(aic8800_crypto PRIVATE ${aic_common_defs} CONFIG_SOCK_RTOS_AL CONFIG_MBEDTLS_V3)
target_include_directories(aic8800_crypto PRIVATE ${tls}/include ${tls}/library
    ${vendor}/port/inc ${drv}/utils/inc ${drv}/layer_common/inc)
target_compile_options(aic8800_crypto PRIVATE -std=gnu99 -w)

# ---- platform ----
target_compile_definitions(${COMPONENT_LIB} PRIVATE ${aic_common_defs} SYS_SOCK_DEFINE
    CONFIG_AIC8800D80N CONFIG_AIC8800D80N_U02C USE_5G CONFIG_LOAD_FW=2)
target_compile_options(${COMPONENT_LIB} PRIVATE -fsigned-char)
set_source_files_properties(${aic_vendor_srcs} PROPERTIES COMPILE_OPTIONS
    "-w;-Wno-error;-Wno-incompatible-pointer-types;-Wno-int-conversion;-Wno-implicit-function-declaration")

target_link_libraries(aic8800_host PRIVATE aic8800_crypto ${COMPONENT_LIB})
target_link_libraries(aic8800_crypto PRIVATE ${COMPONENT_LIB})
target_link_libraries(${COMPONENT_LIB} PRIVATE aic8800_host aic8800_crypto)
