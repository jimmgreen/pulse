# Version-coupled, opt-in Git integration. Pulse builds the catalog but never
# links the DLL or embeds the pack in the installer.
set(_pulse_git_windows
    src/ui/git_window.cpp src/ui/git_window_conflict.cpp src/ui/git_window_history.cpp
    src/ui/git_branch_popup.cpp src/ui/git_image_compare.cpp)
set(_pulse_git_operations
    src/app/git_branches.cpp src/app/git_changes.cpp src/app/git_conflict.cpp src/app/git_history.cpp)
set(_pulse_git_status src/git_pack/git_status_engine.cpp)

add_library(pulse_git_runner SHARED
    src/git_pack/git_runner.cpp src/git_pack/git_pack_commands.cpp src/git_pack/git_pack_windows.cpp
    ${_pulse_git_operations} ${_pulse_git_status} src/app/git_status.cpp src/app/text_diff.cpp
    ${_pulse_git_windows}
    src/ui/confirm_dialog.cpp src/ui/confirm_dialog_view.cpp src/ui/dialog_lifecycle.cpp
    src/ui/edit_host.cpp src/ui/fluent_components.cpp src/ui/tab_shape.cpp src/ui/typography.cpp
    src/ui/ui_compositor.cpp src/ui/window_helpers.cpp src/ui/window_material.cpp)
set_target_properties(pulse_git_runner PROPERTIES OUTPUT_NAME "Pulse.Git")
target_compile_definitions(pulse_git_runner PRIVATE
    UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0603 PULSE_GIT_PACK_UI=1)
target_compile_options(pulse_git_runner PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(pulse_git_runner PRIVATE
    pulse_localization pulse_text d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore ole32
    windowscodecs comctl32 uxtheme shell32 shlwapi uuid advapi32)
# The chooser's edit control uses GetWindowSubclass (ordinal 381 in comctl6).
# An external DLL may be loaded by a host with no common-controls v6 context.
target_link_options(pulse_git_runner PRIVATE
    "/MANIFEST:EMBED,ID=2"
    "/MANIFESTDEPENDENCY:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'")
pulse_enable_lumatext(pulse_git_runner)
pulse_add_version_resource(pulse_git_runner "Pulse Git enhancement pack" "Pulse.Git" "Pulse.Git.dll")

set(PULSE_GIT_PACK_DIR "${CMAKE_BINARY_DIR}/git-pack")
set(PULSE_GIT_PACK_CATALOG "${CMAKE_BINARY_DIR}/generated/git_pack_catalog.h")
add_custom_command(OUTPUT "${PULSE_GIT_PACK_CATALOG}"
    BYPRODUCTS "${PULSE_GIT_PACK_DIR}/git-pack-assets.json"
        "${PULSE_GIT_PACK_DIR}/git-${PULSE_CONTENT_PACK_CHANNEL}-Pulse.Git.dll.lzms"
    COMMAND pulse_pack_catalog --key git --symbol Git --version "${PULSE_VERSION}"
        --channel "${PULSE_CONTENT_PACK_CHANNEL}"
        --base-url "https://github.com/jimmgreen/pulse/releases/download/v${PULSE_VERSION}/"
        --out-dir "${PULSE_GIT_PACK_DIR}" --header "${PULSE_GIT_PACK_CATALOG}"
        "$<TARGET_FILE:pulse_git_runner>"
    DEPENDS pulse_pack_catalog pulse_git_runner "$<TARGET_FILE:pulse_git_runner>"
    COMMENT "Git enhancement pack catalog"
    VERBATIM)
add_custom_target(pulse_git_pack DEPENDS "${PULSE_GIT_PACK_CATALOG}")
if(TARGET pulse)
    # The app glob includes the Git sources. Keep only the pack loader, host
    # adapters and the shared SVN/row projection; never link the pack itself.
    get_target_property(_pulse_host_sources pulse SOURCES)
    foreach(source IN LISTS _pulse_git_windows _pulse_git_operations)
        list(REMOVE_ITEM _pulse_host_sources "${source}" "${CMAKE_CURRENT_SOURCE_DIR}/${source}")
    endforeach()
    set_property(TARGET pulse PROPERTY SOURCES "${_pulse_host_sources}")
    # These files are also used by standalone tests and the x86/x64 picker.
    # Only the full application can route them to the installed Git pack.
    set_property(SOURCE src/app/builtin_menu_items.cpp src/ui/folder_picker_dialog.cpp
        APPEND PROPERTY COMPILE_DEFINITIONS
        "$<$<STREQUAL:$<TARGET_PROPERTY:NAME>,pulse>:PULSE_GIT_PACK_HOST=1>")
    add_dependencies(pulse pulse_git_pack)
    target_sources(pulse PRIVATE "${PULSE_GIT_PACK_CATALOG}")
endif()

foreach(target pulse_git_changes_test pulse_git_extended_test)
    target_sources(${target} PRIVATE src/git_pack/git_runner.cpp ${_pulse_git_status})
    target_compile_definitions(${target} PRIVATE PULSE_GIT_RUNNER_TEST_ONLY=1)
endforeach()
add_executable(pulse_git_pack_test EXCLUDE_FROM_ALL
    src/bench/git_pack_test.cpp src/bench/localization_test.rc
    src/app/git_pack.cpp src/app/git_pack_bridge.cpp src/app/git_status.cpp src/app/content_pack.cpp
    src/app/pack_installer.cpp src/app/update_installer.cpp src/app/update_transport.cpp
    src/app/update_download_cleanup.cpp)
target_compile_definitions(pulse_git_pack_test PRIVATE PULSE_CONTENT_PACK_NO_CATALOG=1)
target_compile_options(pulse_git_pack_test PRIVATE /W4 /permissive- /utf-8)
target_include_directories(pulse_git_pack_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(pulse_git_pack_test PRIVATE pulse_runtime_log bcrypt cabinet shell32 user32 winhttp crypt32 advapi32)
add_dependencies(pulse_git_pack_test pulse_git_pack)

# Local, private-desktop fixture. Headless release jobs use pulse_git_pack_test.
add_executable(pulse_git_pack_ui_test EXCLUDE_FROM_ALL
    src/bench/git_pack_ui_test.cpp src/bench/localization_test.rc)
target_compile_options(pulse_git_pack_ui_test PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(pulse_git_pack_ui_test PRIVATE user32 ole32 shell32)
add_dependencies(pulse_git_pack_ui_test pulse_git_pack)
