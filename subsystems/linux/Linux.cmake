# SSLX, the Linux subsystem (docs/userland/LINUX.md). The kernel half is
# compiled with the kernel (CMakeLists.txt); this file builds the Linux
# fixtures and puts them, with the outputs Linux gave for them, into the
# guest tree under /system/linux/fixtures. Test images only.
#
# The fixtures are built exactly as subsystems/linux/profile/profile.sh
# builds them on the reference host, so each holds the same code and data that
# produced the expected output; linux-fixture-hash-test says when they drift
# (the toolchain version written in .comment does not count).

set(SSLX_ROOT "${CMAKE_SOURCE_DIR}/subsystems/linux")
set(SSLX_OUT "${CMAKE_BINARY_DIR}/linux/fixtures")
set(SSLX_EXPECTED "${SSLX_ROOT}/profile/expected")
file(MAKE_DIRECTORY "${SSLX_OUT}")

# Every fixture depends on this file, so an updated clang or lld rebuilds them.
# It is rewritten at configure time only when a version changes; the tools'
# own timestamps would not do, as a package keeps the date it was built.
execute_process(COMMAND "${CMAKE_C_COMPILER}" --version
    OUTPUT_VARIABLE SSLX_CLANG_VERSION COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_C_COMPILER}" -print-prog-name=ld.lld
    OUTPUT_VARIABLE SSLX_LLD OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${SSLX_LLD}" --version
    OUTPUT_VARIABLE SSLX_LLD_VERSION COMMAND_ERROR_IS_FATAL ANY)
set(SSLX_TOOLCHAIN "${CMAKE_BINARY_DIR}/linux/toolchain.txt")
file(CONFIGURE OUTPUT "${SSLX_TOOLCHAIN}" CONTENT "@SSLX_CLANG_VERSION@@SSLX_LLD_VERSION@" @ONLY)

set(SSLX_TARGET --target=x86_64-pc-linux-gnu)
set(SSLX_FREESTANDING ${SSLX_TARGET} -nostdlib -static -ffreestanding -fno-builtin -fno-stack-protector -O1
    -fuse-ld=lld -s -Wl,--build-id=none)

add_custom_command(OUTPUT "${SSLX_OUT}/hello"
    COMMAND "${CMAKE_C_COMPILER}" ${SSLX_TARGET} -nostdlib -static -fuse-ld=lld -Wl,--build-id=none
            -o "${SSLX_OUT}/hello" "${SSLX_ROOT}/fixtures/hello/hello.S"
    DEPENDS "${SSLX_TOOLCHAIN}" "${SSLX_ROOT}/fixtures/hello/hello.S"
    COMMENT "Building the Linux fixture hello"
    VERBATIM)
add_custom_command(OUTPUT "${SSLX_OUT}/startup"
    COMMAND "${CMAKE_C_COMPILER}" ${SSLX_FREESTANDING} -o "${SSLX_OUT}/startup"
            "${SSLX_ROOT}/fixtures/startup/entry.S" "${SSLX_ROOT}/fixtures/startup/startup.c"
    DEPENDS "${SSLX_TOOLCHAIN}" "${SSLX_ROOT}/fixtures/startup/entry.S" "${SSLX_ROOT}/fixtures/startup/startup.c"
    COMMENT "Building the Linux fixture startup"
    VERBATIM)
add_custom_command(OUTPUT "${SSLX_OUT}/errors"
    COMMAND "${CMAKE_C_COMPILER}" ${SSLX_FREESTANDING} -o "${SSLX_OUT}/errors"
            "${SSLX_ROOT}/fixtures/errors/errors.c"
    DEPENDS "${SSLX_TOOLCHAIN}" "${SSLX_ROOT}/fixtures/errors/errors.c"
    COMMENT "Building the Linux fixture errors"
    VERBATIM)
