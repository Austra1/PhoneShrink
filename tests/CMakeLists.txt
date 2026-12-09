find_package(Qt6 6.5 REQUIRED COMPONENTS Test)
find_package(JPEG REQUIRED)
find_package(PNG 1.6 REQUIRED)
find_package(ZLIB1DLL CONFIG REQUIRED)
find_package(TIFF 4.0 REQUIRED)

get_filename_component(ps_test_compiler_bin "${CMAKE_CXX_COMPILER}" DIRECTORY)
set(ps_msys_bash "${ps_test_compiler_bin}/../../usr/bin/bash.exe")
if(PHONESHRINK_FFMPEG_DIR AND EXISTS "${PHONESHRINK_FFMPEG_DIR}/bin/ffmpeg.exe")
    set(ps_ffmpeg "${PHONESHRINK_FFMPEG_DIR}/bin/ffmpeg.exe")
    set(ps_ffprobe "${PHONESHRINK_FFMPEG_DIR}/bin/ffprobe.exe")
else()
    set(ps_ffmpeg "${PHONESHRINK_DEV_RESOURCE_ROOT}/.tools/bin/media/ffmpeg.exe")
    set(ps_ffprobe "${PHONESHRINK_DEV_RESOURCE_ROOT}/.tools/bin/media/ffprobe.exe")
endif()
set(ps_extra_bins)
if(PHONESHRINK_LIBHEIF_DIR AND EXISTS "${PHONESHRINK_LIBHEIF_DIR}/bin")
    list(APPEND ps_extra_bins "${PHONESHRINK_LIBHEIF_DIR}/bin")
endif()
if(PHONESHRINK_FFMPEG_DIR AND EXISTS "${PHONESHRINK_FFMPEG_DIR}/bin")
    list(APPEND ps_extra_bins "${PHONESHRINK_FFMPEG_DIR}/bin")
endif()

function(phoneshrink_deploy_test_runtime target)
    set(script "${CMAKE_CURRENT_SOURCE_DIR}/deploy-test-runtime.cmake")
    set(extra)
    if(ARGN)
        list(APPEND extra
            "-DGIF_PLUGIN=$<TARGET_FILE:Qt6::QGifPlugin>"
            "-DJPEG_PLUGIN=$<TARGET_FILE:Qt6::QJpegPlugin>"
            "-DOFFSCREEN_PLUGIN=$<TARGET_FILE:Qt6::QOffscreenIntegrationPlugin>")
    endif()
    set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS "${script}")
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND "${CMAKE_COMMAND}"
            "-DTEST_EXE=$<TARGET_FILE:${target}>"
            "-DOBJDUMP=${CMAKE_OBJDUMP}"
            "-DEXTRA_BINS=${ps_extra_bins}"
            "-DCOMPILER_BIN=${ps_test_compiler_bin}"
            "-DQT_BIN=$<TARGET_FILE_DIR:Qt6::Core>"
            ${extra} -P "${script}"
        COMMENT "Deploying ${target} runtime DLLs"
        VERBATIM)
endfunction()

function(phoneshrink_test_exe target src)
    cmake_parse_arguments(ARG "GUI" "" "LIBS;DEPS" ${ARGN})
    add_executable(${target} ${src})
    target_link_libraries(${target} PRIVATE ${ARG_LIBS})
    target_compile_options(${target} PRIVATE -Wall -Wextra)
    if(ARG_DEPS)
        add_dependencies(${target} ${ARG_DEPS})
    endif()
    if(ARG_GUI)
        phoneshrink_deploy_test_runtime(${target} GUI)
    else()
        phoneshrink_deploy_test_runtime(${target})
    endif()
endfunction()

function(phoneshrink_add_core_test name target mode)
    add_test(NAME "${name}" COMMAND "${CMAKE_COMMAND}"
        "-DCHECK=$<TARGET_FILE:${target}>" "-DMODE=${mode}"
        "-DOUTPUT_ROOT=${PROJECT_BINARY_DIR}/core"
        ${ARGN} -P "${CMAKE_CURRENT_SOURCE_DIR}/run-core-check.cmake")
    set_tests_properties("${name}" PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 180)
endfunction()

