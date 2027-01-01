cmake_minimum_required(VERSION 3.16)

# Board support package. Its p4_wireless component must stay out: it drives the same Wi-Fi chip as
# components/aic8800.
set(ESPP4A "${CMAKE_CURRENT_LIST_DIR}/third_party/ESPP4-A")
if(NOT EXISTS "${ESPP4A}/components/gc4023/CMakeLists.txt")
    message(FATAL_ERROR "third_party/ESPP4-A is empty. Run: git submodule update --init")
endif()
set(BMGR "${ESPP4A}/examples/lcd_lvgl/components/gen_bmgr_codes")
set(EXTRA_COMPONENT_DIRS "${ESPP4A}/components/gc4023" "${BMGR}")
set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;${BMGR}/board_manager.defaults")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(MINIMAL_BUILD ON)
project(airscope_pro)