add_custom_command(OUTPUT "${SSLX_OUT}/regions"
    COMMAND "${CMAKE_C_COMPILER}" ${SSLX_FREESTANDING} -o "${SSLX_OUT}/regions"
            "${SSLX_ROOT}/fixtures/regions/regions.c"
    DEPENDS "${SSLX_TOOLCHAIN}" "${SSLX_ROOT}/fixtures/regions/regions.c"
    COMMENT "Building the Linux fixture regions"
    VERBATIM)
add_custom_command(OUTPUT "${SSLX_OUT}/pty"
    COMMAND "${CMAKE_C_COMPILER}" ${SSLX_FREESTANDING} -o "${SSLX_OUT}/pty"
            "${SSLX_ROOT}/fixtures/pty/pty.c"
    DEPENDS "${SSLX_TOOLCHAIN}" "${SSLX_ROOT}/fixtures/pty/pty.c"
    COMMENT "Building the Linux fixture pty"
    VERBATIM)
add_custom_command(OUTPUT "${SSLX_OUT}/alarm"
    COMMAND "${CMAKE_C_COMPILER}" ${SSLX_FREESTANDING} -o "${SSLX_OUT}/alarm"
            "${SSLX_ROOT}/fixtures/alarm/alarm.c"
    DEPENDS "${SSLX_TOOLCHAIN}" "${SSLX_ROOT}/fixtures/alarm/alarm.c"
    COMMENT "Building the Linux fixture alarm"
    VERBATIM)
add_custom_command(OUTPUT "${SSLX_OUT}/inet"
    COMMAND "${CMAKE_C_COMPILER}" ${SSLX_FREESTANDING} -o "${SSLX_OUT}/inet"
            "${SSLX_ROOT}/fixtures/inet/inet.c"
    DEPENDS "${SSLX_TOOLCHAIN}" "${SSLX_ROOT}/fixtures/inet/inet.c"
    COMMENT "Building the Linux fixture inet"
    VERBATIM)
add_custom_command(OUTPUT "${SSLX_OUT}/signals"
    COMMAND "${CMAKE_C_COMPILER}" ${SSLX_FREESTANDING} -o "${SSLX_OUT}/signals"
            "${SSLX_ROOT}/fixtures/signals/signals.c"
    DEPENDS "${SSLX_TOOLCHAIN}" "${SSLX_ROOT}/fixtures/signals/signals.c"
    COMMENT "Building the Linux fixture signals"
    VERBATIM)
add_custom_command(OUTPUT "${SSLX_OUT}/vfork"
    COMMAND "${CMAKE_C_COMPILER}" ${SSLX_FREESTANDING} -o "${SSLX_OUT}/vfork"
            "${SSLX_ROOT}/fixtures/vfork/vfork.c"
    DEPENDS "${SSLX_TOOLCHAIN}" "${SSLX_ROOT}/fixtures/vfork/vfork.c"
    COMMENT "Building the Linux fixture vfork"
    VERBATIM)
add_custom_command(OUTPUT "${SSLX_OUT}/script"
    COMMAND "${CMAKE_C_COMPILER}" ${SSLX_FREESTANDING} -o "${SSLX_OUT}/script"
            "${SSLX_ROOT}/fixtures/script/script.c"
    DEPENDS "${SSLX_TOOLCHAIN}" "${SSLX_ROOT}/fixtures/script/script.c"
    COMMENT "Building the Linux fixture script"
    VERBATIM)
add_custom_command(OUTPUT "${SSLX_OUT}/limits"
    COMMAND "${CMAKE_C_COMPILER}" ${SSLX_FREESTANDING} -o "${SSLX_OUT}/limits"
            "${SSLX_ROOT}/fixtures/limits/limits.c"
    DEPENDS "${SSLX_TOOLCHAIN}" "${SSLX_ROOT}/fixtures/limits/limits.c"
    COMMENT "Building the Linux fixture limits"
    VERBATIM)
