set(PULSE_GLASS_DIR "${CMAKE_CURRENT_LIST_DIR}/../extensions/desktop")
# Build-time HLSL compilation for physical Liquid Glass D2D1 custom effect (ps_4_0).
find_program(PULSE_FXC_EXECUTABLE NAMES fxc fxc.exe)
if(NOT PULSE_FXC_EXECUTABLE AND DEFINED ENV{WindowsSdkDir} AND DEFINED ENV{WindowsSDKVersion})
    file(TO_CMAKE_PATH "$ENV{WindowsSdkDir}/bin/$ENV{WindowsSDKVersion}/x64" _pulse_sdk_bin)
    find_program(PULSE_FXC_EXECUTABLE NAMES fxc fxc.exe HINTS "${_pulse_sdk_bin}" NO_DEFAULT_PATH)
endif()
if(NOT PULSE_FXC_EXECUTABLE)
    file(GLOB _pulse_fxc_glob "C:/Program Files (x86)/Windows Kits/10/bin/10.*/x64/fxc.exe")
    if(_pulse_fxc_glob)
        list(SORT _pulse_fxc_glob)
        list(POP_BACK _pulse_fxc_glob PULSE_FXC_EXECUTABLE)
    endif()
endif()
if(NOT PULSE_FXC_EXECUTABLE)
    message(FATAL_ERROR "fxc.exe was not found in Windows SDK; required to compile tile_liquid_glass.hlsl")
endif()

find_path(PULSE_D2D_SHADER_INCLUDE_DIR NAMES d2d1effecthelpers.hlsli)
if(NOT PULSE_D2D_SHADER_INCLUDE_DIR AND DEFINED ENV{WindowsSdkDir} AND DEFINED ENV{WindowsSDKVersion})
    file(TO_CMAKE_PATH "$ENV{WindowsSdkDir}/Include/$ENV{WindowsSDKVersion}/um" _pulse_sdk_um)
    find_path(PULSE_D2D_SHADER_INCLUDE_DIR NAMES d2d1effecthelpers.hlsli HINTS "${_pulse_sdk_um}" NO_DEFAULT_PATH)
endif()
if(NOT PULSE_D2D_SHADER_INCLUDE_DIR)
    file(GLOB _pulse_hlsli_glob "C:/Program Files (x86)/Windows Kits/10/Include/10.*/um/d2d1effecthelpers.hlsli")
    if(_pulse_hlsli_glob)
        list(SORT _pulse_hlsli_glob)
        list(POP_BACK _pulse_hlsli_glob _pulse_hlsli_file)
        get_filename_component(PULSE_D2D_SHADER_INCLUDE_DIR "${_pulse_hlsli_file}" DIRECTORY)
    endif()
endif()
if(NOT PULSE_D2D_SHADER_INCLUDE_DIR)
    message(FATAL_ERROR "d2d1effecthelpers.hlsli was not found in Windows SDK Include/<ver>/um")
endif()

