idf_component_register(SRCS "ub_identity.c" "ub_tls.c" "ub_codes.c"
                       INCLUDE_DIRS "include"
                       REQUIRES mbedtls ubproto
                       PRIV_REQUIRES lwip pthread)
