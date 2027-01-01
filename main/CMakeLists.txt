idf_component_register(
    SRCS "main.c" "st7735.c" "touch.c" "wifi_portal.c" "buttons.c" "sd_card.c"
         "qr.c" "audio.c" "screenshots.c" "rom_pack.c" "save.cpp" "cheats.cpp"
         "gba_runner.cpp" "core_package.c" "core_runtime.c"
    INCLUDE_DIRS "." "../core_sdk/include"
    REQUIRES fatfs sdmmc esp_driver_sdspi esp_driver_spi esp_driver_gpio vfs
             gba nvs_flash spi_flash esp_partition esp_timer esp_system heap esp_mm
             esp_driver_i2s esp_driver_i2c esp_driver_ledc esp_wifi esp_http_server
             esp_event esp_netif lwip json esp_http_client mbedtls esp_rom
)

# Keep core-facing headers/ABI identical to the gba component build.
target_compile_options(${COMPONENT_LIB} PRIVATE
    -DFRONTEND_SUPPORTS_RGB565
    -DPIX_BE_565
    -DHAVE_STDINT_H
    -DINLINE=inline
    -DLSB_FIRST
    -DUSE_FRAME_SKIP
    -DUSE_TWEAKS=0
    -DTILED_RENDERING
    -DTHREADED_RENDERER=1
    -DUSE_CHEATS=1
)

