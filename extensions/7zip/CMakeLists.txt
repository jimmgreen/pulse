cmake_minimum_required(VERSION 3.25)
project(Pulse7Zip LANGUAGES CXX RC)
# The official Pulse 7-Zip extension. Build in an x64 MSVC environment:
#   cmake -S extensions/7zip -B build-extensions/7zip -G Ninja -DPULSE_7ZIP_DIR=C:/path/with/7z.dll
#   cmake --build build-extensions/7zip
set(PULSE_SDK_INCLUDE "${CMAKE_CURRENT_LIST_DIR}/../../sdk/native/include" CACHE PATH "Public SDK headers")
set(PULSE_7ZIP_DIR "" CACHE PATH "Directory containing x64 7z.dll and License.txt (7-Zip 26.00)")
foreach(file 7z.dll License.txt)
    if(NOT EXISTS "${PULSE_7ZIP_DIR}/${file}")
        message(FATAL_ERROR "PULSE_7ZIP_DIR must contain ${file}")
    endif()
    configure_file("${PULSE_7ZIP_DIR}/${file}" "${CMAKE_CURRENT_BINARY_DIR}/${file}" COPYONLY)
endforeach()
configure_file("${CMAKE_CURRENT_LIST_DIR}/NOTICE.txt" "${CMAKE_CURRENT_BINARY_DIR}/NOTICE.txt" COPYONLY)

file(GLOB PULSE_PUBLIC_HEADERS CONFIGURE_DEPENDS "${PULSE_SDK_INCLUDE}/pulse/*.h" "${PULSE_SDK_INCLUDE}/pulse/*.hpp")

