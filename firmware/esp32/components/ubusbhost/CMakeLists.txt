idf_component_register(SRCS "ub_usbhost.c"
                       INCLUDE_DIRS "include"
                       REQUIRES ubproto
                       PRIV_REQUIRES usb freertos esp_hw_support soc log)
