# usb-bridge sharing node firmware for the ESP32-S3 (N16R8).
#
#   idf.py set-target esp32s3
#   idf.py menuconfig      # usb-bridge: Wi-Fi, node name, first pairing
#   idf.py build flash monitor
#
# The host/ folder is a separate plain CMake project (unit tests and the
# node logic on Linux); ESP-IDF does not build it.
cmake_minimum_required(VERSION 3.16)
set(PROJECT_VER "0.2.0")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(usbbridge-esp32)
