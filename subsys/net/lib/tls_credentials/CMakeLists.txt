# SPDX-License-Identifier: Apache-2.0

zephyr_library_include_directories(.)

zephyr_library_sources(
  tls_credentials_digest_raw.c
  tls_credentials_info_raw.c
)
zephyr_library_sources_ifdef(CONFIG_TLS_CREDENTIALS_BACKEND_VOLATILE
  tls_credentials_volatile.c
)
zephyr_library_sources_ifdef(CONFIG_TLS_CREDENTIALS_BACKEND_PROTECTED_STORAGE
  tls_credentials_protected_storage.c
)
zephyr_library_sources_ifdef(CONFIG_TLS_CREDENTIALS_KEYGEN
  tls_credentials_keygen.c
)
zephyr_library_sources_ifdef(CONFIG_TLS_CREDENTIALS_KEYGEN_KEY_STORE_DEFAULT
  tls_credentials_keygen_store.c
)
zephyr_library_sources_ifdef(CONFIG_TLS_CREDENTIALS_SHELL
  tls_credentials_shell.c
)

if(CONFIG_MBEDTLS_BUILTIN)
  zephyr_library_link_libraries(tfpsacrypto)
  if(CONFIG_MBEDTLS_X509_CRT_PARSE_C OR CONFIG_TLS_CREDENTIALS_KEYGEN)
    zephyr_library_link_libraries(mbedx509)
  endif()
endif()

if(CONFIG_TLS_CREDENTIALS_BACKEND_PROTECTED_STORAGE AND CONFIG_BUILD_WITH_TFM)
  target_include_directories(${ZEPHYR_CURRENT_LIBRARY} PRIVATE
    $<TARGET_PROPERTY:tfm,TFM_BINARY_DIR>/api_ns/interface/include
  )
endif()
