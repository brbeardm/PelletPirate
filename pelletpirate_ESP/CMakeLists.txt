cmake_minimum_required(VERSION 3.16)

set(EXTRA_COMPONENT_DIRS "components")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# Firmware version — single source of truth. ESP-IDF stamps this into the app
# descriptor (serial boot log "App version", OTA metadata) and the boot splash
# renders it, so the on-screen version and the flashed binary never disagree.
project(pelletpirate VERSION 5.0.0)
