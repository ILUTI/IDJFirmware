idf_component_register(
    SRCS "prueba_esclavos.c" "main.c" "diag_idj.c"
    INCLUDE_DIRS "."
)

list(APPEND EXTRA_COMPONENT_DIRS components)