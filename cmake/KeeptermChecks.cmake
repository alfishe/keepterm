# Post-build checks registered as CTest tests with the label "check".

set(kt_check_dir "${CMAKE_CURRENT_LIST_DIR}/checks")

if(APPLE)
    add_test(NAME check_macos_minos
        COMMAND ${CMAKE_COMMAND}
            -DBINARY=$<TARGET_FILE:keepterm>
            -DMINOS=${CMAKE_OSX_DEPLOYMENT_TARGET}
            -P ${kt_check_dir}/macos_minos.cmake)
    set_tests_properties(check_macos_minos PROPERTIES LABELS check)
elseif(UNIX)
    add_test(NAME check_linux_runtime
        COMMAND ${CMAKE_COMMAND}
            -DBINARY=$<TARGET_FILE:keepterm>
            -P ${kt_check_dir}/linux_runtime.cmake)
    set_tests_properties(check_linux_runtime PROPERTIES LABELS check)
endif()

# The icon files and the embedded pixels are what tools/gen_icon.py draws (assets/icon).
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_test(NAME check_icon_generated
        COMMAND ${Python3_EXECUTABLE} -B ${PROJECT_SOURCE_DIR}/tools/gen_icon.py --check)
    set_tests_properties(check_icon_generated PROPERTIES LABELS check TIMEOUT 300)

    # Every vendored tree is what third_party/MANIFEST.toml says (tree_sha256), and the check
    # catches a tree that differs (a fixture with a wrong hash).
    add_test(NAME check_third_party COMMAND ${Python3_EXECUTABLE} -B ${PROJECT_SOURCE_DIR}/tools/check_third_party.py)
    set_tests_properties(check_third_party PROPERTIES LABELS check)
    set(kt_tp_fixture "${CMAKE_BINARY_DIR}/kt_check_fixtures/third_party")
    file(WRITE "${kt_tp_fixture}/MANIFEST.toml" "[x]\npath = \"x\"\ntree_sha256 = \"0000\"\n")
    file(WRITE "${kt_tp_fixture}/x/a.h" "/* changed */\n")
    file(MAKE_DIRECTORY "${kt_tp_fixture}/unlisted")
    add_test(NAME check_third_party_catches_changes
        COMMAND ${Python3_EXECUTABLE} -B ${PROJECT_SOURCE_DIR}/tools/check_third_party.py --third-party ${kt_tp_fixture})
    set_tests_properties(check_third_party_catches_changes PROPERTIES LABELS check
        PASS_REGULAR_EXPRESSION "FAIL: x: tree_sha256 is [0-9a-f]+.*FAIL: third_party/unlisted has no MANIFEST")

    # Linux: no system header outside the C library's, the kernel's and the compiler's went into
    # the build (a vendored tree missing a header built against the system copy on every host
    # with the -dev package, and failed in the clean release container). The fixture holds what
    # it must catch (xkbcommon/, a top-level wayland-*.h) and what it must let through (glibc).
    if(UNIX AND NOT APPLE)
        add_test(NAME check_header_deps
            COMMAND ${Python3_EXECUTABLE} -B ${PROJECT_SOURCE_DIR}/tools/check_header_deps.py
                ${CMAKE_BINARY_DIR} ${CMAKE_MAKE_PROGRAM})
        set_tests_properties(check_header_deps PROPERTIES LABELS check TIMEOUT 300)
        set(kt_hd_fixture "${CMAKE_BINARY_DIR}/kt_check_fixtures/header_deps")
        file(WRITE "${kt_hd_fixture}/a.o.d"
            "a.o: /usr/include/stdio.h /usr/include/x86_64-linux-gnu/bits/types.h \\\n"
            " /usr/include/xkbcommon/xkbcommon-compat.h /usr/include/wayland-client-core.h\n")
        add_test(NAME check_header_deps_catches_system
            COMMAND ${Python3_EXECUTABLE} -B ${PROJECT_SOURCE_DIR}/tools/check_header_deps.py ${kt_hd_fixture})
        set_tests_properties(check_header_deps_catches_system PROPERTIES LABELS check
            PASS_REGULAR_EXPRESSION "a.o used /usr/include/wayland-client-core.h.*a.o used /usr/include/xkbcommon/xkbcommon-compat.h"
            FAIL_REGULAR_EXPRESSION "stdio.h|bits/types.h")
    endif()
endif()

# Windows: both exes carry the application icon and the version (src/app/keepterm.rc.in).
if(WIN32)
    add_executable(kt_win_resources_check ${PROJECT_SOURCE_DIR}/tests/support/win_resources_check.cpp)
    target_link_libraries(kt_win_resources_check PRIVATE version)
    kt_set_warnings(kt_win_resources_check)
    foreach(kt_exe keepterm keepterm-mcp)
        add_test(NAME check_win_resources_${kt_exe}
            COMMAND kt_win_resources_check $<TARGET_FILE:${kt_exe}> ${PROJECT_VERSION} 8)
        set_tests_properties(check_win_resources_${kt_exe} PROPERTIES LABELS check)
    endforeach()
    # The check itself fails on an exe without them (its own).
    add_test(NAME check_win_resources_catches_missing
        COMMAND kt_win_resources_check $<TARGET_FILE:kt_win_resources_check> ${PROJECT_VERSION} 8)
    set_tests_properties(check_win_resources_catches_missing PROPERTIES LABELS check WILL_FAIL TRUE)
endif()

# Release packaging (cmake/KeeptermPackaging.cmake): the package of this tree passes
# cmake/VerifyPackage.cmake, and the verifier catches a package without keepterm-mcp.
# Not in sanitizer trees (their binaries need the sanitizer runtimes).
if(NOT KT_SANITIZE)
    if(APPLE)
        set(kt_pkg_gen TGZ)
        set(kt_pkg_kind macos)
    elseif(WIN32)
        set(kt_pkg_gen ZIP)
        set(kt_pkg_kind windows)
    else()
        set(kt_pkg_gen TGZ)
        set(kt_pkg_kind linux)
    endif()
    foreach(kt_break "" ON)
        set(kt_name check_package)
        if(kt_break)
            set(kt_name check_package_catches_missing)
        endif()
        add_test(NAME ${kt_name}
            COMMAND ${CMAKE_COMMAND} -DBUILD=${CMAKE_BINARY_DIR} -DSOURCE=${PROJECT_SOURCE_DIR}
                -DVERSION=${PROJECT_VERSION} -DGEN=${kt_pkg_gen} -DKIND=${kt_pkg_kind}
                -DNAME=${KT_PACKAGE_NAME} -DCONFIG=$<CONFIG> -DBREAK=${kt_break}
                -P ${kt_check_dir}/package_check.cmake)
        set_tests_properties(${kt_name} PROPERTIES LABELS check TIMEOUT 600 RESOURCE_LOCK kt_package)
    endforeach()
endif()
