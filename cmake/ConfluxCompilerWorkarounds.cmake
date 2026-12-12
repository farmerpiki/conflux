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
