# usb-bridge sharing node firmware for the ESP32-S3 (N16R8) and the ESP32-P4
# (Waveshare ESP32-P4-WIFI6-DEV-KIT).
#
#   idf.py set-target esp32s3      # or esp32p4
#   idf.py menuconfig      # usb-bridge: Wi-Fi, node name, first pairing
#   idf.py build flash monitor
#
# The host/ folder is a separate plain CMake project (unit tests and the
# node logic on Linux); ESP-IDF does not build it.
cmake_minimum_required(VERSION 3.16)
if(DEFINED ENV{UB_VERSION} AND NOT "$ENV{UB_VERSION}" STREQUAL "")
  set(PROJECT_VER "$ENV{UB_VERSION}")   # release builds: the tag's version
else()
  set(PROJECT_VER "0.3.1")
endif()
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(usbbridge-esp32)