# Static C fake test helpers
foreach(helper IN ITEMS image_optimizer_double s06_fake_media r2_fake_adb)
    add_executable(${helper} ${helper}.c)
    set_target_properties(${helper} PROPERTIES AUTOMOC OFF)
    target_compile_options(${helper} PRIVATE -Wall -Wextra)
    target_link_options(${helper} PRIVATE -municode -static)
endforeach()
target_link_libraries(r2_fake_adb PRIVATE ws2_32)

# Appearance, catalog, library & thumbnails
phoneshrink_test_exe(appearance_checks appearance_checks.cpp GUI LIBS phoneshrink_appearance Qt6::Test)
phoneshrink_add_core_test(appearance_light appearance_checks appearance-light)
phoneshrink_add_core_test(appearance_system_palette appearance_checks appearance-system)

phoneshrink_test_exe(catalog_checks catalog_checks.cpp LIBS phoneshrink_catalog)
add_test(NAME catalog_checks COMMAND catalog_checks)
set_tests_properties(catalog_checks PROPERTIES TIMEOUT 60)

phoneshrink_test_exe(library_checks library_checks.cpp GUI LIBS phoneshrink_product)
add_test(NAME library_checks COMMAND library_checks)
set_tests_properties(library_checks PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 120)

phoneshrink_test_exe(thumbnail_checks thumbnail_checks.cpp GUI LIBS phoneshrink_product DEPS phoneshrink-thumb)
phoneshrink_add_core_test(thumbnail_checks thumbnail_checks thumbnails "-DFFMPEG=${ps_ffmpeg}")

phoneshrink_test_exe(mtp_thumbnail_checks mtp_thumbnail_checks.cpp GUI LIBS phoneshrink_browser)
foreach(case IN ITEMS 96_empty 96_image 97_empty 97_image scroll_refresh)
    add_test(NAME "r2_08_${case}" COMMAND mtp_thumbnail_checks "${case}")
    set_tests_properties("r2_08_${case}" PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 100)
endforeach()

# Image engine & photo routes
phoneshrink_test_exe(image_checks image_checks.cpp GUI
    LIBS phoneshrink_image phoneshrink_runtime Qt6::Gui JPEG::JPEG ZLIB1DLL::ZLIB1DLL
    DEPS image_optimizer_double)
phoneshrink_add_core_test(image_core image_checks image)
phoneshrink_add_core_test(s01_png_long_paths image_checks s01-png)

phoneshrink_test_exe(photo_routes_checks photo_routes_checks.cpp GUI
    LIBS phoneshrink_image phoneshrink_queue JPEG::JPEG PNG::PNG TIFF::TIFF
         ${PHONESHRINK_webp} ${PHONESHRINK_webpdemux} ${PHONESHRINK_webpmux}
         ${PHONESHRINK_lcms2} ZLIB1DLL::ZLIB1DLL)
phoneshrink_add_core_test(r610_photo_routes photo_routes_checks photo-routes)
phoneshrink_add_core_test(r622_photo_codecs photo_routes_checks r622-photo)
phoneshrink_add_core_test(r623_photo_advanced photo_routes_checks r623-photo)

# Video media engine
phoneshrink_test_exe(adapter_checks adapter_checks.cpp GUI LIBS phoneshrink_product)
add_test(NAME adapter_checks COMMAND adapter_checks)
set_tests_properties(adapter_checks PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 60)

phoneshrink_test_exe(media_checks media_checks.cpp LIBS phoneshrink_media Qt6::Gui)
phoneshrink_add_core_test(media_core media_checks video)

phoneshrink_test_exe(quick_phone_checks quick_phone_checks.cpp LIBS phoneshrink_media)
foreach(pair IN ITEMS "quick_phone_geometry:quick-phone" "r612_video_compatibility:r612-compatibility" "s04_video_matrix:s04-matrix")
    string(REPLACE ":" ";" kv "${pair}")
    list(GET kv 0 tname)
    list(GET kv 1 tmode)
    phoneshrink_add_core_test(${tname} quick_phone_checks ${tmode} "-DFFMPEG=${ps_ffmpeg}" "-DFFPROBE=${ps_ffprobe}")
endforeach()

