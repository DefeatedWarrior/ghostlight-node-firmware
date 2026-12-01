# Bootloader hook: stop with a clear message when the firmware was built for
# more flash than the chip has (see board_guard.c). ESP-IDF builds every
# component in bootloader_components/ into the 2nd stage bootloader.
idf_component_register(SRCS "board_guard.c"
                       PRIV_REQUIRES bootloader_support esp_app_format hal log esp_rom spi_flash)
