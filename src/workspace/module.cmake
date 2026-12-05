# The workspace model: projects, tabs, splits, windows, state file, session binding.
# kt_workspace is the UI-independent core (no OS calls); kt_workspace_os wires it to the real
# file system, the session hosts and the old per-window files.

# zlib (vendored, core only): the gzip of the state backups. Z_PREFIX renames its symbols
# (z_deflate, ...) so a system zlib loaded into the process cannot clash with them.
set(kt_zlib_dir "${PROJECT_SOURCE_DIR}/third_party/zlib")
add_library(kt_zlib STATIC
    ${kt_zlib_dir}/adler32.c ${kt_zlib_dir}/compress.c ${kt_zlib_dir}/crc32.c ${kt_zlib_dir}/deflate.c
    ${kt_zlib_dir}/inffast.c ${kt_zlib_dir}/inflate.c ${kt_zlib_dir}/inftrees.c ${kt_zlib_dir}/trees.c
    ${kt_zlib_dir}/uncompr.c ${kt_zlib_dir}/zutil.c)
target_include_directories(kt_zlib SYSTEM PUBLIC ${kt_zlib_dir})
target_compile_definitions(kt_zlib PUBLIC Z_PREFIX)
if(MSVC)
    target_compile_options(kt_zlib PRIVATE /w)
    target_compile_definitions(kt_zlib PRIVATE _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS)
else()
    target_compile_options(kt_zlib PRIVATE -w)
endif()
set_target_properties(kt_zlib PROPERTIES C_STANDARD 99 C_EXTENSIONS ON)

kt_module(kt_workspace
    workspace/ids.cpp
    workspace/json.cpp
    workspace/paths.cpp
    workspace/split_tree.cpp
    workspace/model.cpp
    workspace/workspace.cpp
    workspace/state.cpp
    workspace/fs.cpp
    workspace/persist.cpp
    workspace/binder.cpp
    workspace/usage.cpp
    workspace/presets.cpp
    workspace/preset_store.cpp
    workspace/yaml.cpp
    workspace/project_file.cpp
    workspace/gzip.cpp
    workspace/audit.cpp
    workspace/window_frame.cpp)
find_package(Threads REQUIRED)
target_link_libraries(kt_workspace PUBLIC kt_base kt_session_proto kt_agents PRIVATE kt_platform_core kt_zlib Threads::Threads)

kt_module(kt_workspace_os
    workspace/fs_os.cpp
    workspace/audit_file.cpp
    workspace/host_manager.cpp
    workspace/legacy.cpp
    workspace/runtime.cpp)
target_link_libraries(kt_workspace_os PUBLIC kt_workspace kt_config PRIVATE kt_session)
