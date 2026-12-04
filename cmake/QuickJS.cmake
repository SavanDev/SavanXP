# Build only the upstream QuickJS-ng core, without the OS module or CLI.
set(quickjs_dir "${CMAKE_SOURCE_DIR}/vendor/quickjs-ng")
foreach(target IN ITEMS quickjs_sun quickjs_host)
    add_library(${target} STATIC
        "${quickjs_dir}/quickjs.c" "${quickjs_dir}/dtoa.c"
        "${quickjs_dir}/libregexp.c" "${quickjs_dir}/libunicode.c")
    target_include_directories(${target} SYSTEM PUBLIC "${quickjs_dir}")
    target_compile_options(${target} PRIVATE -O2 -w -fwrapv)
    target_compile_definitions(${target} PRIVATE __STDC_NO_ATOMICS__=1)
endforeach()
target_compile_definitions(quickjs_host PRIVATE _GNU_SOURCE)
target_link_libraries(quickjs_host PUBLIC m)
target_compile_options(quickjs_sun PRIVATE ${SAVANXP_USER_COMPILE_OPTIONS_PIC} -gline-tables-only)
target_compile_definitions(quickjs_sun PRIVATE NO_TM_GMTOFF=1)
target_include_directories(quickjs_sun PRIVATE "${CMAKE_SOURCE_DIR}/subsystems/posix/sdk/v1/include")