phoneshrink_test_exe(s06_media_checks s06_media_checks.cpp LIBS phoneshrink_media DEPS s06_fake_media)
foreach(case IN ITEMS io cuda vfr audio_sar color_vui av1_cover validation_edges)
    phoneshrink_add_core_test("s06_${case}" s06_media_checks "s06-${case}" "-DFAKE_MEDIA=$<TARGET_FILE:s06_fake_media>")
endforeach()

phoneshrink_test_exe(s07_checks s07_checks.cpp GUI LIBS phoneshrink_catalog phoneshrink_desk DEPS phoneshrink-thumb s06_fake_media)
foreach(case IN ITEMS orientation audio_prefix thumb_lifecycle player_pipe cuda_env trial_desk preview_play)
    phoneshrink_add_core_test("s07_${case}" s07_checks "s07-${case}"
        "-DFFMPEG=${ps_ffmpeg}" "-DFFPROBE=${ps_ffprobe}" "-DTHUMB_HELPER=$<TARGET_FILE:phoneshrink-thumb>")
    set_tests_properties("s07_${case}" PROPERTIES TIMEOUT 45)
endforeach()
phoneshrink_add_core_test(s07_marker_trial s07_checks s07-marker_trial
    "-DFFMPEG=${ps_ffmpeg}" "-DFFPROBE=${ps_ffprobe}"
    "-DPYTHON=${ps_test_compiler_bin}/python.exe"
    "-DMARKER_FIXTURES=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/make-marker-fixtures.py")

phoneshrink_test_exe(p2_media_checks p2_media_checks.cpp LIBS phoneshrink_media phoneshrink_image phoneshrink_runtime Qt6::Gui)
phoneshrink_add_core_test(p2_media_regressions p2_media_checks p2-media)
phoneshrink_add_core_test(video_trial_aspect p2_media_checks video-trial-aspect)
phoneshrink_add_core_test(png_preview_colors p2_media_checks png-preview-colors)

# Queue, runtime & transfer
phoneshrink_test_exe(s01_checks s01_checks.cpp LIBS phoneshrink_catalog phoneshrink_media phoneshrink_image phoneshrink_runtime phoneshrink_queue)
foreach(case IN ITEMS runtime preview lock)
    phoneshrink_add_core_test("s01_${case}" s01_checks "s01-${case}")
endforeach()

phoneshrink_test_exe(queue_checks queue_checks.cpp GUI LIBS phoneshrink_queue DEPS s06_fake_media)
phoneshrink_add_core_test(queue_core queue_checks queue)

phoneshrink_test_exe(s02_checks s02_checks.cpp LIBS phoneshrink_queue ${PHONESHRINK_SQLITE})
foreach(case IN ITEMS state_machine sqlite_resilience desktop_paths atomic_publish)
    phoneshrink_add_core_test("s02_${case}" s02_checks "s02-${case}")
endforeach()

phoneshrink_test_exe(p1_transfer_checks p1_transfer_checks.cpp GUI LIBS phoneshrink_queue phoneshrink_mtp)
phoneshrink_add_core_test(s09_nonroot p1_transfer_checks s09-nonroot "-DMSYS_BASH=${ps_msys_bash}")
foreach(case IN ITEMS 01 02 03 04 05)
    phoneshrink_add_core_test("p1_transfer_${case}" p1_transfer_checks "p1-${case}" "-DFFMPEG=${ps_ffmpeg}")
endforeach()

phoneshrink_test_exe(p2_transfer_checks p2_transfer_checks.cpp LIBS phoneshrink_product phoneshrink_mtp phoneshrink_runtime)
phoneshrink_add_core_test(p2_transfer_regressions p2_transfer_checks p2-transfer "-DFFMPEG=${ps_ffmpeg}")

phoneshrink_test_exe(universal_write_checks universal_write_checks.cpp LIBS phoneshrink_queue phoneshrink_mtp_transaction)
add_test(NAME universal_write_checks COMMAND universal_write_checks
    "${PROJECT_BINARY_DIR}/core/universal-write-checks" "${ps_msys_bash}")
set_tests_properties(universal_write_checks PROPERTIES TIMEOUT 60)

