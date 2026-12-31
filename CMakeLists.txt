cmake_minimum_required(VERSION 3.21)

# Set extension name - this must match the extension entry point function name
set(TARGET_NAME mssql)
set(EXTENSION_NAME ${TARGET_NAME}_extension)
set(LOADABLE_EXTENSION_NAME ${TARGET_NAME}_loadable_extension)

# Extension version - update this when creating a new release tag
set(MSSQL_EXTENSION_VERSION "0.4.0-rc1")

# Project configuration
project(${TARGET_NAME})

# Note: Do NOT set CMAKE_CXX_STANDARD here - DuckDB's build system handles this.
# Using CACHE FORCE would override DuckDB's settings and cause ODR issues.

# duckdb-ext-common (a submodule): its contracts directory alone on the include path, not the repository's root
# (review of #692); a clone without the submodule fails here, by name, not at a missing header.
if(NOT EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/duckdb-ext-common/contracts/secret_compute.hpp)
  message(FATAL_ERROR "duckdb-ext-common is not checked out: git submodule update --init duckdb-ext-common")
endif()
include_directories(src/include src/include/tds/tls src/include/catalog src/include/table_scan src/include/dml src/include/dml/insert src/include/dml/update src/include/dml/delete src/include/copy src/include/azure duckdb-ext-common/contracts)

# Get DuckDB commit hash for version tracking
execute_process(
    COMMAND git rev-parse --short HEAD
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/duckdb
    OUTPUT_VARIABLE DUCKDB_COMMIT_HASH
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
)

if(NOT DUCKDB_COMMIT_HASH)
    set(DUCKDB_COMMIT_HASH "unknown")
endif()

message(STATUS "Building MSSQL extension against DuckDB commit: ${DUCKDB_COMMIT_HASH}")

# =============================================================================
# OpenSSL for TLS support
# =============================================================================
set(OPENSSL_USE_STATIC_LIBS ON)
find_package(OpenSSL REQUIRED)

message(STATUS "TLS using OpenSSL version: ${OPENSSL_VERSION}")
message(STATUS "  OpenSSL include: ${OPENSSL_INCLUDE_DIR}")

# =============================================================================
# simdutf for SIMD-accelerated UTF-8 / UTF-16LE transcoding
# Used by the LOGIN7 non-ASCII fix (spec 043); bulk consumer migration in 044.
# Statically linked via the project's existing vcpkg static triplets.
# =============================================================================
find_package(simdutf CONFIG REQUIRED)
message(STATUS "simdutf: located via vcpkg (target simdutf::simdutf)")

# zstd for the ZSTD blocks of compressed SQL Server backups (spec 085 task 6). Static, from vcpkg:
# DuckDB's bundled duckdb_zstd is not exported by the host on every platform.
find_package(zstd CONFIG REQUIRED)
if(TARGET zstd::libzstd_static)
    set(MSSQL_ZSTD_TARGET zstd::libzstd_static)
else()
    set(MSSQL_ZSTD_TARGET zstd::libzstd)
endif()
message(STATUS "zstd: located via vcpkg (target ${MSSQL_ZSTD_TARGET})")
# libdeflate for the QAT_DEFLATE blocks (gzip members; spec 101 part 3), static from vcpkg for the same reason.
find_package(libdeflate CONFIG REQUIRED)
if(TARGET libdeflate::libdeflate_static)
    set(MSSQL_LIBDEFLATE_TARGET libdeflate::libdeflate_static)
else()
    # A shared one would make the loadable extension need libdeflate at run time, where it is not.
    message(FATAL_ERROR "libdeflate: no static library (libdeflate::libdeflate_static); use a static vcpkg triplet")
endif()
message(STATUS "libdeflate: located via vcpkg (target ${MSSQL_LIBDEFLATE_TARGET})")
# DuckDB's own third_party/zstd/include/zstd.h (namespace duckdb_zstd) is on the include path
# first, so the vcpkg header is named by its absolute path, for the one source that uses it.
get_target_property(MSSQL_ZSTD_INCLUDES ${MSSQL_ZSTD_TARGET} INTERFACE_INCLUDE_DIRECTORIES)
set(MSSQL_ZSTD_INCLUDE "")
foreach(dir IN LISTS MSSQL_ZSTD_INCLUDES)
    if(NOT MSSQL_ZSTD_INCLUDE AND EXISTS "${dir}/zstd.h")
        set(MSSQL_ZSTD_INCLUDE "${dir}")
    endif()
