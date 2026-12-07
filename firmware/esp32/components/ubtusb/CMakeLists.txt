# The TinyUSB backend (ESP32-P4 with CONFIG_UB_USB_TINYUSB); elsewhere only
# the header, so callers can include it behind the same condition. The
# requirements are listed always: ESP-IDF collects them before Kconfig
# values exist.
set(srcs)
if(IDF_TARGET STREQUAL "esp32p4" AND CONFIG_UB_USB_TINYUSB)
  list(APPEND srcs "ub_tusb.c")
endif()
set(priv freertos esp_hw_support log)
if(IDF_TARGET STREQUAL "esp32p4")
  list(APPEND priv tinyusb usb)
endif()
idf_component_register(SRCS ${srcs}
                       INCLUDE_DIRS "include"
                       REQUIRES ubproto
                       PRIV_REQUIRES ${priv})
