if(CONFLUX_HAS_TLS STREQUAL "true")
conflux_add_module_library(conflux_openssl_raii
    PUBLIC_MODULES
        ${CONFLUX_SRC_ROOT}/openssl_raii.cxx
)
target_link_libraries(conflux_openssl_raii
    PRIVATE conflux_options
    PUBLIC  OpenSSL::SSL
    PUBLIC  OpenSSL::Crypto
)
endif()