phoneshrink_test_exe(r612_workflow_checks r612_workflow_checks.cpp GUI LIBS phoneshrink_queue phoneshrink_image Qt6::Test)
phoneshrink_add_core_test(r612_save_workflow_adb r612_workflow_checks r612-save-adb "-DFFMPEG=${ps_ffmpeg}" "-DFFPROBE=${ps_ffprobe}")
phoneshrink_add_core_test(s03_review_viewer r612_workflow_checks s03-review-viewer)
phoneshrink_add_core_test(s06_adb_transactions r612_workflow_checks s06-adb-transactions "-DMSYS_BASH=${ps_msys_bash}")

# ADB & MTP/WPD transport
phoneshrink_test_exe(s03_wpd_checks s03_wpd_checks.cpp GUI LIBS phoneshrink_product phoneshrink_mtp phoneshrink_mtp_transaction ole32)
target_compile_definitions(s03_wpd_checks PRIVATE NOMINMAX UNICODE _UNICODE)
foreach(case IN ITEMS binding batches session stores volume_export untimed_read connect_visible s06_wpd_transactions scan_pruning_bulk)
    add_test(NAME "s03_${case}" COMMAND s03_wpd_checks "${case}")
    set_tests_properties("s03_${case}" PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 30)
endforeach()
foreach(case IN ITEMS read_cancel media_parse cancel_apartment same_path_reconnect)
    add_test(NAME "s04_${case}" COMMAND s03_wpd_checks "${case}")
    set_tests_properties("s04_${case}" PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 30)
endforeach()
phoneshrink_add_core_test(s03_export_selection s03_wpd_checks s03-export-selection)

phoneshrink_test_exe(s05_adb_checks s05_adb_checks.cpp LIBS phoneshrink_catalog phoneshrink_runtime ws2_32)
add_test(NAME r622_adb_stream COMMAND s05_adb_checks r622_adb_stream)
set_tests_properties(r622_adb_stream PROPERTIES TIMEOUT 40)
foreach(case IN ITEMS peers pull_idle thumbnail filetime output_limit start_failure stderr_disconnect long_pull dotfile_scan)
    add_test(NAME "s05_${case}" COMMAND s05_adb_checks "${case}" "${ps_msys_bash}")
    set_tests_properties("s05_${case}" PROPERTIES TIMEOUT 30)
endforeach()
add_test(NAME s05_large_batch_scan COMMAND s05_adb_checks large_batch_scan "${ps_msys_bash}")
set_tests_properties(s05_large_batch_scan PROPERTIES TIMEOUT 60)

# Desktop product & UI tests
phoneshrink_test_exe(product_checks product_checks.cpp GUI LIBS phoneshrink_product)
phoneshrink_add_core_test(product_core product_checks product)
foreach(case IN ITEMS startup close-backup settings-adb)
    phoneshrink_add_core_test("s08_${case}" product_checks "s08-${case}")
endforeach()

phoneshrink_test_exe(p3_desktop_checks p3_desktop_checks.cpp GUI LIBS phoneshrink_product phoneshrink_image)
phoneshrink_add_core_test(mtp_inventory_diagnostics p3_desktop_checks mtp-inventory)
phoneshrink_add_core_test(image_export_planning p3_desktop_checks image-planning)

phoneshrink_test_exe(s09_ui_checks s09_ui_checks.cpp GUI LIBS phoneshrink_product)
foreach(case IN ITEMS adb-ui mtp-ui inventory-retry)
    phoneshrink_add_core_test("s09_${case}" s09_ui_checks "s09-${case}")
endforeach()

phoneshrink_test_exe(r2_usb_checks r2_usb_checks.cpp GUI LIBS phoneshrink_product phoneshrink_mtp_transaction DEPS r2_fake_adb)
phoneshrink_add_core_test(r2_usb_manual_start r2_usb_checks r2-usb "-DFAKE_ADB=$<TARGET_FILE:r2_fake_adb>")
phoneshrink_add_core_test(r2_usb_legacy_adb r2_usb_checks r2-legacy-adb "-DFAKE_ADB=$<TARGET_FILE:r2_fake_adb>")
phoneshrink_add_core_test(s05_disconnect_conflict r2_usb_checks s05-disconnect-conflict)
phoneshrink_add_core_test(r2_mtp_scan_cancel r2_usb_checks r2-scan)
phoneshrink_add_core_test(s08_adb_session r2_usb_checks s08-adb-session)

