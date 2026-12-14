# CDC Image - PNG/JPEG decode, grayscale JPEG encode and Floyd-Steinberg
# dithering to 1-bit.
#
# Leaf component (no module references). JPEG via the vendored libjpeg component
# and PNG via espressif/libpng (component manager, idf_component.yml); decoding
# is gated by the FEATURE_IMG_* flags. The dither, format-detection and strict
# 1-bit PNG check logic has no third-party dependency.

idf_component_register(
    SRCS
        "src/Dither.cpp"
        "src/ImageFormat.cpp"
        "src/ImageDecoder.cpp"
        "src/JpegEncoder.cpp"
        "src/MonoPng.cpp"
    INCLUDE_DIRS
        "include"
    REQUIRES
        cdc_core
        cdc_log
        libjpeg
        libpng
)
