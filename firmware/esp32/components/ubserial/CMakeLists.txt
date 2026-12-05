idf_component_register(SRCS "ub_serial.c" "ub_rfc2217.c"
                       INCLUDE_DIRS "include"
                       REQUIRES ubproto
                       PRIV_REQUIRES pthread)
