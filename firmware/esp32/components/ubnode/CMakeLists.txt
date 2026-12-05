idf_component_register(SRCS "ub_node.c"
                       INCLUDE_DIRS "include"
                       REQUIRES ubpair ubproto ubserial
                       PRIV_REQUIRES vfs lwip pthread)
