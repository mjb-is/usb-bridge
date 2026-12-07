# TinyUSB host stack, vendored (host only): see VENDORED.md. Compiled only
# for the ESP32-P4 with CONFIG_UB_USB_TINYUSB (the USB backend that does
# split transactions); everywhere else this component has no sources. The
# requirements are listed always: ESP-IDF collects them before Kconfig
# values exist.
set(t ${CMAKE_CURRENT_LIST_DIR}/src)
set(srcs)
set(incs)
if(IDF_TARGET STREQUAL "esp32p4" AND CONFIG_UB_USB_TINYUSB)
  set(srcs ${t}/tusb.c
           ${t}/common/tusb_fifo.c
           ${t}/host/usbh.c
           ${t}/host/hub.c
           ${t}/portable/synopsys/dwc2/hcd_dwc2.c
           ${t}/portable/synopsys/dwc2/dwc2_common.c)
  set(incs src config)
endif()
idf_component_register(SRCS ${srcs}
                       INCLUDE_DIRS ${incs}
                       PRIV_REQUIRES esp_mm esp_hw_support freertos log)

if(srcs)
  target_compile_definitions(${COMPONENT_LIB} PUBLIC
    CFG_TUSB_MCU=OPT_MCU_ESP32P4
    CFG_TUSB_OS=OPT_OS_FREERTOS
    "CFG_TUH_MEM_ALIGN=__attribute__((aligned(64)))")
  # Upstream code as is: no warnings as errors for it.
  target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-error -Wno-unused-function -Wno-format)
endif()
