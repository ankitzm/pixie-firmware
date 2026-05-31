idf_component_register(
  SRCS
    "main.c"
    "panel-menu.c"
    "panel-gallery.c"
    "panel-stream.c"
    "utils.c"

  INCLUDE_DIRS
    ""

  PRIV_REQUIRES
    firefly-hollows
    firefly-scene
    firefly-display
    firefly-ethers
    esp_partition
)
