cmake_minimum_required(VERSION 3.22)
project(PhoneShrink VERSION 0.17.0 LANGUAGES C CXX RC)

option(PHONESHRINK_PORTABLE_RELEASE "Require the portable layout beside the desktop EXE" OFF)
set(PHONESHRINK_DEV_RESOURCE_ROOT "${PROJECT_SOURCE_DIR}" CACHE PATH "Development resource root containing .tools/bin")
set(PHONESHRINK_FFMPEG_DIR "" CACHE PATH "Optional upstream FFmpeg prefix (include/ + lib/) for shared or static linking")
if(NOT PHONESHRINK_FFMPEG_DIR AND EXISTS "${CMAKE_SOURCE_DIR}/.tools/ffmpeg-shared/lib/libavformat.dll.a")
    set(PHONESHRINK_FFMPEG_DIR "${CMAKE_SOURCE_DIR}/.tools/ffmpeg-shared")
endif()
set(PHONESHRINK_LIBHEIF_DIR "" CACHE PATH "Optional decoder-only libheif prefix (include/ + lib/cmake/libheif)")
if(NOT PHONESHRINK_LIBHEIF_DIR AND EXISTS "${CMAKE_SOURCE_DIR}/.tools/libheif-decoder/lib/cmake/libheif")
    set(PHONESHRINK_LIBHEIF_DIR "${CMAKE_SOURCE_DIR}/.tools/libheif-decoder")
endif()
set(PHONESHRINK_FFMPEG_SOURCE "${CMAKE_SOURCE_DIR}/.tools/src/ffmpeg-9.1" CACHE PATH "Fallback dev FFmpeg source directory")
set(PHONESHRINK_FFMPEG_BUILD "${CMAKE_SOURCE_DIR}/build/02-media" CACHE PATH "Fallback dev FFmpeg static build directory")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

find_package(Qt6 6.5 REQUIRED COMPONENTS Widgets Network Concurrent)
find_package(SQLite3 REQUIRED)
if(TARGET SQLite3::SQLite3)
    set(PHONESHRINK_SQLITE SQLite3::SQLite3)
else()
    set(PHONESHRINK_SQLITE SQLite::SQLite3)
endif()

add_library(phoneshrink_runtime STATIC
    src/runtime/layout.cpp
    src/runtime/local_path.cpp
    src/runtime/startup.cpp)
target_include_directories(phoneshrink_runtime PUBLIC src)
target_link_libraries(phoneshrink_runtime PUBLIC Qt6::Core)
target_compile_options(phoneshrink_runtime PRIVATE -Wall -Wextra)
if(NOT PHONESHRINK_PORTABLE_RELEASE)
    # UTF-8 hex avoids C++ quoting and compiler code-page rules for Windows paths.
    string(HEX "${PHONESHRINK_DEV_RESOURCE_ROOT}" ps_dev_root_hex)
    target_compile_definitions(phoneshrink_runtime PRIVATE PHONESHRINK_DEV_ROOT_HEX="${ps_dev_root_hex}")
endif()

add_library(phoneshrink_appearance STATIC
    src/ui/appearance/tokens.cpp
    src/ui/appearance/theme.cpp
    src/ui/appearance/style.cpp
    src/ui/appearance/chrome.cpp
    src/ui/appearance/widgets.cpp
    src/ui/appearance/art.cpp
    src/ui/appearance/icons.cpp
    src/ui/appearance/fonts/fonts.qrc)
set_target_properties(phoneshrink_appearance PROPERTIES AUTORCC ON)
target_include_directories(phoneshrink_appearance PUBLIC src)
target_link_libraries(phoneshrink_appearance PUBLIC Qt6::Widgets PRIVATE user32 dwmapi)
target_compile_options(phoneshrink_appearance PRIVATE -Wall -Wextra)

add_subdirectory(src/image)

add_library(phoneshrink_catalog STATIC
    src/device/protocol.cpp
    src/device/adb.cpp
    src/catalog/library.cpp
    src/catalog/preview.cpp
    src/catalog/thumbnail.cpp
    src/ui/catalog_model.cpp)
target_include_directories(phoneshrink_catalog PUBLIC src)
target_link_libraries(phoneshrink_catalog PUBLIC
    Qt6::Widgets Qt6::Network Qt6::Concurrent phoneshrink_image iphlpapi ws2_32
    PRIVATE phoneshrink_runtime)
target_compile_options(phoneshrink_catalog PRIVATE -Wall -Wextra)

add_library(phoneshrink_media STATIC
    src/media/media.cpp
    src/media/adapters.cpp)
target_include_directories(phoneshrink_media PUBLIC src)
target_link_libraries(phoneshrink_media PUBLIC Qt6::Core PRIVATE dxgi phoneshrink_runtime)
target_compile_options(phoneshrink_media PRIVATE -Wall -Wextra)

add_library(phoneshrink_desk STATIC
    src/media/desk.cpp
    src/media/presets.cpp)
target_link_libraries(phoneshrink_desk PUBLIC phoneshrink_media phoneshrink_appearance Qt6::Widgets Qt6::Concurrent PRIVATE phoneshrink_runtime)
target_compile_options(phoneshrink_desk PRIVATE -Wall -Wextra)

add_library(phoneshrink_queue STATIC
    src/queue/files.cpp
    src/queue/store.cpp
    src/queue/source.cpp
    src/queue/nonroot_replace.cpp
    src/queue/queue.cpp
    src/queue/window.cpp)
target_link_libraries(phoneshrink_queue PUBLIC
    phoneshrink_catalog phoneshrink_media phoneshrink_runtime ${PHONESHRINK_SQLITE}
    PRIVATE phoneshrink_desk)