add_custom_command(OUTPUT "${SSLX_OUT}/process"
    COMMAND "${CMAKE_C_COMPILER}" ${SSLX_FREESTANDING} -o "${SSLX_OUT}/process"
            "${SSLX_ROOT}/fixtures/process/entry.S" "${SSLX_ROOT}/fixtures/process/process.c"
    DEPENDS "${SSLX_TOOLCHAIN}" "${SSLX_ROOT}/fixtures/process/entry.S" "${SSLX_ROOT}/fixtures/process/process.c"
    COMMENT "Building the Linux process/exec fixture"
    VERBATIM)
# Damaged copies of hello the kernel must refuse.
set(SSLX_DAMAGED "${SSLX_OUT}/bad-header" "${SSLX_OUT}/truncated" "${SSLX_OUT}/other-machine")
add_custom_command(OUTPUT ${SSLX_DAMAGED}
    COMMAND "${Python3_EXECUTABLE}" "${SSLX_ROOT}/profile/damage.py" "${SSLX_OUT}/hello" "${SSLX_OUT}"
    DEPENDS "${SSLX_OUT}/hello" "${SSLX_ROOT}/profile/damage.py"
    COMMENT "Making the Linux images SSLX must refuse"
    VERBATIM)

# The static musl fixtures of L2 link against the pinned musl-dev of the L0
# profile's Alpine root, which `profile.sh setup` fetches by hash; nothing of
# it is committed. Without that root they are not built and linuxtest skips
# them. The command is profile.sh's musl_static, so the bytes are the same.
set(SAVANXP_LINUX_MUSL_ROOT "${CMAKE_SOURCE_DIR}/build/linux-profile/root" CACHE PATH
    "Alpine root made by subsystems/linux/profile/profile.sh setup, for the static musl fixtures")
