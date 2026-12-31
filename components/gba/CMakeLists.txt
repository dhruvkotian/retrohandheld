idf_component_register(
    SRCS
        "src/gba.cpp"
        "src/memory.cpp"
        "src/sound.cpp"
        "src/system.cpp"
        "src/gbaover.cpp"
        "src/thread_esp.c"
        "src/simd.S"
    INCLUDE_DIRS "src"
    REQUIRES heap freertos
)

# Same core build flags as the reference ESP32-S3 port. PIX_BE_565 makes the
# core emit panel-order RGB565 directly; THREADED_RENDERER puts the scanline
# renderer on core 1.
target_compile_options(${COMPONENT_LIB} PRIVATE
    -O3
    -DFRONTEND_SUPPORTS_RGB565
    -DPIX_BE_565
    -DHAVE_STDINT_H
    -DINLINE=inline
    -DLSB_FIRST
    -DUSE_FRAME_SKIP
    -DUSE_TWEAKS=1
    -DTILED_RENDERING
    -DUSE_CHEATS=1
    -DTHREADED_RENDERER=1
    -Wno-error=maybe-uninitialized
    -Wno-error=unused-variable
    -Wno-error=unused-function
    -Wno-error=unused-but-set-variable
    -Wno-error=address
    -Wno-error=format
    -Wno-error=volatile
    -Wno-error=attributes
    -Wno-error=implicit-fallthrough
    -Wno-error=deprecated-declarations
)
