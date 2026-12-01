# Extension configuration for DuckDB build system
# This file registers the mssql extension with DuckDB

duckdb_extension_load(mssql
    SOURCE_DIR ${CMAKE_CURRENT_LIST_DIR}
    LOAD_TESTS
)

# Since DuckDB's 6578b0d5d6e (v2.0-cyanoptera, 2026-09-26) duckdb_extension_load()
# only decides what is built; the shell and the test runner link an extension
# only when a config asks for it. Linked as before the change.
duckdb_extension_statically_link(mssql)

# Spec 093 T6: the spatial extension, for test/sql/spatial (a written geometry's valid bit against GEOS's ST_IsValid),
# at the commit and with the patches the duckdb submodule pins for this DuckDB (follow
# duckdb/.github/config/extensions/spatial.cmake on a pin bump). Opt-in, -DMSSQL_TEST_SPATIAL=ON (`make
# MSSQL_TEST_SPATIAL=1`, ci.yml's build job): the distribution pipeline (community) builds with this file on every
# platform. Its vcpkg dependencies (GDAL, PROJ, GEOS) come through the merged manifest (USE_MERGED_VCPKG_MANIFEST).
if(MSSQL_TEST_SPATIAL)
    duckdb_extension_load(spatial
        GIT_URL https://github.com/duckdb/duckdb-spatial
        GIT_TAG a3dbcd1781ec26c3a1be9bd622be05b376d6f47a
        INCLUDE_DIR src/spatial
        APPLY_PATCHES
    )
    duckdb_extension_statically_link(spatial)
endif()