set(SSLX_MUSL_FIXTURES "")
set(SSLX_DYNAMIC_DAMAGED "")
if(EXISTS "${SAVANXP_LINUX_MUSL_ROOT}/usr/lib/libc.a" AND EXISTS "${SAVANXP_LINUX_MUSL_ROOT}/usr/lib/crt1.o")
    execute_process(COMMAND "${CMAKE_C_COMPILER}" -print-resource-dir
        OUTPUT_VARIABLE SSLX_CLANG_RESOURCES OUTPUT_STRIP_TRAILING_WHITESPACE)
    set(SSLX_MUSL "${SAVANXP_LINUX_MUSL_ROOT}")
    foreach(fixture IN ITEMS args tls heap clock files tools transport)
        add_custom_command(OUTPUT "${SSLX_OUT}/${fixture}"
            COMMAND "${CMAKE_C_COMPILER}" --target=x86_64-linux-musl -nostdinc
                    -isystem "${SSLX_MUSL}/usr/include" -isystem "${SSLX_CLANG_RESOURCES}/include"
                    -static -nostdlib -fuse-ld=lld -O2 -Wall -s -Wl,--build-id=none
                    -o "${SSLX_OUT}/${fixture}" "${SSLX_MUSL}/usr/lib/crt1.o" "${SSLX_MUSL}/usr/lib/crti.o"
                    "${SSLX_ROOT}/fixtures/static/${fixture}.c"
                    "${SSLX_MUSL}/usr/lib/libc.a" "${SSLX_MUSL}/usr/lib/crtn.o"
            DEPENDS "${SSLX_TOOLCHAIN}" "${SSLX_ROOT}/fixtures/static/${fixture}.c" "${SSLX_MUSL}/usr/lib/libc.a"
            COMMENT "Building the Linux fixture ${fixture} (static musl)"
            VERBATIM)
        list(APPEND SSLX_MUSL_FIXTURES "${fixture}")
    endforeach()
    set(SSLX_DYNAMIC_FLAGS --target=x86_64-linux-musl -nostdinc
        -isystem "${SSLX_MUSL}/usr/include" -isystem "${SSLX_CLANG_RESOURCES}/include"
        -nostdlib -fuse-ld=lld -O2 -Wall -s -Wl,--build-id=none)
    add_custom_command(OUTPUT "${SSLX_OUT}/libl4tls.so"
        COMMAND "${CMAKE_C_COMPILER}" ${SSLX_DYNAMIC_FLAGS} -fPIC -shared -Wl,-soname,libl4tls.so
                -o "${SSLX_OUT}/libl4tls.so" "${SSLX_ROOT}/fixtures/dynamic/tlslib.c"
                "${SSLX_MUSL}/usr/lib/libc.so"
        DEPENDS "${SSLX_TOOLCHAIN}" "${SSLX_ROOT}/fixtures/dynamic/tlslib.c" "${SSLX_MUSL}/usr/lib/libc.so" VERBATIM)
    add_custom_command(OUTPUT "${SSLX_OUT}/dynamic"
        COMMAND "${CMAKE_C_COMPILER}" ${SSLX_DYNAMIC_FLAGS} -fPIE -pie
                -Wl,--dynamic-linker=/lib/ld-musl-x86_64.so.1 -Wl,-z,now -Wl,-rpath,/fixtures
                -o "${SSLX_OUT}/dynamic" "${SSLX_MUSL}/usr/lib/crt1.o" "${SSLX_MUSL}/usr/lib/crti.o"
                "${SSLX_ROOT}/fixtures/dynamic/dynamic.c" "${SSLX_OUT}/libl4tls.so"
                "${SSLX_MUSL}/usr/lib/libc.so" "${SSLX_MUSL}/usr/lib/crtn.o"
        DEPENDS "${SSLX_TOOLCHAIN}" "${SSLX_ROOT}/fixtures/dynamic/dynamic.c" "${SSLX_OUT}/libl4tls.so" VERBATIM)
    set(SSLX_DYNAMIC_DAMAGED "${SSLX_OUT}/interp-duplicate" "${SSLX_OUT}/interp-nested" "${SSLX_OUT}/interp-unterminated")
    add_custom_command(OUTPUT ${SSLX_DYNAMIC_DAMAGED}
        COMMAND "${Python3_EXECUTABLE}" "${SSLX_ROOT}/profile/damage.py" "${SSLX_OUT}/dynamic" "${SSLX_OUT}" --dynamic
        DEPENDS "${SSLX_OUT}/dynamic" "${SSLX_ROOT}/profile/damage.py" VERBATIM)
    list(APPEND SSLX_MUSL_FIXTURES dynamic libl4tls.so)
    if(EXISTS "${SSLX_MUSL}/usr/lib/libX11.so")
        add_custom_command(OUTPUT "${SSLX_OUT}/xclient"
            COMMAND "${CMAKE_C_COMPILER}" ${SSLX_DYNAMIC_FLAGS}
                -Wl,--dynamic-linker=/lib/ld-musl-x86_64.so.1 -Wl,-z,now
                -o "${SSLX_OUT}/xclient" "${SSLX_MUSL}/usr/lib/crt1.o" "${SSLX_MUSL}/usr/lib/crti.o"
                "${SSLX_ROOT}/fixtures/xclient/xclient.c" "-L${SSLX_MUSL}/usr/lib" -lX11 -lc "${SSLX_MUSL}/usr/lib/crtn.o"
            DEPENDS "${SSLX_TOOLCHAIN}" "${SSLX_ROOT}/fixtures/xclient/xclient.c" "${SSLX_MUSL}/usr/lib/libX11.so" VERBATIM)
        list(APPEND SSLX_MUSL_FIXTURES xclient)
    endif()
else()
    message(STATUS "Linux musl fixtures: no Alpine root at ${SAVANXP_LINUX_MUSL_ROOT} "
        "(subsystems/linux/profile/profile.sh setup); linuxtest skips them")