# 7z.dll engine: linked ONLY into pulse_7zip_worker.exe (and engine_test), NEVER into pulse_7zip.dll.
add_library(pulse_7zip_engine STATIC engine.cpp)
target_compile_features(pulse_7zip_engine PUBLIC cxx_std_20)
target_compile_options(pulse_7zip_engine PRIVATE /W4 /permissive- /utf-8)
target_compile_definitions(pulse_7zip_engine PUBLIC UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(pulse_7zip_engine PUBLIC uuid bcrypt)

# native/pulse_archive (Rust; see native/README.md) when cargo is there:
# ZIP and tar / tar.gz both ways, the parallel file writer under 7-Zip's own
# extraction, and checksums, inside the worker. Without it 7-Zip (and the C++
# checksum loop) does everything; at run time PULSE_UNZIP_ENGINE=7z,
# PULSE_ZIP_ENGINE=7z, PULSE_7Z_SINK=0 and PULSE_HASH_ENGINE=cpp turn parts off.
option(PULSE_7ZIP_RUST "Archive work through native/pulse_archive (needs cargo)" ON)
if(PULSE_7ZIP_RUST)
    find_program(PULSE_CARGO cargo HINTS "$ENV{CARGO_HOME}/bin" "$ENV{USERPROFILE}/.cargo/bin")
endif()
if(PULSE_7ZIP_RUST AND PULSE_CARGO)
    set(_native_dir "${CMAKE_CURRENT_LIST_DIR}/../../native")
    set(_rust_target "${CMAKE_CURRENT_BINARY_DIR}/rust-target")
    set(_native_lib "${_rust_target}/release/pulse_native.lib")
    file(GLOB _rust_srcs CONFIGURE_DEPENDS "${_native_dir}/*/src/*.rs" "${_native_dir}/*/Cargo.toml")
    # This project links the dynamic CRT (/MD); native/.cargo/config.toml asks
    # for the static one that pulse.exe uses, and RUSTFLAGS overrides it.
    add_custom_command(OUTPUT "${_native_lib}"
        COMMAND "${CMAKE_COMMAND}" -E env "RUSTFLAGS=-Ctarget-feature=-crt-static"
                "${PULSE_CARGO}" build --release --locked -p pulse_native --target-dir "${_rust_target}"
        WORKING_DIRECTORY "${_native_dir}"
        DEPENDS ${_rust_srcs} "${_native_dir}/Cargo.toml" "${_native_dir}/Cargo.lock"
        COMMENT "cargo build native/ (dynamic CRT)"
        VERBATIM)
    add_custom_target(pulse_7zip_rust DEPENDS "${_native_lib}")
    add_dependencies(pulse_7zip_engine pulse_7zip_rust)
    target_include_directories(pulse_7zip_engine PRIVATE "${_native_dir}/pulse_archive/include")
    target_compile_definitions(pulse_7zip_engine PRIVATE PULSE_HAS_RUST_ARCHIVE=1)
    target_link_libraries(pulse_7zip_engine PUBLIC "${_native_lib}" kernel32 ntdll userenv ws2_32 dbghelp)
    message(STATUS "7-Zip extension: native/pulse_archive for zip, tar, writes and checksums (${PULSE_CARGO})")
else()
    message(STATUS "7-Zip extension: 7-Zip extracts every format (no cargo)")
endif()

# Authenticated Named Pipe transport shared by pulse_7zip.dll and pulse_7zip_worker.exe.
add_library(pulse_7zip_ipc STATIC worker_ipc.cpp)
target_compile_features(pulse_7zip_ipc PUBLIC cxx_std_20)
target_compile_options(pulse_7zip_ipc PRIVATE /W4 /permissive- /utf-8)
target_compile_definitions(pulse_7zip_ipc PUBLIC UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(pulse_7zip_ipc PUBLIC advapi32 bcrypt)

# Out-of-process worker hosting 7z.dll under a restricted Windows Job Object.
add_executable(pulse_7zip_worker worker_main.cpp worker.manifest)
target_compile_options(pulse_7zip_worker PRIVATE /W4 /permissive- /utf-8)
target_link_options(pulse_7zip_worker PRIVATE /INCREMENTAL:NO /OPT:REF)
target_link_libraries(pulse_7zip_worker PRIVATE pulse_7zip_engine pulse_7zip_ipc)

# Host-facing UI/command/preview/task extension DLL (zero 7z.dll linkage).
set(PLUGIN_SOURCES plugin.cpp text.cpp settings.cpp association.cpp jobs.cpp dialogs.cpp vfs_mount.cpp worker_client.cpp)
add_library(pulse_7zip SHARED ${PLUGIN_SOURCES} plugin.rc)
set_source_files_properties(${PLUGIN_SOURCES} PROPERTIES OBJECT_DEPENDS "${PULSE_PUBLIC_HEADERS}")
file(GLOB_RECURSE PULSE_7ZIP_ICONS CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/icons/*.ico")
set_source_files_properties(plugin.rc PROPERTIES OBJECT_DEPENDS "${PULSE_7ZIP_ICONS}")
target_include_directories(pulse_7zip PRIVATE "${PULSE_SDK_INCLUDE}")
target_compile_features(pulse_7zip PRIVATE cxx_std_20)
target_compile_options(pulse_7zip PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:/W4;/permissive-;/utf-8>")
target_compile_definitions(pulse_7zip PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_options(pulse_7zip PRIVATE /INCREMENTAL:NO /OPT:REF)
target_link_libraries(pulse_7zip PRIVATE pulse_7zip_ipc user32 shell32 ole32 shlwapi advapi32)
add_dependencies(pulse_7zip pulse_7zip_worker)

option(PULSE_7ZIP_TESTS "Build the engine and worker isolation tests" ON)
if(PULSE_7ZIP_TESTS)
    add_executable(pulse_7zip_engine_test engine_test.cpp worker.manifest)
    target_compile_options(pulse_7zip_engine_test PRIVATE /W4 /permissive- /utf-8)
    target_link_options(pulse_7zip_engine_test PRIVATE /INCREMENTAL:NO /OPT:REF)
    target_link_libraries(pulse_7zip_engine_test PRIVATE pulse_7zip_engine)

    add_executable(pulse_7zip_worker_isolation_test worker_isolation_test.cpp worker_client.cpp worker.manifest)
    target_compile_options(pulse_7zip_worker_isolation_test PRIVATE /W4 /permissive- /utf-8)
    target_link_options(pulse_7zip_worker_isolation_test PRIVATE /INCREMENTAL:NO /OPT:REF)
    target_link_libraries(pulse_7zip_worker_isolation_test PRIVATE pulse_7zip_ipc)
    add_dependencies(pulse_7zip_worker_isolation_test pulse_7zip pulse_7zip_worker)

    # 接管压缩包: registry writes and their undo, against a redirected HKEY_CURRENT_USER.
    add_executable(pulse_7zip_association_test association_test.cpp association.cpp text.cpp)
    target_compile_features(pulse_7zip_association_test PRIVATE cxx_std_20)
    target_compile_options(pulse_7zip_association_test PRIVATE /W4 /permissive- /utf-8)
    target_compile_definitions(pulse_7zip_association_test PRIVATE PULSE_ASSOCIATION_TEST UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(pulse_7zip_association_test PRIVATE shell32 ole32 shlwapi advapi32)
endif()

if(PULSE_7ZIP_TESTS)
    # pulse_7zip_unzip_bench <zip> <out_dir> <rounds>: 7-Zip against native/pulse_archive.
    add_executable(pulse_7zip_unzip_bench unzip_bench.cpp worker.manifest)
    target_compile_options(pulse_7zip_unzip_bench PRIVATE /W4 /permissive- /utf-8)
    target_link_libraries(pulse_7zip_unzip_bench PRIVATE pulse_7zip_engine)
    # The same through pulse_7zip_worker.exe (IPC, Job Object): what 解压 runs.
    add_executable(pulse_7zip_worker_unzip_bench unzip_bench.cpp worker_client.cpp worker.manifest)
    target_compile_options(pulse_7zip_worker_unzip_bench PRIVATE /W4 /permissive- /utf-8)
    target_link_libraries(pulse_7zip_worker_unzip_bench PRIVATE pulse_7zip_ipc)
    target_compile_definitions(pulse_7zip_worker_unzip_bench PRIVATE PULSE_7ZIP_BENCH_WORKER=1)
    add_dependencies(pulse_7zip_worker_unzip_bench pulse_7zip_worker)
    # pulse_7zip_zip_bench <out_dir> <rounds> <level> <source>...: 压缩为 zip, 7-Zip against native/pulse_archive.
    add_executable(pulse_7zip_zip_bench zip_bench.cpp worker.manifest)
    target_compile_options(pulse_7zip_zip_bench PRIVATE /W4 /permissive- /utf-8)
    target_link_libraries(pulse_7zip_zip_bench PRIVATE pulse_7zip_engine)
    add_executable(pulse_7zip_worker_zip_bench zip_bench.cpp worker_client.cpp worker.manifest)
    target_compile_options(pulse_7zip_worker_zip_bench PRIVATE /W4 /permissive- /utf-8)
    target_link_libraries(pulse_7zip_worker_zip_bench PRIVATE pulse_7zip_ipc)
    target_compile_definitions(pulse_7zip_worker_zip_bench PRIVATE PULSE_7ZIP_BENCH_WORKER=1)
    add_dependencies(pulse_7zip_worker_zip_bench pulse_7zip_worker)
    # pulse_7zip_hash_bench <rounds> <file>...: 校验和, in process and through the worker.
    add_executable(pulse_7zip_hash_bench hash_bench.cpp worker.manifest)
    target_compile_options(pulse_7zip_hash_bench PRIVATE /W4 /permissive- /utf-8)
    target_link_libraries(pulse_7zip_hash_bench PRIVATE pulse_7zip_engine)
    add_executable(pulse_7zip_worker_hash_bench hash_bench.cpp worker_client.cpp worker.manifest)
    target_compile_options(pulse_7zip_worker_hash_bench PRIVATE /W4 /permissive- /utf-8)
    target_link_libraries(pulse_7zip_worker_hash_bench PRIVATE pulse_7zip_ipc)
    target_compile_definitions(pulse_7zip_worker_hash_bench PRIVATE PULSE_7ZIP_BENCH_WORKER=1)
    add_dependencies(pulse_7zip_worker_hash_bench pulse_7zip_worker)
    add_executable(pulse_7zip_zip_parity_test zip_parity_test.cpp worker.manifest)
    target_compile_options(pulse_7zip_zip_parity_test PRIVATE /W4 /permissive- /utf-8)
    target_link_libraries(pulse_7zip_zip_parity_test PRIVATE pulse_7zip_engine)
    # pulse_7zip_unzip_parity_test <cases> <code_zip> <big_zip> <scratch>: 7-Zip and the reader end alike.
    add_executable(pulse_7zip_unzip_parity_test unzip_parity_test.cpp worker.manifest)
    target_compile_options(pulse_7zip_unzip_parity_test PRIVATE /W4 /permissive- /utf-8)
    target_link_libraries(pulse_7zip_unzip_parity_test PRIVATE pulse_7zip_engine)
    # pulse_7zip_tar_parity_test <cases> <code_tar> <code_tgz> <big_tgz> <code_dir> <big_file> <scratch>:
    # tar / tar.gz both ways and checksums, 7-Zip (and the C++ loop) against native/pulse_archive.
    add_executable(pulse_7zip_tar_parity_test tar_parity_test.cpp worker.manifest)
    target_compile_options(pulse_7zip_tar_parity_test PRIVATE /W4 /permissive- /utf-8)
    target_link_libraries(pulse_7zip_tar_parity_test PRIVATE pulse_7zip_engine)
    add_executable(pulse_7zip_root_path_test root_path_test.cpp)
    target_compile_features(pulse_7zip_root_path_test PRIVATE cxx_std_20)
    target_compile_options(pulse_7zip_root_path_test PRIVATE /W4 /permissive- /utf-8)
endif()

if(PULSE_7ZIP_TESTS)
    add_executable(pulse_7zip_root_engine_test root_engine_test.cpp worker.manifest)
    target_compile_options(pulse_7zip_root_engine_test PRIVATE /W4 /permissive- /utf-8)
    target_link_libraries(pulse_7zip_root_engine_test PRIVATE pulse_7zip_engine)
    add_executable(pulse_7zip_root_worker_test root_engine_test.cpp worker_client.cpp worker.manifest)
    target_compile_definitions(pulse_7zip_root_worker_test PRIVATE ROOT_WORKER_TEST)
    target_compile_options(pulse_7zip_root_worker_test PRIVATE /W4 /permissive- /utf-8)
    target_link_libraries(pulse_7zip_root_worker_test PRIVATE pulse_7zip_ipc)
    add_dependencies(pulse_7zip_root_worker_test pulse_7zip_worker)
    add_executable(pulse_7zip_vfs_test vfs_test.cpp vfs_mount.cpp worker_client.cpp worker.manifest)
    target_compile_features(pulse_7zip_vfs_test PRIVATE cxx_std_20)
    target_include_directories(pulse_7zip_vfs_test PRIVATE "${PULSE_SDK_INCLUDE}")
    target_compile_options(pulse_7zip_vfs_test PRIVATE /W4 /permissive- /utf-8)
    target_link_libraries(pulse_7zip_vfs_test PRIVATE pulse_7zip_ipc)
    add_dependencies(pulse_7zip_vfs_test pulse_7zip_worker)
    add_executable(pulse_7zip_stage_diagnostics_test EXCLUDE_FROM_ALL stage_diagnostics_test.cpp text.cpp)
    target_compile_features(pulse_7zip_stage_diagnostics_test PRIVATE cxx_std_20)
    target_include_directories(pulse_7zip_stage_diagnostics_test PRIVATE "${PULSE_SDK_INCLUDE}")
    target_compile_definitions(pulse_7zip_stage_diagnostics_test PRIVATE NOMINMAX)
    target_compile_options(pulse_7zip_stage_diagnostics_test PRIVATE /W4 /permissive- /utf-8 /Gy)
    target_link_options(pulse_7zip_stage_diagnostics_test PRIVATE /OPT:REF)
    target_link_libraries(pulse_7zip_stage_diagnostics_test PRIVATE user32 ole32)
endif()
