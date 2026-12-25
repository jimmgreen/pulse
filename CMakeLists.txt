cmake_minimum_required(VERSION 3.25)
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/version.txt" PULSE_VERSION LIMIT_COUNT 1)
project(Pulse VERSION ${PULSE_VERSION} LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Self-contained releases, including bundled static dependencies.
if(NOT DEFINED CMAKE_MSVC_RUNTIME_LIBRARY)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

if(NOT MSVC)
    message(FATAL_ERROR "Pulse requires MSVC (Windows SDK / D2D / NT API)")
endif()

option(PULSE_WIN81_CANDIDATE "Require a Windows 8.1-capable release toolset" OFF)
option(PULSE_RELEASE_SYMBOLS "Generate matching PDBs for signed release archives" OFF)
option(PULSE_WITH_IPO "Enable Release interprocedural optimization for pulse.exe" OFF)
if(PULSE_WIN81_CANDIDATE AND MSVC_VERSION GREATER_EQUAL 1950)
    message(FATAL_ERROR "Windows 8.1 candidate builds require VS 2022 v143, not VS 2026")
endif()

add_compile_options(/utf-8 /permissive- /W4 /EHsc)

# AddressSanitizer test builds, in a build directory of their own:
#   cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -DPULSE_ASAN=ON -B build-asan
# then run tests from a vcvars prompt (the ASan runtime DLL is on its PATH),
# or with scripts/run_asan_tests.ps1. Never for release builds.
option(PULSE_ASAN "Build with AddressSanitizer (test builds only)" OFF)
if(PULSE_ASAN)
    add_compile_options(/fsanitize=address /Zi)
    add_link_options(/INCREMENTAL:NO /DEBUG)
    # Rust and prebuilt libraries have no container annotations; without
    # these the linker rejects the mix (annotate_vector mismatch).
    add_compile_definitions(_DISABLE_VECTOR_ANNOTATION _DISABLE_STRING_ANNOTATION)
endif()

# MSVC code analysis (C6xxx/C26xxx warnings), also in a build directory of
# its own; scripts/summarize_msvc_warnings.py counts them from the build log.
# Third-party and SDK headers (angle-bracket includes) are not analyzed.
option(PULSE_ANALYZE "Build with MSVC /analyze (slow; reports only)" OFF)
if(PULSE_ANALYZE)
    add_compile_options(/analyze /analyze:external- /external:anglebrackets /external:W0)
endif()


# Expose optional SDK COM interfaces; runtime calls are capability-checked.
add_compile_definitions(UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0603 WINVER=0x0603 _WIN32_IE=0x0A00 NTDDI_VERSION=NTDDI_WIN10_NI)

option(PULSE_WITH_LUMATEXT "Use LumaText for Pulse-owned single-line text" ON)
set(LUMATEXT_SOURCE_DIR "" CACHE PATH
    "Optional LumaText source tree used for development builds")
set(PULSE_LUMATEXT_TARGET "")
set(PULSE_LUMATEXT_RUNTIME_TARGET "")
if(PULSE_WITH_LUMATEXT)
    # The committed prebuilt package keeps everyday builds from rebuilding the
    # LumaText source tree; an explicit CMAKE_PREFIX_PATH (release SDK) still wins.
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lumatext/bin/lumatext.dll")
        list(APPEND CMAKE_PREFIX_PATH "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lumatext")
    endif()
    if(LUMATEXT_SOURCE_DIR)
        if(NOT EXISTS "${LUMATEXT_SOURCE_DIR}/CMakeLists.txt")
            message(FATAL_ERROR "LUMATEXT_SOURCE_DIR does not contain CMakeLists.txt")
        endif()
        set(LUMATEXT_BUILD_STATIC OFF)
        set(LUMATEXT_BUILD_SAMPLES OFF)
        set(LUMATEXT_BUILD_TESTS OFF)
        set(LUMATEXT_BUILD_REFERENCE_TOOLS OFF)
        add_subdirectory("${LUMATEXT_SOURCE_DIR}"
            "${CMAKE_BINARY_DIR}/_deps/lumatext" EXCLUDE_FROM_ALL)
        if(MSVC)
            foreach(runtime_target lumatext_shared lumatext_harfbuzz freetype)
                if(TARGET ${runtime_target})
                    set_property(TARGET ${runtime_target} PROPERTY MSVC_RUNTIME_LIBRARY
                        "${CMAKE_MSVC_RUNTIME_LIBRARY}")
                endif()
            endforeach()
        endif()
    else()
        find_package(LumaText 0.1 CONFIG QUIET)
    endif()

    if(TARGET lumatext_shared)
        set(PULSE_LUMATEXT_TARGET LumaText::D2D)
        set(PULSE_LUMATEXT_RUNTIME_TARGET lumatext_shared)
        message(STATUS "Pulse text renderer: LumaText shared library")
    elseif(TARGET LumaText::Shared)
        set(PULSE_LUMATEXT_TARGET LumaText::Shared)
        set(PULSE_LUMATEXT_RUNTIME_TARGET LumaText::Shared)
        message(STATUS "Pulse text renderer: installed LumaText shared library")
    elseif(TARGET LumaText::D2D)
        set(PULSE_LUMATEXT_TARGET LumaText::D2D)
        message(STATUS "Pulse text renderer: LumaText package")
    else()
        message(STATUS "Pulse text renderer: DirectWrite (LumaText was not found)")
    endif()
endif()

function(pulse_enable_lumatext target)
    target_sources(${target} PRIVATE src/ui/lumatext_renderer.cpp)
    if(PULSE_LUMATEXT_TARGET)
        target_compile_definitions(${target} PRIVATE PULSE_HAS_LUMATEXT=1)
        target_link_libraries(${target} PRIVATE ${PULSE_LUMATEXT_TARGET} delayimp)
        target_link_options(${target} PRIVATE /DELAYLOAD:lumatext.dll)
        if(PULSE_LUMATEXT_RUNTIME_TARGET)
            add_custom_command(TARGET ${target} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    $<TARGET_FILE:${PULSE_LUMATEXT_RUNTIME_TARGET}>
                    $<TARGET_FILE_DIR:${target}>)
            if(LUMATEXT_SOURCE_DIR)
                add_custom_command(TARGET ${target} POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E make_directory
                        $<TARGET_FILE_DIR:${target}>/licenses/LumaText
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                        "${LUMATEXT_SOURCE_DIR}/LICENSE"
                        $<TARGET_FILE_DIR:${target}>/licenses/LumaText/LumaText.txt
                    COMMAND ${CMAKE_COMMAND} -E copy_directory
                        "${LUMATEXT_SOURCE_DIR}/LICENSES"
                        $<TARGET_FILE_DIR:${target}>/licenses/LumaText)
            elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lumatext/share/LumaText/licenses")
                add_custom_command(TARGET ${target} POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E make_directory
                        $<TARGET_FILE_DIR:${target}>/licenses/LumaText
                    COMMAND ${CMAKE_COMMAND} -E copy_directory
                        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lumatext/share/LumaText/licenses"
                        $<TARGET_FILE_DIR:${target}>/licenses/LumaText)
            endif()
        endif()
    endif()
endfunction()

set(PULSE_BUILD_ID_FILE "${CMAKE_BINARY_DIR}/pulse_build_id.txt")
if(DEFINED PULSE_BUILD_ID AND NOT PULSE_BUILD_ID STREQUAL "")
    file(WRITE "${PULSE_BUILD_ID_FILE}" "${PULSE_BUILD_ID}\n")
elseif(EXISTS "${PULSE_BUILD_ID_FILE}")
    file(STRINGS "${PULSE_BUILD_ID_FILE}" PULSE_BUILD_ID LIMIT_COUNT 1)
else()
    string(TIMESTAMP PULSE_BUILD_TIME "%Y%m%dT%H%M%SZ" UTC)
    string(RANDOM LENGTH 8 ALPHABET 0123456789ABCDEF PULSE_BUILD_RANDOM)
    set(PULSE_BUILD_ID "${PULSE_BUILD_TIME}-${PULSE_BUILD_RANDOM}")
    file(WRITE "${PULSE_BUILD_ID_FILE}" "${PULSE_BUILD_ID}\n")
endif()

file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/generated")
configure_file(cmake/pulse_version.h.in generated/pulse_version.h @ONLY)

set(PULSE_DEFAULT_UPDATE_MANIFEST "https://github.com/jimmgreen/pulse/releases/latest/download/update-manifest.json")
if(PULSE_WIN81_CANDIDATE)
    set(PULSE_DEFAULT_UPDATE_MANIFEST "https://github.com/jimmgreen/pulse/releases/latest/download/update-manifest-win81.json")
endif()
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/cmake/update-public-key.txt" PULSE_DEFAULT_UPDATE_PUBLIC_KEY LIMIT_COUNT 1)
set(PULSE_UPDATE_MANIFEST_URL "${PULSE_DEFAULT_UPDATE_MANIFEST}" CACHE STRING
    "HTTPS URL for the signed update manifest (empty disables update checks)")
set(PULSE_UPDATE_PUBLIC_KEY_HEX "${PULSE_DEFAULT_UPDATE_PUBLIC_KEY}" CACHE STRING
    "ECDSA P-256 public key as an uncompressed SEC1 hex point")
set(PULSE_UPDATE_ENABLED_VALUE 0)
if(NOT PULSE_UPDATE_MANIFEST_URL STREQUAL "" OR
   NOT PULSE_UPDATE_PUBLIC_KEY_HEX STREQUAL "")
    if(NOT PULSE_UPDATE_MANIFEST_URL MATCHES "^https://[^\"]+$")
        message(FATAL_ERROR "PULSE_UPDATE_MANIFEST_URL must be an HTTPS URL")
    endif()
    string(LENGTH "${PULSE_UPDATE_PUBLIC_KEY_HEX}" PULSE_UPDATE_PUBLIC_KEY_LENGTH)
    if(NOT PULSE_UPDATE_PUBLIC_KEY_LENGTH EQUAL 130 OR
       NOT PULSE_UPDATE_PUBLIC_KEY_HEX MATCHES "^04[0-9A-Fa-f]+$")
        message(FATAL_ERROR
            "PULSE_UPDATE_PUBLIC_KEY_HEX must be a 65-byte uncompressed P-256 point")
    endif()
    set(PULSE_UPDATE_ENABLED_VALUE 1)
endif()
configure_file(cmake/pulse_update_config.h.in generated/pulse_update_config.h @ONLY)

# Content enhancement pack: release channel of its assets, and the pdfium.dll
# Pulse.Document.exe accepts from the install directory when it runs from the
# pack (it no longer sits beside it there).
set(PULSE_CONTENT_PACK_CHANNEL windows)
if(PULSE_WIN81_CANDIDATE)
    set(PULSE_CONTENT_PACK_CHANNEL win81)
endif()
set(PULSE_PDFIUM_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/pdfium" CACHE PATH
    "PDFium distribution matching the target architecture")
file(SHA256 "${PULSE_PDFIUM_ROOT}/bin/pdfium.dll" PULSE_PDFIUM_SHA256)
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/generated/pdfium_pin.h" CONTENT
    "// Generated at configure time from third_party/pdfium/bin/pdfium.dll.\n#pragma once\n#define PULSE_PDFIUM_SHA256 L\"@PULSE_PDFIUM_SHA256@\"\n" @ONLY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${PULSE_PDFIUM_ROOT}/bin/pdfium.dll")

function(pulse_add_version_resource target description internal_name original_filename)
    set(PULSE_FILE_DESCRIPTION "${description}")
    set(PULSE_INTERNAL_NAME "${internal_name}")
    set(PULSE_ORIGINAL_FILENAME "${original_filename}")
    configure_file(cmake/version.rc.in "generated/${target}_version.rc" @ONLY)
    target_sources(${target} PRIVATE "${CMAKE_BINARY_DIR}/generated/${target}_version.rc")
endfunction()

add_library(pulse_runtime_log STATIC src/common/runtime_log.cpp)
target_include_directories(pulse_runtime_log PUBLIC "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(pulse_runtime_log PUBLIC psapi)

add_library(pulse_crash_reporter STATIC
    src/common/crash_reporter.cpp
    src/common/diagnostics_exporter.cpp
    src/common/diagnostics_report.cpp
    src/common/diagnostics_archive.cpp
    src/common/diagnostics_package.cpp)
target_include_directories(pulse_crash_reporter PUBLIC "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(pulse_crash_reporter PUBLIC dbghelp shell32 bcrypt version advapi32 pulse_localization pulse_runtime_log)

add_library(pulse_virtual_disk STATIC src/common/virtual_disk_eject.cpp)
target_compile_features(pulse_virtual_disk PRIVATE cxx_std_20)
target_compile_options(pulse_virtual_disk PRIVATE /W4 /permissive- /utf-8)
target_compile_definitions(pulse_virtual_disk PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
target_link_libraries(pulse_virtual_disk PUBLIC virtdisk advapi32 setupapi cfgmgr32)

add_library(pulse_text STATIC src/common/text_decode.cpp)

add_library(pulse_localization STATIC src/common/localization.cpp src/common/zh_hant.cpp
    src/common/service_text.cpp)
target_link_libraries(pulse_localization PUBLIC user32)

add_executable(pulse_localization_test
    src/bench/localization_test.cpp
    src/bench/localization_test.rc)
set_property(SOURCE src/bench/localization_test.rc APPEND PROPERTY OBJECT_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/common/strings.rcinc"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/common/strings_zh_tw.rcinc")
target_link_libraries(pulse_localization_test PRIVATE pulse_localization)

add_executable(pulse_crash_test src/bench/crash_reporter_test.cpp)
target_link_libraries(pulse_crash_test PRIVATE pulse_crash_reporter)

add_executable(pulse_diagnostics_recovery_test src/bench/diagnostics_recovery_test.cpp)
target_link_libraries(pulse_diagnostics_recovery_test PRIVATE pulse_crash_reporter)

# ---- Stage 0 benchmarks (console) ----
add_executable(pulse_bench_enum src/bench/measure_enum.cpp)
add_executable(pulse_bench_shell src/bench/measure_shell.cpp)
target_link_libraries(pulse_bench_shell PRIVATE ole32 shell32 uuid comctl32)
add_executable(pulse_bench_mft src/bench/measure_mft.cpp)
target_link_libraries(pulse_bench_mft PRIVATE shell32)

add_executable(pulse_index_test
    src/bench/index_test_main.cpp
    src/index/index_config.cpp
    src/index/index_query.cpp
    src/index/search_kinds.cpp
    src/index/index_shard.cpp
    src/index/network_index.cpp
    src/index/change_tracking.cpp)
target_link_libraries(pulse_index_test PRIVATE shell32 mpr advapi32)

add_executable(pulse_index_shard_publish_test
    src/bench/index_shard_publish_test.cpp src/index/index_shard.cpp)

add_executable(pulse_index_migration_test
    src/bench/index_migration_test.cpp
    src/index/index_migration.cpp src/index/index_config.cpp)
target_link_libraries(pulse_index_migration_test PRIVATE shell32 advapi32)
add_executable(pulse_archive_plugin_migration_test
    src/bench/archive_plugin_migration_test.cpp src/app/archive_plugin_migration.cpp)
target_link_libraries(pulse_archive_plugin_migration_test PRIVATE user32)
add_executable(pulse_index_security_test src/bench/index_security_test.cpp src/index/index_migration.cpp src/index/index_config.cpp)
target_link_libraries(pulse_index_security_test PRIVATE advapi32)
# Search master switch: config, toolbar visibility and safe index cleanup.
add_executable(pulse_search_switch_test src/bench/search_switch_test.cpp src/index/index_migration.cpp
    src/index/index_config.cpp src/index/index_purge.cpp)
target_link_libraries(pulse_search_switch_test PRIVATE advapi32)
add_executable(pulse_ffmpeg_process_audit_test src/bench/ffmpeg_process_audit_test.cpp)
target_link_libraries(pulse_ffmpeg_process_audit_test PRIVATE shell32)

add_executable(pulse_index_engine_test
    src/bench/index_engine_test.cpp
    src/index/index_engine.cpp
    src/index/change_tracking.cpp
    src/index/index_visibility.cpp
    src/index/index_config.cpp
    src/index/index_query.cpp
    src/index/search_kinds.cpp
    src/index/index_mft.cpp
    src/index/index_paths.cpp
    src/index/index_delta.cpp
    src/index/index_shard.cpp
    src/fs/fs_enum.cpp)
target_link_libraries(pulse_index_engine_test PRIVATE advapi32 shlwapi ole32 shell32 netapi32 mpr pulse_localization)

# End-to-end index latency probe. It talks to the installed/running service so
# timings include the production pipe, query engine, paging, and serialization.
add_executable(pulse_index_perf src/bench/index_perf_main.cpp)

add_executable(pulse_index_host_stress src/bench/index_host_stress.cpp)

add_executable(pulse_content_search_test
    src/bench/content_search_test.cpp
    src/index/content_search.cpp
    src/index/content_search_client.cpp)
target_link_libraries(pulse_content_search_test PRIVATE pulse_text bcrypt ole32)
add_dependencies(pulse_content_search_test pulse_index pulse_content)

add_executable(pulse_duplicate_scan_test
    src/bench/duplicate_scan_test.cpp
    src/ops/duplicate_cleanup_guard.cpp
    src/app/duplicate_scan.cpp src/app/ai_dup_scan.cpp)
target_link_libraries(pulse_duplicate_scan_test PRIVATE ole32 shell32)

add_executable(pulse_drag_drop_test src/bench/drag_drop_test_main.cpp src/ui/bandizip_fast_drop.cpp src/ui/seven_zip_target_drop.cpp)
target_link_libraries(pulse_drag_drop_test PRIVATE ole32 shell32 uuid user32)
add_executable(pulse_virtual_file_drop_test
    src/bench/virtual_file_drop_test.cpp
    src/ops/virtual_file_drop.cpp
    src/ui/drag_drop.cpp
    src/ui/bandizip_fast_drop.cpp
    src/ui/seven_zip_target_drop.cpp)
target_link_libraries(pulse_virtual_file_drop_test PRIVATE ole32 shell32 uuid user32)
add_executable(pulse_picker_places_policy_test src/bench/picker_places_policy_test.cpp src/ui/drag_drop.cpp src/ui/bandizip_fast_drop.cpp src/ui/seven_zip_target_drop.cpp src/ui/folder_picker_model.cpp)
target_link_libraries(pulse_picker_places_policy_test PRIVATE pulse_localization ole32 shell32 uuid user32)

add_executable(pulse_drop_staging_test src/bench/drop_staging_test.cpp src/app/drop_staging.cpp)
add_executable(pulse_drop_staging_failure_test src/bench/drop_staging_failure_test.cpp)
add_executable(pulse_dialog_dpi_placement_test src/bench/dialog_dpi_placement_test.cpp)

add_executable(pulse_saved_search_test
    src/bench/saved_search_test.cpp
    src/app/saved_search.cpp)
target_link_libraries(pulse_saved_search_test PRIVATE shell32 ole32)

# Settings > 备份与迁移: bundle contents, staged import, backup and restore.
add_executable(pulse_settings_transfer_test
    src/bench/settings_transfer_test.cpp
    src/app/settings_transfer.cpp)

add_executable(pulse_search_query_test
    src/bench/search_query_test.cpp
    src/app/search_query.cpp
    src/app/search_query_rewrite.cpp
    src/index/index_query.cpp
    src/index/search_kinds.cpp)

add_executable(pulse_global_search_query_test
    src/bench/global_search_query_test.cpp
    src/app/global_search_query.cpp
    src/app/search_query.cpp
    src/app/search_query_rewrite.cpp
    src/index/index_query.cpp
    src/index/search_kinds.cpp)

add_executable(pulse_update_test
    src/bench/update_checker_test.cpp
    src/app/update_checker.cpp
    src/app/update_transport.cpp)
target_include_directories(pulse_update_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(pulse_update_test PRIVATE bcrypt crypt32 winhttp user32)

add_executable(pulse_update_installer_test
    src/bench/update_installer_test.cpp
    src/app/update_installer.cpp
    src/app/update_transport.cpp)
target_include_directories(pulse_update_installer_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(pulse_update_installer_test PRIVATE bcrypt shell32 user32 winhttp)

add_executable(pulse_pack_installer_test
    src/bench/pack_installer_test.cpp
    src/app/pack_installer.cpp
    src/app/update_installer.cpp
    src/app/update_transport.cpp)
target_include_directories(pulse_pack_installer_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(pulse_pack_installer_test PRIVATE pulse_runtime_log bcrypt cabinet shell32 user32 winhttp)

add_executable(pulse_update_session_test src/bench/update_session_test.cpp src/app/startup_location.cpp)

# ---- Stage 0 visual/perf sample: D2D virtual list (GUI) ----
add_executable(pulse_d2d_list WIN32 src/bench/d2d_list.cpp)
target_link_libraries(pulse_d2d_list PRIVATE d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore)

# Fluent component visual contract: dark/light/high-contrast regression PNGs.
add_executable(pulse_tag_manager_reentry_test EXCLUDE_FROM_ALL
    src/bench/tag_manager_reentry_test.cpp src/ui/tag_manager_panel.cpp
    src/ui/fluent_components.cpp src/ui/tab_shape.cpp src/ui/typography.cpp
    src/ui/ui_compositor.cpp src/ui/window_helpers.cpp)
target_link_libraries(pulse_tag_manager_reentry_test PRIVATE
    d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 windowscodecs comctl32
    pulse_localization)
pulse_enable_lumatext(pulse_tag_manager_reentry_test)
target_compile_options(pulse_tag_manager_reentry_test PRIVATE /WX)

add_executable(pulse_fluent_gallery WIN32
    src/bench/fluent_components_gallery.cpp
    src/ui/fluent_components.cpp
    src/ui/tab_shape.cpp
    src/ui/typography.cpp
    src/ui/ui_compositor.cpp
    src/ui/window_helpers.cpp)
target_link_libraries(pulse_fluent_gallery PRIVATE
    d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 windowscodecs comctl32
    pulse_localization)
pulse_enable_lumatext(pulse_fluent_gallery)

# Pulse's own dialogs: offscreen PNGs in light / dark / high contrast at 100%
# and 150%, plus --live real windows. The open dialog hosts the main window's
# renderer, so it runs inside pulse.exe (pulse.exe --picker-live file|folder|image).
add_executable(pulse_dialog_gallery WIN32
    src/bench/dialog_gallery.cpp
    src/app/extensions/transfer_confirmation.cpp
    src/bench/dialog_gallery.rc
    src/app/ai_question_specs.cpp
    src/ui/confirm_dialog.cpp
    src/ui/toolbar_picker.cpp
    src/ui/confirm_dialog_view.cpp
    src/ui/dialog_lifecycle.cpp
    src/ui/edit_host.cpp
    src/ui/fluent_components.cpp
    src/ui/tab_shape.cpp
    src/ui/typography.cpp
    src/ui/ui_compositor.cpp
    src/ui/window_helpers.cpp)
target_link_libraries(pulse_dialog_gallery PRIVATE
    d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 windowscodecs comctl32 uxtheme shell32
    pulse_localization)
# Pulse's manifest: layered child EDITs need the Windows 8+ compatibility id.
set_property(SOURCE src/bench/dialog_gallery.rc APPEND PROPERTY OBJECT_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/common/strings.rcinc"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/common/strings_zh_tw.rcinc"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/app/pulse.manifest")
target_link_options(pulse_dialog_gallery PRIVATE /MANIFEST:NO)
pulse_enable_lumatext(pulse_dialog_gallery)

target_link_libraries(pulse_dialog_gallery PRIVATE shlwapi uuid)

# Native confirmation first-frame and idle-paint regression, isolated desktop.
add_executable(pulse_confirm_first_frame_test
    src/bench/confirm_first_frame_test.cpp
    src/bench/dialog_gallery.rc
    src/ui/dialog_lifecycle.cpp
    src/ui/confirm_dialog.cpp
    src/ui/confirm_dialog_view.cpp
    src/ui/fluent_components.cpp
    src/ui/tab_shape.cpp
    src/ui/typography.cpp
    src/ui/ui_compositor.cpp
    src/bench/confirm_caption_backdrop.cpp)
target_compile_options(pulse_confirm_first_frame_test PRIVATE /W4 /permissive- /utf-8)
target_link_options(pulse_confirm_first_frame_test PRIVATE /MANIFEST:NO)
target_link_libraries(pulse_confirm_first_frame_test PRIVATE
    d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 windowscodecs comctl32
    uxtheme shell32 shlwapi uuid pulse_localization)
pulse_enable_lumatext(pulse_confirm_first_frame_test)

add_executable(pulse_extension_transfer_confirmation_test
    src/bench/extension_transfer_confirmation_test.cpp
    src/bench/localization_test.rc
    src/app/extensions/transfer_confirmation.cpp)
target_compile_options(pulse_extension_transfer_confirmation_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(pulse_extension_transfer_confirmation_test PRIVATE pulse_localization)
# The open dialog's own chrome (title strip and footer): layout and hit tests.
add_executable(pulse_file_picker_view_test src/bench/file_picker_view_test.cpp
    src/bench/dialog_gallery.rc
    src/ui/dialog_lifecycle.cpp
    src/ui/edit_host.cpp
    src/ui/fluent_components.cpp
    src/ui/folder_picker_view.cpp
    src/ui/tab_shape.cpp
    src/ui/typography.cpp
    src/ui/ui_compositor.cpp
    src/ui/window_helpers.cpp)
target_link_libraries(pulse_file_picker_view_test PRIVATE d3d11 d2d1 dwrite dxgi dcomp
    dwmapi shcore ole32 windowscodecs comctl32 uxtheme shell32 shlwapi uuid pulse_localization)
target_include_directories(pulse_file_picker_view_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/extensions/desktop")
set_property(SOURCE
    src/ui/window_helpers.cpp
    src/ui/folder_picker_view.cpp
    src/ui/folder_picker_dialog.cpp
    src/ui/picker_window_glass.cpp
    src/ui/ui_sidebar.cpp
    src/ui/ui_pane_list.cpp
    src/ui/ui_address_search.cpp
    src/bench/file_picker_view_test.cpp
    APPEND PROPERTY INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/extensions/desktop")
target_link_options(pulse_file_picker_view_test PRIVATE /MANIFEST:NO)
pulse_enable_lumatext(pulse_file_picker_view_test)
# Picker archive selection reuses the isolated 7-Zip worker protocol, never the decoder in process.
add_library(pulse_picker_archive_client STATIC EXCLUDE_FROM_ALL
    extensions/7zip/worker_client.cpp extensions/7zip/worker_ipc.cpp)
target_link_libraries(pulse_picker_archive_client PUBLIC shell32 ole32 advapi32 bcrypt)
add_library(pulse_picker_archive_session STATIC EXCLUDE_FROM_ALL src/ui/picker_archive_session.cpp)
target_link_libraries(pulse_picker_archive_session PUBLIC pulse_picker_archive_client)

add_executable(pulse_file_picker_model_test src/bench/file_picker_model_test.cpp
    src/bench/localization_test.rc src/ui/folder_picker_model.cpp src/ui/folder_picker_loader.cpp src/ui/picker_format_segments.cpp
    src/ui/picker_sidebar_model.cpp)
target_link_libraries(pulse_file_picker_model_test PRIVATE shell32 ole32 uuid pulse_localization pulse_runtime_log)
# The loader enumerates with the main window's fs::EnumerateDirectory.
target_link_libraries(pulse_file_picker_model_test PRIVATE pulse_fs_watch)

add_executable(pulse_dialogs_test
    src/bench/dialogs_test.cpp
    src/bench/localization_test.rc
    src/ui/confirm_dialog_view.cpp
    src/ui/fluent_components.cpp
    src/ui/folder_picker_loader.cpp
    src/ui/folder_picker_model.cpp
    src/ui/tab_shape.cpp
    src/ui/typography.cpp
    src/ui/ui_compositor.cpp
    src/ui/window_helpers.cpp
    src/ui/dialog_lifecycle.cpp)
target_link_libraries(pulse_dialogs_test PRIVATE
    d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 windowscodecs comctl32 uxtheme
    pulse_localization)
pulse_enable_lumatext(pulse_dialogs_test)
target_link_libraries(pulse_dialogs_test PRIVATE uuid pulse_fs_watch pulse_runtime_log)

# Conflict dialog: hovering a cut-off path shows it whole (#55).
add_executable(pulse_conflict_dialog_test
    src/ui/fluent_menu.cpp src/ui/native_menu_surface.cpp src/ui/edit_host.cpp src/ui/window_material.cpp
    src/bench/conflict_dialog_test.cpp
    src/bench/localization_test.rc
    src/ui/file_operation_dialog.cpp
    src/ui/confirm_dialog_view.cpp
    src/ui/dialog_lifecycle.cpp
    src/ui/fluent_components.cpp
    src/ui/tab_shape.cpp
    src/ui/typography.cpp
    src/ui/ui_compositor.cpp
    src/ui/window_helpers.cpp
)
target_link_libraries(pulse_conflict_dialog_test PRIVATE
    d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 windowscodecs comctl32 uxtheme gdiplus
    pulse_localization)
pulse_enable_lumatext(pulse_conflict_dialog_test)
get_target_property(PULSE_PERMISSION_UI_SOURCES pulse_conflict_dialog_test SOURCES)
list(REMOVE_ITEM PULSE_PERMISSION_UI_SOURCES src/bench/conflict_dialog_test.cpp)
add_executable(pulse_file_operation_authorization_dialog_test
    src/bench/file_operation_authorization_dialog_test.cpp ${PULSE_PERMISSION_UI_SOURCES})
target_link_libraries(pulse_file_operation_authorization_dialog_test PRIVATE
    d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 windowscodecs comctl32 uxtheme gdiplus pulse_localization)
pulse_enable_lumatext(pulse_file_operation_authorization_dialog_test)
# Progress card states rendered to PNG + immediate successful completion close.
add_executable(pulse_ops_dialog_shots
    src/bench/ops_dialog_shots.cpp ${PULSE_PERMISSION_UI_SOURCES} src/ui/window_material.cpp)
target_link_libraries(pulse_ops_dialog_shots PRIVATE
    d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 windowscodecs comctl32 uxtheme gdiplus pulse_localization)
pulse_enable_lumatext(pulse_ops_dialog_shots)
add_executable(pulse_delete_dialog_test
    src/bench/delete_dialog_test.cpp ${PULSE_PERMISSION_UI_SOURCES})
target_link_libraries(pulse_delete_dialog_test PRIVATE
    d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 windowscodecs comctl32 uxtheme gdiplus pulse_localization)
pulse_enable_lumatext(pulse_delete_dialog_test)
add_executable(pulse_locked_dialog_test
    src/bench/locked_dialog_test.cpp ${PULSE_PERMISSION_UI_SOURCES})
target_link_libraries(pulse_locked_dialog_test PRIVATE
    d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 windowscodecs comctl32 uxtheme gdiplus pulse_localization)
pulse_enable_lumatext(pulse_locked_dialog_test)

add_executable(pulse_file_picker_operations_test
    src/bench/file_picker_operations_test.cpp
    src/ui/folder_picker_operations.cpp src/app/new_item_name.cpp ${PULSE_PERMISSION_UI_SOURCES}
    src/ops/ops_manager.cpp src/ops/external_tasks.cpp src/ops/duplicate_cleanup_guard.cpp
    src/ops/file_lock_owner.cpp src/ipc/shell_client.cpp)
target_link_libraries(pulse_file_picker_operations_test PRIVATE
    d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 windowscodecs comctl32 uxtheme
    gdiplus shell32 uuid bcrypt pulse_localization)
pulse_enable_lumatext(pulse_file_picker_operations_test)

# Real batch-rename host on an isolated, never activated desktop.
add_executable(pulse_batch_rename_present_test
    src/bench/batch_rename_present_test.cpp src/bench/child_edit_test.rc src/bench/localization_test.rc
    src/ui/batch_rename_dialog.cpp src/app/batch_rename.cpp src/app/batch_rename_plan.cpp
    src/app/batch_rename_presets.cpp src/app/batch_rename_ai.cpp src/app/batch_rename_content.cpp src/common/json_value.cpp
    src/ui/ai_panel_icons.cpp src/fs/fs_enum.cpp src/ui/dialog_lifecycle.cpp src/ui/fluent_components.cpp src/ui/tab_shape.cpp
    src/ui/typography.cpp src/ui/ui_compositor.cpp src/ui/window_helpers.cpp src/ui/edit_host.cpp)
target_compile_definitions(pulse_batch_rename_present_test PRIVATE PULSE_TEST_BATCH_RENAME_PRESENT=1)
target_link_options(pulse_batch_rename_present_test PRIVATE /MANIFEST:NO)
target_link_libraries(pulse_batch_rename_present_test PRIVATE
    d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 windowscodecs comctl32 uxtheme gdiplus
    shell32 shlwapi netapi32 uuid propsys pulse_localization)
pulse_enable_lumatext(pulse_batch_rename_present_test)

get_target_property(PULSE_PERMISSION_UI_SOURCES pulse_conflict_dialog_test SOURCES)
list(REMOVE_ITEM PULSE_PERMISSION_UI_SOURCES src/bench/conflict_dialog_test.cpp)
target_link_libraries(pulse_file_operation_authorization_dialog_test PRIVATE
    d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 windowscodecs comctl32 uxtheme gdiplus pulse_localization)
pulse_enable_lumatext(pulse_file_operation_authorization_dialog_test)

# ---- Focused visual regression: offscreen commands and theme tokens ----
add_executable(pulse_command_icon_test src/bench/command_icon_test.cpp)
target_link_libraries(pulse_command_icon_test PRIVATE d2d1 dwrite dwmapi ole32 windowscodecs user32)

# Sources (from the given list) whose includes reach app_state.h. Headers that
# include it are found transitively, so new wrappers are picked up on configure.
function(pulse_collect_app_state_sources out_var)
    file(GLOB _hdrs "${CMAKE_CURRENT_SOURCE_DIR}/src/app/*.h" "${CMAKE_CURRENT_SOURCE_DIR}/src/ui/*.h")
    set(_seeds "app_state")
    set(_grew TRUE)
    while(_grew)
        set(_grew FALSE)
        string(JOIN "|" _alt ${_seeds})
        foreach(_h IN LISTS _hdrs)
            get_filename_component(_name "${_h}" NAME_WE)
            if(NOT _name IN_LIST _seeds)
                file(STRINGS "${_h}" _hit REGEX "#[ \t]*include[ \t]*\"([^\"]*/)?(${_alt})\\.h\"")
                if(_hit)
                    list(APPEND _seeds "${_name}")
                    set(_grew TRUE)
                endif()
            endif()
        endforeach()
    endwhile()
    string(JOIN "|" _alt ${_seeds})
    set(_out)
    foreach(_src IN LISTS ARGN)
        if(_src MATCHES "\\.cpp$")
            if(IS_ABSOLUTE "${_src}")
                set(_path "${_src}")
            else()
                set(_path "${CMAKE_CURRENT_SOURCE_DIR}/${_src}")
            endif()
            file(STRINGS "${_path}" _hit REGEX "#[ \t]*include[ \t]*\"([^\"]*/)?(${_alt})\\.h\"")
            if(_hit)
                list(APPEND _out "${_src}")
            endif()
        endif()
    endforeach()
    set(${out_var} "${_out}" PARENT_SCOPE)
endfunction()

# ---- Pulse.exe: main UI process ----
# Rust components (native/): optional. Without cargo every caller keeps its
# C++ path; with it, cargo builds the static libraries in this build tree and
# the targets that link them get PULSE_HAS_RUST_<NAME>=1.
option(PULSE_RUST "Build the Rust components in native/ (needs cargo)" ON)
if(PULSE_RUST AND MSVC AND CMAKE_SIZEOF_VOID_P EQUAL 8)
    find_program(PULSE_CARGO cargo HINTS "$ENV{CARGO_HOME}/bin" "$ENV{USERPROFILE}/.cargo/bin")
    if(PULSE_CARGO)
        # One workspace (native/Cargo.toml) and one static library for all
        # crates (pulse_native): two Rust static libraries in one link would
        # each carry the Rust standard library. cargo reads
        # native/.cargo/config.toml (static CRT, like pulse.exe) from the
        # working directory, so it runs there.
        set(_pulse_native_dir "${CMAKE_CURRENT_SOURCE_DIR}/native")
        set(_pulse_rust_target "${CMAKE_CURRENT_BINARY_DIR}/rust-target")
        set(_pulse_native_lib "${_pulse_rust_target}/release/pulse_native.lib")
        file(GLOB _pulse_rust_srcs CONFIGURE_DEPENDS "${_pulse_native_dir}/*/src/*.rs" "${_pulse_native_dir}/*/Cargo.toml")
        add_custom_command(OUTPUT "${_pulse_native_lib}"
            COMMAND "${PULSE_CARGO}" build --release --locked -p pulse_native --target-dir "${_pulse_rust_target}"
            WORKING_DIRECTORY "${_pulse_native_dir}"
            DEPENDS ${_pulse_rust_srcs} "${_pulse_native_dir}/Cargo.toml" "${_pulse_native_dir}/Cargo.lock"
                    "${_pulse_native_dir}/.cargo/config.toml"
            COMMENT "cargo build native/"
            VERBATIM)
        add_custom_target(pulse_native_cargo DEPENDS "${_pulse_native_lib}")
        add_library(pulse_native STATIC IMPORTED GLOBAL)
        # Link line from `cargo rustc -- --print native-static-libs`.
        set_target_properties(pulse_native PROPERTIES
            IMPORTED_LOCATION "${_pulse_native_lib}"
            INTERFACE_LINK_LIBRARIES "kernel32;ntdll;userenv;ws2_32;dbghelp;synchronization")
        # Per crate: its header and PULSE_HAS_RUST_<NAME>=1. A target that links
        # one also needs add_dependencies(<target> pulse_native_cargo).
        foreach(_crate hash archive)
            string(TOUPPER "${_crate}" _crate_upper)
            add_library(pulse_${_crate} INTERFACE IMPORTED GLOBAL)
            set_target_properties(pulse_${_crate} PROPERTIES
                INTERFACE_INCLUDE_DIRECTORIES "${_pulse_native_dir}/pulse_${_crate}/include"
                INTERFACE_COMPILE_DEFINITIONS "PULSE_HAS_RUST_${_crate_upper}=1"
                INTERFACE_LINK_LIBRARIES pulse_native)
        endforeach()
        message(STATUS "Rust components: ${PULSE_CARGO}")
    else()
        message(STATUS "Rust components: cargo not found; C++ fallbacks")
    endif()
endif()

file(GLOB_RECURSE PULSE_APP_SOURCES CONFIGURE_DEPENDS
    src/app/*.cpp src/ui/*.cpp src/fs/*.cpp src/ops/*.cpp src/ipc/*.cpp src/index/*.cpp)
list(FILTER PULSE_APP_SOURCES EXCLUDE REGEX "/index/search_pack/")
list(FILTER PULSE_APP_SOURCES EXCLUDE REGEX "index_host\\.cpp$")
list(FILTER PULSE_APP_SOURCES EXCLUDE REGEX "network_agent_main\\.cpp$")
list(FILTER PULSE_APP_SOURCES EXCLUDE REGEX "content_host_main\\.cpp$")
list(FILTER PULSE_APP_SOURCES EXCLUDE REGEX "content_(agent|index|search|task_search|hit_aliases|instant_session)\\.cpp$")
list(FILTER PULSE_APP_SOURCES EXCLUDE REGEX "filename_timing\\.cpp$")
list(FILTER PULSE_APP_SOURCES EXCLUDE REGEX "text_task_reader\\.cpp$")
list(FILTER PULSE_APP_SOURCES EXCLUDE REGEX "content_timing\\.cpp$")

list(FILTER PULSE_APP_SOURCES EXCLUDE REGEX "lumatext_renderer\\.cpp$")
list(FILTER PULSE_APP_SOURCES EXCLUDE REGEX "(document_(host_main|reader|filter)|office_ooxml|pdfium_text)\\.cpp$")

# The local-volume engine runs in Pulse.Index.exe. Production keeps only the
# lightweight query parser and per-user network index inside pulse.exe.
option(PULSE_WITH_SELFTEST "Embed the legacy --selftest suite in Pulse.exe" OFF)
if(NOT PULSE_WITH_SELFTEST)
    list(FILTER PULSE_APP_SOURCES EXCLUDE REGEX "selftest_1b2\\.cpp$")
    list(FILTER PULSE_APP_SOURCES EXCLUDE REGEX "index_(engine|engine_pinyin|visibility|mft|volume_walk|paths|delta|folder_sizes)\\.cpp$")
endif()
# GUI probes (PULSE_TEST_*_FLOW with --shot) and the --picker-*-test suites.
# Development builds keep them even with SELFTEST=OFF because test scripts
# drive them there; build_release.bat turns them off for the shipped exe.
option(PULSE_WITH_TEST_HOOKS "Build GUI probes and --picker-*-test suites into Pulse.exe" ON)
option(PULSE_WITH_SORT_UPDATES_PROBE "Build only the live sorting GUI regression probe" OFF)
set(PULSE_TEST_HOOKS_EFFECTIVE ${PULSE_WITH_TEST_HOOKS})
if(PULSE_WITH_SELFTEST)
    set(PULSE_TEST_HOOKS_EFFECTIVE ON)
endif()
if(NOT PULSE_TEST_HOOKS_EFFECTIVE)
    list(FILTER PULSE_APP_SOURCES EXCLUDE REGEX "(navigation_audit|selection_input|selection_refresh|folder_size_experience|folder_thumbnail)_probe\\.cpp$")
    # In-app GUI tests and probes driven by PULSE_TEST_* variables (app_main
    # dispatches them under PULSE_WITH_TEST_HOOKS). cloud_sync_probe and
    # download_source_probe are product features and stay.
    list(FILTER PULSE_APP_SOURCES EXCLUDE REGEX "/app/(apply_all_sort|file_click|background_drag|ai_authorization|view_switch|details_preview)_probe\\.cpp$")
    list(FILTER PULSE_APP_SOURCES EXCLUDE REGEX "/app/(window_management|settings_flow|column_resize|workspace_ui|recycle_search_live|hover_motion|settings_interaction|quicklook_settings|extension_store_flow|extension_store_operations)_test\\.cpp$")
    # Extension UI/package probes (PULSE_TEST_EXTENSION_*_CAPTURE) are test
    # drivers; the shipped exe carries none of them.
    list(FILTER PULSE_APP_SOURCES EXCLUDE REGEX "/extensions/(native/)?[a-z_]+_probe\\.cpp$")
endif()
if(NOT PULSE_TEST_HOOKS_EFFECTIVE AND NOT PULSE_WITH_SORT_UPDATES_PROBE)
    list(FILTER PULSE_APP_SOURCES EXCLUDE REGEX "/app/sort_updates_probe\\.cpp$")
endif()
if(PULSE_WITH_SORT_UPDATES_PROBE)
    set_property(SOURCE src/app/app_main.cpp APPEND PROPERTY COMPILE_DEFINITIONS PULSE_WITH_SORT_UPDATES_PROBE=1)
endif()
list(APPEND PULSE_APP_SOURCES src/index/network_agent_client.cpp)
if(PULSE_APP_SOURCES)
    add_executable(pulse WIN32 ${PULSE_APP_SOURCES})
    include(cmake/PulseLiquidGlass.cmake)
    add_executable(pulse_glass_display_rate_test EXCLUDE_FROM_ALL src/bench/glass_display_rate_test.cpp)
    target_compile_features(pulse_glass_display_rate_test PRIVATE cxx_std_20)
    add_executable(pulse_window_glass_pacing_test EXCLUDE_FROM_ALL src/bench/window_glass_pacing_test.cpp)
    target_compile_features(pulse_window_glass_pacing_test PRIVATE cxx_std_20)
    target_compile_definitions(pulse_window_glass_pacing_test PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    add_executable(pulse_window_refracted_underlay_test EXCLUDE_FROM_ALL
        src/bench/window_refracted_underlay_test.cpp)
    target_compile_features(pulse_window_refracted_underlay_test PRIVATE cxx_std_20)
    target_compile_options(pulse_window_refracted_underlay_test PRIVATE /W4 /permissive- /utf-8)
    target_compile_definitions(pulse_window_refracted_underlay_test PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(pulse_window_refracted_underlay_test PRIVATE "${PULSE_GLASS_DIR}")
    target_link_libraries(pulse_window_refracted_underlay_test PRIVATE pulse_liquid_glass d3d11 user32)
    add_executable(pulse_window_glass_property_test EXCLUDE_FROM_ALL
        src/bench/window_glass_property_test.cpp
        src/ui/window_live_glass.cpp
        src/ui/window_underlay_source.cpp
        src/ui/window_glass_thread.cpp)
    target_compile_features(pulse_window_glass_property_test PRIVATE cxx_std_20)
    target_compile_options(pulse_window_glass_property_test PRIVATE /W4 /permissive- /utf-8)
    target_compile_definitions(pulse_window_glass_property_test PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE PULSE_WINDOW_GLASS=1)
    target_include_directories(pulse_window_glass_property_test PRIVATE "${PULSE_GLASS_DIR}")
    target_link_libraries(pulse_window_glass_property_test PRIVATE pulse_liquid_glass d3d11 dxgi dxguid dcomp dwmapi user32 gdi32 ole32 windowscodecs runtimeobject windowsapp)
    # The whole pulse target, not a list of its sources: AppState (app_state.h) carries the window
    # glass thread under this define, so every translation unit that includes it must agree on its
    # layout, and app_main.cpp drives that thread. Other targets compiling these sources stay without.
    target_compile_definitions(pulse PRIVATE PULSE_WINDOW_GLASS=1)
    target_link_libraries(pulse PRIVATE pulse_liquid_glass dxguid runtimeobject dwmapi)
    set_property(SOURCE src/ui/ui_renderer.cpp src/ui/window_glass_thread.cpp src/app/app_commands.cpp src/app/dialog_glass_owner.cpp APPEND PROPERTY INCLUDE_DIRECTORIES "${PULSE_GLASS_DIR}")
    target_sources(pulse PRIVATE extensions/7zip/text.cpp)
    target_link_libraries(pulse PRIVATE pulse_picker_archive_client)
    # The assistant's answers are Markdown, parsed by the same md4c as Quick Look.
    target_sources(pulse PRIVATE src/preview_host/markdown_document.cpp third_party/md4c/md4c.c)
    target_compile_definitions(pulse PRIVATE MD4C_USE_UTF16)
    if(PULSE_WITH_IPO)
        include(CheckIPOSupported)
        check_ipo_supported(RESULT _pulse_ipo_supported OUTPUT _pulse_ipo_error LANGUAGES CXX)
        if(NOT _pulse_ipo_supported)
            message(FATAL_ERROR "PULSE_WITH_IPO is unavailable: ${_pulse_ipo_error}")
        endif()
        set_property(TARGET pulse PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
    endif()
    if(PULSE_WITH_SELFTEST)
        target_compile_definitions(pulse PRIVATE PULSE_WITH_SELFTEST=1)
        target_sources(pulse PRIVATE src/bench/startup_rollback_test.cpp)
        target_sources(pulse PRIVATE src/bench/ui_module_audit_test.cpp)
        target_sources(pulse PRIVATE src/bench/tray_completion_test.cpp)
    endif()
    target_sources(pulse PRIVATE src/app/pulse.rc src/common/ffmpeg_tool.cpp src/common/picker_owner_guard.cpp src/common/picker_layout_settings.cpp src/common/menu_icon.cpp)
    if(PULSE_TEST_HOOKS_EFFECTIVE)
        target_sources(pulse PRIVATE src/bench/volume_removal_live_test.cpp)
        set_property(SOURCE src/app/drive_eject_ui.cpp APPEND PROPERTY COMPILE_DEFINITIONS PULSE_WITH_TEST_HOOKS=1)
        set_property(SOURCE src/ui/ui_settings_store.cpp APPEND PROPERTY COMPILE_DEFINITIONS
            "$<$<STREQUAL:$<TARGET_PROPERTY:NAME>,pulse>:PULSE_WITH_TEST_HOOKS=1>")
        target_sources(pulse PRIVATE src/bench/operation_pill_probe.cpp)
        target_sources(pulse PRIVATE src/bench/quick_preview_audit_test.cpp src/bench/quick_preview_gallery_probe.cpp src/bench/playback_ui_test.cpp src/bench/theme_dialogs_probe.cpp)
        set_source_files_properties(src/bench/playback_ui_test.cpp PROPERTIES COMPILE_DEFINITIONS PULSE_WITH_TEST_HOOKS=1)
        # Scope the probe define to dispatch and its settings fixture helpers.
        set_source_files_properties(src/app/app_main.cpp src/app/settings_flow_test.cpp src/app/shortcut_flow_test.cpp src/app/settings_ui.cpp src/app/operation_intent_ui_test.cpp
            src/app/search_flow_test.cpp src/app/dialog_jump.cpp src/app/global_search_controller.cpp src/ui/toolbar_picker.cpp src/ui/folder_picker_dialog.cpp src/ui/drag_stack.cpp
            src/app/picker_host_mode.cpp src/app/picker_saved_followup.cpp
            PROPERTIES COMPILE_DEFINITIONS PULSE_WITH_TEST_HOOKS=1)
        target_sources(pulse PRIVATE src/bench/file_picker_dialog_test.cpp src/bench/file_picker_operations_test.cpp src/bench/picker_shared_places_ui_test.cpp)
    endif()
    # Settings pages, editors and dialogs are not on a hot path: build them
    # for size (/Os /Oi- is /O1 without the D9025 clash with /O2). Listing,
    # sorting, drawing the file list and input stay at /O2.
    set(PULSE_SIZE_SOURCES
        src/ui/ui_settings_core.cpp src/ui/ui_settings_view.cpp src/ui/ui_settings_layout.cpp
        src/ui/ui_settings_context.cpp src/ui/ui_settings_packs.cpp src/ui/ui_settings_shortcuts.cpp
        src/ui/ui_settings_sysctx.cpp src/ui/file_operation_dialog.cpp src/ui/folder_picker_dialog.cpp
        src/ui/quick_access_editor.cpp src/ui/shortcut_help.cpp src/ui/tag_manager_panel.cpp
        src/ui/toolbar_picker.cpp src/app/settings_ui.cpp src/app/settings_controller.cpp
        src/app/about_info.cpp src/app/shell_integration_registry.cpp src/app/system_ctx_registry.cpp)
    set_source_files_properties(${PULSE_SIZE_SOURCES} PROPERTIES COMPILE_OPTIONS "/Os;/Oi-")
    # Release pulse.exe is built for size throughout (/Os /Oi- /Ob1, like
    # SQLite below; /Gw lets the linker drop unused data): 19.7 -> 15.9 MB with
    # no measurable change in startup or enumerate+sort timing. Per-source
    # speed exceptions do not work here: an optimization switch that differs
    # from the PCH is ignored (C4653). See docs/installer-size-optimization.md.
    option(PULSE_SIZE_DEFAULT "Build Release pulse.exe for size" ON)
    if(PULSE_SIZE_DEFAULT)
        # /O2 already implies /Ob2; the explicit one in the default release
        # flags would make /Ob1 draw D9025 (as for pulse_sqlite_core's C flags).
        string(REPLACE "/Ob2" "" CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE}")
        target_compile_options(pulse PRIVATE $<$<CONFIG:Release>:/Os /Oi- /Ob1 /Gw>)
    endif()
    # Issue #835: the CRT fatal-error path recursed 231 frames of 4288 bytes and
    # hit the 1 MB default stack; the report then runs MiniDumpWriteDump on that
    # same exhausted stack. A larger stack only defers the recursion, not fixes
    # it, but it keeps the reporter on its feet until the recursion is fixed.
    target_link_options(pulse PRIVATE /STACK:4194304)
    # Header parsing is most of pulse.exe's compile time: app-layer sources
    # re-parse app_state.h (~60 project headers), the rest the SDK and STL.
    # Two PCHs cover both groups. The grouping only affects speed: a source
    # outside a group compiles exactly as before, just without that PCH.
    option(PULSE_USE_PCH "Build pulse.exe with precompiled headers" ON)
    if(PULSE_USE_PCH)
        # These redefine NTDDI_VERSION or use INITGUID before <windows.h>. The
        # size-optimised sources can't share a PCH built at /O2 (C4653).
        set(_pulse_no_pch src/ui/audio_waveform.cpp src/ui/preview_format_catalog.cpp
            src/ui/video_preview.cpp src/app/drive_verbs.cpp src/app/ai_web_search.cpp ${PULSE_SIZE_SOURCES})
        # C++ only: md4c.c (the assistant's Markdown) is C.
        target_precompile_headers(pulse PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:${CMAKE_CURRENT_SOURCE_DIR}/src/common/pch_system.h>")
        set_source_files_properties(${_pulse_no_pch} PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
        if(CMAKE_GENERATOR MATCHES "Ninja")
            # CMake allows one PCH per target, so the app_state.h one is wired
            # by hand. Options are limited to pulse: tests compile some of
            # these sources too.
            pulse_collect_app_state_sources(_pulse_app_pch ${PULSE_APP_SOURCES})
            list(TRANSFORM _pulse_no_pch PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/" OUTPUT_VARIABLE _pulse_no_pch_abs)
            list(REMOVE_ITEM _pulse_app_pch ${_pulse_no_pch} ${_pulse_no_pch_abs})
            list(FILTER _pulse_app_pch EXCLUDE REGEX "pch_app_state\\.cpp$")
            set(_pch_h "${CMAKE_CURRENT_SOURCE_DIR}/src/app/pch_app_state.h")
            set(_pch_bin "${CMAKE_CURRENT_BINARY_DIR}/pulse_app_state.pch")
            set(_in_pulse "$<STREQUAL:$<TARGET_PROPERTY:NAME>,pulse>")
            set_property(SOURCE src/app/pch_app_state.cpp APPEND PROPERTY COMPILE_OPTIONS
                "$<${_in_pulse}:/Yc${_pch_h}>" "$<${_in_pulse}:/FI${_pch_h}>" "$<${_in_pulse}:/Fp${_pch_bin}>")
            set_property(SOURCE src/app/pch_app_state.cpp PROPERTY OBJECT_OUTPUTS "${_pch_bin}")
            set_property(SOURCE ${_pulse_app_pch} APPEND PROPERTY COMPILE_OPTIONS
                "$<${_in_pulse}:/Yu${_pch_h}>" "$<${_in_pulse}:/FI${_pch_h}>" "$<${_in_pulse}:/Fp${_pch_bin}>")
            set_property(SOURCE ${_pulse_app_pch} APPEND PROPERTY OBJECT_DEPENDS "${_pch_bin}")
            set_source_files_properties(src/app/pch_app_state.cpp ${_pulse_app_pch}
                PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
            list(LENGTH _pulse_app_pch _n)
            message(STATUS "pulse: ${_n} sources use the app_state.h PCH")
        endif()
    endif()
    include(cmake/release_notes.cmake)
    pulse_embed_release_notes(pulse)
    set_property(SOURCE src/app/pulse.rc APPEND PROPERTY OBJECT_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/global-search-logo.png"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/folder-cards/silver.jpg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/folder-cards/champagne.jpg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/folder-cards/violet.jpg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/folder-cards/crimson.jpg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/folder-cards/jade.jpg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/folder-cards/mist.jpg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/folder-cards/plum.jpg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/folder-cards/empty.jpg"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/app/pulse.ico"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/common/strings.rcinc"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/common/strings_zh_tw.rcinc")
    # Both resource scripts embed the same icons. Ninja does not track RCDATA inputs.
    set_property(SOURCE src/app/pulse.rc src/picker_inprocess/picker_ui.rc APPEND PROPERTY OBJECT_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/fluent/cut_24_color.svg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/fluent/copy_24_color.svg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/fluent/clipboard_paste_24_color.svg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/fluent/rename_24_color.svg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/fluent/delete_24_color.svg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/fluent/star_24_color.svg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/fluent/history_24_color.svg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/fluent/desktop_24_color.svg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/fluent/arrow_square_down_24_color.svg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/fluent/recycle_24_color.svg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/fluent/drive_24_color.svg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/fluent/folder_24_color.svg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/fluent/globe_24_color.svg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/fluent/search_visual_24_color.svg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/fluent/image_24_color.svg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/fluent/video_24_color.svg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/fluent/headphones_24_color.svg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/fluent/document_text_24_color.svg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/fluent/apps_24_color.svg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/fluent/workspace_24_color.svg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/fluent/panel_right_24_color.svg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/fluent/panel_right_contract_24_color.svg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/fluent/add_circle_24_color.svg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/fluent/search_24_color.svg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/fluent/pc_24_color.svg"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/fluent/tag_24_color.svg")
    target_link_options(pulse PRIVATE /MANIFEST:NO)
# pulse.map resolves --hang-watch stack RVAs (Release builds carry no PDB).
target_link_options(pulse PRIVATE /MAP)
    target_link_libraries(pulse PRIVATE
        d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 shell32 uuid comctl32 advapi32 shlwapi version windowscodecs gdi32 netapi32 mpr bcrypt pulse_crash_reporter)
    target_link_libraries(pulse PRIVATE propsys oleaut32)  # shell_window_registry.cpp
    target_link_libraries(pulse PRIVATE cfgmgr32)  # device_shell.cpp: portable device presence
    target_link_libraries(pulse PRIVATE winhttp crypt32 secur32 ws2_32)
    if(TARGET pulse_native)
        target_link_libraries(pulse PRIVATE pulse_hash)     # ai_dup_scan.cpp: BLAKE3 compare
        target_link_libraries(pulse PRIVATE pulse_archive)  # zip_compress.cpp: parallel deflate
        add_dependencies(pulse pulse_native_cargo)
    endif()
    # System DLLs the first frame never calls: delay-loading them takes them
    # and their own imports out of the loader's work at every cold start.
    target_link_libraries(pulse PRIVATE delayimp)
    target_link_options(pulse PRIVATE
        /DELAYLOAD:version.dll /DELAYLOAD:netapi32.dll /DELAYLOAD:mpr.dll
        /DELAYLOAD:winhttp.dll /DELAYLOAD:crypt32.dll /DELAYLOAD:secur32.dll /DELAYLOAD:ws2_32.dll
        /DELAYLOAD:setupapi.dll /DELAYLOAD:cfgmgr32.dll /DELAYLOAD:rstrtmgr.dll
        /DELAYLOAD:winmm.dll)
    target_link_libraries(pulse PRIVATE pulse_localization pulse_text pulse_document_reader)
    pulse_enable_lumatext(pulse)
    pulse_add_version_resource(pulse "Pulse file manager" "pulse" "pulse.exe")
endif()

# ---- Pulse.Index.exe: index + query host (session helper or Windows service) ----
add_executable(pulse_index WIN32
    src/index/index_host.cpp
    src/index/index_purge.cpp
    src/index/index_path_service.cpp
    src/index/index_migration.cpp
    src/index/network_agent_main.cpp
    src/index/index_engine.cpp
    src/index/change_tracking.cpp
    src/index/index_visibility.cpp
    src/index/index_config.cpp
    src/index/index_query.cpp
    src/index/search_kinds.cpp
    src/index/index_mft.cpp
    src/index/index_paths.cpp
    src/index/index_delta.cpp
    src/index/index_shard.cpp
    src/index/network_index.cpp
    src/fs/fs_enum.cpp)
target_sources(pulse_index PRIVATE src/index/index_host.rc)
target_link_options(pulse_index PRIVATE /MANIFEST:NO)
set_target_properties(pulse_index PROPERTIES OUTPUT_NAME "Pulse.Index")
target_link_libraries(pulse_index PRIVATE advapi32 shlwapi ole32 shell32 netapi32 mpr bcrypt pulse_localization
    pulse_crash_reporter pulse_text)
pulse_add_version_resource(pulse_index "Pulse index host" "Pulse.Index" "Pulse.Index.exe")
add_dependencies(pulse_index_host_stress pulse_index)
add_executable(pulse_index_caller_filter_test src/bench/index_caller_filter_test.cpp)
target_link_libraries(pulse_index_caller_filter_test PRIVATE advapi32)
add_dependencies(pulse_index_caller_filter_test pulse_index)

# ---- Pulse.Content.exe: content search agent, shipped in the content enhancement pack ----
add_executable(pulse_content WIN32
    src/index/content_host_main.cpp
    src/index/content_agent.cpp
    src/index/content_instant_session.cpp
    src/index/content_search.cpp
    src/index/index_query.cpp
    src/index/search_kinds.cpp)
target_sources(pulse_content PRIVATE src/index/content_host.rc)
target_link_options(pulse_content PRIVATE /MANIFEST:NO)
set_target_properties(pulse_content PROPERTIES OUTPUT_NAME "Pulse.Content")
target_link_libraries(pulse_content PRIVATE advapi32 shlwapi ole32 shell32 bcrypt pulse_localization
    pulse_crash_reporter pulse_text)
pulse_add_version_resource(pulse_content "Pulse content search agent" "Pulse.Content" "Pulse.Content.exe")

# ---- Pulse.AI.exe: MCP server and AI assistant host, shipped in the AI enhancement pack ----
add_executable(pulse_ai src/ai_host/main.cpp src/ai_host/mcp_server.cpp src/ai_host/mcp_tools.cpp
    src/ai_host/broker_client.cpp src/common/json_value.cpp)
target_include_directories(pulse_ai PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(pulse_ai PRIVATE advapi32)
set_target_properties(pulse_ai PROPERTIES OUTPUT_NAME "Pulse.AI")
pulse_add_version_resource(pulse_ai "Pulse AI and MCP host" "Pulse.AI" "Pulse.AI.exe")

# ---- Stage 1B-1 ops self test (console; drives pulse_shell.exe over the pipe) ----
add_executable(pulse_operation_presentation_test src/bench/operation_presentation_test.cpp)
add_executable(pulse_group_wheel_placement_test src/bench/group_wheel_placement_test.cpp)
add_executable(pulse_group_wheel_footer_test
    src/bench/group_wheel_footer_test.cpp
    src/ui/group_wheel.cpp
    src/ui/snack_style.cpp
    src/ui/window_material.cpp
    src/ui/fluent_components.cpp
    src/ui/tab_shape.cpp
    src/ui/typography.cpp
    src/ui/ui_compositor.cpp)
target_compile_options(pulse_group_wheel_footer_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(pulse_group_wheel_footer_test PRIVATE
    d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 windowscodecs comctl32
    uxtheme shell32 shlwapi uuid pulse_localization)
pulse_enable_lumatext(pulse_group_wheel_footer_test)

add_executable(pulse_column_strip_test src/bench/column_strip_test.cpp src/ui/column_strip_layout.cpp)
add_executable(pulse_playback_controls_test src/bench/playback_controls_test.cpp src/ui/video_preview.cpp
    src/ui/ffmpeg_playback.cpp src/common/ffmpeg_tool.cpp)
target_compile_definitions(pulse_playback_controls_test PRIVATE PULSE_VIDEO_PREVIEW_TESTING=1)
target_link_libraries(pulse_playback_controls_test PRIVATE psapi user32 gdi32 ole32 mfuuid winmm pulse_runtime_log)

# Quick Look playback through the FFmpeg pack; a real FFmpeg stands in for the
# pack (PULSE_TEST_FFMPEG or C:\ffmpeg\bin), else the integration part is skipped.
add_executable(pulse_ffmpeg_playback_test src/bench/ffmpeg_playback_test.cpp
    src/ui/ffmpeg_playback.cpp src/ui/audio_waveform.cpp src/common/ffmpeg_tool.cpp)
target_link_libraries(pulse_ffmpeg_playback_test PRIVATE user32 winmm ole32 mfuuid)
add_executable(pulse_cover_palette_test src/bench/cover_palette_test.cpp)

# Deterministic ETA replay and uniquely owned native-delete counter fixtures.
add_executable(pulse_transfer_eta_test src/bench/transfer_eta_estimator_test.cpp)
add_executable(pulse_recursive_eta_test src/bench/recursive_eta_test.cpp)
add_executable(pulse_multi_root_eta_test src/bench/multi_root_eta_test.cpp)
# Taskbar button progress: the model's rules and the badge / thumbnail icons.
add_executable(pulse_taskbar_progress_test src/bench/taskbar_progress_test.cpp src/app/taskbar_badge_icon.cpp)
target_link_libraries(pulse_taskbar_progress_test PRIVATE user32 gdi32 advapi32)
add_executable(pulse_eta_reference_compare src/bench/eta_reference_compare.cpp)

add_executable(pulse_ops_test
    src/bench/ops_test_main.cpp
    src/bench/retry_template_test.cpp
    src/ops/duplicate_cleanup_guard.cpp
    src/ops/ops_manager.cpp src/ops/external_tasks.cpp
    src/ops/file_lock_owner.cpp
    src/ops/clipboard.cpp
    src/ipc/shell_client.cpp)
target_link_libraries(pulse_ops_test PRIVATE ole32 shell32 uuid bcrypt pulse_localization)
# Copy / delete throughput through OpsManager (synthetic files, cleaned up).
add_executable(pulse_ops_bench
    src/bench/ops_bench_main.cpp
    src/ops/duplicate_cleanup_guard.cpp
    src/ops/ops_manager.cpp src/ops/external_tasks.cpp
    src/ops/file_lock_owner.cpp
    src/ops/clipboard.cpp
    src/ipc/shell_client.cpp)
target_link_libraries(pulse_ops_bench PRIVATE ole32 shell32 uuid bcrypt pulse_localization)
add_executable(pulse_authorization_flow_test src/bench/authorization_flow_test.cpp
    src/ops/ops_manager.cpp src/ops/external_tasks.cpp src/ops/duplicate_cleanup_guard.cpp src/ops/file_lock_owner.cpp src/ipc/shell_client.cpp)
target_link_libraries(pulse_authorization_flow_test PRIVATE ole32 shell32 uuid bcrypt advapi32 pulse_localization)

add_executable(pulse_rename_ops_test src/bench/rename_ops_test.cpp
    src/bench/preview_integrity_strings.rc
    src/app/batch_rename.cpp
    src/ops/duplicate_cleanup_guard.cpp
    src/ops/ops_manager.cpp src/ops/external_tasks.cpp src/ops/file_lock_owner.cpp src/ipc/shell_client.cpp)
target_link_libraries(pulse_rename_ops_test PRIVATE ole32 shell32 uuid bcrypt advapi32 pulse_localization pulse_fs_watch)

add_executable(pulse_rename_error_property_test src/bench/rename_error_property_test.cpp
    src/bench/localization_test.rc
    src/ops/duplicate_cleanup_guard.cpp
    src/ops/ops_manager.cpp src/ops/external_tasks.cpp src/ops/file_lock_owner.cpp src/ipc/shell_client.cpp)
target_link_libraries(pulse_rename_error_property_test PRIVATE ole32 shell32 uuid bcrypt advapi32 rstrtmgr pulse_localization pulse_fs_watch)

add_executable(pulse_create_rename_intent_test src/bench/create_rename_intent_test.cpp
    src/app/create_rename_intent.cpp src/ops/duplicate_cleanup_guard.cpp
    src/ops/ops_manager.cpp src/ops/external_tasks.cpp src/ops/file_lock_owner.cpp src/ipc/shell_client.cpp)
target_link_libraries(pulse_create_rename_intent_test PRIVATE ole32 shell32 uuid bcrypt pulse_localization pulse_fs_watch)

# Locked-item lookup (Restart Manager) + end-process-and-retry through OpsManager.
add_executable(pulse_file_lock_test src/bench/file_lock_owner_test.cpp
    src/ops/duplicate_cleanup_guard.cpp
    src/ops/file_lock_owner.cpp src/ops/ops_manager.cpp src/ops/external_tasks.cpp src/ipc/shell_client.cpp
    src/bench/localization_test.rc)
target_link_libraries(pulse_file_lock_test PRIVATE ole32 shell32 uuid bcrypt rstrtmgr pulse_localization)

add_executable(pulse_picker_owner_guard_test src/bench/picker_owner_guard_test.cpp
    src/common/picker_owner_guard.cpp)
target_link_libraries(pulse_picker_owner_guard_test PRIVATE user32 advapi32)

# ---- Pulse.Shell.exe: COM isolation process (stage 1: recycle bin / IFileOperation) ----
set(PULSE_ELEVATED_HOST_SOURCES
    src/elevated_host/main.cpp
    src/ops/elevated_delete.cpp
    src/ipc/elevated_transfer_transport.cpp
    src/ops/ops_manager.cpp src/ops/external_tasks.cpp
    src/ops/duplicate_cleanup_guard.cpp
    src/ops/file_lock_owner.cpp
    src/ipc/shell_client.cpp)
add_executable(pulse_hotkey_broker WIN32 src/hotkey_broker/main.cpp src/ipc/elevated_transfer_transport.cpp)
target_link_libraries(pulse_hotkey_broker PRIVATE pulse_runtime_log ole32 oleaut32 shell32 uuid advapi32 bcrypt)
pulse_add_version_resource(pulse_hotkey_broker "Pulse elevated shortcut receiver" "pulse_hotkey_broker" "pulse_hotkey_broker.exe")
add_dependencies(pulse pulse_hotkey_broker)
add_executable(pulse_win_e_broker_protocol_test EXCLUDE_FROM_ALL src/bench/win_e_broker_protocol_test.cpp)
target_link_libraries(pulse_win_e_broker_protocol_test PRIVATE user32)
add_executable(pulse_elevated WIN32 ${PULSE_ELEVATED_HOST_SOURCES})
target_compile_definitions(pulse_elevated PRIVATE PULSE_ELEVATED_HOST=1)
target_link_libraries(pulse_elevated PRIVATE ole32 shell32 uuid advapi32 bcrypt
    rstrtmgr pulse_localization)
pulse_add_version_resource(pulse_elevated "Pulse authorized file operations" "pulse_elevated" "pulse_elevated.exe")
if(TARGET pulse)
    add_dependencies(pulse pulse_elevated)
endif()
add_executable(pulse_elevated_test_host WIN32 ${PULSE_ELEVATED_HOST_SOURCES})
target_compile_definitions(pulse_elevated_test_host PRIVATE PULSE_ELEVATED_HOST=1 PULSE_ELEVATED_TEST_HOST=1)
target_link_libraries(pulse_elevated_test_host PRIVATE ole32 shell32 uuid advapi32 bcrypt
    rstrtmgr pulse_localization)
add_executable(pulse_elevated_transfer_protocol_test src/bench/elevated_transfer_protocol_test.cpp)
target_link_libraries(pulse_elevated_transfer_protocol_test PRIVATE pulse_virtual_disk)
add_executable(pulse_elevated_delete_test src/bench/elevated_delete_test.cpp src/ops/elevated_delete.cpp)
target_link_libraries(pulse_elevated_delete_test PRIVATE ole32 shell32 uuid)
add_executable(pulse_elevated_session_test src/bench/elevated_session_test.cpp
    src/ops/elevated_transfer_client.cpp src/ipc/elevated_transfer_transport.cpp)
target_compile_definitions(pulse_elevated_session_test PRIVATE PULSE_ELEVATED_TEST_CLIENT=1)
target_sources(pulse_elevated_session_test PRIVATE src/bench/review_transfer_test.cpp
    src/ops/ops_manager.cpp src/ops/external_tasks.cpp src/ops/duplicate_cleanup_guard.cpp
    src/ops/file_lock_owner.cpp src/ipc/shell_client.cpp)
target_link_libraries(pulse_elevated_session_test PRIVATE ole32 shell32 advapi32 bcrypt
    uuid rstrtmgr pulse_localization)
add_dependencies(pulse_elevated_session_test pulse_elevated_test_host)

file(GLOB_RECURSE PULSE_SHELL_SOURCES CONFIGURE_DEPENDS src/shell_host/*.cpp)
list(APPEND PULSE_SHELL_SOURCES src/common/menu_icon.cpp)
if(PULSE_SHELL_SOURCES)
    add_executable(pulse_shell WIN32 ${PULSE_SHELL_SOURCES})
target_link_libraries(pulse_shell PRIVATE ole32 oleaut32 shell32 uuid advapi32 shlwapi version pulse_crash_reporter)
    pulse_add_version_resource(pulse_shell "Pulse Shell host" "pulse_shell" "pulse_shell.exe")
endif()

# ---- Pulse.Preview.exe: thumbnail decoding / Shell provider isolation ----
add_library(pulse_start_pin SHARED src/start_pin/extension.cpp src/start_pin/extension.def)
target_link_libraries(pulse_start_pin PRIVATE ole32 shell32 uuid advapi32 user32)
add_dependencies(pulse_shell pulse_start_pin)
add_executable(pulse_start_pin_bridge_test src/bench/start_pin_bridge_test.cpp src/ipc/shell_client.cpp)
target_link_libraries(pulse_start_pin_bridge_test PRIVATE ole32 shell32 uuid shlwapi bcrypt pulse_localization)
add_dependencies(pulse_start_pin_bridge_test pulse_shell)

add_executable(pulse_preview WIN32 src/preview_host/main.cpp src/preview_host/video_codec.cpp
    src/preview_host/media_pack.cpp src/preview_host/image_pack.cpp
    src/preview_host/raw_pack.cpp src/preview_host/raw_preview.cpp src/common/ffmpeg_tool.cpp
    src/preview_host/folder_thumbnail.cpp
    src/preview_host/svg_raster.cpp src/preview_host/metafile_raster.cpp
    src/preview_host/pdf_raster.cpp src/preview_host/dwg_thumb.cpp
    src/preview_host/archive_listing.cpp src/preview_host/udf_listing.cpp src/preview_host/psd_raster.cpp
    src/preview_host/font_raster.cpp src/preview_host/portable_raster.cpp src/preview_host/wuffs_raster.cpp
    src/preview_host/preview_decoders.cpp
    src/preview_host/jpeg_dc_preview.cpp src/preview_host/jpeg_embedded_preview.cpp src/preview_host/tiff_reduce.cpp
    src/preview_host/preview_properties.cpp src/preview_host/preview_file_utils.cpp
    src/preview_host/zip_entry.cpp src/preview_host/office_model.cpp src/preview_host/office_sketch.cpp
    src/preview_host/folder_listing.cpp src/preview_host/markdown_document.cpp third_party/md4c/md4c.c
    src/preview_host/office_doc_model.cpp src/preview_host/office_slide_model.cpp
    src/preview_host/office_sheet_model.cpp
    src/preview_host/content_sniff.cpp src/preview_host/table_document.cpp
    src/preview_host/tree_document.cpp src/preview_host/notebook_document.cpp
    src/preview_host/doc_payload.cpp src/preview_host/docx_document.cpp src/preview_host/epub_document.cpp
    src/preview_host/sqlite_document.cpp src/preview_host/email_document.cpp
    src/preview_host/image_frames.cpp src/preview_host/archive_member.cpp
    src/preview_host/gif_decoder.cpp src/preview_host/legacy_word_document.cpp
    src/preview_host/presentation_document.cpp)
set_target_properties(pulse_preview PROPERTIES OUTPUT_NAME "Pulse.Preview")
# md4c (MIT, third_party/md4c) parses Markdown for Quick Look, on UTF-16 text.
target_compile_definitions(pulse_preview PRIVATE MD4C_USE_UTF16)
set_source_files_properties(third_party/md4c/md4c.c PROPERTIES COMPILE_OPTIONS "/W0")
# PDF / AI previews render with PDFium, loaded on demand (LoadLibraryExW) from
# the executable's directory - the same pdfium.dll Pulse.Document.exe uses.
add_custom_command(TARGET pulse_preview POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${PULSE_PDFIUM_ROOT}/bin/pdfium.dll" "$<TARGET_FILE_DIR:pulse_preview>/pdfium.dll")
# gdiplus renders WMF/EMF, including the EMF+ records Office clip art uses.
target_link_libraries(pulse_preview PRIVATE ole32 shell32 gdi32 uuid windowscodecs propsys advapi32 gdiplus shlwapi delayimp pulse_sqlite_core)
# Keep system renderers out of host startup: SVG loads Direct2D on
# demand; Office sketches likewise resolve d2d1/dwrite/xmllite dynamically.
target_link_libraries(pulse_preview PRIVATE pulse_crash_reporter)
target_sources(pulse_preview PRIVATE src/preview_host/preview_host.rc)
target_link_options(pulse_preview PRIVATE /MANIFEST:NO /DELAYLOAD:gdiplus.dll /DELAYLOAD:propsys.dll /DELAYLOAD:shell32.dll /DELAYLOAD:shlwapi.dll)
pulse_add_version_resource(pulse_preview "Pulse preview host" "Pulse.Preview" "Pulse.Preview.exe")

# Preview protocol self test (console; drives Pulse.Preview.exe over the pipe)
add_executable(pulse_icon_decode_test EXCLUDE_FROM_ALL src/bench/icon_decode_test.cpp src/preview_host/image_frames.cpp)
add_dependencies(pulse_icon_decode_test pulse_preview)

add_executable(pulse_preview_test src/bench/preview_test_main.cpp src/bench/preview_coverage.cpp
    src/bench/thumbnail_cache_test.cpp src/ui/thumbnail_cache.cpp src/preview_host/video_codec.cpp
    src/preview_host/zip_entry.cpp src/preview_host/office_model.cpp
    src/preview_host/office_doc_model.cpp src/preview_host/office_slide_model.cpp
    src/preview_host/office_sheet_model.cpp
    src/preview_host/content_sniff.cpp)
target_link_libraries(pulse_preview_test PRIVATE ole32 gdi32 gdiplus shlwapi shell32 advapi32 uuid)
add_dependencies(pulse_preview_test pulse_preview)

# FFmpeg preview pack: parsing units and an end-to-end run through
# Pulse.Preview.exe. A real FFmpeg stands in for the pack (PULSE_TEST_FFMPEG or
# C:\ffmpeg\bin); without one the integration part is skipped.
add_executable(pulse_media_pack_test src/bench/media_pack_test.cpp src/preview_host/media_pack.cpp
    src/common/ffmpeg_tool.cpp)
target_link_libraries(pulse_media_pack_test PRIVATE pulse_runtime_log ole32 shell32 advapi32)
add_dependencies(pulse_media_pack_test pulse_preview)

# Image preview pack: parsing units and an end-to-end run of a built pack
# (PULSE_TEST_IMGPACK, see packs/images/build.ps1) directly and through
# Pulse.Preview.exe; without one the integration part is skipped.
add_executable(pulse_image_pack_test src/bench/image_pack_test.cpp src/preview_host/image_pack.cpp
    src/common/ffmpeg_tool.cpp)
target_link_libraries(pulse_image_pack_test PRIVATE pulse_runtime_log ole32 shell32 advapi32)
add_dependencies(pulse_image_pack_test pulse_preview)

add_executable(pulse_raw_pack_test src/bench/raw_pack_test.cpp src/preview_host/raw_pack.cpp
    src/preview_host/image_pack.cpp src/common/ffmpeg_tool.cpp)
target_link_libraries(pulse_raw_pack_test PRIVATE pulse_runtime_log ole32 shell32 advapi32)
add_dependencies(pulse_raw_pack_test pulse_preview)

add_executable(pulse_raw_pack_host_test src/bench/raw_pack_host_test.cpp)
target_link_libraries(pulse_raw_pack_host_test PRIVATE user32)
add_dependencies(pulse_raw_pack_host_test pulse_preview)

add_executable(pulse_raw_preview_property_test src/bench/raw_preview_property_test.cpp
    src/preview_host/raw_preview.cpp src/preview_host/raw_pack.cpp src/preview_host/image_pack.cpp
    src/preview_host/jpeg_embedded_preview.cpp src/preview_host/preview_properties.cpp
    src/preview_host/preview_file_utils.cpp src/preview_host/media_pack.cpp
    src/preview_host/video_codec.cpp src/common/ffmpeg_tool.cpp)
target_link_libraries(pulse_raw_preview_property_test PRIVATE pulse_runtime_log ole32 propsys shell32 shlwapi advapi32 uuid windowscodecs user32)
add_dependencies(pulse_raw_preview_property_test pulse_preview)

add_executable(pulse_preview_regression_test src/bench/preview_regression_test.cpp
    src/preview_host/doc_payload.cpp src/preview_host/archive_listing.cpp src/preview_host/udf_listing.cpp)
target_link_libraries(pulse_preview_regression_test PRIVATE ole32 shell32 shlwapi pulse_sqlite_core)
add_dependencies(pulse_preview_regression_test pulse_preview)

add_executable(pulse_archive_plugin_required_test src/bench/archive_plugin_required_test.cpp)
target_link_libraries(pulse_archive_plugin_required_test PRIVATE ole32 shell32 shlwapi)
add_dependencies(pulse_archive_plugin_required_test pulse_preview)

# Grid covers read from inside ZIP/7z archives, driven through Pulse.Preview.exe.
add_executable(pulse_archive_cover_test src/bench/archive_cover_test.cpp)
target_link_libraries(pulse_archive_cover_test PRIVATE ole32 shell32 shlwapi)
add_dependencies(pulse_archive_cover_test pulse_preview)

# Progressive JPEG thumbnails from the DC scan alone, against WIC's full decode.
add_executable(pulse_jpeg_dc_test src/bench/jpeg_dc_preview_test.cpp src/preview_host/jpeg_dc_preview.cpp)
target_link_libraries(pulse_jpeg_dc_test PRIVATE ole32 windowscodecs)

# Large TIFF thumbnails: parallel strip/tile reduction against WIC's full decode.
add_executable(pulse_tiff_reduce_test src/bench/tiff_reduce_test.cpp src/preview_host/tiff_reduce.cpp)
target_link_libraries(pulse_tiff_reduce_test PRIVATE ole32 windowscodecs)

# Native Markdown math: focused parsing, layout and offscreen rendering checks.
add_executable(pulse_math_syntax_test src/bench/math_syntax_test.cpp
    src/ui/math_syntax.cpp src/ui/math_macro.cpp src/ui/math_alphabet.cpp src/ui/math_font_metrics.cpp)

add_executable(pulse_math_test src/bench/math_formula_test.cpp
    src/bench/math_formula_stage3_test.cpp src/bench/math_formula_stage4_test.cpp
    src/bench/math_formula_stage5_test.cpp
    src/bench/math_formula_architecture_test.cpp
    src/bench/math_formula_structures_test.cpp
    src/bench/math_formula_reliable_test.cpp
    src/ui/math_formula.cpp src/ui/math_syntax.cpp src/ui/math_layout.cpp
    src/ui/math_macro.cpp src/ui/math_alphabet.cpp
    src/ui/math_font_metrics.cpp src/ui/math_font_face.cpp
    src/ui/markdown_view.cpp src/ui/syntax_highlight.cpp src/ui/typography.cpp
    src/ui/thumbnail_cache.cpp src/ui/ui_compositor.cpp
    src/preview_host/markdown_document.cpp third_party/md4c/md4c.c)
target_compile_definitions(pulse_math_test PRIVATE MD4C_USE_UTF16)
target_link_libraries(pulse_math_test PRIVATE dwrite d2d1 d3d11 dxgi dcomp dwmapi shcore
    windowscodecs ole32 shell32 shlwapi user32 gdi32 comctl32 pulse_localization)
pulse_enable_lumatext(pulse_math_test)

add_executable(pulse_ai_rich_text_test src/bench/ai_rich_text_test.cpp src/ui/ai_rich_text.cpp
    src/preview_host/markdown_document.cpp third_party/md4c/md4c.c)
target_compile_definitions(pulse_ai_rich_text_test PRIVATE MD4C_USE_UTF16)

add_executable(pulse_shell_icons_test src/bench/shell_icons_test.cpp src/ui/shell_icons.cpp)
target_link_libraries(pulse_shell_icons_test PRIVATE ole32 shell32 comctl32 uuid
    d3d11 d2d1 dxgi windowscodecs gdi32 user32 advapi32 shlwapi)

# Exercises the production Shell overlay conversion with a private native image list.
add_executable(pulse_shell_icon_overlay_test src/bench/shell_icon_overlay_test.cpp)
target_compile_options(pulse_shell_icon_overlay_test PRIVATE /W4 /WX /permissive- /utf-8)
target_link_libraries(pulse_shell_icon_overlay_test PRIVATE ole32 shell32 comctl32 uuid
    windowscodecs gdi32 user32 advapi32 shlwapi)

# Packaged (MSIX / sparse) File Explorer context-menu verbs (#48).
add_executable(pulse_packaged_ctx_test src/bench/packaged_ctx_test.cpp
    src/shell_host/packaged_ctx_handlers.cpp src/ipc/shell_client.cpp)
target_link_libraries(pulse_packaged_ctx_test PRIVATE ole32 oleaut32 shell32 uuid shlwapi bcrypt pulse_localization)
# A context-menu handler that never returns: pulse_shell recycles itself (#65).
add_executable(pulse_shell_recycle_test src/bench/shell_recycle_test.cpp src/ipc/shell_client.cpp)
target_link_libraries(pulse_shell_recycle_test PRIVATE ole32 shell32 uuid shlwapi bcrypt pulse_localization)

add_executable(pulse_ctx_handlers_test src/bench/ctx_handlers_test.cpp
    src/shell_host/ctx_handlers.cpp src/shell_host/packaged_ctx_handlers.cpp)
target_sources(pulse_ctx_handlers_test PRIVATE src/common/menu_icon.cpp)
target_link_libraries(pulse_ctx_handlers_test PRIVATE ole32 oleaut32 shell32 uuid shlwapi)

add_executable(pulse_start_pin_menu_test src/bench/start_pin_menu_test.cpp src/ipc/shell_client.cpp)
target_link_libraries(pulse_start_pin_menu_test PRIVATE ole32 shell32 uuid shlwapi bcrypt pulse_localization)

add_executable(pulse_isolated_start_pin_test src/bench/isolated_start_pin_test.cpp
    src/shell_host/isolated_start_pin.cpp src/shell_host/ctx_handlers.cpp
    src/shell_host/packaged_ctx_handlers.cpp)
target_sources(pulse_isolated_start_pin_test PRIVATE src/common/menu_icon.cpp)
target_link_libraries(pulse_isolated_start_pin_test PRIVATE ole32 shell32 uuid shlwapi advapi32)
add_dependencies(pulse_isolated_start_pin_test pulse_shell)
add_dependencies(pulse_start_pin_menu_test pulse_shell)

# Explorer parity diagnosis: native menu vs Pulse pipeline on the real machine.
add_executable(pulse_ctx_parity_probe src/bench/ctx_parity_probe.cpp
    src/shell_host/isolated_start_pin.cpp
    src/shell_host/ctx_handlers.cpp src/shell_host/packaged_ctx_handlers.cpp src/app/shell_verbs.cpp src/common/menu_icon.cpp
    src/app/context_menu_controller.cpp src/app/context_menu_fold.cpp src/app/menu_usage.cpp src/app/ctx_layout_cache.cpp src/app/context_menu_prefs.cpp
    src/app/builtin_menu_items.cpp src/bench/localization_test.rc)
# The localized string table: registry verbs without a label (print, runas,
# 打开方式) take Pulse's text, as in the app.
target_include_directories(pulse_ctx_parity_probe PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(pulse_ctx_parity_probe PRIVATE ole32 oleaut32 shell32 uuid shlwapi advapi32
    version user32 pulse_localization)
add_dependencies(pulse_ctx_parity_probe pulse_shell)

add_executable(pulse_integration src/integration_host/main.cpp src/app/shell_integration_registry.cpp
    src/app/system_ctx_registry.cpp)
target_link_libraries(pulse_integration PRIVATE advapi32 shell32 shlwapi ole32)
add_executable(pulse_system_ctx_test src/bench/system_ctx_test.cpp src/app/system_ctx_registry.cpp)
target_link_libraries(pulse_system_ctx_test PRIVATE advapi32 shell32 shlwapi ole32)

add_executable(pulse_open_request_pipe_test EXCLUDE_FROM_ALL
    src/bench/open_request_pipe_test.cpp src/app/open_request_pipe.cpp)
target_link_libraries(pulse_open_request_pipe_test PRIVATE advapi32)

add_executable(pulse_open_handoff_test src/bench/open_handoff_test.cpp src/app/single_instance_coordinator.cpp src/app/open_request_pipe.cpp src/app/this_pc_argument.cpp)
target_link_libraries(pulse_open_handoff_test PRIVATE user32 ole32 advapi32)

add_executable(pulse_integration_registry_test src/bench/integration_registry_test.cpp
    src/app/shell_integration_registry.cpp)
target_link_libraries(pulse_integration_registry_test PRIVATE advapi32 shlwapi)
target_compile_definitions(pulse_integration_registry_test PRIVATE PULSE_INTEGRATION_TEST=1)

add_executable(pulse_preview_handler_probe
    src/bench/preview_handler_probe.cpp
    src/ui/preview_handler_host.cpp)
target_compile_definitions(pulse_preview_handler_probe PRIVATE
    PULSE_PREVIEW_HANDLER_TESTING=1)
target_link_libraries(pulse_preview_handler_probe PRIVATE
    ole32 shell32 uuid shlwapi oleaut32 d2d1 gdi32 user32 dwmapi)

add_executable(pulse_preview_handler_pan_test src/bench/preview_handler_pan_test.cpp)
add_executable(pulse_directory_test src/bench/directory_regression_test.cpp)
add_executable(pulse_fs_audit_test src/bench/fs_audit_test.cpp)
target_link_libraries(pulse_fs_audit_test PRIVATE pulse_localization user32 shell32 shlwapi netapi32 advapi32)
add_executable(pulse_enum_benchmark_test src/bench/enum_benchmark_test.cpp)
target_link_libraries(pulse_enum_benchmark_test PRIVATE shell32 shlwapi)
add_executable(pulse_network_agent_client_test src/bench/network_agent_client_test.cpp
    src/index/network_agent_client.cpp)
target_link_libraries(pulse_network_agent_client_test PRIVATE shell32 advapi32)
target_link_libraries(pulse_directory_test PRIVATE pulse_localization user32 shell32 shlwapi netapi32)
add_executable(pulse_persistence_test src/bench/persistence_regression_test.cpp
    src/app/app_prefs.cpp src/app/places.cpp src/app/session_tab_model.cpp
    src/app/tab_group_model.cpp src/app/default_file_manager.cpp
    src/app/shell_integration_registry.cpp src/app/startup_launch.cpp
    src/app/folder_view_prefs.cpp src/app/folder_sort_prefs.cpp
    src/ui/view_layout.cpp src/fs/fs_enum.cpp src/app/entry_group.cpp src/app/tag_ads_sync.cpp)
target_link_libraries(pulse_persistence_test PRIVATE
    user32 shell32 ole32 uuid advapi32 shlwapi netapi32 pulse_localization)
# Multi-window M0: single-window session baseline (session v8 must keep it).
add_executable(pulse_session_window_test src/bench/session_window_test.cpp
    src/app/session.cpp src/app/session_tab_model.cpp src/app/tab_group_model.cpp src/app/window_identity.cpp
    src/app/app_model.cpp src/app/cloud_roots.cpp src/app/places.cpp src/app/entry_group.cpp src/app/tag_ads_sync.cpp
    src/app/pane_layout.cpp src/app/column_view_model.cpp src/app/search_query.cpp
    src/app/search_query_rewrite.cpp src/index/index_query.cpp src/index/search_kinds.cpp
    src/index/content_result_store.cpp src/fs/fs_enum.cpp src/ui/view_layout.cpp)
target_sources(pulse_session_window_test PRIVATE
    src/app/entry_sort.cpp src/app/git_status.cpp src/app/tag_query.cpp)
target_link_libraries(pulse_session_window_test PRIVATE
    user32 shell32 ole32 uuid advapi32 shlwapi netapi32 secur32 pulse_localization pulse_runtime_log pulse_sqlite)
# Source Control window, git layer: porcelain v2 parse, quoting, and stage /
# unstage / discard / commit / undo on fixture repos (argument: a bench_data folder).
add_executable(pulse_git_changes_test EXCLUDE_FROM_ALL src/bench/git_changes_test.cpp
    src/app/git_changes.cpp src/app/git_status.cpp src/bench/localization_test.rc)
set_property(SOURCE src/bench/localization_test.rc APPEND PROPERTY OBJECT_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/common/strings.rcinc"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/common/strings_zh_tw.rcinc")
target_link_libraries(pulse_git_changes_test PRIVATE user32 shell32 ole32 advapi32 pulse_localization)
target_compile_options(pulse_git_changes_test PRIVATE /W4 /permissive- /utf-8)
add_executable(pulse_git_extended_test EXCLUDE_FROM_ALL src/bench/git_extended_test.cpp
    src/app/git_branches.cpp src/app/git_history.cpp src/app/git_conflict.cpp
    src/app/git_changes.cpp src/app/git_status.cpp)
target_link_libraries(pulse_git_extended_test PRIVATE user32 shell32 ole32 advapi32 pulse_localization)
target_compile_options(pulse_git_extended_test PRIVATE /W4 /permissive- /utf-8)
# Multi-window M7h: a split tab dropped on a window's edge brings all its panes.
add_executable(pulse_pane_drop_test src/bench/pane_drop_test.cpp src/app/pane_drop.cpp
    src/app/session.cpp src/app/session_tab_model.cpp src/app/window_identity.cpp
    src/app/app_model.cpp src/app/cloud_roots.cpp src/app/places.cpp src/app/entry_group.cpp src/app/tag_ads_sync.cpp
    src/app/tab_group_model.cpp src/app/pane_layout.cpp src/app/column_view_model.cpp src/app/search_query.cpp
    src/app/search_query_rewrite.cpp src/index/index_query.cpp src/index/search_kinds.cpp
    src/index/content_result_store.cpp src/fs/fs_enum.cpp src/ui/view_layout.cpp)
target_link_libraries(pulse_pane_drop_test PRIVATE
    user32 shell32 ole32 uuid advapi32 shlwapi netapi32 secur32 pulse_localization pulse_runtime_log pulse_sqlite)
# Toolbar / chip / item menu: what a drive, a share or a Recycle Bin item can do.
add_executable(pulse_selection_caps_test src/bench/selection_caps_test.cpp
    src/app/app_model.cpp src/app/cloud_roots.cpp src/app/places.cpp src/app/entry_group.cpp src/app/tag_ads_sync.cpp
    src/app/pane_layout.cpp src/app/column_view_model.cpp src/app/search_query.cpp
    src/app/search_query_rewrite.cpp src/index/index_query.cpp src/index/search_kinds.cpp
    src/index/content_result_store.cpp src/fs/fs_enum.cpp src/ui/view_layout.cpp)
target_link_libraries(pulse_selection_caps_test PRIVATE
    user32 shell32 ole32 uuid advapi32 shlwapi netapi32 secur32 pulse_localization pulse_runtime_log pulse_sqlite)
# Multi-window M1: AppState's process-wide members alias one AppCore (compile-time checks).
add_executable(pulse_app_core_alias_test src/bench/app_core_alias_test.cpp)
target_include_directories(pulse_app_core_alias_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
add_executable(pulse_preview_handler_stale_test src/bench/preview_handler_stale_test.cpp
    src/ui/preview_handler_host.cpp)
target_compile_definitions(pulse_preview_handler_stale_test PRIVATE PULSE_PREVIEW_HANDLER_TESTING=1)
target_link_libraries(pulse_preview_handler_stale_test PRIVATE
    ole32 shell32 uuid shlwapi oleaut32 d2d1 gdi32 user32 advapi32 dwmapi)
target_link_libraries(pulse_preview_handler_pan_test PRIVATE gdi32 user32)

add_executable(pulse_material_test
    src/bench/window_material_test.cpp
    src/ui/window_material.cpp
    src/ui/typography.cpp
    src/ui/ui_compositor.cpp)
target_compile_definitions(pulse_material_test PRIVATE
    PULSE_WINDOW_MATERIAL_TESTING=1)
target_link_libraries(pulse_material_test PRIVATE
    d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 windowscodecs user32 gdi32
    comctl32 pulse_localization)
pulse_enable_lumatext(pulse_material_test)

# A swap chain that cannot be resized is rebuilt, never left without a target
# (white window after the monitor it was on went away).
add_executable(pulse_compositor_resize_test
    src/bench/compositor_resize_test.cpp
    src/ui/typography.cpp
    src/ui/ui_compositor.cpp)
target_link_libraries(pulse_compositor_resize_test PRIVATE
    d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 windowscodecs user32 gdi32
    comctl32 pulse_localization)
pulse_enable_lumatext(pulse_compositor_resize_test)

add_executable(pulse_extension_render_test src/bench/extension_render_test.cpp
    src/ui/typography.cpp src/ui/ui_compositor.cpp)
target_link_libraries(pulse_extension_render_test PRIVATE
    d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 windowscodecs user32 gdi32
    comctl32 pulse_localization)
pulse_enable_lumatext(pulse_extension_render_test)

add_executable(pulse_search_history_test
    src/bench/search_history_test.cpp
    src/app/search_history.cpp)

add_executable(pulse_app_controllers_test
    src/bench/app_controllers_test.cpp
    src/bench/localization_test.rc
    src/app/settings_controller.cpp
    src/app/shortcut_settings.cpp
    src/app/keymap.cpp
    src/app/system_ctx_model.cpp
    src/app/system_ctx_registry.cpp
    src/app/pack_installer.cpp
    src/app/update_installer.cpp
    src/app/update_transport.cpp
    src/app/context_menu_controller.cpp src/app/context_menu_fold.cpp src/app/menu_usage.cpp
    src/app/ctx_layout_cache.cpp
    src/app/session_tab_model.cpp
    src/app/tab_group_model.cpp
    src/app/single_instance_coordinator.cpp src/app/open_request_pipe.cpp
    src/app/tray_controller.cpp
    src/app/app_prefs.cpp
    src/app/default_file_manager.cpp
    src/app/shell_integration_registry.cpp
    src/app/shell_window_plan.cpp
    src/app/entry_group.cpp
    src/app/entry_sort.cpp
    src/app/folder_view_prefs.cpp
    src/app/folder_sort_prefs.cpp
    src/app/startup_location.cpp
    src/app/context_menu_prefs.cpp
    src/app/builtin_menu_items.cpp
    src/app/address_bar_command.cpp
    src/app/last_tab_close.cpp
    src/app/startup_launch.cpp
    src/ui/view_layout.cpp
    src/index/index_client.cpp
    src/index/index_purge.cpp
    src/index/network_agent_client.cpp)
target_compile_definitions(pulse_app_controllers_test PRIVATE PULSE_INTEGRATION_TEST=1)
target_include_directories(pulse_app_controllers_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(pulse_app_controllers_test PRIVATE
    user32 shell32 ole32 uuid advapi32 shlwapi version pulse_localization pulse_runtime_log bcrypt winhttp)

# Shell-only operations (recycle bin, Explorer verbs) go through pulse_shell.exe.
# Copy/move use the in-process scheduler plus CopyFile2.
# Filename search goes through Pulse.Index.exe (never Engine::Start in the UI).
if(TARGET pulse AND TARGET pulse_shell)
    add_dependencies(pulse pulse_shell)
endif()
if(TARGET pulse AND TARGET pulse_integration)
    add_dependencies(pulse pulse_integration)
endif()
if(TARGET pulse AND TARGET pulse_preview)
    add_dependencies(pulse pulse_preview)
endif()
if(TARGET pulse AND TARGET pulse_index)
    add_dependencies(pulse pulse_index)
endif()
if(TARGET pulse_ops_test AND TARGET pulse_shell)
    add_dependencies(pulse_ops_test pulse_shell)
    add_dependencies(pulse_file_picker_operations_test pulse_shell)
    add_dependencies(pulse_rename_ops_test pulse_shell)
    add_dependencies(pulse_create_rename_intent_test pulse_shell)
    add_dependencies(pulse_file_lock_test pulse_shell)
    add_dependencies(pulse_packaged_ctx_test pulse_shell)
    add_dependencies(pulse_shell_recycle_test pulse_shell)
endif()

# Headless modal lifecycle checks: no screenshots and no foreground activation.
add_executable(pulse_dialog_close_test src/bench/dialog_close_test.cpp src/ui/dialog_lifecycle.cpp)
target_compile_features(pulse_dialog_close_test PRIVATE cxx_std_20)
target_compile_options(pulse_dialog_close_test PRIVATE /W4 /permissive- /utf-8)
target_compile_definitions(pulse_dialog_close_test PRIVATE UNICODE _UNICODE NOMINMAX)
target_link_libraries(pulse_dialog_close_test PRIVATE dwmapi user32)

add_executable(pulse_dialog_jump_popup_test EXCLUDE_FROM_ALL src/bench/dialog_jump_popup_test.cpp)
if(MSVC)
    # Compile the real hook/dispatch code with a controlled foreground reading.
    # Run via PickerMatrixDesktop; the test refuses the interactive desktop.
    add_executable(pulse_dialog_jump_activation_order_test EXCLUDE_FROM_ALL
        src/bench/dialog_jump_activation_order_test.cpp
        $<FILTER:$<TARGET_OBJECTS:pulse>,EXCLUDE,dialog_jump\\.cpp\\.obj$>)
    target_link_libraries(pulse_dialog_jump_activation_order_test PRIVATE "$<TARGET_PROPERTY:pulse,LINK_LIBRARIES>")
    target_include_directories(pulse_dialog_jump_activation_order_test PRIVATE "$<TARGET_PROPERTY:pulse,INCLUDE_DIRECTORIES>")
    target_compile_definitions(pulse_dialog_jump_activation_order_test PRIVATE "$<TARGET_PROPERTY:pulse,COMPILE_DEFINITIONS>")
    target_link_options(pulse_dialog_jump_activation_order_test PRIVATE "$<TARGET_PROPERTY:pulse,LINK_OPTIONS>")
    target_compile_options(pulse_dialog_jump_activation_order_test PRIVATE /W4 /permissive- /utf-8)
endif()
target_compile_options(pulse_dialog_jump_popup_test PRIVATE /W4 /permissive- /utf-8)
add_executable(pulse_drag_layout_test EXCLUDE_FROM_ALL src/bench/drag_layout_test.cpp)
target_compile_options(pulse_drag_layout_test PRIVATE /W4 /permissive- /utf-8)

add_executable(pulse_child_edit_test
    src/bench/child_edit_test.cpp src/bench/child_edit_test.rc
    src/ui/typography.cpp src/ui/ui_compositor.cpp src/ui/edit_host.cpp)
target_compile_options(pulse_child_edit_test PRIVATE /W4 /permissive- /utf-8)
target_compile_definitions(pulse_child_edit_test PRIVATE PULSE_TEST_LUMATEXT_INIT_FAILURE=1)
target_link_options(pulse_child_edit_test PRIVATE /MANIFEST:NO)
target_link_libraries(pulse_child_edit_test PRIVATE
    d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 windowscodecs user32 gdi32 comctl32 pulse_localization)
pulse_enable_lumatext(pulse_child_edit_test)

# Focused folder change tracking regression tests.
add_executable(pulse_change_tracking_polling_test src/bench/change_tracking_polling_test.cpp)
target_link_libraries(pulse_change_tracking_polling_test PRIVATE user32)
add_executable(pulse_change_tracking_test src/bench/change_tracking_test.cpp src/index/change_tracking.cpp)
add_executable(pulse_change_tracking_memory_test src/bench/change_tracking_memory_test.cpp)
add_executable(pulse_change_feed_memory_test src/bench/change_feed_memory_test.cpp)
add_executable(pulse_usn_packet_queue_test src/bench/usn_packet_queue_test.cpp)
add_executable(pulse_change_tracking_client_test src/bench/change_tracking_client_test.cpp)
target_link_libraries(pulse_change_tracking_client_test PRIVATE pulse_fs_watch)
add_executable(pulse_global_search_hotkey_test src/bench/global_search_hotkey_test.cpp src/app/global_search_hotkey.cpp)
target_link_libraries(pulse_global_search_hotkey_test PRIVATE user32)
add_executable(pulse_quick_jump_test src/bench/quick_jump_test.cpp src/app/double_ctrl.cpp src/app/jump_match.cpp src/app/jump_history.cpp src/app/app_catalog.cpp
    src/index/filename_pinyin.cpp src/index/index_query.cpp src/index/search_kinds.cpp)
target_link_libraries(pulse_quick_jump_test PRIVATE user32 shell32 ole32 uuid)
add_executable(pulse_frame_pump_test src/bench/frame_pump_test.cpp src/app/frame_pump.cpp)
target_link_libraries(pulse_frame_pump_test PRIVATE dwmapi user32)

# Search enhancement: native pinyin data and per-user full-text index.
# Mapping remains disabled by default. Only the short-lived task snapshot opts
# into a RAM-budgeted mapping; the 2 GiB default cap cannot cover large caches.
# Size trims: no SQL JSON functions, extensions, shared cache, column decltype
# or deprecated APIs are used anywhere.
set(PULSE_SQLITE_DEFINITIONS SQLITE_THREADSAFE=1 SQLITE_DQS=0 SQLITE_MAX_MMAP_SIZE=17179869184LL
    SQLITE_OMIT_JSON SQLITE_OMIT_LOAD_EXTENSION SQLITE_OMIT_SHARED_CACHE SQLITE_OMIT_DECLTYPE
    SQLITE_OMIT_DEPRECATED)
add_library(pulse_sqlite STATIC third_party/sqlite/sqlite3.c)
target_compile_definitions(pulse_sqlite PRIVATE SQLITE_ENABLE_FTS5 ${PULSE_SQLITE_DEFINITIONS})
target_include_directories(pulse_sqlite PUBLIC third_party/sqlite)
# pulse.exe only spools content results and reads the legacy configuration
# tables; the FTS5 index lives in Pulse.Index.exe.
add_library(pulse_sqlite_core STATIC third_party/sqlite/sqlite3.c)
target_compile_definitions(pulse_sqlite_core PRIVATE ${PULSE_SQLITE_DEFINITIONS})
target_include_directories(pulse_sqlite_core PUBLIC third_party/sqlite)
# Off the hot path in pulse.exe (spooling, legacy tables): build it for size.
# /Os, /Oi- and /Ob1 rather than /O1, which would draw D9025 against /O2; the
# explicit /Ob2 of the default C release flags goes for the same reason (/O2
# implies it).
string(REPLACE "/Ob2" "" CMAKE_C_FLAGS_RELEASE "${CMAKE_C_FLAGS_RELEASE}")
target_compile_options(pulse_sqlite_core PRIVATE /Os /Oi- /Ob1)
set_source_files_properties(third_party/sqlite/sqlite3.c PROPERTIES COMPILE_OPTIONS "/W0;/TC")

add_executable(pulse_filename_pinyin_test
    src/bench/filename_pinyin_test.cpp src/index/index_query.cpp src/index/search_kinds.cpp)
add_executable(pulse_recycle_search_test
    src/bench/recycle_search_test.cpp src/index/index_query.cpp src/index/search_kinds.cpp)
add_executable(pulse_index_pinyin_test
    src/bench/index_pinyin_test.cpp src/index/index_engine.cpp
    src/index/change_tracking.cpp src/index/index_visibility.cpp src/index/index_config.cpp
    src/index/index_query.cpp src/index/search_kinds.cpp src/index/index_mft.cpp
    src/index/index_paths.cpp src/index/index_delta.cpp src/index/index_shard.cpp src/fs/fs_enum.cpp)
target_link_libraries(pulse_index_pinyin_test PRIVATE advapi32 shlwapi ole32 shell32 netapi32 mpr pulse_localization)
foreach(folder_size_target pulse_index pulse_index_engine_test pulse_index_pinyin_test)
    target_sources(${folder_size_target} PRIVATE src/index/index_folder_sizes.cpp src/index/index_volume_walk.cpp)
    target_link_libraries(${folder_size_target} PRIVATE cfgmgr32)
endforeach()

foreach(search_target pulse_content pulse_content_search_test)
    target_sources(${search_target} PRIVATE src/index/content_index.cpp)
    target_link_libraries(${search_target} PRIVATE pulse_sqlite)
endforeach()
target_link_libraries(pulse PRIVATE pulse_sqlite_core)
target_sources(pulse_content_search_test PRIVATE src/index/index_query.cpp src/index/search_kinds.cpp)
get_property(search_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(search_target IN LISTS search_targets)
    get_target_property(search_sources ${search_target} SOURCES)
    if("${search_sources}" MATCHES "index_query\\.cpp" AND NOT "${search_sources}" MATCHES "filename_pinyin\\.cpp")
        target_sources(${search_target} PRIVATE src/index/filename_pinyin.cpp)
    endif()
    if("${search_sources}" MATCHES "index_engine\\.cpp")
        if(NOT "${search_sources}" MATCHES "index_engine_pinyin\\.cpp")
            target_sources(${search_target} PRIVATE src/index/index_engine_pinyin.cpp)
            target_include_directories(${search_target} PRIVATE "${CMAKE_BINARY_DIR}/generated")
        endif()
        if(NOT "${search_sources}" MATCHES "filename_timing\\.cpp")
            target_sources(${search_target} PRIVATE src/index/filename_timing.cpp)
        endif()
    endif()
endforeach()
add_executable(pulse_content_index_test src/bench/content_index_test.cpp src/bench/content_instant_test.cpp
    src/index/content_instant_session.cpp
    src/index/content_index.cpp src/index/content_search.cpp src/index/content_search_client.cpp
    src/index/index_query.cpp src/index/search_kinds.cpp src/index/filename_pinyin.cpp)
target_link_libraries(pulse_content_index_test PRIVATE pulse_sqlite pulse_text bcrypt ole32)
add_dependencies(pulse_content_index_test pulse_index pulse_content)
add_executable(pulse_search_enhancement_ui_test src/bench/search_enhancement_ui_test.cpp
    src/ui/name_highlight.cpp src/app/search_query.cpp src/app/search_query_rewrite.cpp src/index/index_query.cpp
    src/index/search_kinds.cpp src/index/filename_pinyin.cpp)

add_executable(pulse_search_query_preservation_test
    src/bench/search_query_preservation_test.cpp
    src/app/search_query.cpp src/app/search_query_rewrite.cpp
    src/index/index_query.cpp src/index/search_kinds.cpp src/index/filename_pinyin.cpp)

foreach(paged_target pulse_content_search_test pulse_content_index_test)
    if(TARGET ${paged_target})
        target_sources(${paged_target} PRIVATE src/index/content_result_store.cpp)
        target_link_libraries(${paged_target} PRIVATE pulse_sqlite)
    endif()
endforeach()

add_executable(pulse_content_paging_test src/bench/content_paging_test.cpp
    src/index/content_result_store.cpp src/index/content_index.cpp src/index/content_search.cpp
    src/index/content_search_client.cpp src/index/index_query.cpp src/index/search_kinds.cpp src/index/filename_pinyin.cpp)
target_link_libraries(pulse_content_paging_test PRIVATE pulse_sqlite pulse_text bcrypt ole32)
add_dependencies(pulse_content_paging_test pulse_index pulse_content)

foreach(content_client_target pulse pulse_content_search_test pulse_content_index_test pulse_content_paging_test)
    target_sources(${content_client_target} PRIVATE src/index/content_search_session.cpp)
endforeach()

# Document parsers never load into the UI or the persistent index writer.
add_executable(pulse_content_session_office_cache_test src/bench/content_session_office_cache_test.cpp)
target_link_libraries(pulse_content_session_office_cache_test PRIVATE advapi32)

add_library(pulse_document_reader STATIC src/index/document_reader.cpp)
target_link_libraries(pulse_document_reader PUBLIC pulse_text shell32 ole32 pulse_runtime_log)
add_executable(pulse_document src/index/document_host_main.cpp
    src/index/document_filter.cpp src/index/office_ooxml.cpp src/index/pdfium_text.cpp)
add_custom_command(TARGET pulse_document POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${PULSE_PDFIUM_ROOT}/bin/pdfium.dll" "$<TARGET_FILE_DIR:pulse_document>/pdfium.dll"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${PULSE_PDFIUM_ROOT}/licenses" "$<TARGET_FILE_DIR:pulse_document>/licenses/PDFium"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${PULSE_PDFIUM_ROOT}/LICENSE" "$<TARGET_FILE_DIR:pulse_document>/licenses/PDFium/binary-distribution.txt")
set_target_properties(pulse_document PROPERTIES OUTPUT_NAME "Pulse.Document")
target_link_libraries(pulse_document PRIVATE ole32 uuid xmllite shlwapi advapi32)
add_executable(pulse_pdf_bench src/bench/pdf_bench.cpp)
add_executable(pulse_document_admission_test src/bench/document_admission_test.cpp)
add_executable(pulse_document_failure_fixture src/bench/document_failure_host.cpp)
add_executable(pulse_document_pool_bench src/bench/document_pool_bench.cpp)
target_link_libraries(pulse_document_pool_bench PRIVATE pulse_document_reader psapi)
add_dependencies(pulse_document_pool_bench pulse_document)
target_link_libraries(pulse_pdf_bench PRIVATE pulse_document_reader ole32 psapi)
add_dependencies(pulse_pdf_bench pulse_document)
pulse_add_version_resource(pulse_document "Pulse document text extractor" "Pulse.Document" "Pulse.Document.exe")
foreach(document_target pulse pulse_content pulse_content_search_test pulse_content_index_test pulse_content_paging_test)
    target_link_libraries(${document_target} PRIVATE pulse_document_reader)
    add_dependencies(${document_target} pulse_document)
endforeach()
target_include_directories(pulse_document PRIVATE "${CMAKE_BINARY_DIR}/generated")

# A single signed catalog for keyword, semantic and OCR search.
include(cmake/SearchPack.cmake)
add_executable(pulse_pack_catalog src/build_tools/pack_catalog_tool.cpp)
target_link_libraries(pulse_pack_catalog PRIVATE cabinet bcrypt)
set(PULSE_CONTENT_PACK_DIR "${CMAKE_BINARY_DIR}/content-pack")
set(PULSE_CONTENT_PACK_CATALOG "${CMAKE_BINARY_DIR}/generated/content_pack_catalog.h")
add_custom_command(OUTPUT "${PULSE_CONTENT_PACK_CATALOG}"
    COMMAND pulse_pack_catalog --key content --symbol Content --version "${PULSE_VERSION}"
        --channel "${PULSE_CONTENT_PACK_CHANNEL}"
        --base-url "https://github.com/jimmgreen/pulse/releases/download/v${PULSE_VERSION}/"
        --out-dir "${PULSE_CONTENT_PACK_DIR}" --header "${PULSE_CONTENT_PACK_CATALOG}"
        "$<TARGET_FILE:pulse_content>" "$<TARGET_FILE:pulse_document>" ${PULSE_SEARCH_ASSETS}
    DEPENDS pulse_pack_catalog pulse_content pulse_document pulse_search_assets ${PULSE_SEARCH_ASSETS}
        "$<TARGET_FILE:pulse_content>" "$<TARGET_FILE:pulse_document>"
    COMMENT "Content enhancement pack catalog"
    VERBATIM)
add_custom_target(pulse_content_pack DEPENDS "${PULSE_CONTENT_PACK_CATALOG}")
foreach(pack_test content_pack_test search_pack_test)
    add_executable(pulse_${pack_test} src/bench/${pack_test}.cpp src/app/content_pack.cpp
        src/app/pack_installer.cpp src/app/update_installer.cpp src/app/update_transport.cpp
        src/app/update_download_cleanup.cpp)
    target_include_directories(pulse_${pack_test} PRIVATE "${CMAKE_BINARY_DIR}/generated")
    target_link_libraries(pulse_${pack_test} PRIVATE pulse_runtime_log bcrypt cabinet shell32 user32 winhttp crypt32 advapi32)
endforeach()
target_compile_definitions(pulse_content_pack_test PRIVATE PULSE_CONTENT_PACK_NO_CATALOG=1)
add_dependencies(pulse_content_pack_test pulse_pack_catalog)
add_dependencies(pulse_search_pack_test pulse_content_pack)
if(TARGET pulse)
    add_dependencies(pulse pulse_content_pack)
    target_sources(pulse PRIVATE "${PULSE_CONTENT_PACK_CATALOG}")
    target_include_directories(pulse PRIVATE "${CMAKE_BINARY_DIR}/generated")
endif()

# The AI enhancement pack: Pulse.AI.exe as an LZMS release asset in
# build/ai-pack and the catalog pulse.exe checks it against, like the content
# pack above (same channel, same release).
set(PULSE_AI_PACK_DIR "${CMAKE_BINARY_DIR}/ai-pack")
set(PULSE_AI_PACK_CATALOG "${CMAKE_BINARY_DIR}/generated/ai_pack_catalog.h")
add_custom_command(OUTPUT "${PULSE_AI_PACK_CATALOG}"
    COMMAND pulse_pack_catalog --key ai --symbol Ai --version "${PULSE_VERSION}"
        --channel "${PULSE_CONTENT_PACK_CHANNEL}"
        --base-url "https://github.com/jimmgreen/pulse/releases/download/v${PULSE_VERSION}/"
        --out-dir "${PULSE_AI_PACK_DIR}" --header "${PULSE_AI_PACK_CATALOG}"
        "$<TARGET_FILE:pulse_ai>"
    DEPENDS pulse_pack_catalog pulse_ai "$<TARGET_FILE:pulse_ai>"
    COMMENT "AI enhancement pack catalog"
    VERBATIM)
add_custom_target(pulse_ai_pack DEPENDS "${PULSE_AI_PACK_CATALOG}")
add_executable(pulse_ai_pack_test src/bench/ai_pack_test.cpp src/app/ai_pack.cpp src/app/content_pack.cpp
    src/app/pack_installer.cpp src/app/update_installer.cpp src/app/update_transport.cpp
    src/app/update_download_cleanup.cpp)
target_compile_definitions(pulse_ai_pack_test PRIVATE PULSE_AI_PACK_NO_CATALOG=1 PULSE_CONTENT_PACK_NO_CATALOG=1)
target_include_directories(pulse_ai_pack_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(pulse_ai_pack_test PRIVATE pulse_runtime_log bcrypt cabinet shell32 user32 winhttp crypt32 advapi32)
add_dependencies(pulse_ai_pack_test pulse_pack_catalog pulse_ai)
if(TARGET pulse)
    add_dependencies(pulse pulse_ai_pack)
    target_sources(pulse PRIVATE "${PULSE_AI_PACK_CATALOG}" src/common/json_value.cpp)
endif()

# The AI tool broker (pipe, permissions, ai.json, activity log) and its JSON DOM.
add_executable(pulse_ai_json_test src/bench/ai_json_test.cpp src/common/json_value.cpp)
# Thinking per model (levels, snapping, request fields) and ai.json assistant.thinking.
add_executable(pulse_model_thinking_test src/bench/model_thinking_test.cpp src/app/ai_providers.cpp
    src/app/ai_settings.cpp src/common/json_value.cpp)
target_link_libraries(pulse_model_thinking_test PRIVATE pulse_localization pulse_runtime_log shell32 advapi32)
# Web search, SSRF URL guard, HTML extraction, native search payload & SSE citation parsing.
add_executable(pulse_ai_web_search_test src/bench/ai_web_search_test.cpp src/app/ai_web_search.cpp
    src/app/ai_providers.cpp src/app/ai_settings.cpp src/app/ai_model_stream.cpp src/common/json_value.cpp)
target_compile_options(pulse_ai_web_search_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(pulse_ai_web_search_test PRIVATE pulse_localization pulse_runtime_log winhttp ws2_32 shell32 advapi32)
# Batch 2: full-text content search arguments, query compilation, chips, and local doc matching.
add_executable(pulse_ai_search_spec_test src/bench/ai_search_spec_test.cpp src/app/ai_search_spec.cpp
    src/app/ai_tools_fs.cpp src/app/search_query.cpp src/app/search_query_rewrite.cpp src/app/zip_compress.cpp
    src/index/index_query.cpp src/index/search_kinds.cpp src/index/filename_pinyin.cpp src/common/json_value.cpp)
target_compile_options(pulse_ai_search_spec_test PRIVATE /W4 /permissive- /utf-8)
target_include_directories(pulse_ai_search_spec_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(pulse_ai_search_spec_test PRIVATE pulse_localization pulse_runtime_log pulse_document_reader pulse_text shell32 ole32 uuid version advapi32)
# Batches 3 & 4: local document reading (attachments/read_file) and WIC multimodal vision encoding.
add_executable(pulse_ai_attach_vision_test src/bench/ai_attach_vision_test.cpp src/app/ai_file_reader.cpp
    src/app/ai_vision.cpp src/app/ai_tools_fs.cpp src/app/zip_compress.cpp src/common/json_value.cpp)
target_compile_options(pulse_ai_attach_vision_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(pulse_ai_attach_vision_test PRIVATE pulse_localization pulse_runtime_log pulse_document_reader pulse_text windowscodecs ole32 oleaut32 shell32 uuid version advapi32)
# Batch 5: context compaction and local habit memory store.
add_executable(pulse_ai_context_memory_test src/bench/ai_context_memory_test.cpp src/app/ai_context_memory.cpp
    src/common/json_value.cpp)
target_compile_options(pulse_ai_context_memory_test PRIVATE /W4 /permissive- /utf-8)
# Batch 6: archive inspect, Zip-Slip guarded extract, and folder comparison.
add_executable(pulse_ai_archive_compare_test src/bench/ai_archive_compare_test.cpp src/app/ai_archive_tools.cpp
    src/app/ai_tools_fs.cpp src/app/zip_compress.cpp src/common/json_value.cpp)
target_compile_options(pulse_ai_archive_compare_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(pulse_ai_archive_compare_test PRIVATE shell32 ole32 uuid version advapi32)
if(TARGET pulse_native)  # its zip round trips run the Rust writer
    target_link_libraries(pulse_ai_archive_compare_test PRIVATE pulse_archive)
    add_dependencies(pulse_ai_archive_compare_test pulse_native_cargo)
endif()
# Batch 7: Anthropic /v1/messages + Prompt Caching, workflows store, ai.json mcp_servers, live stdio MCP client.
add_executable(pulse_ai_batch7_test src/bench/ai_batch7_test.cpp src/app/ai_model_stream.cpp
    src/app/ai_workflow_store.cpp src/app/ai_mcp_client.cpp src/app/ai_settings.cpp src/common/json_value.cpp)
target_compile_options(pulse_ai_batch7_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(pulse_ai_batch7_test PRIVATE winhttp shell32 advapi32)
# Pulse 助手's saved conversations (历史对话): files, list, rename, pin, purge.
add_executable(pulse_ai_chat_store_test src/bench/ai_chat_store_test.cpp src/app/ai_chat_store.cpp src/app/ai_providers.cpp
    src/app/ai_settings.cpp src/common/json_value.cpp)
target_link_libraries(pulse_ai_chat_store_test PRIVATE pulse_localization pulse_runtime_log shell32 advapi32)
add_executable(pulse_drive_capacity_test src/bench/drive_capacity_test.cpp src/bench/localization_test.rc)
target_link_libraries(pulse_drive_capacity_test PRIVATE pulse_localization)
add_executable(pulse_preview_sizing_test src/bench/preview_sizing_test.cpp)
add_executable(pulse_media_folder_test src/bench/media_folder_test.cpp src/app/entry_group.cpp src/app/entry_sort.cpp)
target_link_libraries(pulse_media_folder_test PRIVATE pulse_localization shlwapi)
add_executable(pulse_ai_broker_test src/bench/ai_broker_test.cpp src/app/ai_broker.cpp src/app/ai_settings.cpp
    src/app/ai_status.cpp src/app/ai_activity_log.cpp src/app/ai_pack.cpp src/app/content_pack.cpp src/app/pack_installer.cpp
    src/app/update_installer.cpp src/app/update_transport.cpp src/app/update_download_cleanup.cpp
    src/common/json_value.cpp)
target_compile_definitions(pulse_ai_broker_test PRIVATE PULSE_AI_PACK_NO_CATALOG=1 PULSE_CONTENT_PACK_NO_CATALOG=1)
target_include_directories(pulse_ai_broker_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(pulse_ai_broker_test PRIVATE pulse_runtime_log bcrypt cabinet shell32 user32 winhttp crypt32 advapi32)
add_dependencies(pulse_ai_broker_test pulse_ai)

# Pulse.AI.exe --mcp and pulse.exe --mcp-stdio over real pipes, against a
# broker in the test; installs this build's real AI pack into a scratch
# LOCALAPPDATA for the launcher, so it needs pulse, pulse_ai and the pack.
add_executable(pulse_ai_mcp_test src/bench/ai_mcp_test.cpp src/app/ai_broker.cpp src/app/ai_settings.cpp
    src/app/ai_activity_log.cpp src/app/content_pack.cpp src/app/pack_installer.cpp src/app/update_installer.cpp
    src/app/update_transport.cpp src/app/update_download_cleanup.cpp src/common/json_value.cpp)
target_sources(pulse_ai_mcp_test PRIVATE src/app/extensions/developer_contract.cpp
    src/app/extensions/developer_tools.cpp src/app/extensions/manifest.cpp)
target_compile_definitions(pulse_ai_mcp_test PRIVATE PULSE_CONTENT_PACK_NO_CATALOG=1)
target_include_directories(pulse_ai_mcp_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(pulse_ai_mcp_test PRIVATE pulse_runtime_log bcrypt cabinet shell32 user32 winhttp crypt32 advapi32)
add_dependencies(pulse_ai_mcp_test pulse_ai pulse_ai_pack)
if(TARGET pulse)
    add_dependencies(pulse_ai_mcp_test pulse)
endif()

# Focused MCP transport checks without packaging or rebuilding the GUI.
get_target_property(_extension_mcp_sources pulse_ai_mcp_test SOURCES)
add_executable(pulse_extension_mcp_test ${_extension_mcp_sources})
target_compile_definitions(pulse_extension_mcp_test PRIVATE PULSE_CONTENT_PACK_NO_CATALOG=1 PULSE_EXTENSION_MCP_ONLY=1)
target_include_directories(pulse_extension_mcp_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(pulse_extension_mcp_test PRIVATE pulse_runtime_log bcrypt cabinet shell32 user32 winhttp crypt32 advapi32)
add_dependencies(pulse_extension_mcp_test pulse_ai)

# The AI tools' file system side (list, properties, search planning, zip) on
# fixtures under bench_data.
add_executable(pulse_ai_tools_test src/bench/ai_tools_test.cpp src/app/ai_tools_fs.cpp src/app/zip_compress.cpp
    src/common/json_value.cpp)
target_include_directories(pulse_ai_tools_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(pulse_ai_tools_test PRIVATE shell32 ole32 uuid version)
if(TARGET pulse_native)
    target_link_libraries(pulse_ai_tools_test PRIVATE pulse_archive)
    add_dependencies(pulse_ai_tools_test pulse_native_cargo)
endif()

add_executable(pulse_office_ooxml_test src/bench/office_ooxml_test.cpp src/index/office_ooxml.cpp)
target_include_directories(pulse_office_ooxml_test PRIVATE src)
target_link_libraries(pulse_office_ooxml_test PRIVATE ole32 uuid xmllite)
add_executable(pulse_office_index_test src/bench/office_index_test.cpp
    src/index/content_index.cpp src/index/content_search.cpp src/index/content_result_store.cpp
    src/index/index_query.cpp src/index/search_kinds.cpp src/index/filename_pinyin.cpp)
target_link_libraries(pulse_office_index_test PRIVATE pulse_document_reader pulse_sqlite ole32 uuid bcrypt psapi)
add_dependencies(pulse_office_index_test pulse_document)
add_library(pulse_content_task STATIC src/index/content_task_search.cpp src/index/text_task_reader.cpp src/index/content_timing.cpp)
target_link_libraries(pulse_content_task PUBLIC pulse_document_reader pulse_text)
add_executable(pulse_content_timing_test src/bench/content_timing_test.cpp src/index/content_timing.cpp)
add_executable(pulse_text_task_test src/bench/text_task_reader_test.cpp src/index/text_task_reader.cpp)
target_link_libraries(pulse_text_task_test PRIVATE pulse_text)
foreach(task_target pulse_content pulse_content_search_test pulse_content_index_test pulse_content_paging_test pulse_office_index_test)
    target_link_libraries(${task_target} PRIVATE pulse_content_task)
endforeach()

add_library(pulse_fs_watch STATIC src/fs/fs_watch.cpp src/fs/fs_enum.cpp)
target_link_libraries(pulse_fs_watch PUBLIC shell32 shlwapi netapi32 cfgmgr32 pulse_localization)
add_executable(pulse_bitlocker_volume_test src/bench/bitlocker_volume_test.cpp)
target_link_libraries(pulse_bitlocker_volume_test PRIVATE pulse_fs_watch)
add_executable(pulse_watch_lease_test src/bench/watch_lease_test.cpp)
target_link_libraries(pulse_watch_lease_test PRIVATE pulse_fs_watch)
add_executable(pulse_bitlocker_unlock_test src/bench/bitlocker_unlock_test.cpp src/app/bitlocker_unlock.cpp)
target_link_libraries(pulse_bitlocker_unlock_test PRIVATE shell32 ole32 user32)
foreach(watch_target pulse pulse_index pulse_content pulse_content_search_test pulse_content_index_test pulse_content_paging_test pulse_office_index_test)
    target_link_libraries(${watch_target} PRIVATE pulse_fs_watch)
endforeach()

# Configuration storage is shared without linking the body extraction engine into the UI.
get_property(configuration_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(configuration_target IN LISTS configuration_targets)
    get_target_property(configuration_sources ${configuration_target} SOURCES)
    if("${configuration_sources}" MATCHES "content_(index|search_client)\\.cpp" AND NOT "${configuration_sources}" MATCHES "content_configuration\\.cpp")
        target_sources(${configuration_target} PRIVATE src/index/content_configuration.cpp)
    endif()
endforeach()

# Opt-in integration fixture: real view model/renderer, isolated preferences, no installer execution.
option(PULSE_BUILD_PROGRESS_UI_TESTS "Build the content/update status-bar renderer fixture" OFF)

# Focused cross-volume WAL replay regression, sharing the engine fixture dependencies.
get_target_property(delta_replay_sources pulse_index_engine_test SOURCES)
list(REMOVE_ITEM delta_replay_sources src/bench/index_engine_test.cpp)
get_target_property(delta_replay_libraries pulse_index_engine_test LINK_LIBRARIES)
add_executable(pulse_index_delta_replay_test src/bench/index_delta_replay_test.cpp ${delta_replay_sources})
add_executable(pulse_index_volume_pause_test src/bench/index_volume_pause_test.cpp ${delta_replay_sources})
target_link_libraries(pulse_index_volume_pause_test PRIVATE ${delta_replay_libraries} pulse_runtime_log)
foreach(pause_property INCLUDE_DIRECTORIES COMPILE_DEFINITIONS LINK_OPTIONS)
    get_target_property(pause_value pulse_index_engine_test ${pause_property})
    if(pause_value)
        set_property(TARGET pulse_index_volume_pause_test PROPERTY ${pause_property} "${pause_value}")
    endif()
endforeach()
target_link_libraries(pulse_index_delta_replay_test PRIVATE ${delta_replay_libraries})
foreach(delta_replay_property INCLUDE_DIRECTORIES COMPILE_DEFINITIONS LINK_OPTIONS)
    get_target_property(delta_replay_value pulse_index_engine_test ${delta_replay_property})
    if(delta_replay_value)
        set_property(TARGET pulse_index_delta_replay_test PROPERTY ${delta_replay_property} "${delta_replay_value}")
    endif()
endforeach()

add_executable(pulse_runtime_log_test src/bench/runtime_log_test.cpp)
add_executable(pulse_win_e_context_test EXCLUDE_FROM_ALL src/bench/win_e_context_test.cpp src/app/win_e_context.cpp)
target_link_libraries(pulse_win_e_context_test PRIVATE pulse_runtime_log user32 advapi32)
add_executable(pulse_win_e_trace_test EXCLUDE_FROM_ALL src/bench/win_e_trace_test.cpp src/app/win_e_trace.cpp src/app/win_e_context.cpp)
target_link_libraries(pulse_win_e_trace_test PRIVATE pulse_runtime_log user32 advapi32)


add_executable(pulse_elevated_transfer_test src/bench/elevated_transfer_test.cpp src/ops/elevated_transfer.cpp)
target_link_libraries(pulse_elevated_transfer_test PRIVATE ole32 shell32 uuid advapi32)
add_executable(pulse_preview_resource_probe src/bench/preview_resource_probe.cpp)
target_link_libraries(pulse_preview_resource_probe PRIVATE psapi)
add_executable(pulse_pdf_budget_test src/bench/pdf_budget_test.cpp src/preview_host/pdf_raster.cpp)
target_link_libraries(pulse_pdf_budget_test PRIVATE psapi)
add_executable(pulse_preview_perf_property_test src/bench/preview_perf_property_test.cpp src/preview_host/pdf_raster.cpp)
target_link_libraries(pulse_preview_perf_property_test PRIVATE psapi ole32 gdi32 shlwapi advapi32)
add_dependencies(pulse_preview_perf_property_test pulse_preview)
target_link_libraries(pulse_runtime_log_test PRIVATE pulse_crash_reporter)
add_executable(pulse_diagnostics_export_test src/bench/diagnostics_export_test.cpp)
target_link_libraries(pulse_diagnostics_export_test PRIVATE pulse_crash_reporter)
# Standalone fixtures compile these instrumented modules directly.
add_library(pulse_image_neighbor_launch STATIC src/ops/image_neighbor_launch.cpp src/ops/photos_protocol_launch.cpp)
target_link_libraries(pulse_image_neighbor_launch PUBLIC runtimeobject user32 shell32 shlwapi ole32 uuid pulse_runtime_log)
add_executable(pulse_hover_motion_test EXCLUDE_FROM_ALL src/bench/hover_motion_test.cpp)
target_link_libraries(pulse_hover_motion_test PRIVATE user32)
add_executable(pulse_photos_protocol_launch_test EXCLUDE_FROM_ALL src/bench/photos_protocol_launch_test.cpp)
target_link_libraries(pulse_photos_protocol_launch_test PRIVATE pulse_image_neighbor_launch)
add_executable(pulse_image_open_test EXCLUDE_FROM_ALL src/bench/image_open_test.cpp src/ops/shell_command.cpp)
target_link_libraries(pulse_image_open_test PRIVATE pulse_image_neighbor_launch shell32 user32)
add_executable(pulse_open_item_directory_test EXCLUDE_FROM_ALL src/bench/open_item_directory_test.cpp)
get_property(runtime_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(runtime_target IN LISTS runtime_targets)
    get_target_property(runtime_sources ${runtime_target} SOURCES)
    if("${runtime_sources}" MATCHES "ops_manager\\.cpp")
        target_link_libraries(${runtime_target} PRIVATE pulse_virtual_disk)
        if(NOT "${runtime_sources}" MATCHES "elevated_transfer\\.cpp")
            target_sources(${runtime_target} PRIVATE src/ops/elevated_transfer.cpp)
        endif()
        if(NOT "${runtime_sources}" MATCHES "transfer_engine\\.cpp")
            target_sources(${runtime_target} PRIVATE src/ops/transfer_engine.cpp)
        endif()
        if(NOT runtime_target MATCHES "^pulse_elevated(_test_host)?$" AND NOT "${runtime_sources}" MATCHES "ops_manager_shell_transfer\\.cpp")
            target_sources(${runtime_target} PRIVATE src/ops/ops_manager_shell_transfer.cpp)
        endif()
        if(NOT runtime_target MATCHES "^pulse_elevated(_test_host)?$")
            foreach(permission_source ops_manager_authorization ops_manager_authorized_delete elevated_delete)
                if(NOT "${runtime_sources}" MATCHES "${permission_source}\\.cpp")
                    target_sources(${runtime_target} PRIVATE src/ops/${permission_source}.cpp)
                endif()
            endforeach()
            if(NOT "${runtime_sources}" MATCHES "elevated_transfer_client\\.cpp")
                target_sources(${runtime_target} PRIVATE src/ops/elevated_transfer_client.cpp)
            endif()
            if(NOT "${runtime_sources}" MATCHES "elevated_transfer_transport\\.cpp")
                target_sources(${runtime_target} PRIVATE src/ipc/elevated_transfer_transport.cpp)
            endif()
            target_link_libraries(${runtime_target} PRIVATE advapi32 bcrypt)
        endif()
    endif()
    if("${runtime_sources}" MATCHES "ops_manager\\.cpp")
        target_link_libraries(${runtime_target} PRIVATE pulse_image_neighbor_launch)
    endif()
    if("${runtime_sources}" MATCHES "ops_manager\\.cpp" AND NOT "${runtime_sources}" MATCHES "shell_command\\.cpp")
        target_sources(${runtime_target} PRIVATE src/ops/shell_command.cpp)
    endif()
    if("${runtime_sources}" MATCHES "ops_manager\\.cpp" AND NOT "${runtime_sources}" MATCHES "shortcut_launch\\.cpp")
        target_sources(${runtime_target} PRIVATE src/ops/shortcut_launch.cpp)
    endif()
    if("${runtime_sources}" MATCHES "(index_engine|index_delta|filename_timing|update_checker|update_installer|app_worker|app_prefs|ops_manager|file_operation_dialog)\\.cpp")
        target_link_libraries(${runtime_target} PRIVATE pulse_runtime_log)
    endif()
endforeach()

add_executable(pulse_shell_command_test src/bench/shell_command_test.cpp src/ops/shell_command.cpp)
target_link_libraries(pulse_shell_command_test PRIVATE shell32 user32)
add_executable(pulse_reparse_entry_test src/bench/reparse_entry_test.cpp src/bench/preview_integrity_strings.rc)
target_link_libraries(pulse_reparse_entry_test PRIVATE pulse_localization user32 shell32 shlwapi netapi32)

add_executable(pulse_link_destination_test src/bench/link_destination_test.cpp src/app/link_resolve.cpp src/fs/fs_enum.cpp
    src/ops/shortcut_launch.cpp
    src/app/snapshot_patch.cpp src/app/entry_order_hold.cpp src/app/entry_group.cpp src/app/entry_sort.cpp)
target_link_libraries(pulse_link_destination_test PRIVATE pulse_localization shell32 shlwapi netapi32 ole32 uuid)
add_executable(pulse_entry_sort_key_test src/bench/entry_sort_key_test.cpp src/app/entry_group.cpp src/app/entry_sort.cpp)
target_link_libraries(pulse_entry_sort_key_test PRIVATE pulse_localization shlwapi)
# Quick search sort / group order (pure model behind the popup's 排序 and 分组).
add_executable(pulse_global_search_arrange_test src/bench/global_search_arrange_test.cpp src/app/global_search_arrange.cpp
    src/app/entry_group.cpp src/app/entry_sort.cpp src/index/search_kinds.cpp src/index/index_query.cpp
    src/index/filename_pinyin.cpp)
target_link_libraries(pulse_global_search_arrange_test PRIVATE pulse_localization shlwapi)
add_executable(pulse_link_pill_test src/bench/link_pill_test.cpp)
target_link_libraries(pulse_link_pill_test PRIVATE user32)
# Smart list dates: which days read as 周三 and which as 上周五 (pure).
add_executable(pulse_recent_day_label_test src/bench/recent_day_label_test.cpp)
# Release notes: which leading [新功能] / [New] brackets become badges (pure).
add_executable(pulse_release_note_tags_test src/bench/release_note_tags_test.cpp)

add_executable(pulse_network_locations_test src/bench/network_locations_test.cpp src/app/network_locations.cpp)
target_link_libraries(pulse_network_locations_test PRIVATE shell32 ole32 oleaut32 uuid)
# Network page: server address parsing, 最近访问, LAN device merging (pure).
add_executable(pulse_network_connect_parse_test src/bench/network_connect_parse_test.cpp
    src/app/server_address.cpp src/app/network_recent.cpp src/app/lan_device.cpp)
# Phones (D1): pulse:device: paths, the fake device source, the device thread.
add_executable(pulse_device_source_test src/bench/device_source_test.cpp src/fs/device_path.cpp
    src/fs/device_fake.cpp src/fs/device_shell.cpp src/fs/device_worker.cpp)
target_link_libraries(pulse_device_source_test PRIVATE shell32 ole32 uuid propsys cfgmgr32 shlwapi advapi32)
add_executable(pulse_cloud_roots_test src/bench/cloud_roots_test.cpp src/app/cloud_roots.cpp
    src/app/cloud_folder_watch.cpp src/app/cloud_sync_probe.cpp src/fs/cloud_pin.cpp
    src/fs/cloud_hydrate.cpp src/app/cloud_download.cpp)
target_link_libraries(pulse_cloud_roots_test PRIVATE advapi32 shell32 shlwapi ole32 uuid)
# The preview host leaves cloud placeholders unread (thumbnail cache only).
add_executable(pulse_cloud_preview_test src/bench/cloud_preview_test.cpp)
target_link_libraries(pulse_cloud_preview_test PRIVATE shell32 ole32 uuid)
add_dependencies(pulse_cloud_preview_test pulse_preview)

add_executable(pulse_archive_integrity_test src/bench/archive_integrity_test.cpp
    src/preview_host/archive_listing.cpp src/preview_host/udf_listing.cpp)
add_dependencies(pulse_archive_integrity_test pulse_preview)
add_executable(pulse_document_completeness_test src/bench/document_completeness_test.cpp
    src/preview_host/table_document.cpp src/preview_host/epub_document.cpp
    src/preview_host/docx_document.cpp src/preview_host/legacy_word_document.cpp
    src/preview_host/office_doc_model.cpp src/preview_host/office_model.cpp
    src/preview_host/doc_payload.cpp src/preview_host/zip_entry.cpp)
target_link_libraries(pulse_document_completeness_test PRIVATE ole32 shell32 shlwapi uuid)
add_dependencies(pulse_document_completeness_test pulse_preview)
add_executable(pulse_preview_command_test src/bench/preview_command_test.cpp src/bench/preview_integrity_strings.rc)
add_executable(pulse_selection_input_test src/bench/selection_input_test.cpp)
add_executable(pulse_sidebar_refresh_test src/bench/sidebar_refresh_test.cpp)
add_executable(pulse_volume_listing_test src/bench/volume_listing_test.cpp)
target_link_libraries(pulse_volume_listing_test PRIVATE pulse_localization user32 shell32 shlwapi netapi32 advapi32)
add_executable(pulse_folder_thumbnail_test src/bench/folder_thumbnail_test.cpp src/preview_host/folder_thumbnail.cpp)
add_executable(pulse_index_writer_idle_test src/bench/index_writer_idle_test.cpp)
target_link_libraries(pulse_index_writer_idle_test PRIVATE user32 shell32 advapi32)
set(PULSE_FOLDER_SIZE_SOURCES src/app/folder_sizes.cpp src/app/folder_size_scanner.cpp src/app/folder_size_store.cpp)
add_executable(pulse_volume_release_test src/bench/volume_release_test.cpp ${PULSE_FOLDER_SIZE_SOURCES})
target_link_libraries(pulse_volume_release_test PRIVATE pulse_fs_watch)
add_executable(pulse_folder_sizes_experience_test src/bench/folder_sizes_experience_test.cpp ${PULSE_FOLDER_SIZE_SOURCES})
target_link_libraries(pulse_folder_sizes_experience_test PRIVATE pulse_fs_watch)
add_executable(pulse_folder_sizes_perf_test src/bench/folder_sizes_perf_test.cpp ${PULSE_FOLDER_SIZE_SOURCES})
target_link_libraries(pulse_folder_sizes_perf_test PRIVATE pulse_fs_watch)
add_executable(pulse_folder_sizes_navigation_test src/bench/folder_sizes_navigation_perf.cpp ${PULSE_FOLDER_SIZE_SOURCES})
target_link_libraries(pulse_folder_sizes_navigation_test PRIVATE pulse_fs_watch)
add_executable(pulse_folder_sizes_refactor_test src/bench/folder_sizes_refactor_test.cpp
    src/app/folder_sizes_index_test.cpp ${PULSE_FOLDER_SIZE_SOURCES})
target_compile_definitions(pulse_folder_sizes_refactor_test PRIVATE PULSE_WITH_SELFTEST)
target_link_libraries(pulse_folder_sizes_refactor_test PRIVATE pulse_fs_watch)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/bench_data/folder_size_refactor_baseline/folder_sizes.cpp")
    add_executable(pulse_folder_sizes_pre_refactor
        bench_data/folder_size_refactor_baseline/folder_sizes_perf_test.cpp
        bench_data/folder_size_refactor_baseline/folder_sizes.cpp)
    target_include_directories(pulse_folder_sizes_pre_refactor PRIVATE src/app)
    target_link_libraries(pulse_folder_sizes_pre_refactor PRIVATE pulse_fs_watch)
    add_executable(pulse_folder_sizes_navigation_before src/bench/folder_sizes_navigation_perf.cpp
        bench_data/folder_size_refactor_baseline/folder_sizes.cpp)
    target_include_directories(pulse_folder_sizes_navigation_before PRIVATE src/app)
    target_compile_definitions(pulse_folder_sizes_navigation_before PRIVATE PULSE_FOLDER_SIZE_REFACTOR_BASELINE)
    target_link_libraries(pulse_folder_sizes_navigation_before PRIVATE pulse_fs_watch)
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/bench_data/folder_sizes_baseline.cpp")
    add_executable(pulse_folder_sizes_baseline_test src/bench/folder_sizes_perf_test.cpp bench_data/folder_sizes_baseline.cpp)
    target_include_directories(pulse_folder_sizes_baseline_test PRIVATE src/app)
    target_compile_definitions(pulse_folder_sizes_baseline_test PRIVATE PULSE_FOLDER_SIZE_BASELINE)
    target_link_libraries(pulse_folder_sizes_baseline_test PRIVATE pulse_fs_watch)
endif()
target_compile_definitions(pulse_folder_thumbnail_test PRIVATE PULSE_FOLDER_THUMBNAIL_TESTING)
target_link_libraries(pulse_folder_thumbnail_test PRIVATE ole32 shell32 windowscodecs gdiplus gdi32 uuid)
add_executable(pulse_folder_thumbnail_ipc_test src/bench/folder_thumbnail_ipc_test.cpp)
target_link_libraries(pulse_folder_thumbnail_ipc_test PRIVATE ole32 windowscodecs uuid)
add_dependencies(pulse_folder_thumbnail_ipc_test pulse_preview)
add_executable(pulse_folder_thumbnail_cache_test src/bench/folder_thumbnail_cache_test.cpp
    src/ui/thumbnail_cache.cpp src/ui/folder_thumbnail_cache.cpp)
target_link_libraries(pulse_folder_thumbnail_cache_test PRIVATE d2d1 d3d11 dxgi dwrite windowscodecs ole32 shell32 shlwapi uuid)
add_executable(pulse_thumbnail_cache_unit_test src/bench/thumbnail_cache_unit_main.cpp
    src/bench/thumbnail_cache_test.cpp src/ui/thumbnail_cache.cpp)
target_link_libraries(pulse_thumbnail_cache_unit_test PRIVATE d2d1 d3d11 dxgi dwrite windowscodecs ole32 shell32 shlwapi uuid)
target_link_libraries(pulse_preview_command_test PRIVATE pulse_localization)
add_executable(pulse_portable_raster_ipc_test src/bench/portable_raster_ipc_test.cpp)
add_dependencies(pulse_portable_raster_ipc_test pulse_preview)

add_executable(pulse_image_preview_integrity_test src/bench/image_preview_integrity_test.cpp
    src/preview_host/image_frames.cpp src/preview_host/svg_raster.cpp)
target_link_libraries(pulse_image_preview_integrity_test PRIVATE ole32 windowscodecs uuid)
add_dependencies(pulse_image_preview_integrity_test pulse_preview)
add_executable(pulse_preview_integrity_ui_test src/bench/preview_integrity_ui_test.cpp
    src/bench/preview_integrity_strings.rc
    src/ui/archive_preview.cpp src/ui/view_layout.cpp src/ui/table_view.cpp src/ui/typography.cpp src/ui/ui_compositor.cpp
    src/ui/fluent_components.cpp src/ui/tab_shape.cpp src/ui/window_helpers.cpp)
target_link_libraries(pulse_preview_integrity_ui_test PRIVATE dwrite d2d1 d3d11 dxgi dcomp dwmapi shcore
    windowscodecs ole32 shell32 shlwapi user32 gdi32 comctl32 pulse_localization)
pulse_enable_lumatext(pulse_preview_integrity_ui_test)

add_executable(pulse_archive_multiselect_test EXCLUDE_FROM_ALL src/bench/archive_multiselect_test.cpp
    src/bench/preview_integrity_strings.rc src/preview_host/archive_listing.cpp src/preview_host/udf_listing.cpp
    src/ui/archive_preview.cpp src/ui/view_layout.cpp src/ui/typography.cpp src/ui/ui_compositor.cpp)
target_include_directories(pulse_archive_multiselect_test PRIVATE src/ui sdk/native/include)
target_link_libraries(pulse_archive_multiselect_test PRIVATE dwrite d2d1 d3d11 dxgi dcomp dwmapi shcore
    windowscodecs ole32 shell32 shlwapi user32 gdi32 comctl32 pulse_localization pulse_picker_archive_client)
pulse_enable_lumatext(pulse_archive_multiselect_test)

add_executable(pulse_open_with_icons_test src/bench/open_with_icons_test.cpp src/ui/open_with_icons.cpp)
target_link_libraries(pulse_open_with_icons_test PRIVATE ole32 shell32 shlwapi uuid)

add_executable(pulse_udf_listing_test src/bench/udf_listing_test.cpp src/preview_host/archive_listing.cpp src/preview_host/udf_listing.cpp)
add_dependencies(pulse_udf_listing_test pulse_preview)
add_executable(pulse_preview_integrity_test src/bench/preview_integrity_test.cpp)
# Focused regressions for the October review; no full-suite dependency.
add_executable(pulse_audit_persistence_test src/bench/audit_persistence_test.cpp
    src/app/context_menu_prefs.cpp src/app/builtin_menu_items.cpp src/index/index_config.cpp)
target_link_libraries(pulse_audit_persistence_test PRIVATE user32 shell32 ole32 advapi32 uuid shlwapi pulse_localization)

add_executable(pulse_places_persistence_audit_test src/bench/places_persistence_audit_test.cpp
    src/app/places.cpp src/app/tag_ads_sync.cpp src/fs/fs_enum.cpp src/ui/view_layout.cpp
    src/app/context_menu_prefs.cpp src/app/builtin_menu_items.cpp)
target_link_libraries(pulse_places_persistence_audit_test PRIVATE pulse_localization pulse_runtime_log user32 shell32 ole32 uuid advapi32 shlwapi netapi32 psapi)

add_executable(pulse_mft_completion_test src/bench/mft_completion_test.cpp src/index/index_mft.cpp)
add_executable(pulse_usn_enum_page_test src/bench/usn_enum_page_test.cpp)

add_executable(pulse_preview_format_audit_test src/bench/preview_format_audit_test.cpp
    src/preview_host/psd_raster.cpp src/preview_host/office_doc_model.cpp
    src/preview_host/table_document.cpp src/preview_host/notebook_document.cpp
    src/preview_host/archive_listing.cpp src/preview_host/udf_listing.cpp
    src/preview_host/zip_entry.cpp src/preview_host/markdown_document.cpp
    src/preview_host/doc_payload.cpp src/preview_host/office_model.cpp
    src/preview_host/preview_file_utils.cpp third_party/md4c/md4c.c)
target_compile_definitions(pulse_preview_format_audit_test PRIVATE MD4C_USE_UTF16)
target_link_libraries(pulse_preview_format_audit_test PRIVATE ole32 windowscodecs uuid shell32 shlwapi advapi32)
# Keep every target that compiles the built-in ZIP listing on the same backend.
# The ack-audit target below inherits pulse_preview's sources and link interface.
if(TARGET pulse_archive)
    foreach(_zip_preview_target pulse_preview pulse_preview_regression_test pulse_archive_integrity_test
                                pulse_udf_listing_test pulse_preview_format_audit_test pulse_archive_multiselect_test)
        target_link_libraries(${_zip_preview_target} PRIVATE pulse_archive)
        add_dependencies(${_zip_preview_target} pulse_native_cargo)
    endforeach()
endif()

add_executable(pulse_preview_pipeline_audit_test src/bench/preview_pipeline_audit_test.cpp
    src/preview_host/gif_decoder.cpp src/preview_host/folder_listing.cpp src/preview_host/preview_file_utils.cpp)
target_link_libraries(pulse_preview_pipeline_audit_test PRIVATE ole32 windowscodecs uuid shlwapi)
add_executable(pulse_tray_metadata_audit_test src/bench/tray_metadata_audit_test.cpp src/app/tray_compare_metadata.cpp)
add_executable(pulse_paste_source_test src/bench/paste_source_test.cpp src/app/paste_source.cpp)
add_executable(pulse_window_placement_test src/bench/window_placement_test.cpp src/app/window_placement.cpp)
target_link_libraries(pulse_window_placement_test PRIVATE shell32 user32)
add_executable(pulse_tray_placement_test src/bench/tray_placement_test.cpp src/app/tray_controller.cpp)
target_link_libraries(pulse_tray_placement_test PRIVATE shell32 user32 pulse_runtime_log)
add_executable(pulse_network_worker_audit_test src/bench/network_worker_audit_test.cpp
    src/index/index_config.cpp src/index/index_query.cpp src/index/search_kinds.cpp
    src/index/index_shard.cpp src/index/change_tracking.cpp src/index/filename_pinyin.cpp)
target_link_libraries(pulse_network_worker_audit_test PRIVATE shell32 mpr advapi32 pulse_runtime_log)
add_executable(pulse_pdf_unicode_test src/bench/pdf_unicode_test.cpp src/index/pdfium_text.cpp)

get_target_property(transfer_audit_sources pulse_ops_test SOURCES)
list(FILTER transfer_audit_sources EXCLUDE REGEX "(ops_test_main|retry_template_test).cpp$")
get_target_property(transfer_audit_libraries pulse_ops_test LINK_LIBRARIES)
add_executable(pulse_generated_output_test ${transfer_audit_sources} src/bench/generated_output_test.cpp)
target_link_libraries(pulse_generated_output_test PRIVATE ${transfer_audit_libraries} advapi32)
add_dependencies(pulse_generated_output_test pulse_shell)
add_executable(pulse_external_tasks_test ${transfer_audit_sources} src/bench/external_tasks_test.cpp)
target_link_libraries(pulse_external_tasks_test PRIVATE ${transfer_audit_libraries} advapi32)
add_executable(pulse_transfer_audit_test ${transfer_audit_sources} src/bench/transfer_audit_test.cpp)
target_link_libraries(pulse_transfer_audit_test PRIVATE ${transfer_audit_libraries} advapi32)
target_compile_definitions(pulse_transfer_audit_test PRIVATE PULSE_ELEVATED_TEST_CLIENT=1)
add_dependencies(pulse_transfer_audit_test pulse_elevated_test_host)

add_executable(pulse_typography_policy_test src/bench/typography_policy_test.cpp src/bench/child_edit_test.rc
    src/ui/typography.cpp src/ui/ui_compositor.cpp src/ui/edit_host.cpp
    src/ui/fluent_components.cpp src/ui/fluent_menu.cpp src/ui/native_menu_surface.cpp src/ui/tab_shape.cpp
    src/ui/window_material.cpp)
target_compile_definitions(pulse_typography_policy_test PRIVATE PULSE_TEST_LUMATEXT_PRESENT_FAILURE=1)
target_link_options(pulse_typography_policy_test PRIVATE /MANIFEST:NO)
target_link_libraries(pulse_typography_policy_test PRIVATE d3d11 d2d1 dwrite dxgi dcomp dwmapi
    shcore ole32 windowscodecs user32 gdi32 comctl32 uxtheme shell32 pulse_localization)
pulse_enable_lumatext(pulse_typography_policy_test)

# Context-menu access keys: pure matching rules plus the real Fluent modal loop.
add_executable(pulse_menu_mnemonic_test src/bench/menu_mnemonic_test.cpp src/bench/child_edit_test.rc
    src/ui/typography.cpp src/ui/ui_compositor.cpp src/ui/edit_host.cpp
    src/ui/fluent_components.cpp src/ui/fluent_menu.cpp src/ui/native_menu_surface.cpp src/ui/tab_shape.cpp
    src/ui/window_material.cpp)
target_include_directories(pulse_menu_mnemonic_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_options(pulse_menu_mnemonic_test PRIVATE /MANIFEST:NO)
target_link_libraries(pulse_menu_mnemonic_test PRIVATE d3d11 d2d1 dwrite dxgi dcomp dwmapi
    shcore ole32 windowscodecs user32 gdi32 comctl32 uxtheme shell32 imm32 pulse_localization)
pulse_enable_lumatext(pulse_menu_mnemonic_test)

get_target_property(audit_content_sources pulse_content_index_test SOURCES)
list(REMOVE_ITEM audit_content_sources src/bench/content_index_test.cpp src/bench/content_instant_test.cpp)
get_target_property(audit_content_libraries pulse_content_index_test LINK_LIBRARIES)
add_executable(pulse_search_audit_test ${audit_content_sources} src/bench/search_audit_test.cpp
    src/app/search_query.cpp src/app/search_query_rewrite.cpp src/app/global_search_handoff_query.cpp src/index/network_index.cpp
    src/index/index_config.cpp src/index/index_shard.cpp src/index/change_tracking.cpp)
target_link_libraries(pulse_search_audit_test PRIVATE ${audit_content_libraries} shell32 mpr advapi32)
target_sources(pulse PRIVATE src/app/global_search_handoff_query.cpp)
add_executable(pulse_audit_preview_test src/bench/audit_preview_test.cpp
    src/bench/thumbnail_cache_test.cpp src/ui/thumbnail_cache.cpp
    src/preview_host/preview_properties.cpp src/preview_host/preview_file_utils.cpp
    src/preview_host/video_codec.cpp src/preview_host/media_pack.cpp
    src/preview_host/image_pack.cpp src/preview_host/raw_pack.cpp src/preview_host/raw_preview.cpp
    src/preview_host/jpeg_embedded_preview.cpp src/common/ffmpeg_tool.cpp)
target_link_libraries(pulse_audit_preview_test PRIVATE pulse_runtime_log ole32 propsys shell32 shlwapi advapi32 uuid
    gdi32 d3d11 d2d1 dxgi)

add_executable(pulse_quicklook_catalog_test src/bench/quicklook_catalog_test.cpp
    src/ui/preview_format_catalog.cpp src/ui/typography.cpp src/ui/ui_compositor.cpp)
target_link_libraries(pulse_quicklook_catalog_test PRIVATE pulse_localization d3d11 d2d1 dwrite
    dxgi dcomp dwmapi shcore ole32 windowscodecs user32 gdi32 shell32 advapi32 comctl32)
pulse_enable_lumatext(pulse_quicklook_catalog_test)
add_executable(pulse_diagnostics_retention_test src/bench/diagnostics_retention_test.cpp)
target_link_libraries(pulse_diagnostics_retention_test PRIVATE pulse_crash_reporter)
add_executable(pulse_net_cache_audit_test src/bench/net_cache_audit_test.cpp src/fs/fs_net_cache.cpp)
target_compile_definitions(pulse_net_cache_audit_test PRIVATE PULSE_TEST_NET_CACHE=1)
target_link_libraries(pulse_net_cache_audit_test PRIVATE pulse_fs_watch shell32 user32)
add_executable(pulse_common_persistence_test src/bench/common_persistence_test.cpp src/app/places.cpp src/app/tag_ads_sync.cpp src/fs/fs_enum.cpp src/ui/view_layout.cpp)
target_link_libraries(pulse_common_persistence_test PRIVATE pulse_localization pulse_runtime_log user32 shell32 ole32 uuid advapi32 shlwapi netapi32 psapi)

if(PULSE_RELEASE_SYMBOLS)
    foreach(payload_target pulse pulse_index pulse_content pulse_document pulse_ai pulse_preview pulse_shell pulse_integration pulse_elevated pulse_hotkey_broker)
        target_compile_options(${payload_target} PRIVATE /Z7)
        target_link_options(${payload_target} PRIVATE /DEBUG:FULL /OPT:REF /OPT:ICF)
    endforeach()
endif()

add_executable(pulse_deadline_pipe_test src/bench/deadline_pipe_test.cpp)
add_executable(pulse_transport_reuse_test EXCLUDE_FROM_ALL src/bench/transport_reuse_test.cpp src/ipc/elevated_transfer_transport.cpp)
target_link_libraries(pulse_transport_reuse_test PRIVATE advapi32)
add_executable(pulse_shell_client_generation_test src/bench/shell_client_generation_test.cpp)
get_target_property(shell_lifetime_sources pulse_shell SOURCES)
list(FILTER shell_lifetime_sources EXCLUDE REGEX "src/shell_host/main.cpp$")
get_target_property(shell_lifetime_libraries pulse_shell LINK_LIBRARIES)
add_executable(pulse_shell_context_lifetime_audit_test ${shell_lifetime_sources} src/bench/shell_context_lifetime_audit_test.cpp)
target_link_libraries(pulse_shell_context_lifetime_audit_test PRIVATE ${shell_lifetime_libraries})
target_include_directories(pulse_shell_context_lifetime_audit_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
add_executable(pulse_folder_budget_audit_test src/bench/folder_budget_audit_test.cpp)
target_link_libraries(pulse_folder_budget_audit_test PRIVATE shlwapi)
add_executable(pulse_shell_registry_retry_test src/bench/shell_registry_retry_test.cpp
    src/app/shell_window_registry.cpp src/app/shell_window_plan.cpp)
target_link_libraries(pulse_shell_registry_retry_test PRIVATE ole32 oleaut32 shell32 shlwapi propsys uuid user32)
add_executable(pulse_shell_tag_registry_test src/bench/shell_tag_registry_test.cpp src/app/shell_tag_registry.cpp src/app/shell_tag_protocol.cpp)
target_link_libraries(pulse_shell_tag_registry_test PRIVATE advapi32 shell32 shlwapi ole32)
add_executable(pulse_shell_tag_com_test
    src/bench/shell_tag_com_test.cpp src/app/shell_tag_com.cpp
    src/app/shell_tag_protocol.cpp src/app/shell_tag_batch.cpp
    src/app/shell_tag_registry.cpp src/app/places.cpp src/app/tag_ads_sync.cpp
    src/fs/fs_enum.cpp src/ui/view_layout.cpp)
target_link_libraries(pulse_shell_tag_com_test PRIVATE pulse_localization pulse_runtime_log
    user32 shell32 ole32 uuid advapi32 shlwapi netapi32 psapi)
add_executable(pulse_single_instance_audit_test src/bench/single_instance_audit_test.cpp src/app/single_instance_coordinator.cpp src/app/open_request_pipe.cpp)
target_link_libraries(pulse_single_instance_audit_test PRIVATE ole32 user32)
add_executable(pulse_preview_pan_lifetime_audit_test src/bench/preview_pan_lifetime_audit_test.cpp)
target_link_libraries(pulse_preview_pan_lifetime_audit_test PRIVATE gdi32 user32)
add_executable(pulse_markdown_metadata_audit_test src/bench/markdown_metadata_audit_test.cpp src/ui/markdown_image_metadata.cpp)
target_link_libraries(pulse_markdown_metadata_audit_test PRIVATE user32)
add_executable(pulse_update_stage_audit_test src/bench/update_stage_audit_test.cpp src/app/update_stage.cpp)
target_link_libraries(pulse_update_stage_audit_test PRIVATE shell32 bcrypt)
get_target_property(preview_view_sources pulse_math_test SOURCES)
list(FILTER preview_view_sources EXCLUDE REGEX "src/bench/|lumatext_renderer.cpp$")
get_target_property(preview_view_libraries pulse_math_test LINK_LIBRARIES)
add_executable(pulse_preview_view_audit_test ${preview_view_sources} src/bench/preview_view_audit_test.cpp
    src/ui/tree_view.cpp src/ui/table_view.cpp src/preview_host/table_document.cpp src/preview_host/zip_entry.cpp
    src/preview_host/tree_document.cpp src/preview_host/preview_file_utils.cpp)
target_compile_definitions(pulse_preview_view_audit_test PRIVATE MD4C_USE_UTF16)
target_link_libraries(pulse_preview_view_audit_test PRIVATE ${preview_view_libraries} xmllite)
pulse_enable_lumatext(pulse_preview_view_audit_test)
get_target_property(waveform_audit_sources pulse_ffmpeg_playback_test SOURCES)
list(FILTER waveform_audit_sources EXCLUDE REGEX "ffmpeg_playback_test.cpp$")
get_target_property(waveform_audit_libraries pulse_ffmpeg_playback_test LINK_LIBRARIES)
add_executable(pulse_waveform_cancel_audit_test ${waveform_audit_sources} src/bench/waveform_cancel_audit_test.cpp)
target_link_libraries(pulse_waveform_cancel_audit_test PRIVATE ${waveform_audit_libraries})
add_executable(pulse_global_search_state_test src/bench/global_search_state_test.cpp)
# Quick search apps (#58-1): matching, noise and the AppsFolder enumeration.
add_executable(pulse_app_catalog_test src/bench/app_catalog_test.cpp src/app/app_catalog.cpp
    src/index/index_query.cpp src/index/search_kinds.cpp src/index/filename_pinyin.cpp)
target_link_libraries(pulse_app_catalog_test PRIVATE ole32 shell32 uuid)
add_executable(pulse_known_extensions_test src/bench/known_extensions_test.cpp)
target_link_libraries(pulse_known_extensions_test PRIVATE advapi32 user32)
add_executable(pulse_dir_entry_extra_test src/bench/dir_entry_extra_test.cpp)
add_executable(pulse_content_scope_mode_test src/bench/content_scope_mode_test.cpp)
target_link_libraries(pulse_content_scope_mode_test PRIVATE shell32 ole32)
add_executable(pulse_network_agent_deadline_test src/bench/network_agent_deadline_test.cpp)
target_link_libraries(pulse_network_agent_deadline_test PRIVATE advapi32)
add_dependencies(pulse_network_agent_deadline_test pulse_index)
get_target_property(preview_ack_sources pulse_preview SOURCES)
list(FILTER preview_ack_sources EXCLUDE REGEX "(src/preview_host/main\\.cpp|src/preview_host/preview_host\\.rc)$")
get_target_property(preview_ack_libraries pulse_preview LINK_LIBRARIES)
add_executable(pulse_preview_ack_audit_test ${preview_ack_sources} src/bench/preview_ack_audit_test.cpp)
target_compile_definitions(pulse_preview_ack_audit_test PRIVATE MD4C_USE_UTF16)
target_link_libraries(pulse_preview_ack_audit_test PRIVATE ${preview_ack_libraries})
target_include_directories(pulse_preview_ack_audit_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
get_property(audit_dependency_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(audit_target IN LISTS audit_dependency_targets)
    get_target_property(audit_sources ${audit_target} SOURCES)
    if("${audit_sources}" MATCHES "markdown_view\\.cpp")
        target_sources(${audit_target} PRIVATE src/ui/markdown_image_metadata.cpp)
    endif()
    if("${audit_sources}" MATCHES "update_installer\\.cpp" AND NOT "${audit_sources}" MATCHES "update_stage\\.cpp")
        target_sources(${audit_target} PRIVATE src/app/update_stage.cpp)
    endif()
endforeach()

# Focused review P1 security contract tests; no service or user configuration changes.
add_executable(pulse_review_security_test src/bench/review_security_test.cpp
    src/index/index_config.cpp src/index/index_migration.cpp)
target_link_libraries(pulse_review_security_test PRIVATE shell32 advapi32)

# Isolated Shell startup regression: stub never invokes Shell verbs or file operations.
add_executable(pulse_shell_reconnect_stub src/bench/shell_reconnect_stub.cpp)
add_executable(pulse_shell_reconnect_test src/bench/shell_reconnect_test.cpp src/ipc/shell_client.cpp)
target_link_libraries(pulse_shell_reconnect_test PRIVATE pulse_localization shell32 advapi32)
add_dependencies(pulse_shell_reconnect_test pulse_shell_reconnect_stub)
target_compile_definitions(pulse_shell_reconnect_test PRIVATE PULSE_SHELL_RECONNECT_TEST_CLIENT=1)
# Exercise the real host worker-acquisition and join code with controlled OS
# allocation failures; never run the host entry point or installed providers.
set(PULSE_WORKER_TEST_SOURCES ${PULSE_SHELL_SOURCES})
list(REMOVE_ITEM PULSE_WORKER_TEST_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/shell_host/main.cpp")
add_executable(pulse_shell_worker_lifecycle_test src/bench/shell_worker_lifecycle_test.cpp
    ${PULSE_WORKER_TEST_SOURCES})
target_link_libraries(pulse_shell_worker_lifecycle_test PRIVATE ole32 shell32 uuid advapi32
    shlwapi version pulse_crash_reporter)
# Real metadata readers and the validated-payload restore step, tested only on
# privately created $I/$R pairs; never use the user's real Recycle Bin.
add_executable(pulse_recycle_metadata_test src/bench/recycle_metadata_test.cpp
    src/fs/fs_recycle.cpp src/fs/fs_enum.cpp ${PULSE_WORKER_TEST_SOURCES})
target_link_libraries(pulse_recycle_metadata_test PRIVATE ole32 shell32 uuid advapi32
    shlwapi version netapi32 pulse_crash_reporter pulse_localization)
target_compile_definitions(pulse_recycle_metadata_test PRIVATE PULSE_RECYCLE_METADATA_TEST=1)
# Ordinary Win32 path semantics and owned-directory enumeration only.
add_executable(pulse_path_normalize_test src/bench/path_normalize_test.cpp src/fs/fs_enum.cpp
    src/fs/fs_snapshot.cpp)
target_link_libraries(pulse_path_normalize_test PRIVATE netapi32 shlwapi pulse_localization)
add_executable(pulse_snapshot_store_test src/bench/snapshot_store_test.cpp src/fs/fs_enum.cpp
    src/fs/fs_snapshot.cpp)
target_link_libraries(pulse_snapshot_store_test PRIVATE netapi32 shlwapi pulse_localization)

add_executable(pulse_unc_probe_sync_test src/bench/unc_probe_sync_test.cpp src/fs/fs_enum.cpp)
target_link_libraries(pulse_unc_probe_sync_test PRIVATE netapi32 shlwapi pulse_localization)

add_executable(pulse_net_cache_commit_test src/bench/net_cache_commit_test.cpp src/fs/fs_enum.cpp)
target_link_libraries(pulse_net_cache_commit_test PRIVATE netapi32 shlwapi pulse_localization)

add_executable(pulse_watch_retry_test src/bench/watch_retry_test.cpp src/fs/fs_enum.cpp)
target_link_libraries(pulse_watch_retry_test PRIVATE netapi32 shlwapi pulse_localization)

add_executable(pulse_unc_probe_order_test src/bench/unc_probe_order_test.cpp)

add_executable(pulse_enum_cancel_test src/bench/enum_cancel_test.cpp)
target_link_libraries(pulse_enum_cancel_test PRIVATE pulse_localization shell32 shlwapi netapi32)

add_executable(pulse_worker_enum_cancel_test src/bench/worker_enum_cancel_test.cpp)
add_executable(pulse_enumeration_schedule_test src/bench/enumeration_schedule_test.cpp)

add_executable(pulse_shell_benchmark_test src/bench/shell_benchmark_test.cpp)
target_link_libraries(pulse_shell_benchmark_test PRIVATE ole32 shell32 uuid comctl32)

get_target_property(query_narrow_sources pulse_index_pinyin_test SOURCES)
list(REMOVE_ITEM query_narrow_sources src/bench/index_pinyin_test.cpp)
add_executable(pulse_query_narrow_test src/bench/query_narrow_test.cpp ${query_narrow_sources})
target_include_directories(pulse_query_narrow_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(pulse_query_narrow_test PRIVATE advapi32 shlwapi ole32 shell32 netapi32 mpr pulse_localization)
target_link_libraries(pulse_query_narrow_test PRIVATE pulse_runtime_log)

add_executable(pulse_index_scope_move_test src/bench/index_scope_move_test.cpp ${query_narrow_sources})
target_include_directories(pulse_index_scope_move_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(pulse_index_scope_move_test PRIVATE advapi32 shlwapi ole32 shell32 netapi32 mpr pulse_localization pulse_runtime_log)

add_executable(pulse_index_walk_wal_test src/bench/index_walk_wal_test.cpp ${query_narrow_sources})
target_include_directories(pulse_index_walk_wal_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(pulse_index_walk_wal_test PRIVATE advapi32 shlwapi ole32 shell32 netapi32 mpr pulse_localization pulse_runtime_log)

add_executable(pulse_index_mft_read_test src/bench/index_mft_read_test.cpp)

add_executable(pulse_index_fat_unit_test
    src/bench/index_fat_unit_test.cpp
    src/index/index_volume_walk.cpp)

add_executable(pulse_index_prefix_bounds_test src/bench/index_prefix_bounds_test.cpp ${query_narrow_sources})
target_include_directories(pulse_index_prefix_bounds_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(pulse_index_prefix_bounds_test PRIVATE advapi32 shlwapi ole32 shell32 netapi32 mpr pulse_localization pulse_runtime_log)

add_executable(pulse_index_patch_unique_test src/bench/index_patch_unique_test.cpp ${query_narrow_sources})
target_include_directories(pulse_index_patch_unique_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(pulse_index_patch_unique_test PRIVATE advapi32 shlwapi ole32 shell32 netapi32 mpr pulse_localization pulse_runtime_log)

add_executable(pulse_index_deep_path_test src/bench/index_deep_path_test.cpp ${query_narrow_sources})
target_include_directories(pulse_index_deep_path_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(pulse_index_deep_path_test PRIVATE advapi32 shlwapi ole32 shell32 netapi32 mpr pulse_localization pulse_runtime_log)

add_executable(pulse_index_host_backpressure_test src/bench/index_host_backpressure_test.cpp)
add_dependencies(pulse_index_host_backpressure_test pulse_index)

add_executable(pulse_mft_enum_page_test src/bench/mft_enum_page_test.cpp)

add_executable(pulse_network_agent_listener_test src/bench/network_agent_listener_test.cpp)
target_link_libraries(pulse_network_agent_listener_test PRIVATE advapi32)

add_executable(pulse_network_walk_failure_test src/bench/network_walk_failure_test.cpp
    src/index/index_config.cpp src/index/index_query.cpp src/index/search_kinds.cpp src/index/change_tracking.cpp)
target_link_libraries(pulse_network_walk_failure_test PRIVATE shell32 mpr advapi32 shlwapi pulse_localization pulse_runtime_log)
target_sources(pulse_network_walk_failure_test PRIVATE src/index/filename_pinyin.cpp)

add_dependencies(pulse_pdf_unicode_test pulse_document)

add_executable(pulse_network_overlay_race_test src/bench/network_overlay_race_test.cpp
    src/index/index_config.cpp src/index/index_query.cpp src/index/search_kinds.cpp
    src/index/change_tracking.cpp src/index/filename_pinyin.cpp)
target_link_libraries(pulse_network_overlay_race_test PRIVATE shell32 mpr advapi32 shlwapi pulse_localization pulse_runtime_log)
target_link_libraries(pulse_pdf_unicode_test PRIVATE pulse_document_reader)

get_target_property(content_saved_sources pulse_content_paging_test SOURCES)
get_target_property(content_saved_libraries pulse_content_paging_test LINK_LIBRARIES)
list(REMOVE_ITEM content_saved_sources src/bench/content_paging_test.cpp)
add_executable(pulse_content_saved_sort_test src/bench/content_saved_sort_test.cpp ${content_saved_sources})
target_link_libraries(pulse_content_saved_sort_test PRIVATE ${content_saved_libraries})

add_executable(pulse_network_config_integrity_test src/bench/network_config_integrity_test.cpp
    src/index/index_config.cpp src/index/index_query.cpp src/index/search_kinds.cpp
    src/index/change_tracking.cpp src/index/filename_pinyin.cpp)
target_link_libraries(pulse_network_config_integrity_test PRIVATE shell32 mpr advapi32 shlwapi pulse_localization pulse_runtime_log)

add_executable(pulse_content_enumeration_test src/bench/content_enumeration_test.cpp
    src/index/content_search.cpp src/index/content_task_search.cpp src/index/text_task_reader.cpp
    src/index/content_timing.cpp src/index/index_query.cpp src/index/search_kinds.cpp
    src/index/filename_pinyin.cpp)
target_compile_definitions(pulse_content_enumeration_test PRIVATE PULSE_CONTENT_ENUMERATION_TEST)
target_link_libraries(pulse_content_enumeration_test PRIVATE pulse_document_reader pulse_text bcrypt ole32)

get_target_property(content_scope_sources pulse_content_enumeration_test SOURCES)
list(REMOVE_ITEM content_scope_sources src/bench/content_enumeration_test.cpp)
add_executable(pulse_content_scope_enumeration_test src/bench/content_scope_enumeration_test.cpp ${content_scope_sources})
target_compile_definitions(pulse_content_scope_enumeration_test PRIVATE PULSE_CONTENT_ENUMERATION_TEST)
target_link_libraries(pulse_content_scope_enumeration_test PRIVATE pulse_document_reader pulse_text bcrypt ole32)

add_executable(pulse_network_overlap_query_test src/bench/network_overlap_query_test.cpp
    src/index/index_config.cpp src/index/index_query.cpp src/index/search_kinds.cpp
    src/index/change_tracking.cpp src/index/filename_pinyin.cpp)
target_link_libraries(pulse_network_overlap_query_test PRIVATE shell32 mpr advapi32 shlwapi pulse_localization pulse_runtime_log)

add_executable(pulse_network_live_topk_test src/bench/network_live_topk_test.cpp
    src/index/index_config.cpp src/index/index_query.cpp src/index/search_kinds.cpp
    src/index/change_tracking.cpp src/index/filename_pinyin.cpp)
target_link_libraries(pulse_network_live_topk_test PRIVATE shell32 mpr advapi32 shlwapi pulse_localization pulse_runtime_log)

get_target_property(content_reconcile_sources pulse_content_index_test SOURCES)
get_target_property(content_reconcile_libraries pulse_content_index_test LINK_LIBRARIES)
list(REMOVE_ITEM content_reconcile_sources src/bench/content_index_test.cpp src/bench/content_instant_test.cpp)
add_executable(pulse_content_reconcile_retry_test src/bench/content_reconcile_retry_test.cpp ${content_reconcile_sources})
target_link_libraries(pulse_content_reconcile_retry_test PRIVATE ${content_reconcile_libraries})

add_executable(pulse_content_stream_work_test src/bench/content_stream_work_test.cpp src/index/content_search_session.cpp)
target_link_libraries(pulse_content_stream_work_test PRIVATE pulse_sqlite ole32 advapi32)

add_executable(pulse_context_menu_identity_test src/bench/context_menu_identity_test.cpp
    src/app/context_menu_prefs.cpp src/app/builtin_menu_items.cpp)
target_link_libraries(pulse_context_menu_identity_test PRIVATE pulse_localization shell32 advapi32)

add_executable(pulse_ctx_menu_controller_test src/bench/ctx_menu_controller_test.cpp
    src/app/context_menu_controller.cpp src/app/context_menu_fold.cpp src/app/menu_usage.cpp src/app/ctx_layout_cache.cpp
    src/app/context_menu_prefs.cpp src/app/builtin_menu_items.cpp)
target_link_libraries(pulse_ctx_menu_controller_test PRIVATE pulse_localization shell32 shlwapi advapi32 ole32)

add_executable(pulse_shell_registry_watch_test src/bench/shell_registry_watch_test.cpp
    src/app/shell_registry_watch.cpp)
target_link_libraries(pulse_shell_registry_watch_test PRIVATE advapi32)

add_executable(pulse_shell_working_directory_test src/bench/shell_working_directory_test.cpp)

add_executable(pulse_places_save_order_test src/bench/places_save_order_test.cpp
    src/app/places.cpp src/app/tag_ads_sync.cpp src/fs/fs_enum.cpp src/ui/view_layout.cpp)
target_compile_definitions(pulse_places_save_order_test PRIVATE PULSE_PLACES_SAVE_TEST=1)
target_link_libraries(pulse_places_save_order_test PRIVATE user32 shell32 ole32 uuid advapi32 shlwapi netapi32 pulse_localization pulse_runtime_log)

add_executable(pulse_places_tag_recovery_test src/bench/places_tag_recovery_test.cpp
    src/app/places.cpp src/app/tag_ads_sync.cpp src/fs/fs_enum.cpp src/ui/view_layout.cpp)
target_link_libraries(pulse_places_tag_recovery_test PRIVATE user32 shell32 ole32 uuid advapi32 shlwapi netapi32 pulse_localization pulse_runtime_log)

add_executable(pulse_config_capacity_test src/bench/config_capacity_test.cpp
    src/app/places.cpp src/app/tag_ads_sync.cpp src/fs/fs_enum.cpp src/ui/view_layout.cpp)
target_link_libraries(pulse_config_capacity_test PRIVATE user32 shell32 ole32 uuid advapi32 shlwapi netapi32 pulse_localization pulse_runtime_log)

add_executable(pulse_virtual_worker_consumers_test src/bench/virtual_worker_consumers_test.cpp
    src/app/entry_sort.cpp src/app/entry_group.cpp)
target_link_libraries(pulse_virtual_worker_consumers_test PRIVATE pulse_localization shlwapi)

target_sources(pulse_persistence_test PRIVATE src/app/this_pc_argument.cpp)
target_sources(pulse_single_instance_audit_test PRIVATE src/app/this_pc_argument.cpp)
target_sources(pulse_app_controllers_test PRIVATE src/app/this_pc_argument.cpp src/app/update_download_cleanup.cpp)
target_link_libraries(pulse_app_controllers_test PRIVATE crypt32)
add_executable(pulse_single_instance_endpoint_test src/bench/single_instance_endpoint_test.cpp
    src/app/single_instance_coordinator.cpp src/app/open_request_pipe.cpp src/app/shell_tag_command.cpp src/app/this_pc_argument.cpp)
target_link_libraries(pulse_single_instance_endpoint_test PRIVATE user32 advapi32 ole32)
add_executable(pulse_location_foreground_test EXCLUDE_FROM_ALL src/bench/location_foreground_test.cpp)
target_link_libraries(pulse_location_foreground_test PRIVATE user32 comctl32 dwmapi)

add_executable(pulse_host_window_test src/bench/host_window_test.cpp src/app/host_window.cpp
    src/app/single_instance_coordinator.cpp src/app/open_request_pipe.cpp src/app/shell_tag_command.cpp src/app/this_pc_argument.cpp)
target_link_libraries(pulse_host_window_test PRIVATE user32 advapi32 ole32)
add_executable(pulse_window_registry_test src/bench/window_registry_test.cpp)
# Multi-window M7a: where folders opened from outside Pulse go (plan §6).
add_executable(pulse_external_open_test src/bench/external_open_test.cpp src/app/external_open.cpp)
add_executable(pulse_external_open_wait_test EXCLUDE_FROM_ALL
    src/bench/external_open_wait_test.cpp src/app/single_instance_coordinator.cpp
    src/app/open_request_pipe.cpp src/app/this_pc_argument.cpp)
target_link_libraries(pulse_external_open_wait_test PRIVATE user32 ole32 advapi32)
# Internal Explorer delivery shares the bounded external-open queue.
add_executable(pulse_explorer_open_queue_test EXCLUDE_FROM_ALL
    src/bench/explorer_open_queue_test.cpp src/app/single_instance_coordinator.cpp
    src/app/open_request_pipe.cpp src/app/this_pc_argument.cpp)
target_link_libraries(pulse_explorer_open_queue_test PRIVATE user32 ole32 advapi32)
add_executable(pulse_direct_reveal_test EXCLUDE_FROM_ALL
    src/bench/direct_reveal_test.cpp src/app/single_instance_coordinator.cpp
    src/app/open_request_pipe.cpp src/app/this_pc_argument.cpp)
target_link_libraries(pulse_direct_reveal_test PRIVATE user32 ole32 advapi32 pulse_runtime_log)
# Exact-fixture Explorer source and production handoff verification.
add_executable(pulse_explorer_source_probe EXCLUDE_FROM_ALL
    src/bench/explorer_source_probe.cpp src/app/explorer_source_scope.cpp)
target_link_libraries(pulse_explorer_source_probe PRIVATE user32 ole32 oleaut32 shell32 uuid)

# Multi-window M7c: window names and colors (plan §8.3).
add_executable(pulse_window_identity_test src/bench/window_identity_test.cpp src/app/window_identity.cpp)
# Multi-window M7d: the Ctrl+` window switcher (plan section 8, P3).
add_executable(pulse_window_switcher_test src/bench/window_switcher_test.cpp src/app/window_switcher.cpp)
# Multi-window M7e: the Ctrl+Shift+O window overview (plan section 8, P3).
add_executable(pulse_window_overview_test src/bench/window_overview_test.cpp src/app/window_overview.cpp)
# Multi-window M7f: one Ctrl+Shift+T timeline of closed tabs and windows (plan section 8.4).
add_executable(pulse_closed_timeline_test src/bench/closed_timeline_test.cpp)
target_include_directories(pulse_closed_timeline_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
add_executable(pulse_render_cache_sharing_test src/bench/render_cache_sharing_test.cpp)
target_link_libraries(pulse_render_cache_sharing_test PRIVATE user32 d3d11 d2d1)
add_executable(pulse_shell_window_registry_retry_test src/bench/shell_window_registry_retry_test.cpp
    src/app/shell_window_registry.cpp)
target_compile_definitions(pulse_shell_window_registry_retry_test PRIVATE PULSE_SHELL_WINDOW_REGISTRY_TEST=1)
target_link_libraries(pulse_shell_window_registry_retry_test PRIVATE ole32 oleaut32 shell32 shlwapi propsys uuid user32)
target_link_libraries(pulse_shell_tag_registry_test PRIVATE advapi32 shell32 shlwapi)
add_executable(pulse_shell_tag_actions_test src/bench/shell_tag_actions_test.cpp
    src/app/places.cpp src/app/tag_ads_sync.cpp src/fs/fs_enum.cpp src/ui/view_layout.cpp)
target_link_libraries(pulse_shell_tag_actions_test PRIVATE user32 shell32 ole32 uuid advapi32 shlwapi netapi32 pulse_localization pulse_runtime_log)
add_executable(pulse_integration_registry_recovery_test src/bench/integration_registry_recovery_test.cpp)
target_link_libraries(pulse_integration_registry_recovery_test PRIVATE advapi32 shlwapi)
add_executable(pulse_bloom_factory_test src/bench/bloom_factory_test.cpp src/ui/bloom_accent_picker.cpp)
target_link_libraries(pulse_bloom_factory_test PRIVATE d2d1 d3d11 dxgi uuid)
if(PULSE_WITH_SELFTEST)
    target_sources(pulse PRIVATE src/bench/layout_regression_probe.cpp)
endif()
if(PULSE_WITH_SELFTEST)
    target_sources(pulse PRIVATE src/bench/dialog_recovery_test.cpp)
    target_sources(pulse PRIVATE src/bench/tag_color_command_test.cpp)
endif()
add_executable(pulse_view_layout_hit_test src/bench/view_layout_hit_test.cpp src/ui/view_layout.cpp)
add_executable(pulse_pane_marquee_layout_test src/bench/pane_marquee_layout_test.cpp
    src/app/pane_layout.cpp src/ui/view_layout.cpp)

add_executable(pulse_preview_folder_budget_test src/bench/preview_folder_budget_test.cpp
    src/preview_host/preview_file_utils.cpp)
target_link_libraries(pulse_preview_folder_budget_test PRIVATE shlwapi)
add_executable(pulse_notebook_clipping_test src/bench/notebook_clipping_test.cpp
    src/preview_host/notebook_document.cpp src/preview_host/table_document.cpp
    src/preview_host/zip_entry.cpp src/preview_host/doc_payload.cpp
    src/preview_host/markdown_document.cpp third_party/md4c/md4c.c)
target_compile_definitions(pulse_notebook_clipping_test PRIVATE MD4C_USE_UTF16)

add_executable(pulse_preview_data_boundaries_test src/bench/preview_data_boundaries_test.cpp
    src/preview_host/psd_raster.cpp src/preview_host/table_document.cpp src/preview_host/zip_entry.cpp
    src/preview_host/office_model.cpp)
target_link_libraries(pulse_preview_data_boundaries_test PRIVATE ole32 windowscodecs shlwapi uuid xmllite)

add_executable(pulse_rtf_page_text_test src/bench/rtf_page_text_test.cpp
    src/preview_host/office_model.cpp src/preview_host/zip_entry.cpp)
target_link_libraries(pulse_rtf_page_text_test PRIVATE ole32 shlwapi uuid)
add_dependencies(pulse_rtf_page_text_test pulse_preview)
add_executable(pulse_zip_eocd_test src/bench/zip_eocd_test.cpp src/preview_host/udf_listing.cpp)
target_link_libraries(pulse_zip_eocd_test PRIVATE ole32 shell32 shlwapi)

# M15: bounded GIF composition and same-connection preview mapping ACK regression.
add_executable(pulse_gif_decode_test src/bench/gif_decode_test.cpp src/preview_host/gif_decoder.cpp)
target_link_libraries(pulse_gif_decode_test PRIVATE ole32 windowscodecs uuid)
add_executable(pulse_gif_switch_memory_test src/bench/gif_switch_memory_test.cpp)
target_link_libraries(pulse_gif_switch_memory_test PRIVATE ole32 windowscodecs uuid psapi)
add_dependencies(pulse_gif_switch_memory_test pulse_preview)
if(PULSE_WITH_SELFTEST)
    target_compile_definitions(pulse_preview PRIVATE PULSE_PREVIEW_MAPPING_TEST)
    add_executable(pulse_preview_mapping_ack_test src/bench/preview_mapping_ack_test.cpp)
    add_dependencies(pulse_preview_mapping_ack_test pulse_preview)
endif()

add_executable(pulse_preview_interaction_test src/bench/preview_interaction_test.cpp
    src/ui/math_formula.cpp src/ui/math_syntax.cpp src/ui/math_layout.cpp
    src/ui/math_macro.cpp src/ui/math_alphabet.cpp
    src/ui/math_font_metrics.cpp src/ui/math_font_face.cpp
    src/ui/table_view.cpp src/ui/markdown_view.cpp src/ui/syntax_highlight.cpp src/ui/typography.cpp
    src/ui/thumbnail_cache.cpp src/ui/ui_compositor.cpp
    src/preview_host/markdown_document.cpp third_party/md4c/md4c.c)
target_compile_definitions(pulse_preview_interaction_test PRIVATE MD4C_USE_UTF16)
target_link_libraries(pulse_preview_interaction_test PRIVATE dwrite d2d1 d3d11 dxgi dcomp dwmapi shcore
    windowscodecs ole32 shell32 shlwapi user32 gdi32 comctl32 pulse_localization)
pulse_enable_lumatext(pulse_preview_interaction_test)

add_executable(pulse_math_dpi_test src/bench/math_dpi_test.cpp
    src/ui/math_formula.cpp src/ui/math_syntax.cpp src/ui/math_layout.cpp
    src/ui/math_macro.cpp src/ui/math_alphabet.cpp
    src/ui/math_font_metrics.cpp src/ui/math_font_face.cpp)
target_link_libraries(pulse_math_dpi_test PRIVATE dwrite d2d1 ole32 uuid)


# M16-004: real host payload -> TreeView copy -> independent XmlLite parse.
add_executable(pulse_xml_subtree_copy_test src/bench/xml_subtree_copy_test.cpp
    src/ui/tree_view.cpp src/ui/typography.cpp src/ui/ui_compositor.cpp)
target_link_libraries(pulse_xml_subtree_copy_test PRIVATE xmllite dwrite d2d1 d3d11 dxgi dcomp dwmapi shcore
    windowscodecs ole32 shell32 shlwapi user32 gdi32 comctl32 pulse_localization)
pulse_enable_lumatext(pulse_xml_subtree_copy_test)
add_dependencies(pulse_xml_subtree_copy_test pulse_preview)

add_executable(pulse_document_image_cache_test src/bench/document_image_cache_test.cpp src/ui/thumbnail_cache.cpp)
target_link_libraries(pulse_document_image_cache_test PRIVATE d2d1 d3d11 dxgi dwrite windowscodecs ole32 shell32 shlwapi uuid)
add_dependencies(pulse_document_image_cache_test pulse_preview)
get_target_property(PULSE_DOCUMENT_IMAGE_VIEW_SOURCES pulse_preview_interaction_test SOURCES)
list(FILTER PULSE_DOCUMENT_IMAGE_VIEW_SOURCES EXCLUDE REGEX "src/bench/")
add_executable(pulse_document_image_view_test src/bench/document_image_view_test.cpp ${PULSE_DOCUMENT_IMAGE_VIEW_SOURCES})
target_compile_definitions(pulse_document_image_view_test PRIVATE MD4C_USE_UTF16)
target_link_libraries(pulse_document_image_view_test PRIVATE dwrite d2d1 d3d11 dxgi dcomp dwmapi shcore
    windowscodecs ole32 shell32 shlwapi user32 gdi32 comctl32 pulse_localization)
pulse_enable_lumatext(pulse_document_image_view_test)

# M17-005: real input-thread/message-loop lifecycle with fake hook APIs.
add_executable(pulse_preview_handler_pan_thread_test src/bench/preview_handler_pan_thread_test.cpp)
target_link_libraries(pulse_preview_handler_pan_thread_test PRIVATE gdi32 user32)

if(PULSE_WITH_SELFTEST)
    target_sources(pulse PRIVATE src/bench/tray_tags_ui_test.cpp)
endif()

# M18-002: durable, identity-bound update package recovery across process exits.
target_sources(pulse_update_installer_test PRIVATE src/app/update_download_cleanup.cpp)
target_sources(pulse_pack_installer_test PRIVATE src/app/update_download_cleanup.cpp)
target_link_libraries(pulse_pack_installer_test PRIVATE crypt32 advapi32)
target_link_libraries(pulse_update_installer_test PRIVATE crypt32 advapi32)
add_executable(pulse_update_download_cleanup_test src/bench/update_download_cleanup_test.cpp
    src/app/update_download_cleanup.cpp)
target_link_libraries(pulse_update_download_cleanup_test PRIVATE bcrypt crypt32 advapi32 shell32)

add_executable(pulse_places_json_roundtrip_test src/bench/places_json_roundtrip_test.cpp
    src/app/places.cpp src/app/tag_ads_sync.cpp src/fs/fs_enum.cpp src/ui/view_layout.cpp)
target_link_libraries(pulse_places_json_roundtrip_test PRIVATE user32 shell32 ole32 uuid advapi32 shlwapi netapi32 pulse_localization
    pulse_runtime_log)

add_executable(pulse_index_exclusion_concurrency_test src/bench/index_exclusion_concurrency_test.cpp ${query_narrow_sources})
target_include_directories(pulse_index_exclusion_concurrency_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(pulse_index_exclusion_concurrency_test PRIVATE advapi32 shlwapi ole32 shell32 netapi32 mpr pulse_localization pulse_runtime_log)

add_executable(pulse_index_volume_fault_test src/bench/index_volume_fault_test.cpp ${delta_replay_sources})
target_link_libraries(pulse_index_volume_fault_test PRIVATE ${delta_replay_libraries} pulse_runtime_log)
foreach(volume_fault_property INCLUDE_DIRECTORIES COMPILE_DEFINITIONS LINK_OPTIONS)
    get_target_property(volume_fault_value pulse_index_engine_test ${volume_fault_property})
    if(volume_fault_value)
        set_property(TARGET pulse_index_volume_fault_test PROPERTY ${volume_fault_property} "${volume_fault_value}")
    endif()
endforeach()
target_compile_definitions(pulse_index_volume_fault_test PRIVATE PULSE_INDEX_VOLUME_FAULT_TEST=1)

add_executable(pulse_syntax_span_bounds_test
    src/bench/syntax_span_bounds_test.cpp src/ui/syntax_highlight.cpp)
add_executable(pulse_preview_orientation_test src/bench/preview_orientation_test.cpp)
target_link_libraries(pulse_preview_orientation_test PRIVATE ole32 windowscodecs)
add_dependencies(pulse_preview_orientation_test pulse_preview)

add_executable(pulse_content_search_snapshot_test src/bench/content_search_snapshot_test.cpp)

add_executable(pulse_advanced_search_query_test src/bench/advanced_search_query_test.cpp
    src/bench/dialog_gallery.rc
    src/ui/dialog_lifecycle.cpp
    src/ui/advanced_search_dialog.cpp src/ui/edit_host.cpp src/ui/fluent_components.cpp src/ui/ai_panel_icons.cpp
    src/ui/tab_shape.cpp src/ui/typography.cpp src/ui/ui_compositor.cpp src/ui/window_helpers.cpp
    src/app/search_query.cpp src/app/search_query_rewrite.cpp
    src/index/index_query.cpp src/index/search_kinds.cpp src/index/filename_pinyin.cpp)
target_compile_definitions(pulse_advanced_search_query_test PRIVATE PULSE_ADVANCED_QUERY_TEST)
target_link_options(pulse_advanced_search_query_test PRIVATE /MANIFEST:NO)
target_link_libraries(pulse_advanced_search_query_test PRIVATE d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore
    ole32 windowscodecs comctl32 shell32 shlwapi uxtheme pulse_localization)
pulse_enable_lumatext(pulse_advanced_search_query_test)

add_executable(pulse_markdown_image_uri_test src/bench/markdown_image_uri_test.cpp ${PULSE_DOCUMENT_IMAGE_VIEW_SOURCES})
target_compile_definitions(pulse_markdown_image_uri_test PRIVATE MD4C_USE_UTF16)
target_link_libraries(pulse_markdown_image_uri_test PRIVATE dwrite d2d1 d3d11 dxgi dcomp dwmapi shcore
    windowscodecs ole32 shell32 shlwapi user32 gdi32 comctl32 pulse_localization)
pulse_enable_lumatext(pulse_markdown_image_uri_test)

add_executable(pulse_preview_image_cache_race_test src/bench/preview_image_cache_race_test.cpp src/preview_host/doc_payload.cpp)
target_compile_definitions(pulse_preview_image_cache_race_test PRIVATE PULSE_PREVIEW_IMAGE_CACHE_RACE_TEST=1)

if(PULSE_WITH_SELFTEST)
    target_sources(pulse PRIVATE src/bench/tab_pin_boundary_test.cpp)
endif()

add_executable(pulse_enum_benchmark_audit_test src/bench/enum_benchmark_audit_test.cpp)

# Merged targets inherit the same document-image lifetime and GIF decoder sources.
target_compile_definitions(pulse_file_picker_operations_test PRIVATE PULSE_FILE_PICKER_OPERATIONS_STANDALONE=1)
get_property(unified_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(unified_target IN LISTS unified_targets)
    get_target_property(unified_sources ${unified_target} SOURCES)
    if("${unified_sources}" MATCHES "markdown_view[.]cpp" AND NOT "${unified_sources}" MATCHES "markdown_image_metadata[.]cpp")
        target_sources(${unified_target} PRIVATE src/ui/markdown_image_metadata.cpp)
    endif()
endforeach()

foreach(address_test address_completion address_features create_progress details_tree_refresh)
    add_executable(pulse_${address_test}_test src/bench/${address_test}_test.cpp $<TARGET_OBJECTS:pulse>)
    # Resolve after dialog modules append their libraries to Pulse.
    target_link_libraries(pulse_${address_test}_test PRIVATE "$<TARGET_PROPERTY:pulse,LINK_LIBRARIES>")
    foreach(address_property INCLUDE_DIRECTORIES COMPILE_DEFINITIONS COMPILE_OPTIONS LINK_OPTIONS)
        get_target_property(address_value pulse ${address_property})
        if(address_value)
            set_property(TARGET pulse_${address_test}_test PROPERTY ${address_property} "${address_value}")
        endif()
    endforeach()
endforeach()

include(cmake/setup.cmake)

# Large legitimate indexes must round-trip beyond the former five-million cap.
add_executable(pulse_index_capacity_test src/bench/index_capacity_test.cpp ${delta_replay_sources})
target_link_libraries(pulse_index_capacity_test PRIVATE ${delta_replay_libraries} pulse_runtime_log)
foreach(capacity_property INCLUDE_DIRECTORIES COMPILE_DEFINITIONS LINK_OPTIONS)
    get_target_property(capacity_value pulse_index_engine_test ${capacity_property})
    if(capacity_value)
        set_property(TARGET pulse_index_capacity_test PROPERTY ${capacity_property} "${capacity_value}")
    endif()
endforeach()

# Diagnostic events are used by both production preview sources and their isolated probes.
get_property(diagnostics_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(diagnostics_target IN LISTS diagnostics_targets)
    get_target_property(diagnostics_sources ${diagnostics_target} SOURCES)
    if(diagnostics_sources MATCHES "thumbnail_cache[.]cpp|preview_handler_host[.]cpp")
        target_link_libraries(${diagnostics_target} PRIVATE pulse_runtime_log)
    endif()
endforeach()

add_executable(pulse_support_report_test src/bench/support_report_test.cpp)
target_link_libraries(pulse_support_report_test PRIVATE pulse_crash_reporter)

add_executable(pulse_sheet_fill_test src/bench/sheet_fill_test.cpp src/preview_host/table_document.cpp src/preview_host/zip_entry.cpp src/ui/table_view.cpp src/ui/typography.cpp src/ui/ui_compositor.cpp)
target_link_libraries(pulse_sheet_fill_test PRIVATE dwrite d2d1 d3d11 dxgi dcomp dwmapi shcore windowscodecs ole32 shell32 shlwapi user32 gdi32 comctl32 xmllite pulse_localization)
pulse_enable_lumatext(pulse_sheet_fill_test)

add_executable(pulse_window_arrange_test src/bench/window_arrange_test.cpp src/app/window_arrange.cpp)
target_compile_options(pulse_window_arrange_test PRIVATE /W4 /permissive- /utf-8)
target_compile_definitions(pulse_window_arrange_test PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)

include(cmake/PulsePickerBridge.cmake)
target_sources(pulse_file_picker_model_test PRIVATE src/ui/file_save_model.cpp src/ui/file_save_revalidation.cpp src/ui/file_save_access_policy.cpp)
target_sources(pulse_dialogs_test PRIVATE src/ui/file_save_model.cpp src/ui/file_save_revalidation.cpp src/ui/file_save_access_policy.cpp)

include(cmake/PulseDialogRuntime.cmake)
include(cmake/PulseWinrtPicker.cmake)
target_link_libraries(pulse_file_picker_model_test PRIVATE advapi32)

include(cmake/PulsePickerInProcess.cmake)

add_executable(pulse_entry_command_app_test EXCLUDE_FROM_ALL
    src/bench/entry_command_app_test.cpp src/app/shell_integration_registry.cpp)
target_link_libraries(pulse_entry_command_app_test PRIVATE user32 advapi32 shlwapi ole32)

add_executable(pulse_hot_entry_app_test EXCLUDE_FROM_ALL src/bench/hot_entry_app_test.cpp)
target_link_libraries(pulse_hot_entry_app_test PRIVATE user32 advapi32 ole32)

include(cmake/PulseDialogAuto.cmake)
include(cmake/PulseDirectRevealBootstrap.cmake)

if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(PULSE_DIALOG_PACK_DIR "${CMAKE_BINARY_DIR}/dialog-pack")
    set(PULSE_DIALOG_PACK_CATALOG "${CMAKE_BINARY_DIR}/generated/dialog_pack_catalog.h")
    # 32-bit processes need Stub32/Core32/Inject32 (and the x86 explorer bridge,
    # paired with Core32). They come from a separate x86 build
    # (scripts\build_dialog_x86.bat), which must be built before this catalog.
    set(PULSE_DIALOG_X86_DIR "" CACHE PATH
        "x86 build folder whose takeover binaries join the dialog pack (empty: x64-only pack)")
    set(PULSE_DIALOG_PACK_X86_FILES)
    if(PULSE_DIALOG_X86_DIR)
        foreach(dialog_x86_name PulseDialogStub32.dll PulseDialogCore32.dll PulseDialogInject32.exe
                pulse_explorer_bridge.exe)
            if(NOT EXISTS "${PULSE_DIALOG_X86_DIR}/${dialog_x86_name}")
                message(FATAL_ERROR "PULSE_DIALOG_X86_DIR lacks ${dialog_x86_name}: ${PULSE_DIALOG_X86_DIR} "
                    "(run scripts\\build_dialog_x86.bat first, or clear PULSE_DIALOG_X86_DIR)")
            endif()
        endforeach()
        # The pack names files by base name; the x86 explorer bridge ships as
        # pulse_explorer_bridge32.exe, as DialogBridgeStage did.
        set(PULSE_DIALOG_X86_BRIDGE "${CMAKE_BINARY_DIR}/dialog-pack-x86/pulse_explorer_bridge32.exe")
        add_custom_command(OUTPUT "${PULSE_DIALOG_X86_BRIDGE}"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${PULSE_DIALOG_X86_DIR}/pulse_explorer_bridge.exe" "${PULSE_DIALOG_X86_BRIDGE}"
            DEPENDS "${PULSE_DIALOG_X86_DIR}/pulse_explorer_bridge.exe"
            VERBATIM)
        list(APPEND PULSE_DIALOG_PACK_X86_FILES
            "${PULSE_DIALOG_X86_DIR}/PulseDialogStub32.dll"
            "${PULSE_DIALOG_X86_DIR}/PulseDialogCore32.dll"
            "${PULSE_DIALOG_X86_DIR}/PulseDialogInject32.exe"
            "${PULSE_DIALOG_X86_BRIDGE}")
    endif()
    add_custom_command(OUTPUT "${PULSE_DIALOG_PACK_CATALOG}"
        COMMAND pulse_pack_catalog --key dialog --symbol Dialog --version "${PULSE_VERSION}"
            --channel "${PULSE_CONTENT_PACK_CHANNEL}"
            --base-url "https://github.com/jimmgreen/pulse/releases/download/v${PULSE_VERSION}/"
            --out-dir "${PULSE_DIALOG_PACK_DIR}" --header "${PULSE_DIALOG_PACK_CATALOG}"
            "$<TARGET_FILE:pulse_dialog_stub>"
            "$<TARGET_FILE:pulse_dialog_core>"
            "$<TARGET_FILE:pulse_dialog_broker>"
            "$<TARGET_FILE:pulse_dialog_overlay>"
            "$<TARGET_FILE:pulse_dialog_admin_auto>"
            ${PULSE_DIALOG_PACK_X86_FILES}
        DEPENDS pulse_pack_catalog
            pulse_dialog_stub "$<TARGET_FILE:pulse_dialog_stub>"
            pulse_dialog_core "$<TARGET_FILE:pulse_dialog_core>"
            pulse_dialog_broker "$<TARGET_FILE:pulse_dialog_broker>"
            pulse_dialog_overlay "$<TARGET_FILE:pulse_dialog_overlay>"
            pulse_dialog_admin_auto "$<TARGET_FILE:pulse_dialog_admin_auto>"
            ${PULSE_DIALOG_PACK_X86_FILES}
        COMMENT "Dialog takeover on-demand pack catalog"
        VERBATIM)
    add_custom_target(pulse_dialog_pack DEPENDS "${PULSE_DIALOG_PACK_CATALOG}")
    add_executable(pulse_dialog_pack_test EXCLUDE_FROM_ALL
        src/bench/dialog_pack_test.cpp src/app/dialog_pack.cpp src/app/content_pack.cpp
        src/app/pack_installer.cpp src/app/update_installer.cpp src/app/update_stage.cpp
        src/app/update_transport.cpp src/app/update_download_cleanup.cpp)
    target_compile_definitions(pulse_dialog_pack_test PRIVATE PULSE_DIALOG_PACK_NO_CATALOG=1 PULSE_CONTENT_PACK_NO_CATALOG=1)
    target_include_directories(pulse_dialog_pack_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
    target_link_libraries(pulse_dialog_pack_test PRIVATE
        pulse_dialog_bridge_paths pulse_runtime_log bcrypt cabinet shell32 user32 winhttp crypt32 advapi32)
    add_dependencies(pulse_dialog_pack_test pulse_dialog_pack)
    if(TARGET pulse)
        add_dependencies(pulse pulse_dialog_pack)
        target_sources(pulse PRIVATE "${PULSE_DIALOG_PACK_CATALOG}")
    endif()
    # The elevated provisioning step verifies the pack against this same catalog,
    # compiled into setup (installed as uninstall.exe under Program Files).
    if(TARGET pulse_setup)
        add_dependencies(pulse_setup pulse_dialog_pack)
        target_include_directories(pulse_setup PRIVATE "${CMAKE_BINARY_DIR}/generated")
    endif()
else()
    if(TARGET pulse)
        target_compile_definitions(pulse PRIVATE PULSE_DIALOG_PACK_NO_CATALOG=1)
    endif()
    if(TARGET pulse_setup)
        target_compile_definitions(pulse_setup PRIVATE PULSE_DIALOG_PACK_NO_CATALOG=1)
    endif()
endif()

# Bounded, same-user dialog location snapshot (isolated namespace regression).
add_executable(pulse_picker_places_snapshot_test EXCLUDE_FROM_ALL src/bench/picker_places_snapshot_test.cpp)
add_executable(pulse_picker_layout_test EXCLUDE_FROM_ALL src/bench/picker_layout_settings_test.cpp src/common/picker_layout_settings.cpp)
target_include_directories(pulse_picker_layout_test PRIVATE src)
target_link_libraries(pulse_picker_layout_test PRIVATE user32 advapi32 gdi32)
add_executable(pulse_picker_layout_ui_test EXCLUDE_FROM_ALL src/bench/picker_layout_ui_test.cpp src/common/picker_layout_settings.cpp)
target_link_libraries(pulse_picker_layout_ui_test PRIVATE user32 advapi32 gdi32 ole32)
target_link_libraries(pulse_picker_places_snapshot_test PRIVATE advapi32)
# Isolated VHDX fixture; runtime requires a Windows administrator token.
add_library(pulse_virtual_disk_fault_test STATIC src/common/virtual_disk_eject.cpp)
target_compile_features(pulse_virtual_disk_fault_test PRIVATE cxx_std_20)
target_compile_options(pulse_virtual_disk_fault_test PRIVATE /W4 /permissive- /utf-8)
target_compile_definitions(pulse_virtual_disk_fault_test PUBLIC PULSE_VIRTUAL_DISK_FAULT_TEST=1)
target_compile_definitions(pulse_virtual_disk_fault_test PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
target_link_libraries(pulse_virtual_disk_fault_test PUBLIC virtdisk advapi32 setupapi cfgmgr32)
add_executable(pulse_drive_eject_test src/bench/drive_eject_test.cpp
    src/ops/elevated_transfer_client.cpp src/ipc/elevated_transfer_transport.cpp)
target_compile_features(pulse_drive_eject_test PRIVATE cxx_std_20)
target_compile_options(pulse_drive_eject_test PRIVATE /W4 /permissive- /utf-8)
target_compile_definitions(pulse_drive_eject_test PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
target_link_libraries(pulse_drive_eject_test PRIVATE user32 gdi32 shell32 advapi32 bcrypt pulse_virtual_disk_fault_test)

add_executable(pulse_spring_motion_test src/bench/spring_motion_test.cpp)
target_link_libraries(pulse_spring_motion_test PRIVATE user32)
add_executable(pulse_recycle_restore_index_test src/bench/recycle_restore_index_test.cpp)
add_executable(pulse_operation_refresh_test src/bench/operation_refresh_test.cpp)
add_executable(pulse_item_check_motion_test src/bench/item_check_motion_test.cpp)
add_executable(pulse_wall_row_aspects_test src/bench/wall_row_aspects_test.cpp)

add_executable(pulse_startup_idle_test src/bench/startup_idle_test.cpp)
target_link_libraries(pulse_startup_idle_test PRIVATE user32)

if(TARGET pulse)
    target_compile_definitions(pulse PRIVATE PULSE_STARTUP_TRACE_DIAGNOSTICS=1)
endif()

get_target_property(PULSE_LISTING_TEST_SOURCES pulse_selection_caps_test SOURCES)
list(FILTER PULSE_LISTING_TEST_SOURCES EXCLUDE REGEX "selection_caps_test[.]cpp$")
add_executable(pulse_listing_filter_perf_test src/bench/listing_filter_perf_test.cpp ${PULSE_LISTING_TEST_SOURCES} src/app/entry_sort.cpp src/fs/fs_snapshot.cpp)
get_target_property(PULSE_LISTING_TEST_LIBS pulse_selection_caps_test LINK_LIBRARIES)
target_link_libraries(pulse_listing_filter_perf_test PRIVATE ${PULSE_LISTING_TEST_LIBS})
target_include_directories(pulse_listing_filter_perf_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_sources(pulse_listing_filter_perf_test PRIVATE src/app/git_status.cpp src/app/tag_query.cpp)
target_sources(pulse_selection_caps_test PRIVATE src/app/git_status.cpp src/app/tag_query.cpp src/app/entry_sort.cpp)

if(EXISTS "${CMAKE_BINARY_DIR}/listing_filter_baseline_app_model.cpp")
get_target_property(PULSE_FILTER_BASELINE_SOURCES pulse_listing_filter_perf_test SOURCES)
list(FILTER PULSE_FILTER_BASELINE_SOURCES EXCLUDE REGEX "(^|/)app_model[.]cpp$")
add_executable(pulse_listing_filter_baseline EXCLUDE_FROM_ALL ${PULSE_FILTER_BASELINE_SOURCES} "${CMAKE_BINARY_DIR}/listing_filter_baseline_app_model.cpp")
target_include_directories(pulse_listing_filter_baseline PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/app" "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(pulse_listing_filter_baseline PRIVATE ${PULSE_LISTING_TEST_LIBS})
endif()

# Data-only preview lifetime checks share production parsers without creating a GPU device.
get_target_property(PULSE_PREVIEW_BUFFER_SOURCES pulse_preview_view_audit_test SOURCES)
list(FILTER PULSE_PREVIEW_BUFFER_SOURCES EXCLUDE REGEX "src/bench/")
add_executable(pulse_preview_buffer_lifetime_test ${PULSE_PREVIEW_BUFFER_SOURCES}
    src/ui/archive_preview.cpp src/ui/view_layout.cpp src/bench/preview_buffer_lifetime_test.cpp)
get_target_property(PULSE_PREVIEW_BUFFER_LIBRARIES pulse_preview_view_audit_test LINK_LIBRARIES)
target_compile_definitions(pulse_preview_buffer_lifetime_test PRIVATE MD4C_USE_UTF16)
target_link_libraries(pulse_preview_buffer_lifetime_test PRIVATE ${PULSE_PREVIEW_BUFFER_LIBRARIES})
pulse_enable_lumatext(pulse_preview_buffer_lifetime_test)
get_target_property(PULSE_PREVIEW_BUFFER_OPTIONS pulse_preview_buffer_lifetime_test COMPILE_OPTIONS)
list(TRANSFORM PULSE_PREVIEW_BUFFER_OPTIONS REPLACE "^/W4$" "$<$<COMPILE_LANGUAGE:CXX>:/W4>")
set_target_properties(pulse_preview_buffer_lifetime_test PROPERTIES COMPILE_OPTIONS "${PULSE_PREVIEW_BUFFER_OPTIONS}")

# Quick Look's archive thumbnail view: grid model and pictures read out of an archive.
add_executable(pulse_archive_thumbnail_test ${PULSE_PREVIEW_BUFFER_SOURCES}
    src/ui/archive_preview.cpp src/ui/view_layout.cpp src/preview_host/archive_member.cpp src/bench/archive_thumbnail_test.cpp)
target_compile_definitions(pulse_archive_thumbnail_test PRIVATE MD4C_USE_UTF16)
target_link_libraries(pulse_archive_thumbnail_test PRIVATE ${PULSE_PREVIEW_BUFFER_LIBRARIES} windowscodecs shlwapi ole32)
pulse_enable_lumatext(pulse_archive_thumbnail_test)
set_target_properties(pulse_archive_thumbnail_test PROPERTIES COMPILE_OPTIONS "${PULSE_PREVIEW_BUFFER_OPTIONS}")

target_sources(pulse_content_enumeration_test PRIVATE src/bench/content_match_perf_test.cpp)

# Focused preview highlight rendering and selection delta regressions.
add_executable(pulse_search_highlights_test src/bench/search_highlights_test.cpp)
add_executable(pulse_marquee_selection_test src/bench/marquee_selection_test.cpp)
add_executable(pulse_list_selection_gesture_test EXCLUDE_FROM_ALL src/bench/list_selection_gesture_test.cpp)
add_executable(pulse_search_highlight_render_test ${PULSE_PREVIEW_BUFFER_SOURCES}
    src/bench/search_highlight_render_test.cpp)
target_compile_definitions(pulse_search_highlight_render_test PRIVATE MD4C_USE_UTF16)
target_link_libraries(pulse_search_highlight_render_test PRIVATE ${PULSE_PREVIEW_BUFFER_LIBRARIES})
pulse_enable_lumatext(pulse_search_highlight_render_test)
get_target_property(PULSE_HIGHLIGHT_OPTIONS pulse_search_highlight_render_test COMPILE_OPTIONS)
list(TRANSFORM PULSE_HIGHLIGHT_OPTIONS REPLACE "^/W4$" "$<$<COMPILE_LANGUAGE:CXX>:/W4>")
set_target_properties(pulse_search_highlight_render_test PROPERTIES COMPILE_OPTIONS "${PULSE_HIGHLIGHT_OPTIONS}")

add_executable(pulse_preview_payload_test src/bench/preview_payload_test.cpp src/ui/thumbnail_cache.cpp)
target_link_libraries(pulse_preview_payload_test PRIVATE d2d1 d3d11 dxgi dwrite windowscodecs ole32 shell32 shlwapi uuid pulse_crash_reporter)

add_executable(pulse_index_match_cache_test src/bench/index_match_cache_test.cpp ${query_narrow_sources})
target_include_directories(pulse_index_match_cache_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(pulse_index_match_cache_test PRIVATE advapi32 shlwapi ole32 shell32 netapi32 mpr pulse_localization pulse_runtime_log)

add_executable(pulse_preview_identity_test ${PULSE_PREVIEW_BUFFER_SOURCES}
    src/ui/archive_preview.cpp src/ui/view_layout.cpp src/bench/preview_identity_test.cpp)
target_compile_definitions(pulse_preview_identity_test PRIVATE MD4C_USE_UTF16)
target_link_libraries(pulse_preview_identity_test PRIVATE ${PULSE_PREVIEW_BUFFER_LIBRARIES})
pulse_enable_lumatext(pulse_preview_identity_test)
get_target_property(PULSE_IDENTITY_OPTIONS pulse_preview_identity_test COMPILE_OPTIONS)
list(TRANSFORM PULSE_IDENTITY_OPTIONS REPLACE "^/W4$" "$<$<COMPILE_LANGUAGE:CXX>:/W4>")
set_target_properties(pulse_preview_identity_test PROPERTIES COMPILE_OPTIONS "${PULSE_IDENTITY_OPTIONS}")
add_executable(pulse_plain_highlight_test src/bench/plain_highlight_test.cpp)
target_link_libraries(pulse_plain_highlight_test PRIVATE dwrite)
add_executable(pulse_plain_highlight_render_test src/bench/plain_highlight_render_test.cpp)
target_link_libraries(pulse_plain_highlight_render_test PRIVATE dwrite d2d1 d3d11 dxgi)

# Rebuild the saved engine with the identical controlled benchmark fixture.
if(EXISTS "${CMAKE_BINARY_DIR}/index_match_cache_before/index_engine.cpp")
set(PULSE_MATCH_BASELINE_SOURCES ${query_narrow_sources})
list(FILTER PULSE_MATCH_BASELINE_SOURCES EXCLUDE REGEX "(^|/)index_engine[.]cpp$")
add_executable(pulse_index_match_cache_baseline EXCLUDE_FROM_ALL src/bench/index_match_cache_test.cpp
    ${PULSE_MATCH_BASELINE_SOURCES} "${CMAKE_BINARY_DIR}/index_match_cache_before/index_engine.cpp")
target_include_directories(pulse_index_match_cache_baseline PRIVATE "${CMAKE_BINARY_DIR}/generated" "${CMAKE_CURRENT_SOURCE_DIR}/src/index")
target_link_libraries(pulse_index_match_cache_baseline PRIVATE advapi32 shlwapi ole32 shell32 netapi32 mpr pulse_localization pulse_runtime_log)
endif()

add_executable(pulse_source_identity_test src/bench/source_identity_test.cpp)

add_executable(pulse_preview_storage_test ${PULSE_PREVIEW_BUFFER_SOURCES}
    src/ui/archive_preview.cpp src/ui/view_layout.cpp src/bench/preview_storage_test.cpp)
target_compile_definitions(pulse_preview_storage_test PRIVATE MD4C_USE_UTF16)
target_link_libraries(pulse_preview_storage_test PRIVATE ${PULSE_PREVIEW_BUFFER_LIBRARIES})
pulse_enable_lumatext(pulse_preview_storage_test)
get_target_property(PULSE_STORAGE_OPTIONS pulse_preview_storage_test COMPILE_OPTIONS)
list(TRANSFORM PULSE_STORAGE_OPTIONS REPLACE "^/W4$" "$<$<COMPILE_LANGUAGE:CXX>:/W4>")
set_target_properties(pulse_preview_storage_test PROPERTIES COMPILE_OPTIONS "${PULSE_STORAGE_OPTIONS}")

# Main-window text measurements survive initialization of an auxiliary window.
add_executable(pulse_compositor_measure_cache_test EXCLUDE_FROM_ALL
    src/bench/compositor_measure_cache_test.cpp src/ui/typography.cpp src/ui/ui_compositor.cpp)
target_link_libraries(pulse_compositor_measure_cache_test PRIVATE
    d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 windowscodecs user32 gdi32 comctl32 pulse_localization)
pulse_enable_lumatext(pulse_compositor_measure_cache_test)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/build/startup_graphics_before/ui_compositor.cpp")
    add_executable(pulse_compositor_measure_cache_before EXCLUDE_FROM_ALL
        src/bench/compositor_measure_cache_test.cpp src/ui/typography.cpp
        build/startup_graphics_before/ui_compositor.cpp)
    target_include_directories(pulse_compositor_measure_cache_before PRIVATE src/ui)
    target_link_libraries(pulse_compositor_measure_cache_before PRIVATE
        d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 windowscodecs user32 gdi32 comctl32 pulse_localization)
    pulse_enable_lumatext(pulse_compositor_measure_cache_before)
endif()

# Measure actual independent menu rendering with shared dependencies.
foreach(menu_frame_variant IN ITEMS test before)
    if(menu_frame_variant STREQUAL "before")
        set(menu_frame_source "${CMAKE_CURRENT_SOURCE_DIR}/build/menu_frame_before/fluent_menu.cpp")
        if(NOT EXISTS "${menu_frame_source}")
            continue()
        endif()
    else()
        set(menu_frame_source src/ui/fluent_menu.cpp src/ui/native_menu_surface.cpp)
    endif()
    set(menu_frame_target pulse_menu_frame_${menu_frame_variant})
    add_executable(${menu_frame_target} EXCLUDE_FROM_ALL src/bench/menu_frame_test.cpp src/bench/child_edit_test.rc
        src/ui/typography.cpp src/ui/ui_compositor.cpp src/ui/edit_host.cpp src/ui/fluent_components.cpp
        ${menu_frame_source} src/ui/tab_shape.cpp src/ui/window_material.cpp)
    target_include_directories(${menu_frame_target} PRIVATE "${CMAKE_BINARY_DIR}/generated" src/ui)
    target_link_options(${menu_frame_target} PRIVATE /MANIFEST:NO)
    target_link_libraries(${menu_frame_target} PRIVATE d3d11 d2d1 dwrite dxgi dcomp dwmapi
        shcore ole32 windowscodecs user32 gdi32 comctl32 uxtheme shell32 imm32 pulse_localization)
    pulse_enable_lumatext(${menu_frame_target})
endforeach()

add_executable(pulse_visible_text_test EXCLUDE_FROM_ALL
    src/bench/visible_text_test.cpp src/ui/visible_text_renderer.cpp)
target_compile_features(pulse_visible_text_test PRIVATE cxx_std_20)
target_compile_definitions(pulse_visible_text_test PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(pulse_visible_text_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(pulse_visible_text_test PRIVATE d3d11 d2d1 dwrite dxgi ole32 uuid)

add_executable(pulse_transfer_stage_timing_test src/bench/transfer_stage_timing_test.cpp)

# Same real copy/conflict workload with the former quadratic counter, opt-in build only.
get_target_property(conflict_baseline_sources pulse_ops_test SOURCES)
get_target_property(conflict_baseline_libraries pulse_ops_test LINK_LIBRARIES)
add_executable(pulse_ops_conflict_baseline_test EXCLUDE_FROM_ALL ${conflict_baseline_sources})
target_link_libraries(pulse_ops_conflict_baseline_test PRIVATE ${conflict_baseline_libraries})
target_compile_definitions(pulse_ops_conflict_baseline_test PRIVATE PULSE_CONFLICT_SNAPSHOT_BASELINE=1)
add_dependencies(pulse_ops_conflict_baseline_test pulse_shell)

# Matched-code delivery benchmarks; baseline snapshots are explicitly saved before edits.
get_target_property(copy_delivery_sources pulse_ops_bench SOURCES)
get_target_property(copy_delivery_libraries pulse_ops_bench LINK_LIBRARIES)
list(REMOVE_ITEM copy_delivery_sources src/bench/ops_bench_main.cpp)
add_executable(pulse_copy_delivery_bench src/bench/copy_delivery_bench_main.cpp ${copy_delivery_sources})
target_link_libraries(pulse_copy_delivery_bench PRIVATE ${copy_delivery_libraries})
add_executable(pulse_copy_recovery_test EXCLUDE_FROM_ALL src/bench/copy_delivery_bench_main.cpp ${copy_delivery_sources})
target_compile_definitions(pulse_copy_recovery_test PRIVATE PULSE_COPY_RECOVERY_TEST=1)
target_link_libraries(pulse_copy_recovery_test PRIVATE ${copy_delivery_libraries})
if(EXISTS "${CMAKE_BINARY_DIR}/copy_delivery_before/src/ops/ops_manager.cpp")
    set(copy_delivery_baseline_sources ${copy_delivery_sources})
    list(FILTER copy_delivery_baseline_sources EXCLUDE REGEX "(ops_manager|transfer_engine)\\.cpp$")
    add_executable(pulse_copy_delivery_baseline src/bench/copy_delivery_bench_main.cpp
        ${copy_delivery_baseline_sources}
        "${CMAKE_BINARY_DIR}/copy_delivery_before/src/ops/ops_manager.cpp"
        "${CMAKE_BINARY_DIR}/copy_delivery_before/src/ops/transfer_engine.cpp")
    target_include_directories(pulse_copy_delivery_baseline PRIVATE
        "${CMAKE_BINARY_DIR}/copy_delivery_before/src/ops" "${CMAKE_CURRENT_SOURCE_DIR}/src/ops")
    target_link_libraries(pulse_copy_delivery_baseline PRIVATE ${copy_delivery_libraries})
endif()

add_executable(pulse_copy_security_compatibility_test EXCLUDE_FROM_ALL
    src/bench/copy_security_compatibility_test.cpp src/ops/transfer_engine.cpp)
target_link_libraries(pulse_copy_security_compatibility_test PRIVATE ole32 advapi32 crypt32 ncrypt)

add_executable(pulse_copy_pool_control_test EXCLUDE_FROM_ALL
    src/bench/copy_pool_control_test.cpp src/ops/transfer_engine.cpp)
target_link_libraries(pulse_copy_pool_control_test PRIVATE pulse_runtime_log)

add_executable(pulse_overwrite_authorization_contract_test EXCLUDE_FROM_ALL
    src/bench/overwrite_authorization_contract_test.cpp src/ops/undo_file_version.cpp)
target_link_libraries(pulse_overwrite_authorization_contract_test PRIVATE bcrypt ole32)

add_executable(pulse_replacement_backup_test EXCLUDE_FROM_ALL src/bench/replacement_backup_test.cpp src/ops/replacement_backup.cpp)
target_link_libraries(pulse_replacement_backup_test PRIVATE ole32 bcrypt)

add_executable(pulse_copy_fault_test EXCLUDE_FROM_ALL src/bench/copy_fault_test.cpp src/ops/transfer_engine.cpp)
target_link_libraries(pulse_copy_fault_test PRIVATE ole32 pulse_runtime_log)
add_executable(pulse_resource_thread_test EXCLUDE_FROM_ALL src/bench/resource_thread_test.cpp src/ops/transfer_engine.cpp)
target_compile_definitions(pulse_resource_thread_test PRIVATE PULSE_RESOURCE_REUSE_TEST=1)
target_link_libraries(pulse_resource_thread_test PRIVATE ole32 shell32 advapi32 uuid)

# Copy pipeline components are shared by production and focused operation fixtures.
get_property(copy_pipeline_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(copy_target IN LISTS copy_pipeline_targets)
    get_target_property(copy_sources ${copy_target} SOURCES)
    if("src/ops/ops_manager.cpp" IN_LIST copy_sources)
        target_sources(${copy_target} PRIVATE src/ops/replacement_backup.cpp)
        target_link_libraries(${copy_target} PRIVATE pulse_image_neighbor_launch)
    endif()
    if("src/ops/transfer_engine.cpp" IN_LIST copy_sources)
        target_sources(${copy_target} PRIVATE src/ops/verification_worker.cpp src/ops/transfer_device_budget.cpp)
        target_link_libraries(${copy_target} PRIVATE bcrypt)
    endif()
endforeach()
add_executable(pulse_verification_worker_test EXCLUDE_FROM_ALL
    src/bench/verification_worker_test.cpp src/ops/verification_worker.cpp)
target_link_libraries(pulse_verification_worker_test PRIVATE bcrypt)
add_executable(pulse_transfer_device_budget_test EXCLUDE_FROM_ALL
    src/bench/transfer_device_budget_test.cpp src/ops/transfer_device_budget.cpp)
add_executable(pulse_target_directory_cache_test EXCLUDE_FROM_ALL src/bench/target_directory_cache_test.cpp)

add_executable(pulse_transfer_enumeration_cursor_test EXCLUDE_FROM_ALL src/bench/transfer_enumeration_cursor_test.cpp)

add_executable(pulse_copy_block_experiment EXCLUDE_FROM_ALL src/bench/copy_block_experiment.cpp src/ops/verification_worker.cpp)
target_link_libraries(pulse_copy_block_experiment PRIVATE bcrypt ole32)

add_executable(pulse_thumbnail_writer_test src/bench/thumbnail_writer_test.cpp src/ui/thumbnail_disk_cache.cpp)
target_link_libraries(pulse_thumbnail_writer_test PRIVATE d2d1 windowscodecs ole32 shell32 shlwapi uuid)
add_executable(pulse_shell_bitmap_orientation_test src/bench/shell_bitmap_orientation_test.cpp)
target_link_libraries(pulse_shell_bitmap_orientation_test PRIVATE gdi32)
add_executable(pulse_thumbnail_orientation_cache_test src/bench/thumbnail_orientation_cache_test.cpp)
target_link_libraries(pulse_thumbnail_orientation_cache_test PRIVATE d2d1 windowscodecs ole32 shell32 shlwapi uuid)

add_executable(pulse_wall_layout_job_test src/bench/wall_layout_job_test.cpp src/ui/view_layout.cpp)

add_executable(pulse_image_grid_benchmark src/bench/image_grid_benchmark.cpp src/ui/thumbnail_cache.cpp)
target_link_libraries(pulse_image_grid_benchmark PRIVATE d2d1 d3d11 dxgi dwrite windowscodecs ole32 shell32 shlwapi uuid psapi pulse_runtime_log)
add_executable(pulse_wall_aspect_demand_test src/bench/wall_aspect_demand_test.cpp src/ui/wall_aspects.cpp)
target_link_libraries(pulse_wall_aspect_demand_test PRIVATE ole32 shell32 propsys user32 uuid)
add_executable(pulse_wall_layout_source_test src/bench/wall_layout_source_test.cpp src/ui/view_layout.cpp src/ui/wall_aspects.cpp)
target_link_libraries(pulse_wall_layout_source_test PRIVATE user32 ole32 propsys shell32 uuid)
add_executable(pulse_decode_memory_budget_test src/bench/decode_memory_budget_test.cpp)
add_executable(pulse_thumb_scale_bench src/bench/thumb_scale_bench.cpp)

add_executable(pulse_builtin_menu_coverage_test src/bench/builtin_menu_coverage_test.cpp
    src/bench/localization_test.rc
    src/app/context_menu.cpp src/app/context_menu_prefs.cpp src/app/builtin_menu_items.cpp src/ui/view_layout.cpp)
set_property(SOURCE src/bench/localization_test.rc APPEND PROPERTY OBJECT_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/common/strings.rcinc"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/common/strings_zh_tw.rcinc")
target_link_libraries(pulse_builtin_menu_coverage_test PRIVATE pulse_localization shell32 shlwapi advapi32 ole32)
# Keep this focused executable independent of unused palette/navigation builders.
target_compile_options(pulse_builtin_menu_coverage_test PRIVATE /Gy)
target_link_options(pulse_builtin_menu_coverage_test PRIVATE /OPT:REF)

# The settings scan reuses read-only MSIX discovery; it never instantiates commands.
target_sources(pulse PRIVATE src/shell_host/packaged_ctx_handlers.cpp)
target_sources(pulse_app_controllers_test PRIVATE src/shell_host/packaged_ctx_handlers.cpp)
add_executable(pulse_system_ctx_packaged_test src/bench/system_ctx_packaged_test.cpp
    src/app/system_ctx_registry.cpp src/shell_host/packaged_ctx_handlers.cpp)
target_link_libraries(pulse_system_ctx_packaged_test PRIVATE ole32 shell32 shlwapi advapi32 uuid)

add_executable(pulse_native_delete_stream_test src/bench/native_delete_stream_test.cpp)

add_executable(pulse_toolbar_view_order_test EXCLUDE_FROM_ALL src/bench/toolbar_view_order_test.cpp)

add_executable(pulse_delete_preflight_test EXCLUDE_FROM_ALL
    src/bench/delete_preflight_test.cpp src/app/delete_preflight.cpp src/ops/elevated_delete.cpp)
target_link_libraries(pulse_delete_preflight_test PRIVATE ole32 shell32 uuid)

add_executable(pulse_recycle_policy_test src/bench/recycle_policy_test.cpp src/ops/elevated_delete.cpp)
target_link_libraries(pulse_recycle_policy_test PRIVATE ole32 shell32 uuid)

get_target_property(delete_delivery_sources pulse_ops_bench SOURCES)
get_target_property(delete_delivery_libraries pulse_ops_bench LINK_LIBRARIES)
list(REMOVE_ITEM delete_delivery_sources src/bench/ops_bench_main.cpp)
add_executable(pulse_delete_delivery_test src/bench/delete_delivery_test.cpp ${delete_delivery_sources})
target_link_libraries(pulse_delete_delivery_test PRIVATE ${delete_delivery_libraries})
add_executable(pulse_delete_policy_test EXCLUDE_FROM_ALL src/bench/delete_policy_test.cpp ${delete_delivery_sources})
target_compile_definitions(pulse_delete_policy_test PRIVATE PULSE_NATIVE_DELETE_TEST)
target_link_libraries(pulse_delete_policy_test PRIVATE ${delete_delivery_libraries})
# Uses only its own unique files, but exercises the real per-user Recycle Bin.
add_executable(pulse_recycle_version_undo_test EXCLUDE_FROM_ALL
    src/bench/recycle_version_undo_test.cpp ${delete_delivery_sources})
target_link_libraries(pulse_recycle_version_undo_test PRIVATE ${delete_delivery_libraries})


target_compile_definitions(pulse_copy_delivery_bench PRIVATE PULSE_COPY_STREAM_TESTING=1)
if(EXISTS "${CMAKE_BINARY_DIR}/delete_policy_baseline.cpp")
    get_target_property(delete_baseline_sources pulse_ops_bench SOURCES)
    get_target_property(delete_baseline_libraries pulse_ops_bench LINK_LIBRARIES)
    list(REMOVE_ITEM delete_baseline_sources src/ops/ops_manager_authorized_delete.cpp)
    add_executable(pulse_delete_baseline_bench EXCLUDE_FROM_ALL ${delete_baseline_sources} "${CMAKE_BINARY_DIR}/delete_policy_baseline.cpp")
    target_include_directories(pulse_delete_baseline_bench PRIVATE src/ops)
    target_link_libraries(pulse_delete_baseline_bench PRIVATE ${delete_baseline_libraries})
endif()

target_compile_definitions(pulse_delete_delivery_test PRIVATE PULSE_NATIVE_DELETE_TEST)

add_executable(pulse_batch_rename_reuse_test src/bench/batch_rename_reuse_test.cpp src/app/batch_rename_plan.cpp
    src/app/batch_rename_presets.cpp src/common/json_value.cpp)
target_compile_definitions(pulse_batch_rename_reuse_test PRIVATE PULSE_TEST_RENAME_REUSE=1)
target_link_libraries(pulse_batch_rename_reuse_test PRIVATE user32)

add_executable(pulse_background_provider_test EXCLUDE_FROM_ALL src/bench/background_provider_test.cpp)
add_executable(pulse_breadcrumb_cache_test EXCLUDE_FROM_ALL src/bench/breadcrumb_cache_test.cpp)
add_executable(pulse_folder_statistics_test EXCLUDE_FROM_ALL src/bench/folder_statistics_test.cpp src/app/folder_statistics.cpp)
target_link_libraries(pulse_folder_statistics_test PRIVATE pulse_fs_watch)
add_executable(pulse_tag_rule_roots_test EXCLUDE_FROM_ALL src/bench/tag_rule_roots_test.cpp)


add_executable(pulse_ai_assistant_settings_cache_test src/bench/ai_assistant_settings_cache_test.cpp
    src/app/ai_settings.cpp src/common/json_value.cpp)

add_executable(pulse_resource_reuse_perf EXCLUDE_FROM_ALL src/bench/resource_reuse_perf.cpp src/app/folder_statistics.cpp)
target_link_libraries(pulse_resource_reuse_perf PRIVATE pulse_fs_watch shell32 advapi32)

add_executable(pulse_host_log_batch_test EXCLUDE_FROM_ALL src/bench/host_log_batch_test.cpp)
add_executable(pulse_recycle_batch_reuse_test EXCLUDE_FROM_ALL src/bench/recycle_batch_reuse_test.cpp)
target_compile_definitions(pulse_recycle_batch_reuse_test PRIVATE PULSE_RESOURCE_REUSE_TEST=1)
target_link_libraries(pulse_recycle_batch_reuse_test PRIVATE shell32 advapi32)
add_executable(pulse_native_delete_reuse_bench EXCLUDE_FROM_ALL src/bench/native_delete_reuse_bench.cpp)
add_executable(pulse_rename_click_timing_test EXCLUDE_FROM_ALL src/bench/rename_click_timing_test.cpp)
add_executable(pulse_anchored_popup_position_test EXCLUDE_FROM_ALL src/bench/anchored_popup_position_test.cpp)
add_executable(pulse_file_click_gesture_test EXCLUDE_FROM_ALL src/bench/file_click_gesture_test.cpp)
target_link_libraries(pulse_rename_click_timing_test PRIVATE user32)
add_executable(pulse_group_selection_plan_test EXCLUDE_FROM_ALL src/bench/group_selection_plan_test.cpp
    src/app/new_item_name.cpp src/app/create_rename_intent.cpp)
add_executable(pulse_recycle_refresh_test EXCLUDE_FROM_ALL src/bench/recycle_refresh_test.cpp)
add_executable(pulse_delete_diagnostics_test EXCLUDE_FROM_ALL src/bench/delete_diagnostics_test.cpp)
target_link_libraries(pulse_recycle_refresh_test PRIVATE shell32 ole32 uuid user32)
add_executable(pulse_recycle_empty_completion_test EXCLUDE_FROM_ALL src/bench/recycle_empty_completion_test.cpp)
target_link_libraries(pulse_recycle_empty_completion_test PRIVATE shell32 advapi32)

add_executable(pulse_dialog_upgrade_host_test EXCLUDE_FROM_ALL
    src/bench/dialog_upgrade_host_test.cpp src/shell_bridge/file_dialog_ui_provider.cpp)
target_link_libraries(pulse_dialog_upgrade_host_test PRIVATE pulse_dialog_bundle ole32 user32)

add_library(pulse_app_runtime_paths STATIC src/common/app_runtime_paths.cpp)
add_library(pulse_app_identity STATIC src/common/app_identity.cpp)
target_link_libraries(pulse_app_identity PUBLIC shell32 ole32 propsys)
add_executable(pulse_app_identity_test EXCLUDE_FROM_ALL src/bench/app_identity_test.cpp)
target_link_libraries(pulse_app_identity_test PRIVATE pulse_app_identity shlwapi user32)
target_link_libraries(pulse_setup PRIVATE pulse_app_identity)
if(TARGET pulse)
    target_link_libraries(pulse PRIVATE pulse_app_identity)
endif()
target_link_libraries(pulse_app_runtime_paths PUBLIC pulse_dialog_bundle)
add_executable(pulse_launcher WIN32 src/app_launcher/main.cpp src/app_launcher/launcher.rc)
target_link_libraries(pulse_launcher PRIVATE pulse_dialog_bundle shell32 ole32 pulse_runtime_log pulse_app_identity)
target_link_options(pulse_launcher PRIVATE /MANIFEST:NO)
if(MSVC)
    target_compile_options(pulse_launcher PRIVATE $<$<CONFIG:Release>:/Os /Oi- /Ob1 /Gy /Gw>)
    target_link_options(pulse_launcher PRIVATE $<$<CONFIG:Release>:/OPT:REF /OPT:ICF>)
endif()
if(TARGET pulse)
    add_dependencies(pulse pulse_launcher)
endif()
pulse_add_version_resource(pulse_launcher "Pulse file manager launcher" "pulse" "pulse.exe")
add_executable(pulse_app_launcher_probe WIN32 EXCLUDE_FROM_ALL src/bench/app_launcher_probe.cpp)
target_link_libraries(pulse_app_launcher_probe PRIVATE pulse_app_runtime_paths shell32)
add_executable(pulse_shell_open_entry_test src/bench/shell_open_entry_test.cpp)
target_link_libraries(pulse_shell_open_entry_test PRIVATE shell32)
# The same application preference sources also compile into focused tests and
# the picker DLL. Link only their owning targets, without forcing unrelated
# running services to relink whenever the path helper changes.
get_property(_runtime_path_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(_target IN LISTS _runtime_path_targets)
    get_target_property(_sources ${_target} SOURCES)
    if("${_sources}" MATCHES "(about_info|app_diagnostics|app_prefs|app_main|default_file_manager|dialog_management_controller|picker_layout_settings|shell_tag_menu|settings_transfer_ui|settings_flow_test|update_installer|window_jump_list)\\.cpp")
        target_link_libraries(${_target} PRIVATE pulse_app_runtime_paths)
    endif()
endforeach()

add_executable(pulse_listing_selection_identity_test EXCLUDE_FROM_ALL src/bench/listing_selection_identity_test.cpp
    ${PULSE_LISTING_TEST_SOURCES} src/app/git_status.cpp src/app/tag_query.cpp src/app/entry_sort.cpp)
target_link_libraries(pulse_listing_selection_identity_test PRIVATE ${PULSE_LISTING_TEST_LIBS})
target_include_directories(pulse_listing_selection_identity_test PRIVATE "${CMAKE_BINARY_DIR}/generated")

# Standalone public extension contract checks (no UI or user preferences).
add_executable(pulse_extension_resource_contract_test
    src/bench/extension_resource_contract_test.cpp src/app/extensions/resource_contract.cpp src/common/json_value.cpp)
target_compile_options(pulse_extension_resource_contract_test PRIVATE /W4 /permissive- /utf-8)
add_executable(pulse_extension_resource_reference_test
    src/bench/extension_resource_reference_test.cpp src/app/extensions/authorization.cpp)
target_compile_features(pulse_extension_resource_reference_test PRIVATE cxx_std_20)
target_compile_options(pulse_extension_resource_reference_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(pulse_extension_resource_reference_test PRIVATE bcrypt)
add_executable(pulse_extension_resource_settings_test
    src/bench/extension_resource_settings_test.cpp src/app/extensions/resource_settings.cpp src/common/json_value.cpp)
target_compile_options(pulse_extension_resource_settings_test PRIVATE /W4 /permissive- /utf-8)

add_executable(pulse_extension_manifest_test
    src/bench/extension_manifest_test.cpp
    src/app/extensions/manifest.cpp
    src/common/json_value.cpp)
target_compile_definitions(pulse_extension_manifest_test PRIVATE
    PULSE_EXTENSION_EXAMPLES_PATH="${CMAKE_CURRENT_SOURCE_DIR}/examples/extensions")

add_executable(pulse_extension_runtime_test
    src/bench/extension_runtime_test.cpp
    src/app/extensions/runtime.cpp
    src/app/extensions/authorization.cpp
    src/app/extensions/package_store.cpp
    src/app/extensions/development_reload.cpp
    src/app/extensions/developer_cli.cpp
    src/app/extensions/developer_contract.cpp
    src/app/extensions/manifest.cpp
    src/common/json_value.cpp)

# Extension tool-window lifecycle and native rendering, independent of AppState.
set(PULSE_EXTENSION_PANEL_RENDER_SOURCES
    src/app/frame_pump.cpp
    src/ui/extension_panel.cpp
    src/ui/extension_tree.cpp
    src/ui/extension_tree_controls.cpp
    src/ui/extension_tree_extra_controls.cpp
    src/ui/extension_tree_layout.cpp
    src/ui/extension_data_view.cpp
    src/ui/extension_data_controller.cpp
    src/ui/extension_data_accessibility.cpp
    src/ui/edit_host.cpp
    src/ui/fluent_menu.cpp src/ui/native_menu_surface.cpp
    src/ui/window_material.cpp
    src/ui/fluent_components.cpp
    src/ui/tab_shape.cpp
    src/ui/typography.cpp
    src/ui/ui_compositor.cpp
    src/ui/window_helpers.cpp)
add_executable(pulse_extension_panel_test
    src/bench/extension_panel_test.cpp ${PULSE_EXTENSION_PANEL_RENDER_SOURCES}
    src/app/extensions/ui_tree.cpp src/common/json_value.cpp)
target_link_libraries(pulse_extension_panel_test PRIVATE
    d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 windowscodecs comctl32
    pulse_localization)
pulse_enable_lumatext(pulse_extension_panel_test)

# Public extension development contract, with targeted MCP discovery checks.
add_executable(pulse_extension_developer_contract_test
    src/bench/extension_developer_contract_test.cpp
    src/app/extensions/developer_contract.cpp
    src/app/extensions/manifest.cpp
    src/ai_host/mcp_tools.cpp
    src/common/json_value.cpp)
target_compile_definitions(pulse_extension_developer_contract_test PRIVATE
    PULSE_EXTENSION_SCHEMA_PATH="${CMAKE_CURRENT_SOURCE_DIR}/schemas/extensions/manifest.schema.json")

add_executable(pulse_extension_developer_tools_test
    src/bench/extension_developer_tools_test.cpp
    src/app/extensions/developer_tools.cpp
    src/app/extensions/developer_contract.cpp
    src/app/extensions/manifest.cpp
    src/common/json_value.cpp)

add_executable(pulse_extension_developer_cli_test
    src/bench/extension_developer_cli_test.cpp
    src/app/extensions/runtime.cpp
    src/app/extensions/authorization.cpp
    src/app/extensions/package_store.cpp
    src/app/extensions/development_reload.cpp
    src/app/extensions/developer_cli.cpp
    src/app/extensions/developer_contract.cpp
    src/app/extensions/manifest.cpp
    src/common/json_value.cpp)

add_executable(pulse_extension_development_reload_test
    src/bench/extension_development_reload_test.cpp
    src/app/extensions/runtime.cpp
    src/app/extensions/authorization.cpp
    src/app/extensions/package_store.cpp
    src/app/extensions/development_reload.cpp
    src/app/extensions/developer_cli.cpp
    src/app/extensions/developer_contract.cpp
    src/app/extensions/manifest.cpp
    src/common/json_value.cpp)

add_executable(pulse_extension_authorization_test
    src/bench/extension_authorization_test.cpp
    src/app/extensions/authorization.cpp)
target_link_libraries(pulse_extension_authorization_test PRIVATE bcrypt)
target_compile_options(pulse_extension_authorization_test PRIVATE /W4 /permissive- /utf-8)

add_executable(pulse_extension_transfer_snapshot_test
    src/bench/extension_transfer_snapshot_test.cpp
    src/app/extensions/transfer_snapshot.cpp)
target_compile_options(pulse_extension_transfer_snapshot_test PRIVATE /W4 /permissive- /utf-8)

add_executable(pulse_extension_transfer_preparation_test
    src/bench/extension_transfer_preparation_test.cpp
    src/app/extensions/transfer_preparation.cpp
    src/app/extensions/transfer_snapshot.cpp
    src/app/extensions/transfer_plan.cpp
    src/app/extensions/authorization.cpp)
target_link_libraries(pulse_extension_transfer_preparation_test PRIVATE bcrypt)
target_compile_options(pulse_extension_transfer_preparation_test PRIVATE /W4 /permissive- /utf-8)

get_target_property(controlled_ops_sources pulse_ops_test SOURCES)
list(FILTER controlled_ops_sources EXCLUDE REGEX "(ops_test_main|retry_template_test)\\.cpp$")
get_target_property(controlled_ops_libraries pulse_ops_test LINK_LIBRARIES)
add_executable(pulse_controlled_ops_test EXCLUDE_FROM_ALL
    src/bench/controlled_ops_test.cpp src/bench/localization_test.rc ${controlled_ops_sources})
target_link_libraries(pulse_controlled_ops_test PRIVATE ${controlled_ops_libraries})
target_compile_options(pulse_controlled_ops_test PRIVATE /W4 /permissive- /utf-8)

# Recycle undo replay: batching and exact retry, no Recycle Bin access.
add_executable(pulse_recycle_undo_batch_test EXCLUDE_FROM_ALL
    src/bench/recycle_undo_batch_test.cpp src/bench/localization_test.rc ${controlled_ops_sources})
target_link_libraries(pulse_recycle_undo_batch_test PRIVATE ${controlled_ops_libraries})
target_compile_options(pulse_recycle_undo_batch_test PRIVATE /W4 /permissive- /utf-8)

# Every OpsManager consumer uses the same controlled executor. Main sources are
# absolute glob results; focused fixtures list relative paths. Avoid duplicates.
get_property(controlled_ops_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(controlled_target IN LISTS controlled_ops_targets)
    get_target_property(controlled_sources ${controlled_target} SOURCES)
    set(has_ops_manager FALSE)
    foreach(source IN LISTS controlled_sources)
        if(source MATCHES "(^|/)ops_manager\\.cpp$")
            set(has_ops_manager TRUE)
        endif()
    endforeach()
    if(has_ops_manager)
        foreach(dependency IN ITEMS src/ops/controlled_transfer.cpp
            src/app/extensions/authorization.cpp src/app/extensions/transfer_plan.cpp
            src/app/extensions/transfer_snapshot.cpp)
            get_filename_component(dependency_name "${dependency}" NAME)
            set(already_present FALSE)
            foreach(source IN LISTS controlled_sources)
                get_filename_component(source_name "${source}" NAME)
                if(source_name STREQUAL dependency_name)
                    set(already_present TRUE)
                endif()
            endforeach()
            if(NOT already_present)
                target_sources(${controlled_target} PRIVATE ${dependency})
            endif()
        endforeach()
        target_link_libraries(${controlled_target} PRIVATE bcrypt)
    endif()
endforeach()

add_executable(pulse_controlled_transfer_test
    src/bench/controlled_transfer_test.cpp src/ops/controlled_transfer.cpp
    src/app/extensions/transfer_snapshot.cpp src/app/extensions/transfer_plan.cpp
    src/app/extensions/authorization.cpp)
target_link_libraries(pulse_controlled_transfer_test PRIVATE bcrypt)
target_compile_options(pulse_controlled_transfer_test PRIVATE /W4 /permissive- /utf-8)

# Tree parsing is part of the manifest contract, including standalone consumers.
get_property(extension_tree_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(tree_target IN LISTS extension_tree_targets)
    get_target_property(tree_sources ${tree_target} SOURCES)
    if("${tree_sources}" MATCHES "(^|[;/])manifest\\.cpp" OR
       "${tree_sources}" MATCHES "extensions/manifest\\.cpp")
        if(NOT "${tree_sources}" MATCHES "extensions/ui_tree\\.cpp")
            target_sources(${tree_target} PRIVATE src/app/extensions/ui_tree.cpp)
        endif()
    endif()
    if("${tree_sources}" MATCHES "extension_panel\\.cpp")
        target_link_libraries(${tree_target} PRIVATE comctl32 uxtheme oleacc oleaut32 imm32 shell32)
    endif()
endforeach()

add_executable(pulse_extension_tree_test
    src/bench/extension_tree_test.cpp src/bench/child_edit_test.rc ${PULSE_EXTENSION_PANEL_RENDER_SOURCES}
    src/app/extensions/ui_tree.cpp src/common/json_value.cpp)
target_link_libraries(pulse_extension_tree_test PRIVATE
    d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 windowscodecs comctl32
    uxtheme oleacc oleaut32 imm32 shell32 pulse_localization)
target_link_options(pulse_extension_tree_test PRIVATE /MANIFEST:NO)
pulse_enable_lumatext(pulse_extension_tree_test)
target_compile_options(pulse_extension_tree_test PRIVATE /W4 /permissive- /utf-8)

add_executable(pulse_ext_settings_glass_test EXCLUDE_FROM_ALL
    src/bench/ext_settings_glass_test.cpp src/bench/child_edit_test.rc
    ${PULSE_EXTENSION_PANEL_RENDER_SOURCES}
    src/ui/ui_settings_layout.cpp src/ui/preview_format_catalog.cpp src/app/builtin_menu_items.cpp
    src/app/extensions/ui_tree.cpp src/common/json_value.cpp)
target_compile_features(pulse_ext_settings_glass_test PRIVATE cxx_std_20)
target_compile_definitions(pulse_ext_settings_glass_test PRIVATE
    NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE PULSE_WINDOW_GLASS=1)
target_include_directories(pulse_ext_settings_glass_test PRIVATE "${PULSE_GLASS_DIR}")
target_link_libraries(pulse_ext_settings_glass_test PRIVATE
    d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 windowscodecs comctl32
    uxtheme oleacc oleaut32 imm32 shell32 advapi32 pulse_localization)
target_link_options(pulse_ext_settings_glass_test PRIVATE /MANIFEST:NO /OPT:REF)
pulse_enable_lumatext(pulse_ext_settings_glass_test)
target_compile_options(pulse_ext_settings_glass_test PRIVATE /W4 /permissive- /utf-8 /Gy)

add_executable(pulse_extension_control_identity_test
    src/bench/extension_control_identity_test.cpp src/bench/child_edit_test.rc
    ${PULSE_EXTENSION_PANEL_RENDER_SOURCES} src/app/extensions/ui_tree.cpp src/common/json_value.cpp)
target_link_libraries(pulse_extension_control_identity_test PRIVATE
    d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 windowscodecs comctl32
    uxtheme oleacc oleaut32 imm32 shell32 pulse_localization)
target_link_options(pulse_extension_control_identity_test PRIVATE /MANIFEST:NO)
target_compile_options(pulse_extension_control_identity_test PRIVATE /W4 /permissive- /utf-8)
pulse_enable_lumatext(pulse_extension_control_identity_test)

add_executable(pulse_extension_data_view_test
    src/bench/extension_data_view_test.cpp src/ui/extension_data_view.cpp
    src/ui/fluent_components.cpp src/ui/tab_shape.cpp src/ui/typography.cpp
    src/ui/ui_compositor.cpp src/ui/window_helpers.cpp)
target_link_libraries(pulse_extension_data_view_test PRIVATE
    d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 windowscodecs comctl32
    uxtheme oleacc imm32 shell32 pulse_localization)
target_compile_options(pulse_extension_data_view_test PRIVATE /W4 /permissive- /utf-8)
pulse_enable_lumatext(pulse_extension_data_view_test)

add_executable(pulse_extension_data_accessibility_test
    src/bench/extension_data_accessibility_test.cpp src/ui/extension_data_accessibility.cpp)
target_link_libraries(pulse_extension_data_accessibility_test PRIVATE oleacc oleaut32 ole32 user32)
target_compile_options(pulse_extension_data_accessibility_test PRIVATE /W4 /permissive- /utf-8)

add_executable(pulse_extension_tree_catalog_test
    src/bench/extension_tree_catalog_test.cpp src/bench/child_edit_test.rc
    ${PULSE_EXTENSION_PANEL_RENDER_SOURCES} src/app/extensions/ui_tree.cpp src/common/json_value.cpp)
target_link_libraries(pulse_extension_tree_catalog_test PRIVATE
    d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 windowscodecs comctl32
    uxtheme oleacc oleaut32 imm32 shell32 pulse_localization)
target_link_options(pulse_extension_tree_catalog_test PRIVATE /MANIFEST:NO)
target_compile_options(pulse_extension_tree_catalog_test PRIVATE /W4 /permissive- /utf-8)
pulse_enable_lumatext(pulse_extension_tree_catalog_test)

add_executable(pulse_extension_isolation_probe
    src/extension_host/probe_main.cpp src/extension_host/isolation.cpp
    src/extension_host/loopback_evidence.cpp)
target_compile_definitions(pulse_extension_isolation_probe PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
target_compile_options(pulse_extension_isolation_probe PRIVATE /W4 /permissive- /utf-8)
set_property(TARGET pulse_extension_isolation_probe PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
target_link_libraries(pulse_extension_isolation_probe PRIVATE userenv advapi32 ws2_32)

add_executable(pulse_extension_catalog_test
    src/bench/extension_catalog_test.cpp src/app/extensions/store/catalog.cpp
    src/common/json_value.cpp)
target_compile_definitions(pulse_extension_catalog_test PRIVATE PULSE_EXTENSION_CATALOG_TESTING)
target_compile_options(pulse_extension_catalog_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(pulse_extension_catalog_test PRIVATE bcrypt)

add_executable(pulse_extension_catalog_client_test
    src/bench/extension_catalog_client_test.cpp src/app/extensions/store/catalog_client.cpp
    src/app/extensions/store/catalog.cpp src/common/json_value.cpp src/app/update_transport.cpp)
target_compile_definitions(pulse_extension_catalog_client_test PRIVATE
    PULSE_EXTENSION_CATALOG_CLIENT_TESTING PULSE_EXTENSION_CATALOG_TESTING)
target_compile_options(pulse_extension_catalog_client_test PRIVATE /W4 /permissive- /utf-8)
target_include_directories(pulse_extension_catalog_client_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(pulse_extension_catalog_client_test PRIVATE bcrypt winhttp)

add_executable(pulse_extension_catalog_service_test
    src/bench/extension_catalog_service_test.cpp src/app/extensions/store/catalog_service.cpp
    src/app/extensions/store/catalog_client.cpp src/app/extensions/store/catalog.cpp
    src/common/json_value.cpp src/app/update_transport.cpp)
target_compile_definitions(pulse_extension_catalog_service_test PRIVATE PULSE_EXTENSION_CATALOG_SERVICE_TESTING)
target_include_directories(pulse_extension_catalog_service_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_compile_options(pulse_extension_catalog_service_test PRIVATE /W4 /WX /permissive- /utf-8)
target_link_libraries(pulse_extension_catalog_service_test PRIVATE bcrypt winhttp)

set(PULSE_EXTENSION_PACKAGE_ARCHIVE_TEST_SOURCES
    src/app/extensions/store/package_archive.cpp src/app/extensions/manifest.cpp
    src/app/extensions/package_signature.cpp src/app/extensions/native_image_verify.cpp
    src/app/extensions/resource_settings.cpp src/app/extensions/command_projection_cache.cpp
    src/common/json_value.cpp)
add_executable(pulse_extension_package_archive_test
    src/bench/extension_package_archive_test.cpp ${PULSE_EXTENSION_PACKAGE_ARCHIVE_TEST_SOURCES})
target_compile_options(pulse_extension_package_archive_test PRIVATE /W4 /WX /permissive- /utf-8)
target_link_libraries(pulse_extension_package_archive_test PRIVATE bcrypt)

add_executable(pulse_extension_visual_store_probe
    src/bench/extension_visual_store_probe.cpp src/app/extensions/store/catalog.cpp src/app/extensions/store/catalog_client.cpp
    src/app/extensions/store/package_download.cpp src/app/extensions/store/install_transaction.cpp
    src/app/extensions/package_store.cpp src/app/update_transport.cpp
    ${PULSE_EXTENSION_PACKAGE_ARCHIVE_TEST_SOURCES})
target_include_directories(pulse_extension_visual_store_probe PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_compile_options(pulse_extension_visual_store_probe PRIVATE /W4 /WX /permissive- /utf-8)
target_link_libraries(pulse_extension_visual_store_probe PRIVATE bcrypt winhttp)

add_executable(pulse_extension_install_transaction_test
    src/bench/extension_install_transaction_test.cpp src/app/extensions/store/install_transaction.cpp
    src/app/extensions/package_store.cpp ${PULSE_EXTENSION_PACKAGE_ARCHIVE_TEST_SOURCES})
target_compile_definitions(pulse_extension_install_transaction_test PRIVATE PULSE_EXTENSION_INSTALL_TRANSACTION_TESTING)
target_compile_options(pulse_extension_install_transaction_test PRIVATE /W4 /WX /permissive- /utf-8)
target_link_libraries(pulse_extension_install_transaction_test PRIVATE bcrypt)

add_executable(pulse_folder_grid_name_test
    src/bench/folder_grid_name_test.cpp src/ui/ui_compositor.cpp src/ui/typography.cpp
    src/ui/view_layout.cpp src/ui/window_material.cpp)
target_include_directories(pulse_folder_grid_name_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_compile_options(pulse_folder_grid_name_test PRIVATE /W4 /permissive- /utf-8 /Gy /Gw)
target_link_options(pulse_folder_grid_name_test PRIVATE /OPT:REF /OPT:ICF)
target_link_libraries(pulse_folder_grid_name_test PRIVATE pulse_localization
    d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 windowscodecs user32 gdi32
    comctl32 uxtheme shell32 imm32 advapi32)
pulse_enable_lumatext(pulse_folder_grid_name_test)

add_executable(pulse_extension_install_retry_test
    src/bench/extension_install_retry_test.cpp
    src/app/extensions/store/install_transaction.cpp src/app/extensions/store/install_service.cpp
    src/app/extensions/store/package_download.cpp src/app/update_transport.cpp
    src/app/extensions/package_store.cpp ${PULSE_EXTENSION_PACKAGE_ARCHIVE_TEST_SOURCES}
    src/common/localization.cpp src/common/zh_hant.cpp src/bench/localization_test.rc)
target_compile_definitions(pulse_extension_install_retry_test PRIVATE
    PULSE_EXTENSION_INSTALL_TRANSACTION_TESTING PULSE_EXTENSION_INSTALL_SERVICE_TESTING)
target_include_directories(pulse_extension_install_retry_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_compile_options(pulse_extension_install_retry_test PRIVATE /W4 /WX /permissive- /utf-8)
target_link_libraries(pulse_extension_install_retry_test PRIVATE bcrypt winhttp)

add_executable(pulse_extension_package_download_test
    src/bench/extension_package_download_test.cpp src/app/extensions/store/package_download.cpp
    src/app/update_transport.cpp ${PULSE_EXTENSION_PACKAGE_ARCHIVE_TEST_SOURCES})
target_include_directories(pulse_extension_package_download_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_compile_options(pulse_extension_package_download_test PRIVATE /W4 /WX /permissive- /utf-8)
target_link_libraries(pulse_extension_package_download_test PRIVATE bcrypt winhttp)

add_executable(pulse_extension_install_service_test
    src/bench/extension_install_service_test.cpp src/app/extensions/store/install_service.cpp
    src/app/extensions/store/install_transaction.cpp src/app/extensions/store/package_download.cpp
    src/app/update_transport.cpp ${PULSE_EXTENSION_PACKAGE_ARCHIVE_TEST_SOURCES})
target_compile_definitions(pulse_extension_install_service_test PRIVATE PULSE_EXTENSION_INSTALL_SERVICE_TESTING)
target_include_directories(pulse_extension_install_service_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_compile_options(pulse_extension_install_service_test PRIVATE /W4 /WX /permissive- /utf-8)
target_link_libraries(pulse_extension_install_service_test PRIVATE bcrypt winhttp)

add_executable(pulse_extension_installed_store_test
    src/bench/extension_installed_store_test.cpp src/app/extensions/store/installed_store.cpp
    src/app/extensions/store/install_transaction.cpp ${PULSE_EXTENSION_PACKAGE_ARCHIVE_TEST_SOURCES})
target_compile_definitions(pulse_extension_installed_store_test PRIVATE PULSE_EXTENSION_INSTALLED_STORE_TESTING)
target_compile_options(pulse_extension_installed_store_test PRIVATE /W4 /WX /permissive- /utf-8)
target_link_libraries(pulse_extension_installed_store_test PRIVATE bcrypt)

add_executable(pulse_extension_store_review_test src/bench/extension_store_review_test.cpp)
target_compile_options(pulse_extension_store_review_test PRIVATE /W4 /WX /permissive- /utf-8)

add_executable(pulse_extension_store_layout_test
    src/bench/extension_store_layout_test.cpp src/ui/fluent_components.cpp
    src/ui/typography.cpp src/ui/ui_compositor.cpp src/ui/tab_shape.cpp
    src/ui/preview_format_catalog.cpp src/common/localization.cpp src/common/zh_hant.cpp
    src/bench/localization_test.rc)
target_compile_options(pulse_extension_store_layout_test PRIVATE /W4 /WX /permissive- /utf-8 /Gy /wd4505)
target_link_options(pulse_extension_store_layout_test PRIVATE /OPT:REF /STACK:8388608)
target_link_libraries(pulse_extension_store_layout_test PRIVATE d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32 windowscodecs user32 gdi32 shell32 advapi32 comctl32)
pulse_enable_lumatext(pulse_extension_store_layout_test)

add_executable(pulse_extension_publisher_trust_test
    src/bench/extension_publisher_trust_test.cpp src/app/extensions/store/install_transaction.cpp
    ${PULSE_EXTENSION_PACKAGE_ARCHIVE_TEST_SOURCES})
target_compile_options(pulse_extension_publisher_trust_test PRIVATE /W4 /WX /permissive- /utf-8)
target_link_libraries(pulse_extension_publisher_trust_test PRIVATE bcrypt)

add_executable(pulse_extension_package_signature_test
    src/bench/package_signature_test.cpp src/app/extensions/package_signature.cpp
    src/common/json_value.cpp)
target_compile_options(pulse_extension_package_signature_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(pulse_extension_package_signature_test PRIVATE bcrypt)
get_property(extension_signature_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(signature_target IN LISTS extension_signature_targets)
    get_target_property(signature_sources ${signature_target} SOURCES)
    if("${signature_sources}" MATCHES "package_store\\.cpp")
        if(NOT "${signature_sources}" MATCHES "package_signature\\.cpp")
            target_sources(${signature_target} PRIVATE src/app/extensions/package_signature.cpp)
        endif()
        target_link_libraries(${signature_target} PRIVATE bcrypt)
    endif()
endforeach()

add_executable(pulse_ai_authority_boundary_test
    src/bench/ai_authority_boundary_test.cpp src/ai_host/mcp_tools.cpp
    src/common/json_value.cpp src/app/actions/action_policy.cpp)
target_compile_options(pulse_ai_authority_boundary_test PRIVATE /W4 /permissive- /utf-8)

add_executable(pulse_media_props_batch_test EXCLUDE_FROM_ALL src/bench/media_props_batch_test.cpp src/app/media_props.cpp)
target_link_libraries(pulse_media_props_batch_test PRIVATE ole32 shell32 propsys uuid)
target_compile_options(pulse_media_props_batch_test PRIVATE /W4 /permissive- /utf-8)



# Queue admission/delivery diagnostics are exercised by the focused endpoint tests.
foreach(open_diagnostics_target pulse_open_handoff_test pulse_single_instance_audit_test pulse_single_instance_endpoint_test
    pulse_host_window_test pulse_external_open_wait_test pulse_explorer_open_queue_test)
    target_link_libraries(${open_diagnostics_target} PRIVATE pulse_runtime_log)
endforeach()

# Scoped extension navigation policy, independent of AppState.

# Persisted host diagnostics are shared by every extension-runtime consumer.
add_executable(pulse_extension_audit_persistence_test
    src/bench/extension_audit_persistence_test.cpp
    src/app/extensions/audit_persistence.cpp src/common/json_value.cpp)
target_compile_features(pulse_extension_audit_persistence_test PRIVATE cxx_std_20)
target_compile_options(pulse_extension_audit_persistence_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(pulse_extension_audit_persistence_test PRIVATE bcrypt)
get_property(extension_audit_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(extension_audit_target IN LISTS extension_audit_targets)
    get_target_property(extension_audit_sources ${extension_audit_target} SOURCES)
    set(extension_audit_consumer FALSE)
    foreach(extension_audit_source IN LISTS extension_audit_sources)
        if(extension_audit_source MATCHES "(^|/)extensions/(runtime|audit_log)\\.cpp$")
            set(extension_audit_consumer TRUE)
        endif()
    endforeach()
    if(extension_audit_consumer)
        foreach(extension_audit_dependency IN ITEMS audit_persistence.cpp audit_diagnostics_cli.cpp store_trust_watch.cpp)
            set(extension_audit_present FALSE)
            foreach(extension_audit_source IN LISTS extension_audit_sources)
                get_filename_component(extension_audit_name "${extension_audit_source}" NAME)
                if(extension_audit_name STREQUAL extension_audit_dependency)
                    set(extension_audit_present TRUE)
                endif()
            endforeach()
            if(NOT extension_audit_present)
                target_sources(${extension_audit_target} PRIVATE src/app/extensions/${extension_audit_dependency})
            endif()
        endforeach()
        target_link_libraries(${extension_audit_target} PRIVATE bcrypt)
    endif()
endforeach()

# Same real loader/runtime as startup tests; exercises live local trust revocation.
get_target_property(extension_store_trust_sources pulse_extension_runtime_test SOURCES)
list(FILTER extension_store_trust_sources EXCLUDE REGEX "(^|/)extension_runtime_test\\.cpp$")
get_target_property(extension_store_trust_libraries pulse_extension_runtime_test LINK_LIBRARIES)
add_executable(pulse_extension_store_trust_test src/bench/extension_store_trust_test.cpp ${extension_store_trust_sources})
target_compile_features(pulse_extension_store_trust_test PRIVATE cxx_std_20)
target_compile_options(pulse_extension_store_trust_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(pulse_extension_store_trust_test PRIVATE ${extension_store_trust_libraries})

add_library(crash_test_entry_dll SHARED src/bench/crash_test_entry_dll.cpp)
target_compile_features(crash_test_entry_dll PRIVATE cxx_std_20)
target_compile_options(crash_test_entry_dll PRIVATE /W4 /WX /permissive- /utf-8)
set_property(TARGET crash_test_entry_dll PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_library(crash_test_sidecar_dll SHARED src/bench/crash_test_sidecar_dll.cpp)
target_compile_features(crash_test_sidecar_dll PRIVATE cxx_std_20)
target_compile_options(crash_test_sidecar_dll PRIVATE /W4 /WX /permissive- /utf-8)
set_property(TARGET crash_test_sidecar_dll PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_executable(pulse_native_crash_attribution_test
    src/bench/native_crash_attribution_test.cpp
    src/app/extensions/native/crash_guard.cpp
    src/common/crash_reporter.cpp
    ${extension_store_trust_sources})
target_compile_features(pulse_native_crash_attribution_test PRIVATE cxx_std_20)
target_include_directories(pulse_native_crash_attribution_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_compile_options(pulse_native_crash_attribution_test PRIVATE /W4 /WX /permissive- /utf-8)
target_link_libraries(pulse_native_crash_attribution_test PRIVATE
    ${extension_store_trust_libraries} pulse_runtime_log dbghelp shell32 version advapi32 psapi bcrypt delayimp)
target_link_options(pulse_native_crash_attribution_test PRIVATE /DELAYLOAD:shell32.dll)
add_dependencies(pulse_native_crash_attribution_test crash_test_entry_dll crash_test_sidecar_dll)

add_executable(pulse_extension_loopback_evidence_test src/bench/extension_loopback_evidence_test.cpp)
target_compile_definitions(pulse_extension_loopback_evidence_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0603)
target_compile_options(pulse_extension_loopback_evidence_test PRIVATE /W4 /permissive- /utf-8)
set_property(TARGET pulse_extension_loopback_evidence_test PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
target_link_libraries(pulse_extension_loopback_evidence_test PRIVATE advapi32)

add_executable(pulse_shell_cache_readers_test src/bench/shell_cache_readers_test.cpp)
target_compile_features(pulse_shell_cache_readers_test PRIVATE cxx_std_20)
target_compile_options(pulse_shell_cache_readers_test PRIVATE /W4 /permissive- /utf-8)
set_property(TARGET pulse_shell_cache_readers_test PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
include(cmake/PulseExtensionRename.cmake)
include(cmake/PulseNativeSdk.cmake)
target_sources(pulse_native_ui_services_test PRIVATE
    src/app/extensions/native/tray_adapter.cpp
    src/app/extensions/native/search_adapter.cpp
    src/app/extensions/native/shell_adapter.cpp)
include(cmake/PulseNativeUiTest.cmake)
include(cmake/PulseNativeFilesTest.cmake)
include(cmake/PulseNativeUiModelTest.cmake)
include(cmake/PulseNativeResourcesTest.cmake)

# File presses retain stable identities while live directory snapshots change.
add_executable(pulse_file_press_refresh_test EXCLUDE_FROM_ALL src/bench/file_press_refresh_test.cpp ${PULSE_LISTING_TEST_SOURCES} src/app/git_status.cpp src/app/tag_query.cpp src/app/entry_sort.cpp)
target_link_libraries(pulse_file_press_refresh_test PRIVATE ${PULSE_LISTING_TEST_LIBS})
target_include_directories(pulse_file_press_refresh_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
include(cmake/PulseNativeDispatchTest.cmake)
include(cmake/PulseNativeUiEventsTest.cmake)
include(cmake/PulseNativeUiMountTest.cmake)
include(cmake/PulseNativeUiDataTest.cmake)
include(cmake/PulseNativeContextTest.cmake)
include(cmake/PulseNativeDirectoriesTest.cmake)
include(cmake/PulseExtensionDataControllerTest.cmake)

include(cmake/PulseNativePerformanceTest.cmake)

add_executable(pulse_picker_blank_click_test EXCLUDE_FROM_ALL src/bench/picker_blank_click_test.cpp)

include(cmake/PulseNativePackageRuntime.cmake)

include(cmake/PulseNativePackageContract.cmake)
include(cmake/PulseExtensionBrokerTest.cmake)
include(cmake/PulseExtensionAbiCompatTest.cmake)
include(cmake/PulseExtensionLocalInstallTest.cmake)
include(cmake/PulsePluginHarness.cmake)
target_sources(pulse_plugin_harness PRIVATE
    src/app/extensions/native/tray_adapter.cpp
    src/app/extensions/native/search_adapter.cpp
    src/app/extensions/native/shell_adapter.cpp
    src/app/extensions/native/associations_adapter.cpp
    src/app/extensions/associations_registry.cpp
    src/app/extensions/native/vfs_adapter.cpp
    src/app/extensions/vfs_registry.cpp
    src/app/extensions/native/columns_adapter.cpp
    src/app/extensions/column_registry.cpp
    src/app/extensions/native/statusbar_adapter.cpp
    src/app/extensions/statusbar_registry.cpp
    src/app/extensions/native/fileevents_adapter.cpp
    src/app/extensions/file_event_hub.cpp
    src/app/extensions/native/decorators_adapter.cpp
    src/app/extensions/decorator_registry.cpp
    src/app/extensions/native/sidebar_adapter.cpp
    src/app/extensions/sidebar_registry.cpp
    src/app/extensions/native/ai_tools_adapter.cpp
    src/app/extensions/ai_tool_registry.cpp)

add_executable(pulse_icon_themes_test EXCLUDE_FROM_ALL
    src/bench/native_sdk/icon_themes_test.cpp
    src/common/json_value.cpp
    src/app/extensions/manifest.cpp
    src/app/extensions/package_store.cpp
    src/app/extensions/package_signature.cpp
    src/app/extensions/native_image_verify.cpp
    src/ui/icon_theme_cache.cpp
    src/ui/store_icons.cpp)
target_include_directories(pulse_icon_themes_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_compile_features(pulse_icon_themes_test PRIVATE cxx_std_20)
target_compile_definitions(pulse_icon_themes_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(pulse_icon_themes_test PRIVATE /W4 /permissive- /utf-8 /EHsc)
target_link_libraries(pulse_icon_themes_test PRIVATE bcrypt d2d1 shlwapi user32 dwmapi crypt32 wintrust)

add_executable(pulse_ai_tools_menu_hook_test EXCLUDE_FROM_ALL
    src/bench/native_sdk/ai_tools_menu_hook_test.cpp
    src/app/extensions/ai_tool_registry.cpp
    src/app/extensions/native/ai_tools_adapter.cpp
    src/app/extensions/native/context_menu_hook.cpp
    src/app/extensions/native/commands_adapter.cpp
    src/app/extensions/native/diagnostics_adapter.cpp
    src/app/ai_broker.cpp
    src/app/ai_settings.cpp
    src/app/ai_activity_log.cpp
    src/ai_host/mcp_tools.cpp
    src/common/json_value.cpp)
target_include_directories(pulse_ai_tools_menu_hook_test PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/sdk/native/include"
    "${CMAKE_BINARY_DIR}/generated")
target_compile_features(pulse_ai_tools_menu_hook_test PRIVATE cxx_std_20)
target_compile_definitions(pulse_ai_tools_menu_hook_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(pulse_ai_tools_menu_hook_test PRIVATE /W4 /permissive- /utf-8 /EHsc)
target_link_libraries(pulse_ai_tools_menu_hook_test PRIVATE pulse_runtime_log kernel32 advapi32 psapi user32 shell32 bcrypt)

# Bounded short-frame sampling regression, independent of the legacy selftest suite.
add_executable(pulse_frame_watch_test EXCLUDE_FROM_ALL src/bench/frame_watch_test.cpp src/app/hang_watch.cpp)
target_link_libraries(pulse_frame_watch_test PRIVATE dbghelp user32 pulse_runtime_log)
target_include_directories(pulse_frame_watch_test PRIVATE src)

add_executable(pulse_high_contrast_state_test EXCLUDE_FROM_ALL src/bench/high_contrast_state_test.cpp)
target_link_libraries(pulse_high_contrast_state_test PRIVATE user32)

# Capture Pulse only after all modules append their sources and dependencies.
if(PULSE_BUILD_PROGRESS_UI_TESTS)
    get_target_property(progress_ui_sources pulse SOURCES)
    # pch_app_state.cpp's OBJECT_OUTPUTS names pulse's PCH; compiling it here
    # too would make two rules generate pulse_app_state.pch.
    list(FILTER progress_ui_sources EXCLUDE REGEX "pch_app_state[.]cpp$")
    # The standalone test already compiles this probe's included implementation.
    list(FILTER progress_ui_sources EXCLUDE REGEX "operation_pill_probe[.]cpp$")
    add_executable(pulse_content_progress_ui_test src/bench/content_progress_ui_test.cpp ${progress_ui_sources})
    target_link_libraries(pulse_content_progress_ui_test PRIVATE "$<TARGET_PROPERTY:pulse,LINK_LIBRARIES>")
    add_dependencies(pulse_content_progress_ui_test pulse_content_pack)
    foreach(progress_property INCLUDE_DIRECTORIES COMPILE_DEFINITIONS LINK_OPTIONS)
        get_target_property(progress_value pulse ${progress_property})
        if(progress_value)
            set_property(TARGET pulse_content_progress_ui_test PROPERTY ${progress_property} "${progress_value}")
        endif()
    endforeach()
    # Address search editor stability reuses the compiled Pulse objects.
    add_executable(pulse_address_edit_stability_test src/bench/address_edit_stability_test.cpp $<TARGET_OBJECTS:pulse>)
    add_executable(pulse_breadcrumb_address_test EXCLUDE_FROM_ALL src/bench/breadcrumb_address_test.cpp $<TARGET_OBJECTS:pulse>)
    target_link_libraries(pulse_breadcrumb_address_test PRIVATE "$<TARGET_PROPERTY:pulse,LINK_LIBRARIES>")
    foreach(breadcrumb_property INCLUDE_DIRECTORIES COMPILE_DEFINITIONS COMPILE_OPTIONS LINK_OPTIONS)
        get_target_property(breadcrumb_value pulse ${breadcrumb_property})
        if(breadcrumb_value)
            set_property(TARGET pulse_breadcrumb_address_test PROPERTY ${breadcrumb_property} "${breadcrumb_value}")
        endif()
    endforeach()
    target_link_libraries(pulse_address_edit_stability_test PRIVATE "$<TARGET_PROPERTY:pulse,LINK_LIBRARIES>")
    foreach(progress_property INCLUDE_DIRECTORIES COMPILE_DEFINITIONS COMPILE_OPTIONS LINK_OPTIONS)
        get_target_property(progress_value pulse ${progress_property})
        if(progress_value)
            set_property(TARGET pulse_address_edit_stability_test PROPERTY ${progress_property} "${progress_value}")
        endif()
    endforeach()
endif()

# Manual network check of the public extension catalog (not run in CI).
add_executable(pulse_extension_store_live_probe
    src/bench/extension_store_live_probe.cpp src/app/extensions/store/catalog_service.cpp
    src/app/extensions/store/catalog_client.cpp src/app/extensions/store/catalog.cpp
    src/app/extensions/store/install_service.cpp src/app/extensions/store/install_transaction.cpp
    src/app/extensions/store/package_download.cpp src/app/update_transport.cpp
    ${PULSE_EXTENSION_PACKAGE_ARCHIVE_TEST_SOURCES})
target_include_directories(pulse_extension_store_live_probe PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_compile_options(pulse_extension_store_live_probe PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(pulse_extension_store_live_probe PRIVATE bcrypt winhttp)

# Directory notifications prepare metadata off the UI thread.
add_executable(pulse_dir_notify_async_test src/bench/dir_notify_async_test.cpp
    src/app/link_resolve.cpp src/fs/fs_enum.cpp src/ops/shortcut_launch.cpp
    src/app/entry_order_hold.cpp src/app/entry_group.cpp src/app/entry_sort.cpp)
target_link_libraries(pulse_dir_notify_async_test PRIVATE pulse_localization shell32 shlwapi netapi32 ole32 uuid)

# Exercise deferred COM provider history without depending on HKCU permissions.
get_target_property(_family_host_sources pulse_file_dialog_inprocess_wrapper_test SOURCES)
list(REMOVE_ITEM _family_host_sources src/bench/file_dialog_inprocess_wrapper_test.cpp)
add_executable(pulse_file_dialog_family_host_test EXCLUDE_FROM_ALL src/bench/file_dialog_family_host_test.cpp ${_family_host_sources})
get_target_property(_family_host_libs pulse_file_dialog_inprocess_wrapper_test LINK_LIBRARIES)
target_link_libraries(pulse_file_dialog_family_host_test PRIVATE ${_family_host_libs})

get_target_property(_deferred_history_sources pulse_file_dialog_inprocess_wrapper_test SOURCES)
list(REMOVE_ITEM _deferred_history_sources src/shell_bridge/file_dialog_client_state.cpp)
add_executable(pulse_file_dialog_deferred_history_test EXCLUDE_FROM_ALL
    ${_deferred_history_sources} src/bench/file_dialog_client_state_memory.cpp)
target_compile_definitions(pulse_file_dialog_deferred_history_test PRIVATE PULSE_DEFERRED_HISTORY_MEMORY=1)
get_target_property(_deferred_history_libraries pulse_file_dialog_inprocess_wrapper_test LINK_LIBRARIES)
target_link_libraries(pulse_file_dialog_deferred_history_test PRIVATE ${_deferred_history_libraries})

# Startup must never launch an interactive Win+E elevation broker.
add_executable(pulse_win_e_startup_test EXCLUDE_FROM_ALL src/bench/win_e_startup_test.cpp)
target_link_libraries(pulse_win_e_startup_test PRIVATE user32 ole32)
target_compile_options(pulse_win_e_startup_test PRIVATE /W4 /permissive- /utf-8)

add_executable(pulse_window_effect_support_test EXCLUDE_FROM_ALL src/bench/window_effect_support_test.cpp)
target_link_libraries(pulse_window_effect_support_test PRIVATE user32)

add_executable(pulse_tab_width_fit_test EXCLUDE_FROM_ALL src/bench/tab_width_fit_test.cpp)
target_link_libraries(pulse_tab_width_fit_test PRIVATE user32)

# Warm Win+E entry uses the existing authenticated singleton transport before
# loading/verifying a new runtime; cold launches keep full bundle validation.
target_sources(pulse_launcher PRIVATE src/app/single_instance_coordinator.cpp
    src/app/open_request_pipe.cpp src/app/this_pc_argument.cpp)
target_link_libraries(pulse_launcher PRIVATE user32 advapi32)
add_executable(pulse_win_e_fast_entry_test EXCLUDE_FROM_ALL src/bench/win_e_fast_entry_test.cpp)

# Container fallback for media columns, independent of installed Shell handlers.
target_sources(pulse_media_props_batch_test PRIVATE src/app/media_matroska.cpp)
add_executable(pulse_media_video_props_test EXCLUDE_FROM_ALL src/bench/media_video_props_test.cpp src/app/media_props.cpp src/app/media_matroska.cpp)
target_link_libraries(pulse_media_video_props_test PRIVATE ole32 shell32 propsys uuid)

# Native XLS Quick Look: actual host payload, shared table renderer and sheet switching.
add_executable(pulse_xls_native_view_test EXCLUDE_FROM_ALL src/bench/xls_native_view_test.cpp
    src/ui/table_view.cpp src/ui/typography.cpp src/ui/ui_compositor.cpp)
target_link_libraries(pulse_xls_native_view_test PRIVATE dwrite d2d1 d3d11 dxgi dcomp dwmapi shcore
    windowscodecs ole32 shell32 shlwapi user32 gdi32 comctl32 xmllite pulse_localization)
pulse_enable_lumatext(pulse_xls_native_view_test)

# Native Office content reading in the isolated preview worker.

add_executable(pulse_legacy_word_document_test EXCLUDE_FROM_ALL src/bench/legacy_word_document_test.cpp
    src/preview_host/legacy_word_document.cpp src/preview_host/office_doc_model.cpp
    src/preview_host/office_model.cpp src/preview_host/docx_document.cpp
    src/preview_host/doc_payload.cpp src/preview_host/zip_entry.cpp)
target_link_libraries(pulse_legacy_word_document_test PRIVATE ole32 shell32 shlwapi uuid)

add_executable(pulse_word_preview_property_test EXCLUDE_FROM_ALL src/bench/word_preview_property_test.cpp
    src/preview_host/legacy_word_document.cpp
    src/preview_host/office_doc_model.cpp src/preview_host/office_model.cpp
    src/preview_host/docx_document.cpp src/preview_host/doc_payload.cpp
    src/preview_host/zip_entry.cpp)
target_link_libraries(pulse_word_preview_property_test PRIVATE ole32 shell32 shlwapi uuid)

get_target_property(office_native_view_sources pulse_preview_interaction_test SOURCES)
list(REMOVE_ITEM office_native_view_sources src/bench/preview_interaction_test.cpp)
add_executable(pulse_office_native_view_test EXCLUDE_FROM_ALL src/bench/office_native_view_test.cpp ${office_native_view_sources})
target_compile_definitions(pulse_office_native_view_test PRIVATE MD4C_USE_UTF16)
target_link_libraries(pulse_office_native_view_test PRIVATE dwrite d2d1 d3d11 dxgi dcomp dwmapi shcore
    windowscodecs ole32 shell32 shlwapi user32 gdi32 comctl32 pulse_localization)
pulse_enable_lumatext(pulse_office_native_view_test)
add_dependencies(pulse_office_native_view_test pulse_preview)

target_link_libraries(pulse_office_native_view_test PRIVATE pulse_runtime_log)

target_sources(pulse_office_native_view_test PRIVATE src/bench/preview_integrity_strings.rc)

# Fluent menu pictograms share the store vector paths, including standalone tests.
get_target_property(store_menu_sources pulse_menu_mnemonic_test SOURCES)
list(REMOVE_ITEM store_menu_sources src/bench/menu_mnemonic_test.cpp)
add_executable(pulse_extension_store_menu_test EXCLUDE_FROM_ALL
    src/bench/extension_store_menu_test.cpp src/bench/localization_test.rc ${store_menu_sources})
target_include_directories(pulse_extension_store_menu_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_options(pulse_extension_store_menu_test PRIVATE /MANIFEST:NO)
target_link_libraries(pulse_extension_store_menu_test PRIVATE "$<TARGET_PROPERTY:pulse_menu_mnemonic_test,LINK_LIBRARIES>")
pulse_enable_lumatext(pulse_extension_store_menu_test)
if(TARGET pulse)
    add_executable(pulse_extension_store_render_test EXCLUDE_FROM_ALL
        src/bench/extension_store_render_test.cpp $<TARGET_OBJECTS:pulse>)
    target_link_libraries(pulse_extension_store_render_test PRIVATE "$<TARGET_PROPERTY:pulse,LINK_LIBRARIES>")
    foreach(store_property INCLUDE_DIRECTORIES COMPILE_DEFINITIONS COMPILE_OPTIONS LINK_OPTIONS)
        get_target_property(store_value pulse ${store_property})
        if(store_value)
            set_property(TARGET pulse_extension_store_render_test PROPERTY ${store_property} "${store_value}")
        endif()
    endforeach()
endif()
get_property(pulse_vector_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(pulse_vector_target IN LISTS pulse_vector_targets)
    get_target_property(pulse_vector_sources ${pulse_vector_target} SOURCES)
    if(pulse_vector_sources)
        string(JOIN ";" pulse_vector_source_text ${pulse_vector_sources})
        if(pulse_vector_source_text MATCHES "index_engine\\.cpp")
            if(NOT pulse_vector_source_text MATCHES "index_volume_walk\\.cpp")
                target_sources(${pulse_vector_target} PRIVATE src/index/index_volume_walk.cpp)
            endif()
            target_link_libraries(${pulse_vector_target} PRIVATE cfgmgr32)
        endif()
        if(pulse_vector_source_text MATCHES "fluent_components\\.cpp" AND
           NOT pulse_vector_source_text MATCHES "store_icons\\.cpp")
            target_sources(${pulse_vector_target} PRIVATE src/ui/store_icons.cpp)
        endif()
        # Product tiles live beside the line icons (store_icons.h declares both).
        if((pulse_vector_source_text MATCHES "fluent_components\\.cpp" OR pulse_vector_source_text MATCHES "store_icons\\.cpp") AND
           NOT pulse_vector_source_text MATCHES "product_tiles\\.cpp")
            target_sources(${pulse_vector_target} PRIVATE src/ui/product_tiles.cpp)
        endif()
        if(pulse_vector_source_text MATCHES "ui_settings_packs\\.cpp" AND
           NOT pulse_vector_source_text MATCHES "ui_settings_store\\.cpp")
            target_sources(${pulse_vector_target} PRIVATE src/ui/ui_settings_store.cpp)
        endif()
    endif()
endforeach()

# What the installer ships (tools/pack_installer/pack_installer.py DEFAULT_LAYOUT
# and the dialog bundle roots in tools/pack_dialog_experiment/pack.py), and
# nothing else: build_release.bat builds this target, so the ~350 test programs
# in ALL neither slow a package down nor block it when one is broken. CI builds
# its tests by name (scripts/build_release_ci.ps1). pdfium.dll and lumatext.dll
# are copied next to the binaries by pulse_preview/pulse_document and pulse.
# A target missing in this configuration (e.g. a channel without it) is skipped;
# pack_setup.bat still fails on any missing payload file.
add_custom_target(pulse_package)
foreach(pulse_package_target IN ITEMS
        pulse pulse_ai pulse_content pulse_document pulse_index pulse_preview
        pulse_elevated pulse_hotkey_broker pulse_shell pulse_start_pin pulse_integration
        pulse_dialog_launcher pulse_file_dialog_ui_proof_runtime pulse_picker_ui_proof
        pulse_file_dialog_auto_entry_runtime pulse_dialog_auto pulse_dialog_auto_control
        pulse_dialog_admin_auto pulse_dialog_stub pulse_dialog_core pulse_dialog_broker
        pulse_dialog_inject32 pulse_dialog_overlay pulse_dialog_pack pulse_setup pulse_launcher pulse_user_maintenance)
    if(TARGET ${pulse_package_target})
        add_dependencies(pulse_package ${pulse_package_target})
    endif()
endforeach()

# Privacy-preserving diagnostics for caller filename/default-extension shapes.
add_executable(pulse_file_dialog_parameter_shape_test EXCLUDE_FROM_ALL src/bench/file_dialog_parameter_shape_test.cpp)

add_executable(pulse_file_dialog_parameter_contract_test EXCLUDE_FROM_ALL
    src/bench/file_dialog_parameter_contract_test.cpp
    src/shell_bridge/file_dialog_contract.cpp src/ipc/picker_protocol.cpp)


add_executable(pulse_archive_take_state_test EXCLUDE_FROM_ALL src/bench/archive_take_state_test.cpp)

if(TARGET pulse)
    add_executable(pulse_tab_close_input_test EXCLUDE_FROM_ALL src/bench/tab_close_input_test.cpp $<TARGET_OBJECTS:pulse>)
    target_link_libraries(pulse_tab_close_input_test PRIVATE "$<TARGET_PROPERTY:pulse,LINK_LIBRARIES>")
    foreach(prop INCLUDE_DIRECTORIES COMPILE_DEFINITIONS COMPILE_OPTIONS LINK_OPTIONS)
        get_target_property(value pulse ${prop})
        if(value)
            set_property(TARGET pulse_tab_close_input_test PROPERTY ${prop} "${value}")
        endif()
    endforeach()
endif()

add_executable(pulse_desktop_preview_session_test EXCLUDE_FROM_ALL
    src/bench/desktop_preview_session_test.cpp)
target_compile_features(pulse_desktop_preview_session_test PRIVATE cxx_std_20)
if(MSVC)
    target_compile_options(pulse_desktop_preview_session_test PRIVATE /W4 /WX /utf-8)
endif()

# Tree paste/move destinations: isolated real OpsManager fixture, no main-app hooks.
get_target_property(tree_destination_sources pulse_ops_test SOURCES)
list(FILTER tree_destination_sources EXCLUDE REGEX "(ops_test_main|retry_template_test).cpp$")
get_target_property(tree_destination_libraries pulse_ops_test LINK_LIBRARIES)
add_executable(pulse_tree_transfer_destination_test EXCLUDE_FROM_ALL
    ${tree_destination_sources} src/bench/tree_transfer_destination_test.cpp
    src/app/tree_transfer_destination.cpp src/app/tree_transfer_confirmation.cpp
    src/bench/localization_test.rc)
target_compile_options(pulse_tree_transfer_destination_test PRIVATE /W4 /permissive- /utf-8 /Gy)
target_link_options(pulse_tree_transfer_destination_test PRIVATE /OPT:REF)
target_link_libraries(pulse_tree_transfer_destination_test PRIVATE ${tree_destination_libraries} advapi32)

# Reuse the existing confirmation surface in the focused destination test.
get_target_property(tree_destination_dialog_sources pulse_dialog_gallery SOURCES)
list(FILTER tree_destination_dialog_sources EXCLUDE REGEX "(dialog_gallery|transfer_confirmation|ai_question_specs|toolbar_picker)\\.(cpp|rc)$")
target_sources(pulse_tree_transfer_destination_test PRIVATE ${tree_destination_dialog_sources})
target_link_libraries(pulse_tree_transfer_destination_test PRIVATE
    d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore windowscodecs comctl32 uxtheme shlwapi)
pulse_enable_lumatext(pulse_tree_transfer_destination_test)

include(cmake/ops_interactive_test.cmake)
include(cmake/SmallFilesLiveProbe.cmake)
include(cmake/CopyDiagnosticsProbe.cmake)

include(cmake/AnimationDialogTests.cmake OPTIONAL)
include(cmake/AnimationListTests.cmake OPTIONAL)
include(cmake/AnimationAuxTests.cmake OPTIONAL)
include(cmake/AnimationCoreTests.cmake OPTIONAL)

if(TARGET pulse)
    add_executable(pulse_row_action_input_test EXCLUDE_FROM_ALL
        src/bench/row_action_input_test.cpp $<TARGET_OBJECTS:pulse>)
    target_link_libraries(pulse_row_action_input_test PRIVATE "$<TARGET_PROPERTY:pulse,LINK_LIBRARIES>")
    foreach(prop INCLUDE_DIRECTORIES COMPILE_DEFINITIONS COMPILE_OPTIONS LINK_OPTIONS)
        get_target_property(value pulse ${prop})
        if(value)
            set_property(TARGET pulse_row_action_input_test PROPERTY ${prop} "${value}")
        endif()
    endforeach()
endif()

include(cmake/CtrlSearchTests.cmake)

if(TARGET pulse)
    add_executable(pulse_partial_copy_dismiss_test EXCLUDE_FROM_ALL
        src/bench/partial_copy_dismiss_test.cpp $<TARGET_OBJECTS:pulse>)
    target_link_libraries(pulse_partial_copy_dismiss_test PRIVATE "$<TARGET_PROPERTY:pulse,LINK_LIBRARIES>")
    foreach(prop INCLUDE_DIRECTORIES COMPILE_DEFINITIONS COMPILE_OPTIONS LINK_OPTIONS)
        get_target_property(value pulse ${prop})
        if(value)
            set_property(TARGET pulse_partial_copy_dismiss_test PROPERTY ${prop} "${value}")
        endif()
    endforeach()
endif()

include(cmake/AnimationIntegrationTests.cmake OPTIONAL)
include(cmake/ExtensionPartialRedrawTests.cmake OPTIONAL)
include(cmake/AnimationThemeTests.cmake OPTIONAL)
include(cmake/ContextMenuReviewTests.cmake)

include(cmake/SystemCtxSettingsTests.cmake)

include(cmake/PulseExplorerProcess.cmake)

include(cmake/FolderIconVisibilityTests.cmake OPTIONAL)

# Picker confirmation consumes tray references, never the backing file.
get_target_property(PULSE_TRAY_CONSUME_MODEL_SOURCES pulse_selection_caps_test SOURCES)
list(REMOVE_ITEM PULSE_TRAY_CONSUME_MODEL_SOURCES src/bench/selection_caps_test.cpp)
add_executable(pulse_picker_tray_consume_test EXCLUDE_FROM_ALL src/bench/picker_tray_consume_test.cpp ${PULSE_TRAY_CONSUME_MODEL_SOURCES})
target_link_libraries(pulse_picker_tray_consume_test PRIVATE user32 shell32 ole32 uuid advapi32 shlwapi netapi32 secur32 pulse_localization pulse_runtime_log pulse_sqlite)

add_executable(pulse_picker_tray_ui_test EXCLUDE_FROM_ALL src/bench/picker_jump_ui_test.cpp src/bench/dialog_gallery.rc ${PULSE_TRAY_CONSUME_MODEL_SOURCES})
target_compile_definitions(pulse_picker_tray_ui_test PRIVATE PULSE_PICKER_TRAY_CONSUME_TEST=1)
target_link_libraries(pulse_picker_tray_ui_test PRIVATE user32 shell32 ole32 uuid advapi32 shlwapi netapi32 secur32 pulse_localization pulse_runtime_log pulse_sqlite)
target_link_options(pulse_picker_tray_ui_test PRIVATE /MANIFEST:NO)

add_executable(pulse_picker_archive_runtime_test EXCLUDE_FROM_ALL src/bench/picker_archive_runtime_test.cpp)
target_link_libraries(pulse_picker_archive_runtime_test PRIVATE user32 advapi32)
add_executable(pulse_picker_archive_session_test EXCLUDE_FROM_ALL src/bench/picker_archive_session_test.cpp)
target_link_libraries(pulse_picker_archive_session_test PRIVATE pulse_picker_archive_session)


get_property(_picker_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(_picker_target IN LISTS _picker_targets)
    get_target_property(_picker_sources ${_picker_target} SOURCES)
    if(NOT _picker_target STREQUAL "pulse" AND "${_picker_sources}" MATCHES "folder_picker_loader\\.cpp")
        target_link_libraries(${_picker_target} PRIVATE pulse_picker_archive_session)
    endif()
endforeach()
get_target_property(_picker_archive_loader_sources pulse_file_picker_model_test SOURCES)
list(REMOVE_ITEM _picker_archive_loader_sources src/bench/file_picker_model_test.cpp)
get_target_property(_picker_archive_loader_libraries pulse_file_picker_model_test LINK_LIBRARIES)
add_executable(pulse_picker_archive_loader_test EXCLUDE_FROM_ALL src/bench/picker_archive_loader_test.cpp ${_picker_archive_loader_sources})
target_link_libraries(pulse_picker_archive_loader_test PRIVATE ${_picker_archive_loader_libraries})

# Save follow-up observes real writes after picker result delivery.
add_library(pulse_picker_save_watch STATIC EXCLUDE_FROM_ALL src/common/picker_save_watch.cpp)
target_include_directories(pulse_picker_save_watch PUBLIC src)
target_link_libraries(pulse_picker_save_watch PUBLIC user32)
target_link_libraries(pulse PRIVATE pulse_picker_save_watch)
get_property(_save_watch_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(_save_watch_target IN LISTS _save_watch_targets)
    get_target_property(_save_watch_sources ${_save_watch_target} SOURCES)
    if("${_save_watch_sources}" MATCHES "folder_picker_loader\\.cpp")
        target_link_libraries(${_save_watch_target} PRIVATE pulse_picker_save_watch)
    endif()
endforeach()

# After pulse's last link library: the rename overlay test copies pulse's list.
include(cmake/RenameOverlayTests.cmake OPTIONAL)

add_executable(pulse_picker_save_watch_test EXCLUDE_FROM_ALL src/bench/picker_save_watch_test.cpp)
target_link_libraries(pulse_picker_save_watch_test PRIVATE pulse_picker_save_watch)
get_target_property(_picker_saved_toast_sources pulse_file_picker_view_test SOURCES)
list(REMOVE_ITEM _picker_saved_toast_sources src/bench/file_picker_view_test.cpp src/ui/folder_picker_view.cpp)
add_executable(pulse_picker_saved_toast_test EXCLUDE_FROM_ALL src/bench/picker_saved_toast_test.cpp
    src/ui/picker_saved_toast.cpp src/ui/notification_toast.cpp src/ui/snack_style.cpp src/ui/window_material.cpp ${_picker_saved_toast_sources})
target_compile_definitions(pulse_picker_saved_toast_test PRIVATE PULSE_PICKER_SAVED_TOAST_TEST=1)
get_target_property(_picker_saved_toast_libs pulse_file_picker_view_test LINK_LIBRARIES)
target_link_libraries(pulse_picker_saved_toast_test PRIVATE ${_picker_saved_toast_libs})
target_link_options(pulse_picker_saved_toast_test PRIVATE /MANIFEST:NO)
pulse_enable_lumatext(pulse_picker_saved_toast_test)

target_link_libraries(pulse_picker_tray_ui_test PRIVATE pulse_picker_save_watch)
if(TARGET pulse_picker_jump_ui_test)
    target_link_libraries(pulse_picker_jump_ui_test PRIVATE pulse_picker_save_watch)
endif()
get_target_property(_saved_followup_sources pulse_selection_caps_test SOURCES)
list(REMOVE_ITEM _saved_followup_sources src/bench/selection_caps_test.cpp)
get_target_property(_saved_followup_libraries pulse_selection_caps_test LINK_LIBRARIES)
add_executable(pulse_picker_saved_followup_test EXCLUDE_FROM_ALL src/bench/picker_saved_followup_test.cpp ${_saved_followup_sources})
target_link_libraries(pulse_picker_saved_followup_test PRIVATE ${_saved_followup_libraries})
add_executable(pulse_picker_save_capability_test EXCLUDE_FROM_ALL src/bench/picker_save_capability_test.cpp)
target_link_libraries(pulse_picker_save_capability_test PRIVATE user32 advapi32)
add_executable(pulse_picker_save_request_test EXCLUDE_FROM_ALL src/bench/picker_save_request_test.cpp)
target_link_libraries(pulse_picker_save_request_test PRIVATE user32 advapi32)
add_executable(pulse_picker_tag_catalog_shared_test EXCLUDE_FROM_ALL src/bench/picker_tag_catalog_shared_test.cpp)
target_link_libraries(pulse_picker_tag_catalog_shared_test PRIVATE user32 advapi32)

# Inline details expansion uses the same row facts as the main pane renderer.
add_executable(pulse_picker_details_tree_test EXCLUDE_FROM_ALL
    src/bench/picker_details_tree_test.cpp src/ui/folder_picker_model.cpp)

include(cmake/CalcSearchTests.cmake)

# Any target compiling zip_entry.cpp links pulse_archive so OOXML/ODF/EPUB/ZIP
# member reading works on every Windows version without archiveint.dll.
if(TARGET pulse_archive)
    get_property(_all_zip_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
    foreach(_zip_target IN LISTS _all_zip_targets)
        get_target_property(_zip_srcs ${_zip_target} SOURCES)
        if("${_zip_srcs}" MATCHES "zip_entry\\.cpp")
            target_link_libraries(${_zip_target} PRIVATE pulse_archive)
            add_dependencies(${_zip_target} pulse_native_cargo)
        endif()
    endforeach()
endif()

# pulse_dup_scan_bench <folder>: the duplicate finder's compare with the
# byte-by-byte C++ engine and the Rust BLAKE3 one; checks both find the same.
if(TARGET pulse_native)
    add_executable(pulse_dup_scan_bench src/bench/dup_scan_bench.cpp src/app/ai_dup_scan.cpp)
    target_link_libraries(pulse_dup_scan_bench PRIVATE pulse_hash shell32 ole32)
    add_dependencies(pulse_dup_scan_bench pulse_native_cargo)
endif()
