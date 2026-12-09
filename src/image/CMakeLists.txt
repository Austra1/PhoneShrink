find_package(JPEG REQUIRED)
find_package(PNG 1.6 REQUIRED)
# MSYS2 libpng imports zlib1.dll; use the same UCRT64 ABI rather than a second libz-1.dll.
find_package(ZLIB1DLL CONFIG REQUIRED)
find_package(TIFF 4.0 REQUIRED)
if(PHONESHRINK_LIBHEIF_DIR AND EXISTS "${PHONESHRINK_LIBHEIF_DIR}/lib/cmake/libheif")
    find_package(libheif CONFIG REQUIRED PATHS "${PHONESHRINK_LIBHEIF_DIR}" NO_DEFAULT_PATH)
else()
    find_package(libheif CONFIG REQUIRED)
endif()
foreach(codec IN ITEMS webp webpdemux webpmux raw_r lcms2)
    find_library(PHONESHRINK_${codec} NAMES ${codec} REQUIRED)
endforeach()

add_library(phoneshrink_image STATIC
    image.cpp codec_common.cpp jpeg.cpp png.cpp preview.cpp photo.cpp photo_structure.cpp)
target_include_directories(phoneshrink_image PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(phoneshrink_image PUBLIC Qt6::Gui PRIVATE phoneshrink_runtime
    JPEG::JPEG ZLIB1DLL::ZLIB1DLL PNG::PNG TIFF::TIFF heif
    ${PHONESHRINK_webp} ${PHONESHRINK_webpdemux} ${PHONESHRINK_webpmux}
    ${PHONESHRINK_raw_r} ${PHONESHRINK_lcms2})
target_compile_options(phoneshrink_image PRIVATE -Wall -Wextra)
