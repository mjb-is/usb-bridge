idf_component_register(SRCS "ub_node.c"
                       INCLUDE_DIRS "include"
                       REQUIRES ubpair ubproto
                       PRIV_REQUIRES vfs lwip pthread)