endforeach()
if(NOT MSSQL_ZSTD_INCLUDE)
    message(FATAL_ERROR "zstd: no zstd.h in the include directories of ${MSSQL_ZSTD_TARGET}: ${MSSQL_ZSTD_INCLUDES}")
endif()
set_source_files_properties(src/backup/backup_zstd.cpp PROPERTIES
    COMPILE_DEFINITIONS "MSSQL_ZSTD_HEADER=\"${MSSQL_ZSTD_INCLUDE}/zstd.h\"")

# =============================================================================
# Integrated Authentication (Kerberos / SSPI) — Spec 042
#
# POSIX: dynamic link to system libgssapi_krb5 (Linux) / GSS.framework (macOS)
# Windows: link secur32.dll (Windows SDK)
# Auto-detected — if libraries are missing on POSIX the build still succeeds
# without integrated-auth support, and Trusted_Connection=yes / authenticator=krb5
# produce a "compiled without Kerberos support" error per FR-012.
# =============================================================================
option(ENABLE_KRB5 "Enable Kerberos / SSPI integrated authentication" ON)

set(MSSQL_KRB5_AVAILABLE FALSE)
set(MSSQL_SSPI_AVAILABLE FALSE)

if(ENABLE_KRB5)
    if(WIN32)
        # SSPI ships with the OS. secur32.lib is in the Windows SDK.
        set(MSSQL_SSPI_AVAILABLE TRUE)
        message(STATUS "Integrated Auth: Windows SSPI enabled (secur32)")
    elseif(APPLE)
        find_library(MSSQL_GSS_FRAMEWORK GSS)
        if(MSSQL_GSS_FRAMEWORK)
            set(MSSQL_KRB5_AVAILABLE TRUE)
            message(STATUS "Integrated Auth: macOS Kerberos enabled (${MSSQL_GSS_FRAMEWORK})")
        else()
            message(WARNING "Integrated Auth: GSS.framework not found on macOS; Kerberos disabled")
        endif()
    else()
        # Linux + other POSIX: prefer pkg-config, fall back gracefully if missing.
        # Need both krb5-gssapi (for gss_* symbols) AND krb5 (for krb5_*
        # symbols used by raw-credentials mode -- krb5_init_context,
        # krb5_get_init_creds_password, krb5_get_error_message, etc.).
        # libkrb5 does NOT come in transitively via krb5-gssapi.pc on at
        # least Ubuntu 24.04 -- linking only -lgssapi_krb5 produces
        # "undefined reference to symbol 'krb5_free_error_message@@krb5_3_MIT'".
        find_package(PkgConfig QUIET)
        if(PkgConfig_FOUND)
            pkg_check_modules(MSSQL_GSSAPI krb5-gssapi)
            pkg_check_modules(MSSQL_KRB5_BASE krb5)
            if(MSSQL_GSSAPI_FOUND AND MSSQL_KRB5_BASE_FOUND)
                set(MSSQL_KRB5_AVAILABLE TRUE)
                message(STATUS "Integrated Auth: Linux Kerberos enabled (GSSAPI ${MSSQL_GSSAPI_VERSION}, krb5 ${MSSQL_KRB5_BASE_VERSION})")
            elseif(NOT MSSQL_GSSAPI_FOUND)
                message(WARNING "Integrated Auth: pkg-config could not locate krb5-gssapi; install Kerberos development headers (libkrb5-dev on Debian/Ubuntu, krb5-devel on RHEL/Fedora) to enable")
            else()
                message(WARNING "Integrated Auth: krb5-gssapi found but base krb5 missing; install Kerberos development headers (libkrb5-dev on Debian/Ubuntu, krb5-devel on RHEL/Fedora) to enable")
            endif()
        else()
            message(WARNING "Integrated Auth: pkg-config not found; Linux Kerberos discovery skipped")
        endif()
    endif()
else()
    message(STATUS "Integrated Auth: disabled (ENABLE_KRB5=OFF)")
endif()

