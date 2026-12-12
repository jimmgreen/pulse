# Version-coupled, opt-in Git runner. This is a release asset, never a
# dependency of the setup payload or a hard-linked dependency of pulse.exe.
add_library(pulse_git_runner SHARED src/git_pack/git_runner.cpp)
set_target_properties(pulse_git_runner PROPERTIES OUTPUT_NAME "Pulse.Git")
target_compile_definitions(pulse_git_runner PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0603)
target_compile_options(pulse_git_runner PRIVATE /W4 /permissive- /utf-8)
pulse_add_version_resource(pulse_git_runner "Pulse Git enhancement runner" "Pulse.Git" "Pulse.Git.dll")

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
    add_dependencies(pulse pulse_git_pack)
    target_sources(pulse PRIVATE "${PULSE_GIT_PACK_CATALOG}")
endif()

foreach(target pulse_git_changes_test pulse_git_extended_test)
    target_sources(${target} PRIVATE src/git_pack/git_runner.cpp)
    target_compile_definitions(${target} PRIVATE PULSE_GIT_RUNNER_TEST_ONLY=1)
endforeach()
add_executable(pulse_git_pack_test EXCLUDE_FROM_ALL
    src/bench/git_pack_test.cpp src/app/git_pack.cpp src/app/git_pack_bridge.cpp src/app/content_pack.cpp
    src/app/pack_installer.cpp src/app/update_installer.cpp src/app/update_transport.cpp
    src/app/update_download_cleanup.cpp)
target_compile_definitions(pulse_git_pack_test PRIVATE PULSE_CONTENT_PACK_NO_CATALOG=1)
target_compile_options(pulse_git_pack_test PRIVATE /W4 /permissive- /utf-8)
target_include_directories(pulse_git_pack_test PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(pulse_git_pack_test PRIVATE pulse_runtime_log bcrypt cabinet shell32 user32 winhttp crypt32 advapi32)
add_dependencies(pulse_git_pack_test pulse_git_pack)