endif()
list(TRANSFORM SSLX_MUSL_FIXTURES PREPEND "${SSLX_OUT}/" OUTPUT_VARIABLE SSLX_MUSL_FILES)

add_custom_target(savanxp_linux_fixtures
    DEPENDS "${SSLX_OUT}/hello" "${SSLX_OUT}/startup" "${SSLX_OUT}/errors" "${SSLX_OUT}/regions" "${SSLX_OUT}/pty" "${SSLX_OUT}/alarm" "${SSLX_OUT}/process" "${SSLX_OUT}/inet" "${SSLX_OUT}/signals" "${SSLX_OUT}/vfork" "${SSLX_OUT}/script" "${SSLX_OUT}/limits" "${SSLX_ROOT}/fixtures/script/script-argument" "${SSLX_ROOT}/fixtures/script/script-plain" "${SSLX_ROOT}/fixtures/script/script-nested" "${SSLX_ROOT}/fixtures/script/script-missing" "${SSLX_ROOT}/fixtures/script/script-empty" "${SSLX_ROOT}/fixtures/script/script-loop" ${SSLX_DAMAGED}
            ${SSLX_MUSL_FILES} ${SSLX_DYNAMIC_DAMAGED})

add_test(NAME linux-fixture-hash-test
    COMMAND "${Python3_EXECUTABLE}" "${SSLX_ROOT}/profile/check_hashes.py"
            "${SSLX_EXPECTED}/fixtures.sha256" "${SSLX_OUT}" hello startup errors regions vfork script limits ${SSLX_MUSL_FIXTURES})

set(SAVANXP_LINUX_COPY_COMMANDS "")
if(SAVANXP_INCLUDE_TEST_APPS)
    set(SSLX_GUEST_FIXTURES "${SAVANXP_DISKFS_ROOT}/system/linux/fixtures")
    set(SAVANXP_LINUX_COPY_COMMANDS
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${SSLX_GUEST_FIXTURES}/expected"
        # Where the files fixture writes, as /work in the guest.
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${SAVANXP_DISKFS_ROOT}/system/linux/work"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${SSLX_OUT}/hello" "${SSLX_OUT}/startup" "${SSLX_OUT}/errors" "${SSLX_OUT}/regions" "${SSLX_OUT}/pty" "${SSLX_OUT}/alarm" "${SSLX_OUT}/process" "${SSLX_OUT}/inet" "${SSLX_OUT}/signals" "${SSLX_OUT}/vfork" "${SSLX_OUT}/script" "${SSLX_OUT}/limits" "${SSLX_ROOT}/fixtures/script/script-argument" "${SSLX_ROOT}/fixtures/script/script-plain" "${SSLX_ROOT}/fixtures/script/script-nested" "${SSLX_ROOT}/fixtures/script/script-missing" "${SSLX_ROOT}/fixtures/script/script-empty" "${SSLX_ROOT}/fixtures/script/script-loop" ${SSLX_DAMAGED}
                ${SSLX_MUSL_FILES} ${SSLX_DYNAMIC_DAMAGED}
                "${SSLX_GUEST_FIXTURES}/"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${SSLX_EXPECTED}/hello.stdout" "${SSLX_EXPECTED}/hello.status"
                "${SSLX_EXPECTED}/startup.stdout" "${SSLX_EXPECTED}/startup.status"
                "${SSLX_EXPECTED}/errors.stdout" "${SSLX_EXPECTED}/errors.status"
                "${SSLX_EXPECTED}/regions.stdout" "${SSLX_EXPECTED}/regions.status"
                "${SSLX_EXPECTED}/pty.stdout" "${SSLX_EXPECTED}/pty.status"
                "${SSLX_EXPECTED}/alarm.stdout" "${SSLX_EXPECTED}/alarm.status"
                "${SSLX_EXPECTED}/process.stdout" "${SSLX_EXPECTED}/process.status"
                "${SSLX_EXPECTED}/inet.stdout" "${SSLX_EXPECTED}/inet.status"
                "${SSLX_EXPECTED}/signals.stdout" "${SSLX_EXPECTED}/signals.status"
                "${SSLX_EXPECTED}/vfork.stdout" "${SSLX_EXPECTED}/vfork.status"
                "${SSLX_EXPECTED}/script.stdout" "${SSLX_EXPECTED}/script.status"
                "${SSLX_EXPECTED}/limits.stdout" "${SSLX_EXPECTED}/limits.status"
                "${SSLX_EXPECTED}/args.stdout" "${SSLX_EXPECTED}/args.status"
                "${SSLX_EXPECTED}/tls.stdout" "${SSLX_EXPECTED}/tls.status"
                "${SSLX_EXPECTED}/heap.stdout" "${SSLX_EXPECTED}/heap.status"
                "${SSLX_EXPECTED}/clock.stdout" "${SSLX_EXPECTED}/clock.status"
                "${SSLX_EXPECTED}/tools-denied.stdout" "${SSLX_EXPECTED}/tools-denied.status"
                "${SSLX_EXPECTED}/tools.stdout" "${SSLX_EXPECTED}/tools.status"
                "${SSLX_EXPECTED}/files-write.stdout" "${SSLX_EXPECTED}/files-write.status"
                "${SSLX_EXPECTED}/files-check.stdout" "${SSLX_EXPECTED}/files-check.status"
                "${SSLX_EXPECTED}/files-remove.stdout" "${SSLX_EXPECTED}/files-remove.status"
                "${SSLX_EXPECTED}/files-links.stdout" "${SSLX_EXPECTED}/files-links.status"
                "${SSLX_EXPECTED}/files-exclusive.stdout" "${SSLX_EXPECTED}/files-exclusive.status"
                "${SSLX_EXPECTED}/files-append.stdout" "${SSLX_EXPECTED}/files-append.status"
                "${SSLX_EXPECTED}/files-positioned.stdout" "${SSLX_EXPECTED}/files-positioned.status"
                "${SSLX_GUEST_FIXTURES}/expected/")