phoneshrink_test_exe(r621_regression_checks r621_regression_checks.cpp GUI LIBS phoneshrink_product phoneshrink_mtp_transaction DEPS r2_fake_adb)
phoneshrink_add_core_test(r621_connection_callback r621_regression_checks r621-connection "-DFAKE_ADB=$<TARGET_FILE:r2_fake_adb>")
phoneshrink_add_core_test(r621_capture_time_display r621_regression_checks r621-capture-time)

phoneshrink_test_exe(r622_regression_checks r622_regression_checks.cpp GUI LIBS phoneshrink_product phoneshrink_mtp_transaction)
phoneshrink_add_core_test(r622_mtp_write_journal r622_regression_checks r622-mtp)

phoneshrink_test_exe(mtp_ui_tests mtp_ui_tests.cpp GUI LIBS phoneshrink_product phoneshrink_mtp_transaction phoneshrink_image Qt6::Test
    DEPS phoneshrink-thumb image_checks photo_routes_checks)
phoneshrink_add_core_test(p2_p3_image_admission mtp_ui_tests image-admission "-DIMAGE_FIXTURES=$<TARGET_FILE:image_checks>")
phoneshrink_add_core_test(r68_photo_gallery mtp_ui_tests r68-photo-gallery "-DIMAGE_FIXTURES=$<TARGET_FILE:image_checks>")
phoneshrink_add_core_test(r610_photo_ui_mtp mtp_ui_tests r610-photo-ui "-DPHOTO_FIXTURES=$<TARGET_FILE:photo_routes_checks>")
phoneshrink_add_core_test(r612_photo_copy_mtp mtp_ui_tests r612-photo-ui "-DPHOTO_FIXTURES=$<TARGET_FILE:photo_routes_checks>")
foreach(mode IN ITEMS paired unpaired)
    phoneshrink_add_core_test("r612_video_mtp_${mode}" mtp_ui_tests "r612-video-mtp-${mode}" "-DFIXTURE_ROOT=${PHONESHRINK_DEV_RESOURCE_ROOT}")
endforeach()
phoneshrink_add_core_test(r613_video_track_review_mtp mtp_ui_tests r613-video-review "-DFIXTURE_ROOT=${PHONESHRINK_DEV_RESOURCE_ROOT}")
foreach(case IN ITEMS mtp-priority adb-images)
    phoneshrink_add_core_test("s08_${case}" mtp_ui_tests "s08-${case}")
endforeach()

phoneshrink_test_exe(s07_ui_checks s07_ui_checks.cpp GUI LIBS phoneshrink_product phoneshrink_mtp_transaction phoneshrink_image Qt6::Test DEPS s06_fake_media)
foreach(case IN ITEMS modal-exclusion ui-state-mtp desk-preview preset-editor)
    phoneshrink_add_core_test("s07_ui_${case}" s07_ui_checks "s07-ui-${case}"
        "-DFFMPEG=${ps_ffmpeg}" "-DFFPROBE=${ps_ffprobe}" "-DFAKE_MEDIA=$<TARGET_FILE:s06_fake_media>")
    set_tests_properties("s07_ui_${case}" PROPERTIES TIMEOUT 90)
endforeach()

phoneshrink_test_exe(image_product_checks image_product_checks.cpp GUI LIBS phoneshrink_product phoneshrink_image Qt6::Test DEPS image_checks)
phoneshrink_add_core_test(image_product_core image_product_checks image-product "-DIMAGE_FIXTURES=$<TARGET_FILE:image_checks>")

# Standalone visual QA screenshot capture utility (does not pollute PhoneShrink.exe)
phoneshrink_test_exe(visual_qa_capture visual_qa_capture.cpp GUI
    LIBS phoneshrink_product phoneshrink_desk phoneshrink_mtp_transaction phoneshrink_image Qt6::Test)
target_sources(visual_qa_capture PRIVATE "${PROJECT_SOURCE_DIR}/src/ui/appearance/app-icon/app.qrc")
set_target_properties(visual_qa_capture PROPERTIES AUTORCC ON)
