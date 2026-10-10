function(conflux_apply_module_compiler_workarounds)
    if(CONFLUX_INTERFACE_MODE STREQUAL "MODULE_INTERFACE"
            AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang"
            AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 22
            AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 23
            AND NOT CMAKE_CXX_FLAGS MATCHES "(^| )-fno-modules-reduced-bmi( |$)")
        # hack: Clang 22 reduced BMIs duplicate aligned operator new lookups
        # when global-fragment headers and import std mix (LLVM #184957).
        set(CMAKE_CXX_FLAGS
            "${CMAKE_CXX_FLAGS} --start-no-unused-arguments -fno-modules-reduced-bmi --end-no-unused-arguments"
            PARENT_SCOPE)
    endif()
endfunction()

function(conflux_apply_template_compiler_workarounds source)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU"
            AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 16)
        # GCC 15 currently ICEs in the ealias pass on this C++ module
        # implementation unit at release optimization levels. Function-level
        # optimize attributes are ignored for modules, so keep the workaround
        # scoped to this source file.
        set_source_files_properties("${source}" PROPERTIES COMPILE_OPTIONS "-O0")
    endif()
endfunction()

function(conflux_apply_http_server_compiler_workarounds source)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU"
            AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 16)
        # GCC 15 release builds have needed this fallback for the HTTP send
        # partition. Keep it scoped to this source file instead of disabling
        # optimization or LTO for the wider target.
        set_source_files_properties("${source}" PROPERTIES COMPILE_OPTIONS "-O0")
    endif()
endfunction()