endif()

# L3 uses the pinned distribution binary, unchanged.
if(EXISTS "${SAVANXP_LINUX_MUSL_ROOT}/bin/busybox.static")
    file(SHA256 "${SAVANXP_LINUX_MUSL_ROOT}/bin/busybox.static" SSLX_BUSYBOX_HASH)
    if(NOT SSLX_BUSYBOX_HASH STREQUAL "a41ebdd99ec25249e176c3ec27a89b5d1630fede267e747cee213107c50792d6")
        message(FATAL_ERROR "Linux BusyBox does not match the pinned L0 profile")
    endif()
    if(SAVANXP_INCLUDE_TEST_APPS)
        list(APPEND SAVANXP_LINUX_COPY_COMMANDS
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${SAVANXP_DISKFS_ROOT}/system/linux/bin"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${SAVANXP_LINUX_MUSL_ROOT}/bin/busybox.static" "${SAVANXP_DISKFS_ROOT}/system/linux/bin/"
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/linux_applets.py"
                --root "${SAVANXP_DISKFS_ROOT}/system/linux" --target bin/busybox.static)
        foreach(case IN ITEMS echo cat ls pwd-root wc mkdir cat-missing null)
            list(APPEND SAVANXP_LINUX_COPY_COMMANDS
                COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${SSLX_EXPECTED}/bb-${case}.stdout" "${SSLX_EXPECTED}/bb-${case}.stderr" "${SSLX_EXPECTED}/bb-${case}.status"
                "${SSLX_GUEST_FIXTURES}/expected/")
        endforeach()
    endif()
endif()

