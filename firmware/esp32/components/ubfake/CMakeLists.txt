idf_component_register(SRCS "ub_fake_cdc.c"
                       INCLUDE_DIRS "include"
                       REQUIRES ubproto
                       PRIV_REQUIRES pthread)
