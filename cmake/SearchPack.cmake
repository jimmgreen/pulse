# Keep the existing "content" release key so users upgrade in place.
find_package(Python3 COMPONENTS Interpreter REQUIRED)
set(PULSE_SEARCH_ASSETS
    det.onnx rec.onnx dictionary.txt LICENSE-PaddleOCR.txt
    onnxruntime.dll onnxruntime_providers_shared.dll ort-LICENSE.txt ort-ThirdPartyNotices.txt)
list(TRANSFORM PULSE_SEARCH_ASSETS PREPEND "${CMAKE_CURRENT_BINARY_DIR}/")
set(search_ort_include "${CMAKE_CURRENT_BINARY_DIR}/search-ort/include")
add_custom_command(OUTPUT ${PULSE_SEARCH_ASSETS} "${search_ort_include}/onnxruntime_cxx_api.h"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/prepare_search_pack.py"
        "${CMAKE_CURRENT_BINARY_DIR}"
    DEPENDS scripts/prepare_search_pack.py packs/search/dictionary.txt
            packs/search/LICENSE-PaddleOCR.txt
    COMMENT "Verify offline search models and CPU runtime"
    VERBATIM)
add_custom_target(pulse_search_assets DEPENDS ${PULSE_SEARCH_ASSETS} "${search_ort_include}/onnxruntime_cxx_api.h")
foreach(target pulse_content pulse_document)
    add_dependencies(${target} pulse_search_assets)
    target_include_directories(${target} SYSTEM PRIVATE "${search_ort_include}")
    target_compile_definitions(${target} PRIVATE PULSE_SEARCH_ENHANCED=1)
endforeach()
target_sources(pulse_document PRIVATE src/index/search_pack/ocr.cpp)
target_link_libraries(pulse_document PRIVATE windowscodecs)
