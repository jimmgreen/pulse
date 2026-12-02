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
