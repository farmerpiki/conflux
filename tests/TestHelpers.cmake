find_package(CURL QUIET)
include(Catch)

file(READ "${_CATCH_DISCOVER_TESTS_SCRIPT}" _conflux_catch_discovery)
set(_conflux_catch_broken_args [=[    "${extra_args}"
    "${reporter_arg}"
    "--order decl"]=])
string(FIND "${_conflux_catch_discovery}" "${_conflux_catch_broken_args}" _conflux_catch_broken_offset)
if(NOT _conflux_catch_broken_offset EQUAL -1)
    # hack: Catch2 3.16.1 discovery emits argument lists as single CLI tokens.
    string(REPLACE "${_conflux_catch_broken_args}" [=[    ${extra_args}
    ${reporter_arg}]=] _conflux_catch_discovery "${_conflux_catch_discovery}")
    string(REPLACE [=[set(reporter_arg "--reporter ${reporter}")]=]
        [=[set(reporter_arg --reporter "${reporter}")]=]
        _conflux_catch_discovery "${_conflux_catch_discovery}")
    set(_CATCH_DISCOVER_TESTS_SCRIPT "${CMAKE_CURRENT_BINARY_DIR}/ConfluxCatchAddTests.cmake")
    file(WRITE "${_CATCH_DISCOVER_TESTS_SCRIPT}.in" "${_conflux_catch_discovery}")
    configure_file("${_CATCH_DISCOVER_TESTS_SCRIPT}.in" "${_CATCH_DISCOVER_TESTS_SCRIPT}" COPYONLY)
    file(REMOVE "${_CATCH_DISCOVER_TESTS_SCRIPT}.in")
endif()

option(CONFLUX_BUILD_LIBCURL_EXTERNAL_TESTS
       "Build libcurl-based external HTTP tests"
       ${CURL_FOUND})

set(CONFLUX_CATCH_RNG_SEED "" CACHE STRING "Optional Catch2 RNG seed used by discovered CTest tests")

function(conflux_catch_extra_args out_var)
    set(extra_args --order lex)
    if(NOT CONFLUX_CATCH_RNG_SEED STREQUAL "")
        list(APPEND extra_args --rng-seed ${CONFLUX_CATCH_RNG_SEED})
    endif()
    set(${out_var} ${extra_args} PARENT_SCOPE)
endfunction()

function(conflux_discover_tests target)
    conflux_catch_extra_args(extra_args)
    set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS "${_CATCH_DISCOVER_TESTS_SCRIPT}")
    catch_discover_tests(${target}
        ${ARGN}
        EXTRA_ARGS ${extra_args}
        PROPERTIES RUN_SERIAL TRUE
        TIMEOUT 10
    )
endfunction()

function(conflux_discover_stress_tests target)
    conflux_catch_extra_args(extra_args)
    set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS "${_CATCH_DISCOVER_TESTS_SCRIPT}")
    catch_discover_tests(${target}
        ${ARGN}
        EXTRA_ARGS ${extra_args}
        PROPERTIES RUN_SERIAL TRUE LABELS stress TIMEOUT 120
    )
endfunction()

function(conflux_add_compile_fail_test)
    set(one_value_args TARGET SOURCE TEST)
    set(multi_value_args LINK LABELS EXPECT)
    cmake_parse_arguments(CF "" "${one_value_args}" "${multi_value_args}" ${ARGN})
    if(NOT CF_TARGET OR NOT CF_SOURCE OR NOT CF_TEST OR NOT CF_LINK OR NOT CF_EXPECT)
        message(FATAL_ERROR "conflux_add_compile_fail_test requires TARGET, SOURCE, TEST, LINK, and EXPECT")
    endif()

    add_library(${CF_TARGET} EXCLUDE_FROM_ALL OBJECT ${CF_SOURCE})
    target_link_libraries(${CF_TARGET} PRIVATE ${CF_LINK})
    add_test(NAME ${CF_TEST}
        COMMAND "${PROJECT_SOURCE_DIR}/scripts/check-compile-fail-target.sh"
                "${PROJECT_BINARY_DIR}"
                ${CF_TARGET}
                ${CF_EXPECT})
    set_tests_properties(${CF_TEST} PROPERTIES
        LABELS "${CF_LABELS}"
        RUN_SERIAL TRUE)
endfunction()

function(conflux_discover_db_integration_tests target)
    conflux_catch_extra_args(extra_args)
    set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS "${_CATCH_DISCOVER_TESTS_SCRIPT}")
    set(env_props "")
    if(NOT CONFLUX_PG_TEST_CONNINFO STREQUAL "")
        list(APPEND env_props ENVIRONMENT "PG_TEST_CONNINFO=${CONFLUX_PG_TEST_CONNINFO}")
    endif()
    catch_discover_tests(${target}
        EXTRA_ARGS ${extra_args}
        ADD_TAGS_AS_LABELS TRUE
        PROPERTIES RUN_SERIAL TRUE ${env_props}
    )
endfunction()