# L4: stage the distribution's original executable and resolved library names.
if(EXISTS "${SAVANXP_LINUX_MUSL_ROOT}/usr/bin/jq" AND SAVANXP_INCLUDE_TEST_APPS)
    foreach(item IN ITEMS
        "usr/bin/jq|usr/bin/jq|08eee682e6f041c89a61b7b95bdfcdac182d4ced3c342f57884e603ace4430ed"
        "usr/lib/libjq.so.1.0.4|usr/lib/libjq.so.1|59d38cbad1e15be199449f7ebc1b1d74194d9bd50fe1ea3320257264577ee4ce"
        "usr/lib/libonig.so.5.5.0|usr/lib/libonig.so.5|5c2f25ea34db8ab4408ad220f8760fb037346c20f683bd16787963ac7308524f")
        string(REPLACE "|" ";" fields "${item}")
        list(GET fields 0 source)
        list(GET fields 1 destination)
        list(GET fields 2 expected_hash)
        file(SHA256 "${SAVANXP_LINUX_MUSL_ROOT}/${source}" actual_hash)
        if(NOT actual_hash STREQUAL expected_hash)
            message(FATAL_ERROR "Linux L4 profile hash mismatch: ${source}")
        endif()
        get_filename_component(directory "${destination}" DIRECTORY)
        list(APPEND SAVANXP_LINUX_COPY_COMMANDS
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${SAVANXP_DISKFS_ROOT}/system/linux/${directory}"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${SAVANXP_LINUX_MUSL_ROOT}/${source}"
                    "${SAVANXP_DISKFS_ROOT}/system/linux/${destination}")
    endforeach()
    file(SHA256 "${SAVANXP_LINUX_MUSL_ROOT}/lib/ld-musl-x86_64.so.1" SSLX_INTERPRETER_HASH)
    if(NOT SSLX_INTERPRETER_HASH STREQUAL "095b047c631447e4fa50401fa7ffce01f678587040d65ba18c574981dc630de5")
        message(FATAL_ERROR "Linux L4 profile hash mismatch: musl interpreter")
    endif()
    list(APPEND SAVANXP_LINUX_COPY_COMMANDS
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${SAVANXP_DISKFS_ROOT}/system/linux/lib"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${SAVANXP_LINUX_MUSL_ROOT}/lib/ld-musl-x86_64.so.1"
                "${SAVANXP_DISKFS_ROOT}/system/linux/lib/ld-musl-x86_64.so.1")
    foreach(case IN ITEMS jq jq-missing-lib jq-missing-interp dynamic)
        list(APPEND SAVANXP_LINUX_COPY_COMMANDS COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${SSLX_EXPECTED}/${case}.stdout" "${SSLX_EXPECTED}/${case}.stderr" "${SSLX_EXPECTED}/${case}.status"
            "${SSLX_GUEST_FIXTURES}/expected/")
    endforeach()
endif()

# The same portable engine is tested through bytes and through a real Xlib
# connection on the host. It uses the platform painter in both environments.
add_library(savanxp_x11_host_engine STATIC
    "${SSLX_ROOT}/x11/x11.c" "${CMAKE_SOURCE_DIR}/system/gfx/gfx2d.c" "${CMAKE_SOURCE_DIR}/system/gfx/pixels.c")
target_include_directories(savanxp_x11_host_engine PUBLIC "${CMAKE_SOURCE_DIR}/include")
add_executable(savanxp-linux-x11-test "${CMAKE_SOURCE_DIR}/tests/host/linux_x11_test.c")
target_link_libraries(savanxp-linux-x11-test PRIVATE savanxp_x11_host_engine)
add_test(NAME linux-x11-protocol-test COMMAND savanxp-linux-x11-test)
add_dependencies(savanxp_tests savanxp-linux-x11-test)
add_executable(savanxp-linux-x11-server "${CMAKE_SOURCE_DIR}/tests/host/linux_x11_server.c")
target_link_libraries(savanxp-linux-x11-server PRIVATE savanxp_x11_host_engine)
add_dependencies(savanxp_tests savanxp-linux-x11-server)

