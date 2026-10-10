# cmake/Dependencies.cmake
# Resolved in order: selected system packages first, then optional FetchContent
# for small test-only dependencies not yet packaged on this host. pkg-config is
# requested lazily so core/header/package configures do not require it.

include("${CMAKE_CURRENT_LIST_DIR}/ConfluxExternalDependencyRegistry.cmake")

function(conflux_require_pkg_config reason)
    if(NOT PkgConfig_FOUND)
        find_package(PkgConfig REQUIRED)
    endif()
endfunction()

function(conflux_find_pkg_config out required reason)
    if(PkgConfig_FOUND AND PKG_CONFIG_EXECUTABLE)
        set(${out} TRUE PARENT_SCOPE)
        return()
    endif()

    if(required)
        find_package(PkgConfig REQUIRED)
    else()
        find_package(PkgConfig QUIET)
    endif()

    if(PkgConfig_FOUND AND PKG_CONFIG_EXECUTABLE)
        set(${out} TRUE PARENT_SCOPE)
    else()
        set(${out} FALSE PARENT_SCOPE)
    endif()
endfunction()

function(conflux_pkg_provider prefix required)
    set(_packages ${ARGN})
    if(NOT _packages)
        message(FATAL_ERROR "conflux_pkg_provider(${prefix}): missing pkg-config package")
    endif()
    conflux_find_pkg_config(_conflux_has_pkg_config "${required}" "${prefix}")
    if(NOT _conflux_has_pkg_config)
        set(${prefix}_FOUND FALSE PARENT_SCOPE)
        if(required)
            message(FATAL_ERROR "conflux: required pkg-config executable missing for ${prefix}")
        endif()
        return()
    endif()
    execute_process(
        COMMAND "${PKG_CONFIG_EXECUTABLE}" --exists ${_packages}
        RESULT_VARIABLE _exists
        OUTPUT_QUIET
        ERROR_QUIET)
    if(NOT _exists EQUAL 0)
        set(${prefix}_FOUND FALSE PARENT_SCOPE)
        if(required)
            string(JOIN " " _pkg_list ${_packages})
            message(FATAL_ERROR "conflux: required pkg-config package(s) missing for ${prefix}: ${_pkg_list}")
        endif()
        return()
    endif()

    execute_process(
        COMMAND "${PKG_CONFIG_EXECUTABLE}" --modversion ${ARGV2}
        OUTPUT_VARIABLE _version
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
    execute_process(
        COMMAND "${PKG_CONFIG_EXECUTABLE}" --cflags ${_packages}
        OUTPUT_VARIABLE _cflags
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
    execute_process(
        COMMAND "${PKG_CONFIG_EXECUTABLE}" --cflags-only-I ${_packages}
        OUTPUT_VARIABLE _include_flags
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
    execute_process(
        COMMAND "${PKG_CONFIG_EXECUTABLE}" --libs ${_packages}
        OUTPUT_VARIABLE _libs
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)

    if(NOT TARGET PkgConfig::${prefix})
        add_library(PkgConfig::${prefix} INTERFACE IMPORTED)
        set(_include_dirs)
        if(NOT _include_flags STREQUAL "")
            separate_arguments(_include_flags_list UNIX_COMMAND "${_include_flags}")
            foreach(_flag IN LISTS _include_flags_list)
                if(_flag MATCHES "^-I(.+)$")
                    list(APPEND _include_dirs "${CMAKE_MATCH_1}")
                endif()
            endforeach()
            if(_include_dirs)
                set_target_properties(PkgConfig::${prefix} PROPERTIES
                    INTERFACE_INCLUDE_DIRECTORIES "${_include_dirs}")
            endif()
        endif()
        if(NOT _cflags STREQUAL "")
            separate_arguments(_cflags_list UNIX_COMMAND "${_cflags}")
            foreach(_dir IN LISTS _include_dirs)
                list(REMOVE_ITEM _cflags_list "-I${_dir}")
            endforeach()
            set_target_properties(PkgConfig::${prefix} PROPERTIES
                INTERFACE_COMPILE_OPTIONS "${_cflags_list}")
        endif()
        if(NOT _libs STREQUAL "")
            separate_arguments(_libs_list UNIX_COMMAND "${_libs}")
            set_target_properties(PkgConfig::${prefix} PROPERTIES
                INTERFACE_LINK_LIBRARIES "${_libs_list}")
        endif()
    endif()
    set(${prefix}_FOUND TRUE PARENT_SCOPE)
    set(${prefix}_VERSION "${_version}" PARENT_SCOPE)
endfunction()

function(conflux_pkg_provider_from_registry token required)
    if(NOT token IN_LIST CONFLUX_EXTERNAL_DEPENDENCY_TOKENS)
        message(FATAL_ERROR "conflux_pkg_provider_from_registry(${token}): unknown external dependency token")
    endif()
    if(NOT CONFLUX_EXTERNAL_DEPENDENCY_KIND_${token} STREQUAL "PKG_CONFIG")
        message(FATAL_ERROR
            "conflux_pkg_provider_from_registry(${token}): external dependency is not pkg-config based")
    endif()
    conflux_pkg_provider("${token}" "${required}" ${CONFLUX_EXTERNAL_DEPENDENCY_PACKAGES_${token}})
    # PARENT_SCOPE inside conflux_pkg_provider only reaches this function's scope.
    # Re-propagate so the caller (Dependencies.cmake file scope) sees the result.
    set(${token}_FOUND "${${token}_FOUND}" PARENT_SCOPE)
    set(${token}_VERSION "${${token}_VERSION}" PARENT_SCOPE)
endfunction()

if(CONFLUX_BUILD_TESTS)
    string(TOUPPER "${CONFLUX_TEST_CATCH2_PROVIDER}" CONFLUX_TEST_CATCH2_PROVIDER_UPPER)
    if(NOT CONFLUX_TEST_CATCH2_PROVIDER_UPPER MATCHES "^(FETCH|SYSTEM|AUTO)$")
        message(FATAL_ERROR
            "conflux: CONFLUX_TEST_CATCH2_PROVIDER must be FETCH, SYSTEM, or AUTO "
            "(got '${CONFLUX_TEST_CATCH2_PROVIDER}')")
    endif()

    if(CONFLUX_CATCH2_SOURCE_DIR)
        set(FETCHCONTENT_SOURCE_DIR_CATCH2 "${CONFLUX_CATCH2_SOURCE_DIR}" CACHE PATH
            "Local Catch2 source tree" FORCE)
    endif()

    set(_conflux_catch2_local_source FALSE)
    if(DEFINED FETCHCONTENT_SOURCE_DIR_CATCH2 AND NOT "${FETCHCONTENT_SOURCE_DIR_CATCH2}" STREQUAL "")
        set(_conflux_catch2_local_source TRUE)
    endif()

    function(conflux_fetch_catch2)
        if(NOT CONFLUX_FETCH_TEST_DEPS AND NOT _conflux_catch2_local_source)
            message(FATAL_ERROR
                "conflux: Catch2 provider FETCH needs either "
                "-DCONFLUX_FETCH_TEST_DEPS=ON to download Catch2, "
                "-DCONFLUX_CATCH2_SOURCE_DIR=<local Catch2 source dir>, or "
                "-DFETCHCONTENT_SOURCE_DIR_CATCH2=<local Catch2 source dir>. "
                "Alternatively use -DCONFLUX_TEST_CATCH2_PROVIDER=SYSTEM with a compatible Catch2 package.")
        endif()

        include(FetchContent)
        FetchContent_Declare(
            Catch2
            GIT_REPOSITORY https://github.com/catchorg/Catch2.git
            GIT_TAG        ${CONFLUX_CATCH2_GIT_TAG}
            GIT_SHALLOW    FALSE
            OVERRIDE_FIND_PACKAGE
        )
        FetchContent_MakeAvailable(Catch2)
        FetchContent_GetProperties(Catch2 SOURCE_DIR _conflux_catch2_source_dir)
        get_directory_property(_conflux_catch2_version DIRECTORY "${_conflux_catch2_source_dir}"
            DEFINITION Catch2_VERSION)
        if(_conflux_catch2_version VERSION_LESS 3)
            message(FATAL_ERROR "conflux: tests require Catch2 3+; got ${_conflux_catch2_version}")
        endif()
        set(CONFLUX_CATCH2_EXTRAS_DIR "${_conflux_catch2_source_dir}/extras" PARENT_SCOPE)
        message(STATUS "conflux: tests using source-built Catch2")
    endfunction()

    if(CONFLUX_TEST_CATCH2_PROVIDER_UPPER STREQUAL "SYSTEM")
        find_package(Catch2 REQUIRED)
        if(Catch2_VERSION VERSION_LESS 3)
            message(FATAL_ERROR "conflux: tests require Catch2 3+; got ${Catch2_VERSION}")
        endif()
        message(STATUS "conflux: tests using system Catch2")
    elseif(CONFLUX_TEST_CATCH2_PROVIDER_UPPER STREQUAL "AUTO")
        find_package(Catch2 QUIET)
        if(Catch2_FOUND)
            if(Catch2_VERSION VERSION_LESS 3)
                message(FATAL_ERROR "conflux: tests require Catch2 3+; got ${Catch2_VERSION}")
            endif()
            message(STATUS "conflux: tests using system Catch2")
        else()
            conflux_fetch_catch2()
        endif()
    else()
        conflux_fetch_catch2()
    endif()

    if(NOT CONFLUX_CATCH2_EXTRAS_DIR AND DEFINED Catch2_DIR)
        set(CONFLUX_CATCH2_EXTRAS_DIR "${Catch2_DIR}")
    endif()
    if(CONFLUX_CATCH2_EXTRAS_DIR AND EXISTS "${CONFLUX_CATCH2_EXTRAS_DIR}/Catch.cmake")
        list(APPEND CMAKE_MODULE_PATH "${CONFLUX_CATCH2_EXTRAS_DIR}")
    endif()

    set(CONFLUX_HAS_JSON_TESTSUITE FALSE)
    if(CONFLUX_ENABLE_JSON_TESTSUITE)
        if(JSONTESTSUITE_DIR AND EXISTS "${JSONTESTSUITE_DIR}/test_parsing")
            set(JSONTESTSUITE_DIR "${JSONTESTSUITE_DIR}/test_parsing" CACHE PATH
                "Path to nst/JSONTestSuite/test_parsing" FORCE)
        endif()

        if(JSONTESTSUITE_DIR AND EXISTS "${JSONTESTSUITE_DIR}")
            set(CONFLUX_HAS_JSON_TESTSUITE TRUE)
            message(STATUS "conflux: JSONTestSuite gate enabled (${JSONTESTSUITE_DIR})")
        elseif(CONFLUX_FETCH_TEST_DEPS)
            include(FetchContent)
            FetchContent_Declare(
                JSONTestSuite
                GIT_REPOSITORY https://github.com/nst/JSONTestSuite.git
                GIT_TAG        ${CONFLUX_JSON_TESTSUITE_GIT_TAG}
                GIT_SHALLOW    FALSE
            )
            FetchContent_MakeAvailable(JSONTestSuite)
            set(JSONTESTSUITE_DIR "${jsontestsuite_SOURCE_DIR}/test_parsing" CACHE PATH
                "Path to nst/JSONTestSuite/test_parsing" FORCE)
            set(CONFLUX_HAS_JSON_TESTSUITE TRUE)
            message(STATUS "conflux: JSONTestSuite gate enabled (${JSONTESTSUITE_DIR})")
        else()
            message(STATUS
                "conflux: JSONTestSuite gate skipped "
                "(CONFLUX_ENABLE_JSON_TESTSUITE=ON, but JSONTESTSUITE_DIR is unset "
                "and CONFLUX_FETCH_TEST_DEPS=OFF)")
        endif()
    else()
        message(STATUS "conflux: JSONTestSuite gate disabled")
    endif()
endif()
if(CONFLUX_NEEDS_RUNTIME)
    conflux_require_pkg_config("liburing")
    conflux_pkg_provider_from_registry(LIBURING TRUE)
else()
    message(STATUS "conflux: liburing not required by preset '${CONFLUX_FEATURE_SET}'")
endif()

string(TOUPPER "${CONFLUX_JSON_HASH_PROVIDER}" CONFLUX_JSON_HASH_PROVIDER_UPPER)
if(NOT CONFLUX_JSON_HASH_PROVIDER_UPPER MATCHES "^(AUTO|XXHASH|INTERNAL)$")
    message(FATAL_ERROR
        "conflux: CONFLUX_JSON_HASH_PROVIDER must be AUTO, XXHASH, or INTERNAL "
        "(got '${CONFLUX_JSON_HASH_PROVIDER}')")
endif()
if(CONFLUX_WANT_JSON AND NOT CONFLUX_JSON_HASH_PROVIDER_UPPER STREQUAL "INTERNAL")
    if(CONFLUX_JSON_HASH_PROVIDER_UPPER STREQUAL "XXHASH")
        conflux_pkg_provider_from_registry(XXHASH TRUE)
    else()
        conflux_pkg_provider_from_registry(XXHASH FALSE)
        if(XXHASH_FOUND)
            set(CONFLUX_JSON_HASH_PROVIDER_UPPER "XXHASH")
        else()
            set(CONFLUX_JSON_HASH_PROVIDER_UPPER "INTERNAL")
        endif()
        set(CONFLUX_JSON_HASH_PROVIDER_UPPER "${CONFLUX_JSON_HASH_PROVIDER_UPPER}" CACHE INTERNAL
            "Resolved JSON hash provider" FORCE)
    endif()
elseif(CONFLUX_WANT_JSON)
    set(CONFLUX_JSON_HASH_PROVIDER_UPPER "INTERNAL" CACHE INTERNAL
        "Resolved JSON hash provider" FORCE)
endif()
if(CONFLUX_WANT_JSON)
    set(CONFLUX_RESOLVED_JSON_HASH_PROVIDER "${CONFLUX_JSON_HASH_PROVIDER_UPPER}" CACHE STRING
        "Resolved JSON object-name hash provider" FORCE)
    message(STATUS "conflux: JSON hash provider ${CONFLUX_JSON_HASH_PROVIDER_UPPER}")
else()
    set(CONFLUX_RESOLVED_JSON_HASH_PROVIDER "INTERNAL" CACHE STRING
        "Resolved JSON object-name hash provider" FORCE)
endif()

string(TOUPPER "${CONFLUX_GZIP_PROVIDER}" CONFLUX_GZIP_PROVIDER_UPPER)
string(TOUPPER "${CONFLUX_BROTLI_PROVIDER}" CONFLUX_BROTLI_PROVIDER_UPPER)
string(TOUPPER "${CONFLUX_ZSTD_PROVIDER}" CONFLUX_ZSTD_PROVIDER_UPPER)
if(CONFLUX_WANT_HTTP_COMPRESSION AND NOT CONFLUX_GZIP_PROVIDER_UPPER STREQUAL "OFF")
    conflux_pkg_provider_from_registry(LIBDEFLATE FALSE)
    conflux_pkg_provider_from_registry(ZLIB_NG FALSE)
    conflux_pkg_provider_from_registry(LIBISAL FALSE)
endif()
if(CONFLUX_WANT_HTTP_COMPRESSION AND NOT CONFLUX_BROTLI_PROVIDER_UPPER STREQUAL "OFF")
    conflux_pkg_provider_from_registry(BROTLI FALSE)
endif()
if(CONFLUX_WANT_HTTP_COMPRESSION AND NOT CONFLUX_ZSTD_PROVIDER_UPPER STREQUAL "OFF")
    conflux_pkg_provider_from_registry(ZSTD FALSE)
endif()
string(TOUPPER "${CONFLUX_HTTP2_PROVIDER}" CONFLUX_HTTP2_PROVIDER_UPPER)
if((CONFLUX_WANT_HTTP_SERVER OR CONFLUX_WANT_HTTP_CLIENT)
        AND NOT CONFLUX_HTTP2_PROVIDER_UPPER STREQUAL "OFF")
    conflux_pkg_provider_from_registry(NGHTTP2 FALSE)
endif()
string(TOUPPER "${CONFLUX_HTTP3_PROVIDER}" CONFLUX_HTTP3_PROVIDER_UPPER)
if(CONFLUX_WANT_HTTP_SERVER
        AND CONFLUX_ENABLE_EXPERIMENTAL
        AND NOT CONFLUX_HTTP3_PROVIDER_UPPER STREQUAL "OFF")
    conflux_pkg_provider_from_registry(NGTCP2 FALSE)
    conflux_pkg_provider_from_registry(NGTCP2_CRYPTO_OSSL FALSE)
    conflux_pkg_provider_from_registry(NGHTTP3 FALSE)
endif()
string(TOUPPER "${CONFLUX_PASSWORD_HASH_ARGON2_PROVIDER}" CONFLUX_ARGON2_PROVIDER_UPPER)
if(CONFLUX_WANT_HTTP_AUTH
        AND (CONFLUX_ARGON2_PROVIDER_UPPER STREQUAL "AUTO"
            OR CONFLUX_ARGON2_PROVIDER_UPPER STREQUAL "SYSTEM"))
    conflux_pkg_provider_from_registry(ARGON2 FALSE)
endif()
string(TOUPPER "${CONFLUX_POSTGRES_PROVIDER}" CONFLUX_POSTGRES_PROVIDER_UPPER)
if(CONFLUX_WANT_DB_POSTGRES AND NOT CONFLUX_POSTGRES_PROVIDER_UPPER STREQUAL "OFF")
    conflux_pkg_provider_from_registry(LIBPQ FALSE)
    if(LIBPQ_FOUND)
        include(CheckIncludeFileCXX)
        set(_conflux_saved_required_includes "${CMAKE_REQUIRED_INCLUDES}")
        get_target_property(_conflux_libpq_include_dirs PkgConfig::LIBPQ INTERFACE_INCLUDE_DIRECTORIES)
        if(_conflux_libpq_include_dirs)
            set(CMAKE_REQUIRED_INCLUDES "${_conflux_libpq_include_dirs}")
        endif()
        check_include_file_cxx("libpq-fe.h" CONFLUX_LIBPQ_HAS_HEADER)
        set(CMAKE_REQUIRED_INCLUDES "${_conflux_saved_required_includes}")
        if(NOT CONFLUX_LIBPQ_HAS_HEADER)
            set(LIBPQ_FOUND FALSE)
            message(STATUS "conflux: libpq pkg-config entry found, but libpq-fe.h is not usable")
        endif()
    endif()
endif()