set(PULSE_GENERATED_SHADER_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(PULSE_TILE_LIQUID_GLASS_SHADER_HEADER "${PULSE_GENERATED_SHADER_DIR}/tile_liquid_glass_ps.h")
add_custom_command(
    OUTPUT "${PULSE_TILE_LIQUID_GLASS_SHADER_HEADER}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${PULSE_GENERATED_SHADER_DIR}"
    COMMAND "${PULSE_FXC_EXECUTABLE}" /nologo /T ps_4_0 /E main /O3 /WX /Qstrip_debug
            /D D2D_FULL_SHADER /D D2D_ENTRY=main
            /I "${PULSE_D2D_SHADER_INCLUDE_DIR}"
            /I "${PULSE_GLASS_DIR}/host/render/shaders"
            /Fh "${PULSE_TILE_LIQUID_GLASS_SHADER_HEADER}"
            /Vn g_tile_liquid_glass_ps
            "${PULSE_GLASS_DIR}/host/render/shaders/tile_liquid_glass.hlsl"
    DEPENDS
        "${PULSE_GLASS_DIR}/host/render/shaders/tile_liquid_glass.hlsl"
    COMMENT "Compiling tile_liquid_glass.hlsl (ps_4_0) with fxc.exe"
    VERBATIM
)
# Shared optical pass: window clients do not need the desktop host, video or Shell stack.
add_library(pulse_liquid_glass STATIC
    "${PULSE_GLASS_DIR}/host/render/tile_liquid_glass.cpp"
    "${PULSE_TILE_LIQUID_GLASS_SHADER_HEADER}")
target_compile_features(pulse_liquid_glass PUBLIC cxx_std_20)
target_compile_options(pulse_liquid_glass PRIVATE /W4 /permissive- /utf-8)
target_compile_definitions(pulse_liquid_glass PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(pulse_liquid_glass PRIVATE "${PULSE_GLASS_DIR}" "${PULSE_GENERATED_SHADER_DIR}")
target_link_libraries(pulse_liquid_glass PUBLIC d2d1 dxguid)

# Optional native preview. Keep the stock renderer and dependency graph when unset.
set(PULSE_LIQUIDGLASSUI_DIR "" CACHE PATH "Source directory of LiquidGlassUI for the native Pulse preview")
if(PULSE_LIQUIDGLASSUI_DIR)
    if(NOT EXISTS "${PULSE_LIQUIDGLASSUI_DIR}/include/lg/GlassPaint.h")
        message(FATAL_ERROR "PULSE_LIQUIDGLASSUI_DIR must point at a LiquidGlassUI checkout")
    endif()
    add_subdirectory("${PULSE_LIQUIDGLASSUI_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/LiquidGlassUI" EXCLUDE_FROM_ALL)
    # Pulse advertises 8.1 to its own sources. LiquidGlassUI's Win32 runtime uses
    # the per-monitor DPI APIs. Limit the newer SDK surface to its directory.
    get_property(_lg_flags DIRECTORY "${PULSE_LIQUIDGLASSUI_DIR}" PROPERTY COMPILE_DEFINITIONS)
    list(FILTER _lg_flags EXCLUDE REGEX "^(_WIN32_WINNT|WINVER)=")
    set_property(DIRECTORY "${PULSE_LIQUIDGLASSUI_DIR}" PROPERTY COMPILE_DEFINITIONS
                 ${_lg_flags} _WIN32_WINNT=0x0A00 WINVER=0x0A00)
    # Let the external controls target use its own warning level.
    get_target_property(_lg_options liquidglass COMPILE_OPTIONS)
    list(REMOVE_ITEM _lg_options "/W4")
    set_property(TARGET liquidglass PROPERTY COMPILE_OPTIONS ${_lg_options})
    if(TARGET pulse)
        # The galleries should exercise the very same widgets as the app.
        add_executable(pulse_glass_style_test EXCLUDE_FROM_ALL src/bench/pulse_glass_style_test.cpp)
        target_compile_features(pulse_glass_style_test PRIVATE cxx_std_20)
        target_compile_definitions(pulse_glass_style_test PRIVATE PULSE_WINDOW_GLASS=1)
        target_sources(pulse_glass_style_test PRIVATE
            src/ui/tab_mru_view.cpp src/ui/window_switcher_view.cpp
            src/ui/typography.cpp src/ui/ui_compositor.cpp)
        target_link_libraries(pulse_glass_style_test PRIVATE d3d11 d2d1 dwrite dxgi dcomp dwmapi shcore
                                                           ole32 windowscodecs comctl32 pulse_localization)
        pulse_enable_lumatext(pulse_glass_style_test)
        foreach(_target IN ITEMS pulse pulse_glass_style_test pulse_fluent_gallery pulse_dialog_gallery)
            if(NOT _target STREQUAL "pulse")
                target_sources(${_target} PRIVATE src/ui/pulse_glass_style.cpp src/ui/pulse_glass_controls.cpp
                                                  src/ui/pulse_glass_color_picker.cpp)
            endif()
            target_compile_definitions(${_target} PRIVATE PULSE_NATIVE_GLASS_UI=1)
            target_link_libraries(${_target} PRIVATE liquidglass::liquidglass)
        endforeach()
        function(pulse_link_native_glass_menu_test)
            if(TARGET pulse_menu_frame_test)
                target_sources(pulse_menu_frame_test PRIVATE
                    src/ui/pulse_glass_style.cpp src/ui/pulse_glass_controls.cpp src/ui/pulse_glass_color_picker.cpp)
                target_compile_definitions(pulse_menu_frame_test PRIVATE PULSE_NATIVE_GLASS_UI=1)
                target_link_libraries(pulse_menu_frame_test PRIVATE liquidglass::liquidglass)
            endif()
        endfunction()
        cmake_language(DEFER CALL pulse_link_native_glass_menu_test)
    endif()
endif()