# =============================================================================
# Extension Sources
# =============================================================================
set(EXTENSION_SOURCES
    src/mssql_extension.cpp
    src/mssql_secret.cpp
    src/mssql_connection_error.cpp
    src/mssql_host_allocator.cpp
    src/mssql_counted_bytes.cpp
    src/catalog/mssql_metadata_pool.cpp
    src/mssql_reserved_bytes.cpp
    src/mssql_connection_info.cpp
    src/mssql_connection_string.cpp
    src/mssql_storage.cpp
    src/mssql_pooled_memory.cpp
    src/mssql_spilling_rows.cpp
    src/mssql_functions.cpp
    src/mssql_function_docs.cpp
    # Encoding utilities (in tds namespace)
    src/tds/encoding/utf16.cpp
    src/tds/encoding/decimal_encoding.cpp
    src/tds/encoding/datetime_encoding.cpp
    src/tds/encoding/guid_encoding.cpp
    src/tds/encoding/type_converter.cpp
    src/tds/encoding/bcp_row_encoder.cpp
    # Codec layer (spec 045) — per-type-family modules. Phase 2 lands the
    # foundational dispatch helpers + per-family stubs; family bodies are
    # populated in Phase 3 (US1 Integer MVP) onwards.
    src/codec/type_family.cpp
    src/codec/sql_server_type_text.cpp
    src/codec/staging/column_staging.cpp
    src/codec/staging/column_ops.cpp
    src/codec/write_column_ops.cpp
    src/codec/staging/row_stager.cpp
    src/codec/literal_format.cpp
    src/codec/boolean_codec.cpp
    src/codec/integer_codec.cpp
    src/codec/float_codec.cpp
    src/codec/decimal_codec.cpp
    src/codec/money_codec.cpp
    src/codec/string_codec.cpp
    src/codec/target_string_type.cpp
    src/catalog/mssql_table_options.cpp
    src/codec/binary_codec.cpp
    src/codec/datetime_codec.cpp
    src/codec/uuid_codec.cpp
    src/codec/variant/variant_envelope.cpp
    src/codec/variant/variant_codec.cpp
    src/codec/json/json_binary.cpp
    src/codec/json/json_codec.cpp
    src/codec/xml/binxml.cpp
    src/codec/xml/xml_compressed.cpp
    src/codec/xml/xml_codec.cpp
    src/codec/clr/ssclrt_wkb.cpp
    src/codec/clr/ssclrt_write.cpp
    src/codec/clr/spatial_validate.cpp
    src/codec/clr/spatial_codec.cpp
    src/codec/clr/hierarchyid.cpp
    src/codec/clr/hierarchyid_codec.cpp
    src/codec/sql_vector/vector_bytes.cpp
    src/codec/sql_vector/vector_codec.cpp
    src/codec/variant/variant_write.cpp
    # Backup reader (spec 085): the parsers over byte spans, DuckDB-free (D15).
    src/backup/backup_allocation.cpp
    src/backup/backup_boot.cpp
    src/backup/backup_bytes.cpp
    src/backup/backup_catalog_model.cpp
    src/backup/backup_changes_function.cpp
    src/backup/backup_changed_tables_function.cpp
    src/backup/backup_cd_record.cpp
    src/backup/backup_cd_writer.cpp
    src/backup/backup_checkpoint.cpp
    src/backup/backup_filestream.cpp
    src/backup/backup_collation.cpp
    src/backup/backup_container.cpp
    src/backup/backup_crypto.cpp
    src/backup/backup_function_common.cpp
    src/backup/backup_type_forms.cpp
    src/backup/backup_history.cpp
    src/backup/backup_iam.cpp
    src/backup/backup_in_memory.cpp
    src/backup/backup_in_memory_rows.cpp
    src/backup/backup_in_memory_step.cpp
    src/backup/backup_in_memory_table.cpp
    src/backup/backup_in_memory_value.cpp
    src/backup/backup_indexes.cpp
    src/backup/backup_graph.cpp
    src/backup/backup_lob.cpp
    src/backup/backup_lob_map.cpp
    src/backup/backup_info_function.cpp
    src/backup/backup_key_secret.cpp
    src/backup/backup_mtf.cpp
    src/backup/backup_files.cpp
    src/backup/backup_fuzzy.cpp
    src/backup/backup_hash.cpp
    src/backup/backup_log_tail.cpp
    src/backup/backup_log_map.cpp
    src/backup/backup_log_truncates.cpp
    src/backup/backup_versions.cpp
    src/backup/backup_aborted.cpp
    src/backup/backup_open_pass.cpp
    src/backup/backup_opened.cpp
    src/backup/backup_page_spill.cpp
    src/backup/backup_page.cpp
    src/backup/backup_page_index.cpp
    src/backup/backup_pass_search.cpp
    src/backup/backup_ranges.cpp
    src/backup/backup_record.cpp
    src/backup/backup_recovery.cpp
    src/backup/backup_record_stager.cpp
    src/backup/backup_reservation.cpp
    src/backup/backup_scan_function.cpp
    src/backup/backup_change_collector.cpp
    src/backup/backup_change_columnstore.cpp
    src/backup/backup_change_in_memory.cpp
    src/backup/backup_table_changes_function.cpp
    src/backup/backup_schema_changes.cpp
    src/backup/backup_set.cpp
    src/backup/backup_snapshots_function.cpp
    src/backup/backup_apply_cleanup.cpp
    src/backup/backup_apply_evolve.cpp
    src/backup/backup_apply_function.cpp
    src/backup/backup_apply_history.cpp
    src/backup/backup_apply_layout.cpp
    src/backup/backup_apply_partitions.cpp
    src/backup/backup_apply_registry.cpp
    src/backup/backup_apply_session.cpp
    src/backup/backup_apply_steps.cpp
    src/backup/backup_apply_tables.cpp
    src/backup/backup_apply_target.cpp
    src/backup/backup_apply_variant.cpp
    src/backup/backup_sql_variant.cpp
    src/backup/backup_system_tables.cpp
    src/backup/backup_tables_function.cpp
    src/backup/backup_transactions_function.cpp
    src/backup/backup_xpress.cpp
    src/backup/columnstore/cs_catalog.cpp
    src/backup/columnstore/cs_container.cpp
    src/backup/columnstore/cs_dictionary.cpp
    src/backup/columnstore/cs_segment.cpp
    src/backup/columnstore/cs_values.cpp
    src/backup/columnstore/cs_vld.cpp
    src/backup/columnstore/cs_vectors.cpp
    src/backup/columnstore/cs_rowgroup.cpp
    src/backup/backup_zstd.cpp
    src/backup/backup_deflate.cpp
    src/catalog/backup/mssql_backup_catalog.cpp
    src/backup/backup_source.cpp
    # SQL Server code pages (spec 091): the server-generated tables and the decode kernels.
    src/codec/code_page/code_page.cpp
    src/codec/code_page/code_page_avx2.cpp
    src/codec/code_page/code_page_avx512.cpp
    src/codec/code_page/code_page_codec.cpp
    src/codec/code_page/code_page_tables.cpp
    # TDS protocol layer (pure C++, no DuckDB dependencies)
    src/tds/tds_types.cpp
    src/tds/tds_packet.cpp
    src/tds/tds_socket.cpp
    src/tds/tds_protocol.cpp
    src/tds/tds_rpc.cpp
    src/tds/tds_connection.cpp
    src/tds/tds_connection_pool.cpp
    src/tds/tds_column_metadata.cpp
    # TDS authentication strategies (Spec 031, Spec 032, Spec 042)
    src/tds/auth/sql_auth_strategy.cpp
    src/tds/auth/manual_token_strategy.cpp
    src/tds/auth/auth_strategy_factory.cpp
    src/tds/auth/krb5_test_function.cpp
    src/tds/auth/winsspi_test_function.cpp
    src/tds/tds_token_parser.cpp
    src/tds/tds_row_reader.cpp
    # TLS layer (OpenSSL)
    src/tds/tls/tds_tls_impl.cpp
    src/tds/tls/tds_tls_context.cpp
    src/tds/tls/tls_ca_bundle.cpp
    src/tds/tls/tls_platform_trust.cpp
    # Query execution layer (DuckDB integration)
    src/query/mssql_query_executor.cpp
    src/query/mssql_result_stream.cpp
    src/query/mssql_describe_cache.cpp
    src/query/mssql_simple_query.cpp
    src/query/mssql_sql_params.cpp
    # Connection management layer (DuckDB integration)
    src/connection/mssql_settings.cpp
    src/connection/mssql_diagnostic.cpp
    src/connection/mssql_login_retry.cpp
    src/connection/mssql_connection_provider.cpp
    src/connection/instance_resolver.cpp
    # Catalog integration layer (DuckDB catalog API)
    src/catalog/mssql_catalog_filter.cpp
    src/catalog/mssql_column_info.cpp
    src/catalog/mssql_code_page.cpp
    src/catalog/mssql_metadata_cache.cpp
    src/catalog/mssql_primary_key.cpp
    src/catalog/mssql_catalog.cpp
    src/catalog/mssql_catalog_cache.cpp
    src/catalog/mssql_catalog_plan.cpp
    src/catalog/mssql_catalog_pushdown.cpp
    src/catalog/mssql_bind_anchors.cpp
    src/catalog/mssql_entry_name_filter.cpp
    src/catalog/mssql_schema_entry.cpp
    src/catalog/mssql_table_entry.cpp
    src/catalog/mssql_table_set.cpp
    src/catalog/mssql_table_function.cpp
    src/catalog/mssql_preload_catalog.cpp
    src/catalog/mssql_refresh_function.cpp
    src/catalog/mssql_transaction.cpp
    src/catalog/mssql_transaction_metadata.cpp
    src/catalog/mssql_ddl_translator.cpp
    src/catalog/mssql_statistics.cpp
    # Table scan layer (refactored table scan and filter encoding)
    src/table_scan/table_scan_bind.cpp
    src/table_scan/table_scan_state.cpp
    src/table_scan/table_scan_execute.cpp
    src/table_scan/filter_encoder.cpp
    src/table_scan/join_filter_encoder.cpp
    src/table_scan/mssql_spatial_join_hint.cpp
    src/table_scan/function_mapping.cpp
    src/table_scan/table_scan.cpp
    src/table_scan/table_scan_pushdown.cpp
    src/table_scan/table_scan_serialize.cpp
    src/table_scan/mssql_optimizer.cpp
    src/pushdown/mssql_expression_vocabulary.cpp
    src/pushdown/mssql_vector_distance.cpp
    src/pushdown/mssql_year_range.cpp
    src/pushdown/mssql_session_zone.cpp
    src/pushdown/mssql_decimal_arithmetic.cpp
    src/pushdown/mssql_node_writer.cpp
    src/pushdown/mssql_node_writer_aggregates.cpp
    src/pushdown/mssql_node_writer_from.cpp
    src/pushdown/mssql_node_writer_dml.cpp
    src/pushdown/mssql_merge_shape.cpp
    src/pushdown/mssql_node_writer_order.cpp
    src/pushdown/mssql_node_writer_select.cpp
    src/pushdown/mssql_node_writer_setops.cpp
    src/pushdown/mssql_node_writer_subqueries.cpp
    src/pushdown/mssql_node_writer_values.cpp
    src/pushdown/mssql_node_writer_vectors.cpp
    src/pushdown/mssql_node_writer_dates.cpp
    src/pushdown/mssql_node_writer_spatial.cpp
    src/pushdown/mssql_node_writer_windows.cpp
    src/pushdown/mssql_order_term.cpp
    src/pushdown/mssql_pushdown_resolution.cpp
    src/pushdown/mssql_query_tree.cpp
    src/pushdown/mssql_sql_writer.cpp
    # DML shared layer (UPDATE/DELETE common)
    src/dml/mssql_dml_config.cpp
    src/dml/mssql_rowid_extractor.cpp
    # DML INSERT layer
    src/dml/insert/mssql_insert_config.cpp
    src/dml/insert/mssql_insert_target.cpp
    src/dml/insert/mssql_value_serializer.cpp
    src/dml/insert/mssql_insert_statement.cpp
    src/dml/insert/mssql_batch_builder.cpp
    src/dml/mssql_statement_connection.cpp
    src/dml/mssql_dml_execute.cpp
    src/dml/insert/mssql_insert_executor.cpp
    src/dml/insert/mssql_physical_insert.cpp
    src/dml/insert/mssql_returning_parser.cpp
    # DML UPDATE layer
    src/dml/update/mssql_update_target.cpp
    src/dml/update/mssql_update_statement.cpp
    src/dml/update/mssql_update_executor.cpp
    src/dml/update/mssql_physical_update.cpp
    # DML DELETE layer
    src/dml/delete/mssql_delete_target.cpp
    src/dml/delete/mssql_delete_statement.cpp
    src/dml/delete/mssql_delete_executor.cpp
    src/dml/delete/mssql_physical_delete.cpp
    # DML staged UPDATE/DELETE through #stage (spec 080 D3)
    src/dml/mssql_staged_dml.cpp
    src/dml/mssql_session_stage.cpp
    src/dml/merge/mssql_merge_rewrite.cpp
    src/dml/merge/mssql_logical_staged_merge.cpp
    src/dml/merge/mssql_physical_staged_merge.cpp
    src/dml/merge/mssql_staged_merge.cpp
    src/dml/mssql_physical_staged_dml.cpp
    # The vehicle of a pushed DML (spec 080 D1)
    src/dml/mssql_dml_function.cpp
    # DML CTAS layer (CREATE TABLE AS SELECT)
    src/dml/ctas/mssql_ctas_executor.cpp
    src/dml/ctas/mssql_ctas_planner.cpp
    src/dml/ctas/mssql_physical_ctas.cpp
    # COPY layer (BulkLoadBCP)
    src/copy/bcp_config.cpp
    src/copy/target_resolver.cpp
    src/copy/bcp_writer.cpp
    src/copy/bulk_load_session.cpp
    src/copy/load_transaction.cpp
    src/copy/copy_function.cpp
    # Azure AD authentication layer
    src/azure/azure_command_runner.cpp
    src/azure/azure_arc.cpp
    src/azure/azure_http.cpp
    src/azure/azure_json.cpp
    src/azure/azure_identity_hosts.cpp
    src/azure/azure_managed_identity.cpp
    src/azure/azure_workload_identity.cpp
    src/azure/azure_url.cpp
    src/azure/azure_secret_reader.cpp
    src/azure/azure_token.cpp
    src/azure/azure_token_source.cpp
    src/azure/azure_catalog_token.cpp
    src/azure/azure_test_function.cpp
    src/azure/azure_renew_function.cpp
    src/azure/azure_device_code.cpp
    src/azure/azure_fedauth.cpp
    src/azure/jwt_parser.cpp
)

