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
        GIT_TAG 37bff11aea111375eca0acad7b37a7ac41896af9
        INCLUDE_DIR src/spatial
    )
    duckdb_extension_statically_link(spatial)
    # spatial returns a unique_ptr<Derived> as a unique_ptr<Base> by an implicit move that GCC before 13 makes only
    # under C++20 (P1825; measured: GCC 11 and 12 refuse it under C++17, 13 takes it, clang does): there its targets
    # alone build as C++20 -- the CI build job's GCC 11.4 --, everything else as DuckDB's C++17. They are created
    # after this file, so the property is set at the end of the top directory's configure.
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 13)
        function(mssql_spatial_cxx20)
            foreach(target spatial_extension spatial_loadable_extension)
                if(TARGET ${target})
                    set_target_properties(${target} PROPERTIES CXX_STANDARD 20)
                endif()
            endforeach()
        endfunction()
        cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL mssql_spatial_cxx20)
    endif()
endif()

# Spec 089 PR 2: DuckLake, for test/sql/ducklake (the applier's target; what spec 089 assumes of DuckLake, task 7) at the
# commit and with the patches the duckdb submodule pins for this DuckDB (follow
# duckdb/.github/config/extensions/ducklake.cmake on a pin bump). Opt-in, -DMSSQL_TEST_DUCKLAKE=ON (`make
# MSSQL_TEST_DUCKLAKE=1`, ci.yml's build job), as spatial is: the distribution pipeline builds no DuckLake. It needs
# parquet, which the build carries, and roaring (its deletion vectors) from vcpkg, through the merged manifest.
if(MSSQL_TEST_DUCKLAKE)
    duckdb_extension_load(ducklake
        GIT_URL https://github.com/duckdb/ducklake
        GIT_TAG 08089b16dc8a18ce04abb6efd87e25cb4d64803a
        APPLY_PATCHES
    )
    duckdb_extension_statically_link(ducklake)
endif()