target_compile_options(phoneshrink_queue PRIVATE -Wall -Wextra)

add_subdirectory(src/mtp)

add_library(phoneshrink_browser STATIC
    src/ui/browser.cpp
    src/ui/gallery.cpp
    src/ui/gallery_thumbnails.cpp
    src/ui/mtp_browse.cpp)
target_link_libraries(phoneshrink_browser PUBLIC phoneshrink_catalog phoneshrink_appearance phoneshrink_mtp)
target_compile_options(phoneshrink_browser PRIVATE -Wall -Wextra)

add_library(phoneshrink_product STATIC
    src/ui/product.cpp
    src/ui/photo_settings.cpp
    src/ui/hardware_dialog.cpp
    src/ui/photo_batch_dialog.cpp
    src/ui/image_trial_dialog.cpp
    src/ui/video_trial_launcher.cpp)
target_link_libraries(phoneshrink_product PUBLIC phoneshrink_browser phoneshrink_queue
    PRIVATE phoneshrink_desk phoneshrink_mtp_transaction)
target_compile_options(phoneshrink_product PRIVATE -Wall -Wextra)

# Thumbnail decode helper: supports shared FFmpeg prefix, dev static build, or pkg-config.
add_executable(phoneshrink-thumb src/catalog/thumb_decode.c)
set_target_properties(phoneshrink-thumb PROPERTIES C_STANDARD 11 AUTOMOC OFF)
target_compile_options(phoneshrink-thumb PRIVATE -Wall -Wextra)
target_link_options(phoneshrink-thumb PRIVATE "$<$<CONFIG:Release>:-s>")
if(PHONESHRINK_FFMPEG_DIR AND EXISTS "${PHONESHRINK_FFMPEG_DIR}/lib/libavformat.dll.a")
    target_include_directories(phoneshrink-thumb PRIVATE "${PHONESHRINK_FFMPEG_DIR}/include")
    target_link_libraries(phoneshrink-thumb PRIVATE
        "${PHONESHRINK_FFMPEG_DIR}/lib/libavformat.dll.a"
        "${PHONESHRINK_FFMPEG_DIR}/lib/libavcodec.dll.a"
        "${PHONESHRINK_FFMPEG_DIR}/lib/libswscale.dll.a"
        "${PHONESHRINK_FFMPEG_DIR}/lib/libavutil.dll.a")
    file(GLOB ps_ffmpeg_dlls "${PHONESHRINK_FFMPEG_DIR}/bin/*.dll")
    foreach(dll IN LISTS ps_ffmpeg_dlls)
        get_filename_component(dll_name "${dll}" NAME)
        configure_file("${dll}" "${CMAKE_BINARY_DIR}/${dll_name}" COPYONLY)
    endforeach()
elseif(EXISTS "${PHONESHRINK_FFMPEG_BUILD}/libavformat/libavformat.a")
    target_include_directories(phoneshrink-thumb PRIVATE "${PHONESHRINK_FFMPEG_SOURCE}" "${PHONESHRINK_FFMPEG_BUILD}")
    target_link_libraries(phoneshrink-thumb PRIVATE -Wl,--start-group
        "${PHONESHRINK_FFMPEG_BUILD}/libavformat/libavformat.a"
        "${PHONESHRINK_FFMPEG_BUILD}/libavcodec/libavcodec.a"
        "${PHONESHRINK_FFMPEG_BUILD}/libswscale/libswscale.a"
        "${PHONESHRINK_FFMPEG_BUILD}/libswresample/libswresample.a"
        "${PHONESHRINK_FFMPEG_BUILD}/libavutil/libavutil.a" -Wl,--end-group
        dav1d x264 ole32 user32 bcrypt atomic m)
    foreach(dll IN ITEMS libdav1d-7.dll libx264-165.dll libwinpthread-1.dll)
        if(EXISTS "${PHONESHRINK_DEV_RESOURCE_ROOT}/.tools/bin/media/${dll}")
            configure_file("${PHONESHRINK_DEV_RESOURCE_ROOT}/.tools/bin/media/${dll}" "${CMAKE_BINARY_DIR}/${dll}" COPYONLY)
        endif()
    endforeach()
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(PHONESHRINK_FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libswscale libavutil)
    target_link_libraries(phoneshrink-thumb PRIVATE PkgConfig::PHONESHRINK_FFMPEG)
endif()

set(ps_icon_dir "${CMAKE_CURRENT_SOURCE_DIR}/src/ui/appearance/app-icon")
add_executable(PhoneShrink WIN32 src/main.cpp "${ps_icon_dir}/app.rc" "${ps_icon_dir}/app.qrc")
set_target_properties(PhoneShrink PROPERTIES AUTORCC ON)
target_include_directories(PhoneShrink PRIVATE "${ps_icon_dir}")
set_property(SOURCE "${ps_icon_dir}/app.rc" APPEND PROPERTY OBJECT_DEPENDS "${ps_icon_dir}/app.ico")
add_dependencies(PhoneShrink phoneshrink-thumb)
target_compile_options(PhoneShrink PRIVATE -Wall -Wextra)
target_compile_definitions(PhoneShrink PRIVATE PHONESHRINK_VERSION="${PROJECT_VERSION}")
if(PHONESHRINK_PORTABLE_RELEASE)
    target_compile_definitions(PhoneShrink PRIVATE PHONESHRINK_PORTABLE_RELEASE)
endif()
target_link_libraries(PhoneShrink PRIVATE
    phoneshrink_product phoneshrink_mtp_transaction phoneshrink_runtime phoneshrink_image)

include(CTest)
if(BUILD_TESTING)
    add_subdirectory(tests)
endif()