# Spec 042: conditional inclusion of the platform-specific integrated-auth
# authenticator. POSIX gets krb5_authenticator.cpp when GSSAPI is discovered;
# Windows gets winsspi_authenticator.cpp via secur32.dll (Phase 4).
if(MSSQL_KRB5_AVAILABLE)
    list(APPEND EXTENSION_SOURCES src/tds/auth/krb5_authenticator.cpp)
    # Spec 053 (#161): runtime dlopen/dlsym shim for GSSAPI/krb5 so the Linux
    # binary carries no link-time (DT_NEEDED) dependency on the Kerberos runtime.
    list(APPEND EXTENSION_SOURCES src/tds/auth/gssapi_runtime.cpp)
endif()
if(MSSQL_SSPI_AVAILABLE)
    list(APPEND EXTENSION_SOURCES src/tds/auth/winsspi_authenticator.cpp)
endif()

# Build static extension (linked into DuckDB)
# Spec 091: GCC for Win64 (MinGW) does not realign the stack past 16 bytes (GCC bug 54412),
# so an aligned spill of a 32- or 64-byte vector in the x86 code-page kernels could fault.
# They are assembled with every aligned vector move made unaligned; an assembler without
# that option (binutils < 2.38) builds the kernels out, and x86 takes the scalar path.
if(MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    include(CheckCXXCompilerFlag)
    check_cxx_compiler_flag("-Wa,-muse-unaligned-vector-move" MSSQL_HAS_UNALIGNED_VECTOR_MOVE)
    if(MSSQL_HAS_UNALIGNED_VECTOR_MOVE)
        set_source_files_properties(src/codec/code_page/code_page_avx2.cpp src/codec/code_page/code_page_avx512.cpp
            PROPERTIES COMPILE_OPTIONS "-Wa,-muse-unaligned-vector-move")
    else()
        set_source_files_properties(src/codec/code_page/code_page.cpp
            PROPERTIES COMPILE_DEFINITIONS MSSQL_CODE_PAGE_NO_X86_KERNELS)
    endif()
endif()

build_static_extension(${TARGET_NAME} ${EXTENSION_SOURCES})

# Build loadable extension (.duckdb_extension file)
build_loadable_extension(${TARGET_NAME} " " ${EXTENSION_SOURCES})

# =============================================================================
# Static Extension Configuration
# =============================================================================
target_include_directories(${EXTENSION_NAME} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/include/tds/tls
    ${CMAKE_CURRENT_SOURCE_DIR}/duckdb/third_party/httplib
    ${OPENSSL_INCLUDE_DIR}
)
target_compile_definitions(${EXTENSION_NAME} PRIVATE CPPHTTPLIB_OPENSSL_SUPPORT)
target_link_libraries(${EXTENSION_NAME} OpenSSL::SSL OpenSSL::Crypto)
target_link_libraries(${EXTENSION_NAME} simdutf::simdutf ${MSSQL_ZSTD_TARGET} ${MSSQL_LIBDEFLATE_TARGET})
if(WIN32)
    # Windows: static OpenSSL and httplib need Windows system libraries (both MSVC and MinGW)
    target_link_libraries(${EXTENSION_NAME} ws2_32 crypt32)
elseif(APPLE)
    # macOS: httplib reads the trusted roots out of the system keychain rather
    # than an OpenSSL CA bundle -- it turns CPPHTTPLIB_USE_CERTS_FROM_MACOSX_KEYCHAIN
    # on by itself for Apple + clang + OpenSSL, and calls SecTrustSettingsCopyCertificates
    # and the CoreFoundation accessors around it. Without these two frameworks the
    # link fails outright on undefined _SecTrustSettingsCopyCertificates / _CFRelease.
    #
    # This is what we WANT on macOS: vcpkg's static OpenSSL carries no CA bundle,
    # so the alternative (CPPHTTPLIB_DISABLE_MACOSX_AUTOMATIC_ROOT_CERTIFICATES)
    # leaves Azure AD token acquisition verifying against an empty trust store.
    target_link_libraries(${EXTENSION_NAME} "-framework CoreFoundation" "-framework Security")
endif()

# Integrated Authentication (Spec 042) — compile defines + link libs per platform
if(MSSQL_SSPI_AVAILABLE)
    target_compile_definitions(${EXTENSION_NAME} PRIVATE MSSQL_ENABLE_SSPI=1)
    target_link_libraries(${EXTENSION_NAME} secur32)
endif()
if(MSSQL_KRB5_AVAILABLE)
    target_compile_definitions(${EXTENSION_NAME} PRIVATE MSSQL_ENABLE_KRB5=1)
    if(APPLE)
        target_link_libraries(${EXTENSION_NAME} ${MSSQL_GSS_FRAMEWORK})
    else()
        # Spec 053 (#161): keep the GSSAPI/krb5 INCLUDE dirs (the headers are
        # needed at build time for types/constants/OID structs) but DO NOT
        # link the libraries. gssapi_runtime.cpp resolves the gss_*/krb5_*
        # symbols at runtime via dlopen/dlsym, so the binary carries no
        # DT_NEEDED on libgssapi_krb5.so.2 / libkrb5.so.3 and loads on images
        # without the Kerberos runtime installed. Link libdl for dlopen.
        target_include_directories(${EXTENSION_NAME} PRIVATE
            ${MSSQL_GSSAPI_INCLUDE_DIRS} ${MSSQL_KRB5_BASE_INCLUDE_DIRS})
        target_link_libraries(${EXTENSION_NAME} ${CMAKE_DL_LIBS})
    endif()
endif()

# Extension version (overrides DuckDB's git-hash-based EXT_VERSION_MSSQL)
target_compile_definitions(${EXTENSION_NAME} PRIVATE MSSQL_VERSION="${MSSQL_EXTENSION_VERSION}")

message(STATUS "Static extension configured with TLS (OpenSSL) and Azure AD authentication (httplib)")

# =============================================================================
# Loadable Extension Configuration
# =============================================================================
target_include_directories(${LOADABLE_EXTENSION_NAME} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/include/tds/tls
    ${CMAKE_CURRENT_SOURCE_DIR}/duckdb/third_party/httplib
    ${OPENSSL_INCLUDE_DIR}
)
target_compile_definitions(${LOADABLE_EXTENSION_NAME} PRIVATE CPPHTTPLIB_OPENSSL_SUPPORT)
target_link_libraries(${LOADABLE_EXTENSION_NAME} OpenSSL::SSL OpenSSL::Crypto)
target_link_libraries(${LOADABLE_EXTENSION_NAME} simdutf::simdutf ${MSSQL_ZSTD_TARGET} ${MSSQL_LIBDEFLATE_TARGET})
if(WIN32)
    # Windows: static OpenSSL and httplib need Windows system libraries (both MSVC and MinGW)
    target_link_libraries(${LOADABLE_EXTENSION_NAME} ws2_32 crypt32)
elseif(APPLE)
    # macOS: httplib reads the trusted roots out of the system keychain rather
    # than an OpenSSL CA bundle -- it turns CPPHTTPLIB_USE_CERTS_FROM_MACOSX_KEYCHAIN
    # on by itself for Apple + clang + OpenSSL, and calls SecTrustSettingsCopyCertificates
    # and the CoreFoundation accessors around it. Without these two frameworks the
    # link fails outright on undefined _SecTrustSettingsCopyCertificates / _CFRelease.
    #
    # This is what we WANT on macOS: vcpkg's static OpenSSL carries no CA bundle,
    # so the alternative (CPPHTTPLIB_DISABLE_MACOSX_AUTOMATIC_ROOT_CERTIFICATES)
    # leaves Azure AD token acquisition verifying against an empty trust store.
    target_link_libraries(${LOADABLE_EXTENSION_NAME} "-framework CoreFoundation" "-framework Security")
endif()

# Integrated Authentication (Spec 042) — compile defines + link libs per platform
if(MSSQL_SSPI_AVAILABLE)
    target_compile_definitions(${LOADABLE_EXTENSION_NAME} PRIVATE MSSQL_ENABLE_SSPI=1)
    target_link_libraries(${LOADABLE_EXTENSION_NAME} secur32)
endif()
if(MSSQL_KRB5_AVAILABLE)
    target_compile_definitions(${LOADABLE_EXTENSION_NAME} PRIVATE MSSQL_ENABLE_KRB5=1)
    if(APPLE)
        target_link_libraries(${LOADABLE_EXTENSION_NAME} ${MSSQL_GSS_FRAMEWORK})
    else()
        # Spec 053 (#161): headers only, no link-time GSSAPI/krb5 dependency.
        # See the static-extension block above for the rationale (runtime
        # dlopen via gssapi_runtime.cpp). Link libdl for dlopen.
        target_include_directories(${LOADABLE_EXTENSION_NAME} PRIVATE
            ${MSSQL_GSSAPI_INCLUDE_DIRS} ${MSSQL_KRB5_BASE_INCLUDE_DIRS})
        target_link_libraries(${LOADABLE_EXTENSION_NAME} ${CMAKE_DL_LIBS})
    endif()
endif()

# Hide all symbols except extension entry point to avoid multiple definition errors
if(NOT WIN32)
    target_compile_options(${LOADABLE_EXTENSION_NAME} PRIVATE -fvisibility=hidden)
endif()
# Extension version (overrides DuckDB's git-hash-based EXT_VERSION_MSSQL)
target_compile_definitions(${LOADABLE_EXTENSION_NAME} PRIVATE MSSQL_VERSION="${MSSQL_EXTENSION_VERSION}")

# Symbol export control - hide all symbols except extension entry point
if(APPLE)
    # macOS: Use -exported_symbols_list to only export extension entry point
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/extension_exports.txt"
        "_mssql_duckdb_cpp_init\n"
    )
    target_link_options(${LOADABLE_EXTENSION_NAME} PRIVATE
        "-Wl,-exported_symbols_list,${CMAKE_CURRENT_BINARY_DIR}/extension_exports.txt"
    )
    message(STATUS "Loadable extension: macOS symbol export via exported_symbols_list")
elseif(UNIX)
    # Linux: Use version script to only export extension entry point
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/extension_version.map"
        "{ global: mssql_duckdb_cpp_init; local: *; };\n"
    )
    target_link_options(${LOADABLE_EXTENSION_NAME} PRIVATE
        "-Wl,--version-script,${CMAKE_CURRENT_BINARY_DIR}/extension_version.map"
    )
    message(STATUS "Loadable extension: Linux symbol export via version script")
elseif(WIN32)
    # Windows: Use module definition file (.def) to control exports
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/mssql_extension.def"
        "LIBRARY mssql\n"
        "EXPORTS\n"
        "    mssql_duckdb_cpp_init\n"
    )
    target_sources(${LOADABLE_EXTENSION_NAME} PRIVATE
        "${CMAKE_CURRENT_BINARY_DIR}/mssql_extension.def"
    )
    message(STATUS "Loadable extension: Windows symbol export via .def file")
endif()

message(STATUS "Loadable extension configured with TLS (OpenSSL) and Azure AD authentication (httplib)")

# =============================================================================
# Installation
# =============================================================================
install(
    TARGETS ${EXTENSION_NAME}
    EXPORT "${DUCKDB_EXPORT_SET}"
    LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
    ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")
