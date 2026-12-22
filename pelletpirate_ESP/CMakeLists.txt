cmake_minimum_required(VERSION 3.16)

set(EXTRA_COMPONENT_DIRS "components")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# Firmware version — single source of truth. ESP-IDF stamps this into the app
# descriptor (serial boot log "App version", OTA metadata) and the boot splash
# renders it, so the on-screen version and the flashed binary never disagree.
# Scheme (user-decided 2026-12-12): MAJOR = PCB board revision (5 = V5),
# MINOR.PATCH = firmware/feature/UI enhancements.
project(pelletpirate VERSION 5.5.3)