if(SSLX_MUSL AND EXISTS "${SSLX_MUSL}/usr/lib/libX11.so" AND SAVANXP_INCLUDE_TEST_APPS)
    foreach(item IN ITEMS
        "libX11.so.6.4.0|libX11.so.6|5a7c2df00148b914e9d66b7455680bd2a1b29a0eaef68b115a0133ce441d2a76"
        "libxcb.so.1.1.0|libxcb.so.1|fd7bc55e8680c183fe038b22d5cc7407c323e3b1e1bd6ee488b57137124b0292"
        "libXau.so.6.0.0|libXau.so.6|0fd15be141dc06c149f2f2b92408dc91f4429d1f872a3fb9a655490e8c994578"
        "libXdmcp.so.6.0.0|libXdmcp.so.6|cb4e243ca95695d59f1de5abc8cb0092d5ac1066811302c0f874a9341778b7eb"
        "libbsd.so.0.12.2|libbsd.so.0|a5b321623fe7274c695805b7f46bb2ed8ac4e970413a4930f09701a17c44ed21"
        "libmd.so.0.2.0|libmd.so.0|4fd22b05b1297facf99c57988915345ff0ba033fbb2c6f07e4e3bb41fdedfeea")
        string(REPLACE "|" ";" fields "${item}")
        list(GET fields 0 source)
        list(GET fields 1 destination)
        list(GET fields 2 expected_hash)
        file(SHA256 "${SSLX_MUSL}/usr/lib/${source}" actual_hash)
        if(NOT actual_hash STREQUAL expected_hash)
            message(FATAL_ERROR "Linux L5 profile hash mismatch: ${source}")
        endif()
        list(APPEND SAVANXP_LINUX_COPY_COMMANDS
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${SAVANXP_DISKFS_ROOT}/system/linux/usr/lib"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${SSLX_MUSL}/usr/lib/${source}"
                "${SAVANXP_DISKFS_ROOT}/system/linux/usr/lib/${destination}")
    endforeach()
endif()
add_test(NAME linux-x11-xlib-test
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/host/linux_xclient_test.py"
        --server "$<TARGET_FILE:savanxp-linux-x11-server>" --root "${SAVANXP_LINUX_MUSL_ROOT}" --fixture "${SSLX_OUT}/xclient")
set_tests_properties(linux-x11-xlib-test PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
add_test(NAME linux-transport-reference-test
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/host/linux_transport_test.py" "${SSLX_OUT}/transport")
set_tests_properties(linux-transport-reference-test PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)

add_test(NAME linux-x11-xeyes-test
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/host/linux_xeyes_test.py"
        --server "$<TARGET_FILE:savanxp-linux-x11-server>" --root "${SAVANXP_LINUX_MUSL_ROOT}"
        --fixture "${SAVANXP_LINUX_MUSL_ROOT}/usr/bin/xeyes")
set_tests_properties(linux-x11-xeyes-test PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 40)

# Exact guest comparisons include the compositor's cursor and shadow over the
# Linux golden; no content rectangle is masked, including either pupil.
add_executable(savanxp-linux-cursor-reference
    "${CMAKE_SOURCE_DIR}/tests/host/linux_cursor_reference.c"
    "${CMAKE_SOURCE_DIR}/system/compositord/cursor_cur.c"
    "${CMAKE_SOURCE_DIR}/system/compositord/shadow.c")
target_link_libraries(savanxp-linux-cursor-reference PRIVATE savanxp_x11_host_engine)
add_dependencies(savanxp_linux_fixtures savanxp-linux-cursor-reference)
target_sources(savanxp-linux-cursor-reference PRIVATE "${CMAKE_SOURCE_DIR}/subsystems/posix/sdk/v1/runtime/sximg.c")
target_compile_options(savanxp-linux-cursor-reference PRIVATE -idirafter "${CMAKE_SOURCE_DIR}/subsystems/posix/sdk/v1/include")
