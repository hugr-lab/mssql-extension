# mssql-extension Development Guidelines

DuckDB extension for SQL Server via a custom TDS protocol implementation (no FreeTDS/ODBC).

## Technology

- **Language**: C++17 (DuckDB extension standard)
- **DuckDB**: `v2.0-cyanoptera`, DuckDB's 2.0 branch (2.0 API track, spec 069). Tracked instead of `main` since the branch was cut on 2026-09-03; since v2.0.0 (2026-10-20) it carries the backports of the 2.0.x line. The pin is the **v2.0.1 tag** (`8d78114e90a`, 2026-11-19; moved there 2026-12-14 from the branch head `4569c0a1eeb`, owner's call), so a build is labelled v2.0.1 and its loadable loads into a stock DuckDB 2.0.1. A head that is not a release tag builds as `-dev` and loads into no released DuckDB, so a release sits on a 2.0.x tag (see Versioning); on a bump, follow `duckdb/.github/config/extensions/spatial.cmake` in `extension_config.cmake` (httpfs follows by include). `main` (2.1-dev) is not tracked: measured 2026-11-08, it is mid-refactor (`ClientContext` giving way to `Context` / `ExecutionServices`, `registered_state` gone) and table functions default to `stability = CONSISTENT_WITHIN_QUERY`, which a side-effecting vehicle (`mssql_dml`) would have to opt out of. The 1.5.x world lives on branch `duckdb-v1.5.5` for 0.2.x maintenance releases; main compiles against the pinned duckdb submodule SHA only (no dual-API shim since spec 069 retired `mssql_compat.hpp`)
- **duckdb-ext-common**: a submodule of header-only contracts (`contracts/secret_compute.hpp`, spec 087's computed keys), fetched by scripts/ci/checkout_duckdb.sh; in an existing clone, `git submodule update --init duckdb-ext-common`
- **TLS**: OpenSSL via vcpkg (statically linked, symbol visibility controlled)
- **Platforms**: Linux (GCC), macOS (Clang), Windows (MSVC, MinGW/Rtools 4.2)

## Project Structure

```text
src/
  azure/                # Azure AD authentication infrastructure
  backup/               # Spec 085: SQL Server backup files (.bak/.trn) read with no server.
                        # backup_source (DuckDB FileSystem, ranges), backup_mtf, backup_container
                        # (MSSQLBAK) + backup_xpress / backup_zstd, backup_set (TAPE/SSET/SCIN/SFIN),
                        # backup_opened (OpenedHeaders; OpenedBackup, the opened-file cache's entry,
                        # PR 4a) + backup_files (StatementFiles / BoundFile: a statement's files under the
                        # shared state), backup_page_index / _pass_search /
                        # _allocation (pages, PR 2), backup_page / _record / _boot / _collation /
                        # _iam / _system_tables / _sql_variant / _lob / _catalog_model / _reservation (PageStore,
                        # records, the boot page, IAM chains, the base tables, the catalog model; PR 2b; D17's reservations, PR 2e),
                        # backup_hash (XXH64 / SHA-256 digests of the row changes, PR 4c-3),
                        # backup_crypto (spec 087: PVK / PFX / PEM keys, the unwrap, AES / 3DES CBC; OpenSSL) +
                        # backup_key_secret [DuckDB] (the mssql_backup_key secret, D3's selection; a computed
                        # key through duckdb-ext-common's secret_compute, D11-D14),
                        # backup_log_tail (the MQTL tail's blocks and records, PR 5) + backup_fuzzy (D11's
                        # status: FuzzySummary, TableFuzziness) + backup_transactions_function (the log's
                        # transactions and records), backup_recovery (spec 090 PR 1, restore mode; D11 step 1.5b: redo by page through a PageSpill for a table past an
                        # eighth of memory_limit, backup_page_spill [DuckDB] -- SpilledPages, RecoverySpill -- the buffer
                        # manager's blocks a table's pages and buckets live in; RecoveredPage --
                        # D8's page model --, RecoverTail -- the tail redone, the transactions open at LastLSN undone --,
                        # PlanRecovery's units and guards, DDL in the tail among them; the RecoveredPages overlay a
                        # second PageStore reads first),
                        # backup_scan_function / _table_changes_function (the scan; a table's row changes,
                        # PR 4c-3) sharing backup_scan_internal.hpp, the changes' collector in
                        # backup_change_collector (ChangeCollector, LoneRows, PlacedChanges),
                        # backup_cd_record (ROW compression, spec 086 PR 1: CD records and their values
                        # put in the uncompressed form, E22; PAGE compression, PR 2: the compression-information
                        # record, its anchor and dictionary, E23), backup_cd_writer (spec 090 PR 4c: a CD record laid out by E22, a stored
                        # record put in ROW form against its page's CI, PageEncoder -- E26's rule -- the PAGE form again),
                        # backup_lob (LOB trees; off-row pointers of rows, PR 3) / _lob_map (the
                        # _mssql_lob format, PR 3) / _record_stager (rows into the codec's kernels),
                        # backup_info_function / _tables_function (+ _function_common); mssql_backup_catalog is
                        # the scan's (schema sys).
                        # columnstore/ (spec 088): cs_catalog (a CCI's rowsets by role, syscsrowgroups /
                        # syscscolsegments / syscsdictionaries by hobt id, the columns on hbcolids) and
                        # cs_container (a blob through data_ptr, the container's MS-XCA frames unwrapped; a segment's head, words and VLD pages read through it, grown as read), cs_segment
                        # (a segment of encodings 1-4 into data ids, a chunk at a time: RLE, a bit-unpack kernel per
                        # width, the words through a WordSource), cs_values (encodings 1 / 2 / 4: a data id's
                        # canonical value in its column's record form, for RecordStager::StageColumn -- the
                        # columnar input -- and the codec's kernels: no decoder of its own), cs_dictionary (string
                        # dictionaries: plain and Huffman pages, (max) entries, encoding 3's slots), cs_vld (encoding 5:
                        # VLD pages a chunk at a time, a decimal(19)'s canonical pages -- twice the value -- into its
                        # record form) and cs_vectors
                        # [DuckDB] (a dictionary decoded once through the column's kernels into a DuckDB dictionary
                        # vector: encoding 2's values, encoding 3's strings, (max) off row via ReadOffRowEntry), cs_rowgroup
                        # [DuckDB] (tasks 6-7: RowgroupReader -- a COMPRESSED rowgroup's projected columns less its
                        # DeleteBitmap's tuples, a unit of mssql_backup_scan; an OPEN / CLOSED rowgroup's delta store is
                        # the scan's rowstore unit, BuildDeltaCursor, its values' prefix by UseValuePrefix; TOMBSTONE skipped).
                        # DuckDB-free except
                        # the files whose header says [DuckDB] (D15)
  catalog/              # DuckDB catalog integration + transaction manager
    backup/             # Spec 085 PR 4b: ATTACH … (TYPE mssql_backup), a backup as a read-only
                        # catalog (MSSQLBackupCatalog, its entries, a stateless transaction manager)
  codec/                # Per-type-family codec layer (spec 045): boolean/integer/
                        # float/decimal/money/string/binary/datetime/uuid. Each
                        # <family>_codec.cpp owns EncodeToBcp / DecodeFromTds /
                        # FormatSqlLiteral / FormatDdlTypeName for its types.
                        # literal_format.cpp + type_family.cpp are the dispatchers.
                        # code_page/ (spec 091): server-generated code-page tables
                        # (tools/code_pages/), the code-page -> UTF-8 kernels, the
                        # UTF-16 stage 1 (DecodeToUtf16) and the collation lookups
                        # (by CollationId, by name, by wire key -> code page).
                        # variant/ (spec 093 T1): a sql_variant as a DuckDB VARIANT --
                        # variant_envelope (the TDS envelope -> VARIANT payload, DuckDB-free; T8b:
                        # SplitDiskVariant, a backup record's form of a value into the TDS one)
                        # and variant_codec (the vector, through DuckDB's VariantBuilder).
                        # clr/ (spec 093 T4): hierarchyid's bit string as its ToString() text --
                        # hierarchyid (DuckDB-free, fuzz_hierarchyid) and hierarchyid_codec.
                        # clr/ too (spec 093 T5): ssclrt_wkb (geometry / geography's MS-SSCLRT
                        # bytes -> ISO WKB, DuckDB-free, fuzz_ssclrt) and spatial_codec
                        # (the column's kernel, FinalizeKernel::Spatial). T6, the write:
                        # ssclrt_write (ISO WKB -> MS-SSCLRT, DuckDB-free, plan + scatter, V's
                        # simple checks, geography rings oriented; fuzz_ssclrt_write),
                        # spatial_codec's PlanColumn / ScatterBlock / EncodeToBcp / SRID from
                        # the CRS, spatial_validate (the spatial extension's ST_IsValid).
                        # json/ (spec 086 PR 6): SQL Server 2025's stored binary json --
                        # json_binary (DuckDB-free: JsonDocument, RenderJsonText, fuzz_json_binary)
                        # and json_codec (FinalizeKernel::Json: the server's text into JSON, or a
                        # VARIANT as DuckDB's JSON -> VARIANT builds it; ColumnMetadata::json_disk_form,
                        # set by the backup reader -- over the wire the server sends text, J1).
                        # xml/ (spec 086 PR 4): an xml value's stored MS-BINXML -- binxml (DuckDB-free:
                        # RenderBinXml, the server's text in UTF-16, fuzz_binxml) and xml_codec
                        # (FinalizeKernel::Xml into VARCHAR; ColumnMetadata::xml_disk_form, set by the
                        # backup reader -- over the wire the server sends text).
  connection/           # Connection pooling, provider, settings
  dml/                  # DML operations
    insert/             # INSERT (batched VALUES, OUTPUT INSERTED for RETURNING)
    update/             # UPDATE (rowid-based, VALUES JOIN pattern)
    delete/             # DELETE (rowid-based, VALUES JOIN pattern)
  include/              # Headers (mirrors src/ layout)
  query/                # Query execution and result streaming
  table_scan/           # Table scan with filter/projection pushdown
  tds/                  # TDS protocol implementation
    auth/               # Authentication strategies (SQL auth, FEDAUTH)
    encoding/           # Type encoding (datetime, decimal, GUID, UTF-16)
    tls/                # TLS via OpenSSL with custom BIO callbacks
test/
  sql/                  # SQLLogicTest files (require SQL Server for most)
    attach/             # ATTACH/DETACH tests
    azure/              # Azure AD authentication tests (no SQL Server required)
    backup/             # mssql_backup_info / _tables / _views / _columns / _catalog / _scan over test/data/backup (no SQL Server required)
    spatial/            # Spec 093 T6: writes against the spatial extension's GEOS (`require spatial`: linked in by
                        # extension_config.cmake under MSSQL_TEST_SPATIAL -- ci.yml's build, `make MSSQL_TEST_SPATIAL=1`)
    types/              # Spec 093 types on any server: hierarchyid (H1 vs ToString()); a user CLR type
                        # (MSSQL_TEST_CLR=1; assembly from test/clr/build.sh, a .NET SDK container)
    catalog/            # Catalog, DDL, filter pushdown, statistics
    copy/               # COPY TO MSSQL (BulkLoadBCP) tests
    ctas/               # CREATE TABLE AS SELECT tests
    dml/                # UPDATE and DELETE tests
    insert/             # INSERT tests
    integration/        # Core integration (pool, TLS, large data)
    query/              # Query-level tests
    rowid/              # Rowid pseudo-column tests
    tds_connection/     # TDS protocol tests
    transaction/        # Transaction management tests
  cpp/                  # C++ unit tests (no SQL Server required); cpp/backup/ for spec 085
  backup/               # Spec 085 PR 2a/2b/2c: gen/ (generate.sh; fixtures samples / catalog / partition
                        # (partitioned tables of every boundary type) / files (two files, a file
                        # removed) / load (backups under a workload) / fuzzy (E3's controls under load, PR 5) / open_tail (one transaction left open, committed under test/data/backup/open_tail) / large (data past a GAM interval) / rows (record
# forms, E20) / dbcs (double-byte code pages) / lob (every off-row form, PR 3) / cd (ROW) / page (PAGE, spec 086 PR 2) / schema_changes (truncates, a shrink, a sliding window, PR 4c-3; not run by default) / history_break (a full restored over its database between two fulls, committed under test/data/backup/history_break) / bulk_logged (log backups of a BULK_LOGGED window, which carry the changed extents as a data stream, and one after it: E25, run by default, committed under test/data/backup/bulk_logged) / clr_types (the CLR system types geometry / geography / hierarchyid in every storage form and off row, read by the TDS kernels: spec 093 T8, run by default, committed under test/data/backup/clr_types) / variant (sql_variant of every base type in every storage form, a full and a differential: spec 093 T8b, run by default, committed under test/data/backup/variant) / datetime2 (datetime2(7) at TIMESTAMP_NS's edges and datetime2's in every storage form, a temporal table, a full and a differential: spec 093 T8c, run by default, committed under test/data/backup/datetime2) / columnstore (clustered columnstore: OPEN / COMPRESSED / TOMBSTONE rowgroups, a delete bitmap, a dropped column, ARCHIVE, partitions, every non-string type under encodings 1 / 2 / 4 beside its rows as a heap (cs_enc_*, task 3), every string form under encoding 3, global and rowgroup dictionaries (cs_str, cs_str_local beside cs_str_rows, task 4), encoding 5 (cs_vld beside cs_vld_rows, task 5), with the server's rowgroups / segments / dictionaries; spec 088, every version (below 2022 through gen/before_2022.py), run by default and compared in the oracle lane since task 8, committed under test/data/backup/columnstore) / columnstore_more (spec 088 task 8: columns added after compression, a CCI beside B-tree indexes -- its hidden row locator, column_id 65535 --, incompressible (max) values past 64 KB, each beside its heap, a full and a differential paired as columnstore_more_over; every version, run by default, committed under test/data/backup/columnstore) / columnstore_rebuild (a clustered columnstore's schema events between a full and a differential: a REBUILD of a partition and of a table, a heap made one and one made a heap, a TRUNCATE, and none for a sliding window, a REORGANIZE, a rowstore's REBUILD; spec 088 acceptance 8, every version, run by default, compared in the oracle lane as columnstore_rebuild_over, committed under test/data/backup/columnstore; its seven schema events checked on every version, test/backup/events/columnstore_rebuild_over.events) / columnstore_gated (the version matrix's gated cells: an ordered CCI from 2022, json and vector in a CCI on 2025; spec 088 task 8, compared in the oracle lane on 2022 and 2025 as QUIET_GATED, not committed) / vector (SQL Server 2025's vector, float32 and float16 at their edges and dimension limits, in every storage form and off row, a full and a differential: spec 093 T8d, run by default on 2025 only, committed under test/data/backup/vector) / json (SQL Server 2025's json: E9's corpora in every storage form, changed in place, grown, a defaulted column, a full and a differential: spec 086 PR 6, run on 2025 only (generate.sh skips it below major 17; compare_rows' OVERLAYS_2025), committed under test/data/backup/json) / xml (xml in its stored MS-BINXML form, untyped and typed under a schema collection, every storage form, .modify(), a full and a differential: spec 086 PR 4, run by default, committed under test/data/backup/xml) / clr (CLR columns of every storage form, a Format.Native user type stored as binary at a fixed offset, committed under test/data/backup/clr) / sparse (sparse columns: every type, ALTER ... ADD / DROP SPARSE, a column set, a differential; spec 086 PR 3, run by default, committed under test/data/backup/sparse) / tail_window (changes at known points of a backup's copy: the backup written into a FIFO, held in its two data passes; committed under test/data/backup/tail_window) / ddl_window (spec 090 PR 2: DDL of every kind in a backup's tail, committed, rolled back and left open, held as tail_window's; run by default, compared in restore mode by compare_rows' RECOVERY; committed under test/data/backup/ddl_window as DDL_WINDOW_DEFERRED=0 makes it, 7 MB -- the lane's adds a table past 128 extents for a TRUNCATE's deferred drop (DDL_DEFERRED)) / columnstore_window (spec 090 PR 4: clustered columnstore tables changed in a backup's tail -- delta-store rows, REORGANIZEs, a rowgroup compressed directly, a delta store made, a delete bitmap's rows, an open transaction's rows and bulk load -- held as ddl_window's; every version (2017's compressed columnstore catalog recovered by pass 1 since the ROW / PAGE redo), compared in restore mode by compare_rows' RECOVERY, cs_bitmap's delete bitmap redone as a PAGE unit; COLUMNSTORE_WINDOW_RECOVERY=SIMPLE for minimally logged segments; committed under test/data/backup/columnstore_window, 12 MB); undo_keys (spec 090 PR 4a: 22 tables of every clustered key form, one transaction open on all of them across a full; run by default, compared in restore mode by compare_rows' RECOVERY; committed under test/data/backup/undo_keys); row_window (spec 090 PR 4b: ROW-compressed tables -- undo_keys' key forms, a heap's forwarded rows, page splits -- changed in a backup's tail and by a transaction open at its end, held as columnstore_window's, then row_window_after, a full once it ended (the RESTORE's rows); run by default, compared in restore mode by compare_rows' RECOVERY; committed under test/data/backup/row_window); page_window (spec 090 PR 4c: row_window's scripts on PAGE-compressed tables -- :setvar WINDOW / WINDOW_COMPRESSION, then :r --, a split's PAGE-form moves, COMPRESSION_INFO of every kind, a heap's rows grown on pages with a CI and with none; run by default, compared in restore mode; committed under test/data/backup/page_window); catalog_golden.sql, run by generate.sh with ONE -v path
                        # variable (sqlcmd substitutes no :setvar and only the first -v in :OUT); images.txt pinning each
                        # SQL Server image by digest), compare_catalog.py (mssql_backup_tables / _views vs the
                        # server's catalog), compare_info.py (mssql_backup_info vs RESTORE,
                        # local dir or s3://), compare_remote.py / .sh (every backup function over s3:// and
                        # https:// against the local files, an S3 server of its own: RustFS on TLS; spec 085 task 25), httpfs_extension_config.cmake + oracle_vcpkg_manifest.py
                        # (the oracle build: httpfs static, curl from vcpkg)
  data/backup/          # Synthetic backup samples + golden RESTORE HEADERONLY/LABELONLY/FILELISTONLY,
                        # made by generate.sh on a throwaway container. Never commit a backup of
                        # any other instance (spec 085 T4); .gitignore admits only this directory's .bak and its switch_in/, lob_changes/,
                        # open_tail/, history_break/, bulk_logged/, clr/, clr_types/, sparse/, tail_window/, ddl_window/, columnstore_window/, variant/, datetime2/, vector/, json/, xml/, columnstore/, undo_keys/, row_window/, page_window/ and encryption/ (databases of their own;
                        # encryption/ holds spec 087's test-only certificates, their PVKs and their public password)
docs/                   # Architecture documentation (see docs/architecture.md)
docker/                 # SQL Server container and Linux CI build
tools/
  code_pages/           # Spec 091: generate.py asks a SQL Server how it reads every
                        # code-page byte (data/, committed); emit_tables.py checks the
                        # answers and writes src/codec/code_page/code_page_tables.cpp
```

## Versioning

- The extension version is defined in `CMakeLists.txt` as `MSSQL_EXTENSION_VERSION` (e.g., `set(MSSQL_EXTENSION_VERSION "0.1.10")`)
- This is passed to C++ code via the `MSSQL_VERSION` compile definition and returned by `mssql_version()`
- **When releasing a new version**: update `MSSQL_EXTENSION_VERSION` in `CMakeLists.txt` and `version` in `vcpkg.json`
- **DuckDB's own label**: DuckDB 2.0's CMake calls every build `v<X.Y>.0-dev<N>` unless `OVERRIDE_GIT_DESCRIBE` is set, even on a release tag's commit. A `-dev` build looks for extensions under its source id, where DuckDB publishes nothing for a release, and its loadable loads into no released DuckDB. So when the duckdb pin IS a release tag (`scripts/ci/duckdb_release_tag.sh`), the build is labelled with it: `checkout_duckdb.sh` exports it in CI and release, and the Makefile sets it locally from the submodule's local tags (`git -C duckdb fetch --tags` after a bump). The release notes then say that the binaries load into a stock DuckDB of that version.

## Commands

```bash
# Build
make                    # Release build (with TLS via vcpkg)
make debug              # Debug build
make clean              # Remove build artifacts

# Test
make test               # Unit tests (no SQL Server required)
make docker-up          # Start SQL Server container (no .env needed; `cp .env.example .env` to override port/password)
make integration-test   # Integration tests (requires SQL Server), in a database of the run's own
scripts/ci/test_db.sh run build/release/test/unittest test/sql/x.test
                        # One file (or any runner command) the same way: TestDB_<run> made from docker/init,
                        # every DSN pointed at it, dropped after (issue #578: two runs on one server share
                        # nothing; files that create databases or logins name them *_{MSSQL_TEST_RUN}); the server
                        # from the environment, else .env as make reads it, else the defaults, exported
make test-all           # All tests
make test-debug         # Tests with debug build
make test-code-page     # Code-page kernels vs the committed server data (spec 091; no
                        # SQL Server, no DuckDB); test-code-page-portable = SWAR form
make bench-code-page    # Code-page kernel microbenchmark (manual, not in CI)
make code-pages-check-wire   # Every collation's wire key against a live server (spec 092 D1)
make bench-code-page-column  # One 2048-row column, staging to vector: DecodeColumn vs today's
                        # NVARCHAR path (needs a release build; CELL=thai filters cells)
make test-backup-golden # mssql_backup_info vs the samples' golden RESTORE output, every field (spec 085)
make backup-oracle-build # Release build with httpfs linked in statically, for the backup oracle lane
                        # (.github/workflows/backup-oracle.yml: backups of 2017-2025 in R2, read via s3://)
make fuzz-backup-replay # Replay the backup reader's fuzz corpora (mtf, container, xpress, page, catalog, record, lob,
                        # cd, log, page_ci, cs_segment, cs_dictionary, cs_vld, cs_container; variant_envelope, vector, hierarchyid, ssclrt, ssclrt_write, json_binary), DuckDB-free, under sanitizers

# Docker
make docker-up          # Start SQL Server test container
make docker-down        # Stop container
make docker-status      # Check container health

# Load extension in DuckDB CLI
./build/release/duckdb
# Or dynamically:
duckdb --unsigned -c "INSTALL mssql FROM local_build_debug; LOAD mssql;"
```

## Code Style

- C++17, follow DuckDB extension conventions
- Use clang-format (version 14): `find src -name '*.cpp' -o -name '*.hpp' | xargs clang-format -i`

## Naming Conventions

### Files
- Source files: `mssql_<component>.cpp` for extension code, `tds_<component>.cpp` for TDS protocol, `backup_<component>.cpp` for the backup reader (spec 085 DQ-37)
- Headers mirror source layout in `src/include/`
- Test files: `test_<component>.cpp` (C++), `<feature>_<scenario>.test` (SQL)

### Namespace Prefix Rule

**Critical**: The `MSSQL` or `Tds` prefix depends on namespace placement:

| Namespace | Prefix | Rationale | Examples |
|-----------|--------|-----------|----------|
| `duckdb` (common) | **Required** (`MSSQL`, `Tds`) | Avoid name collisions in shared namespace | `MSSQLCatalog`, `MSSQLTransaction`, `TdsConnection`, `TdsSocket` |
| `duckdb::mssql` | **No prefix** | Already scoped by namespace | `ConnectionProvider`, `PoolStatistics`, `InsertConfig` |
| `duckdb::tds` | **No prefix** | Already scoped by namespace | `Connection`, `Socket`, `PacketType` |
| `duckdb::tds::tls` | **No prefix** | Already scoped by namespace | `TlsContext`, `TlsBio` |
| `duckdb::encoding` | **No prefix** | Already scoped by namespace | `TypeConverter`, `DatetimeEncoding` |

### Classes and Structs
- **PascalCase** always. Prefix per namespace rule above.
- Info/metadata structs: `PrimaryKeyInfo`, `ColumnInfo`, `TableMetadata`, `PoolStatistics`
- Config structs: `InsertConfig`, `DMLConfig`, `PoolConfig`

### Methods
- **PascalCase** (DuckDB convention): `GetConnection()`, `SetPinnedConnection()`, `ExecuteBatch()`
- Getters: `Get<Property>()` — Setters: `Set<Property>()`
- Boolean queries: `Is<State>()`, `Has<Property>()` (e.g., `IsAlive()`, `HasPinnedConnection()`)

### Variables
- **Member variables**: `snake_case` with trailing underscore: `connection_pool_`, `schema_mutex_`, `transaction_descriptor_[8]`
- **Local variables**: `snake_case` without underscore: `row_count`, `schema_name`
- **Constants**: `constexpr` with UPPER_SNAKE_CASE: `TDS_VERSION_7_4`, `TDS_HEADER_SIZE`, `DEFAULT_IDLE_TIMEOUT`

### Enums
- `enum class` with PascalCase values: `ConnectionState::Idle`, `PacketType::SQL_BATCH`, `MSSQLCacheState::LOADED`
- All-caps for protocol constants: `DONE_FINAL`, `ENCRYPT_ON`

### Namespaces
- `duckdb` — main extension entry points and DuckDB API overrides (prefixed)
- `duckdb::tds` — TDS protocol layer (no prefix)
- `duckdb::tds::tls` — TLS implementation (no prefix)
- `duckdb::mssql` — MSSQL-specific utilities (no prefix)
- `duckdb::encoding` — Type encoding/decoding (no prefix)

### Test Naming
- SQL test files: `# group: [sql]`, `[mssql]`, `[integration]`, `[transaction]`, `[dml]`
- SQL test context names: unique per file, prefixed by operation (e.g., `txtest`, `mssql_upd_scalar`)
- Test tables: PascalCase (`TestSimplePK`, `TxTestOrders`) or snake_case for simple ones (`tx_test`)

## Documentation

- **`DATAMODEL.md`** is the layered-architecture reference (TDS → connection pool → catalog → cache → codec) with Mermaid diagrams. **On every PR, consider whether `DATAMODEL.md` needs updating** — if the change adds/removes a layer component, alters an invariant (lifetime, cache invalidation, threading, ownership), or changes an end-to-end flow, update the relevant layer section (and its diagram) in the same PR.
- Keep architecture/internals diagrams in `DATAMODEL.md`; keep `README.md` user-facing (link into `DATAMODEL.md` rather than duplicating internals).
- Use GitHub-rendered ```mermaid``` fenced blocks for diagrams.

## Key Architecture Concepts

- **Custom TDS implementation**: No external TDS/ODBC library. TDS v7.4 protocol, and TDS 8.0 under `Encrypt=Strict` (TLS first on the socket, ALPN `tds/8.0`; spec 098), with PRELOGIN, LOGIN7, SQL_BATCH, RPC, ATTENTION packet types. A request is a `tds::Request` (`tds/tds_request.hpp`): batch text, or an RPC body (`tds::RpcRequestBuilder`, `tds/tds_rpc.hpp`) with the batch text beside it for logs and errors; `TdsConnection::ExecuteRequest` sends either through one path (descriptor, RESET_CONNECTION, fragmentation).
- **Connection pool**: Thread-safe pool, **owned per `MSSQLCatalog` (spec 047; since the issue #178 review a `shared_ptr` whose SOLE strong reference is the catalog — result streams hold `weak_ptr` handles for safe destructor-time release)** — pool lifetime is bounded by catalog lifetime; no singleton, no cross-instance sharing. Two ATTACHes against the same DSN under different aliases get independent pools; DETACH tears down the pool deterministically via RAII. Idle timeout, background cleanup, configurable limits as before.
- **Transaction support**: Connection pinning maps DuckDB transactions to SQL Server transactions via 8-byte ENVCHANGE descriptors -- explicit transactions, and since issue #451 an autocommit statement that writes to the catalog (UPDATE / DELETE / MERGE; INSERT / CTAS when their `use_bcp` setting is off), which runs as a transaction of one statement. See `docs/transactions.md`.
- **Catalog integration**: DuckDB Catalog/Schema/Table APIs with incremental metadata cache (lazy loading, TTL-based expiration, point invalidation; **the shared cache holds committed state only** — inside an explicit transaction a miss loads on the pinned connection into the transaction's own `MSSQLTransactionMetadata`, the names the transaction changed are forgotten in the shared cache at COMMIT/ROLLBACK, and `mssql_refresh_cache` / `mssql_preload_catalog` are refused once the transaction has used any MSSQL catalog; issue #380; at COMMIT/ROLLBACK what the transaction loaded and did not change is published into the shared cache from memory, with no round trip (`PublishTransactionMetadata`; withheld after `mssql_exec` DDL, under READ UNCOMMITTED, for filter-hidden names, and entirely when the shared cache was invalidated while the transaction ran -- `GetInvalidationEpoch`, so any DDL through the catalog withholds it); inside a transaction the shared metadata cache is read into the transaction's own layer, and a miss there is never "does not exist"; issue #383, review of #386), rowid key discovery for rowid support — the primary key if it is usable, else a usable unique index (spec 077 W1: not filtered, not disabled, key columns NOT NULL and matchable by a literal; a `SQL_VARIANT`, `time(7)` or `datetimeoffset(7)` key is not, #354/#358 -- a `DATETIME` key is since spec 080 W3, compared in its own type --, and such a table falls through to another unique index or refuses by name).
- **Read path (spec 075)**: `mssql_scan` describes at Bind and executes at InitGlobal; in a transaction every scan of a catalog materialises at init under the pinned connection's materialize lock (`MSSQLCatalog::MaterializeMutexFor`: the transaction's own, so other DuckDB connections' transactions run in parallel -- issue #409; the catalog's in autocommit on a pool of one), and the planner also materialises the catalog scans of any catalog the plan **sinks into** (COPY's BulkLoadBCP, INSERT, CTAS, and since spec 080 PR 1 UPDATE / DELETE / MERGE) — the sink and the scan feeding it share the ONE pinned connection. The per-table metadata queries (columns, PK, row count, table list) send the names as `sp_executesql` parameters, so one server plan serves every table (#334); since spec 076 the primary key rides in the same batch as the table's metadata, so a fresh table costs one round trip before its first row. Since spec 084 every metadata load computes a table's row count once per OBJECT (it used to sit beside the columns, evaluated per column row): a first touch is one batch of three result sets (object row, columns, keys, routed by ordinal); the bulk loads (preload, listing, `mssql_refresh_cache`; one function, `LoadObjectsAndColumnsLocked`) are objects / columns / keys, grouped on `object_id`, with the whole-catalog row counts from one `sys.dm_db_partition_stats` pass into `@rc` when unfiltered and permitted (`VIEW DATABASE STATE`; not on Fabric/Synapse, not in a transaction). Every load that publishes columns carries the rowid key, so a table entry is born with it (columns LOADED => `pk_loaded`, asserted) and nothing discovers it lazily.
- **DML**: an UPDATE / DELETE / INSERT … SELECT the remote-pushdown rewriter can write in T-SQL goes to the server whole as `SELECT * FROM mssql_dml(…)` (spec 080 PR 3c / 3d, `mssql_dml_pushdown`); the rest takes the paths below. The row-by-row INSERT / UPDATE / DELETE batches, INSERT … OUTPUT and the pushed DML read their response through ONE function, `mssql::ExecuteDmlBatch` (`dml/mssql_dml_execute.hpp`, spec 080 acceptance 7: five copies of the token loop before it; the staged path's #stage / JOIN statements, IDENTITY_INSERT and BEGIN / COMMIT still use `MSSQLSimpleQuery`): `mssql_query_timeout` per statement (it was a fixed 30 s; a pushed DML has none), 1 s slices that ask `ClientContext::IsInterrupted` (Ctrl-C cancels any of them; a read cut short by a signal is retried, not a timeout), the parse lever, the first ERROR as the cause, INFO tokens to the log, the socket drained to EOM after a server error, a desync, a timeout or an interrupt; a failed statement is a status, not an exception -- the caller words it and fails its statement. INSERT loads through `INSERT BULK` above `mssql_insert_bcp_threshold` rows (spec 062; staged in a `MSSQLStagedRows` buffer until the threshold decides, then the operator's `BulkLoadSession` on the pinned or a pool connection, parallel writers where locks allow) and as batched VALUES statements otherwise; UPDATE/DELETE use the rowid key (primary key, else a usable unique index) in VALUES JOIN statements up to `mssql_dml_stage_threshold` rows (held in `MSSQLStageSwitch` until the threshold decides), and past it -- and always for a table with no usable key, keyed by every column (spec 080 D3 rung 3: hidden virtual key columns at `MSSQL_KEYLESS_KEY_START`, `catalog/mssql_keyless_key.hpp`; refused by name unless the plan under the DML is projections over the table's own scan with every filter on the server and nothing volatile, and for a column that cannot be a key -- `IsRoundTripExactForKey`, shared with rung 2) -- through a session `#stage_<uuid>` filled by INSERT BULK on the statement's connection and ONE `UPDATE/DELETE … JOIN #stage` (`MSSQLStagedDml`, never batched; string key columns also matched by bytes; nullable ones by `IS NOT DISTINCT FROM` on 2022+ / Azure SQL, else `EXISTS (… INTERSECT …)`). A `DATETIME` key is compared in its own type (#358). The platform's DML forms are `DmlCapabilities` (spec 080 D0: host test, EngineEdition 6 = Synapse; Synapse refuses UPDATE/DELETE, its keys are NOT ENFORCED; Fabric, with no `UPDATE/DELETE … FROM … JOIN`, always stages and matches through `WHERE EXISTS` / a correlated `TOP (1)` subquery -- `join_by_subquery` -- not MERGE, whose 8672 would need a collation-folding DISTINCT). A MERGE whose source is in the catalog goes to the server whole since spec 080 PR 4a (`NodeWriter::WriteMerge`, `mssql_dml` kind 'merge'; T-SQL's shape only -- two WHEN MATCHED (UPDATE + DELETE, the first conditional), one NOT MATCHED INSERT, two NOT MATCHED BY SOURCE (UPDATE + DELETE, the first conditional), a trailing DO NOTHING dropped; a NOT MATCHED BY TARGET action is bound against the source alone and a BY SOURCE one against the target alone, as DuckDB binds them (`merge_forbidden_first_/last_`: an unqualified name skips the other side, a qualified one naming it is vetoed; USING (c) maps c to the side the rows have); no subquery in a MERGE expression, no join source, no identity column in the INSERT); every other MERGE is staged (PR 4b, `dml/merge/`): MSSQLOptimizer's **pre-optimize** hook (`PreOptimizeRoot`) replaces the binder's `LogicalMergeInto` with `MSSQLLogicalStagedMerge` (`mssql::RewriteMerge`) before DuckDB's optimizers take the join apart -- the join and the target's scan go, ON = the join's conditions + the filters the binder pushed onto the target's side, each action expression inlined through the binder's projection and split: a largest source-only part (any DuckDB function) becomes a `#src` column DuckDB computes under a projection over the untouched source, a part over no column is folded, what touches the target is written in T-SQL by FilterEncoder with a `ColumnResolver` for `[t].[col]` / `[s].[cN]` and `widening_casts` (an exact numeric widening cast as `CAST(… AS …)`), and the binder's assignment cast (integer / string) is dropped where the value reads the target; a source value compared directly with a target column is a like-target `#src` column (the target's type and collation, strings / binaries widened to MAX, a code-page char / varchar as nvarchar(max) so it compares in Unicode, rowversion as binary(8); a value between a temporal column's steps is rounded onto them, as the server compares), any other CTAS-typed (strings nvarchar(max) / varchar(max) COLLATE DATABASE_DEFAULT); a target column ON compares with the source must pass `IsRoundTripExactForKey`; the shapes are `CheckMergeShape`'s (shared with 4a). `MSSQLStagedMerge` creates `#src` by `SELECT … INTO … FROM (SELECT 1) d LEFT JOIN t ON 1 = 0 WHERE 1 = 0 UNION ALL …` (measured: through the join alone an identity column came out NOT NULL IDENTITY), fills it through `MSSQLSessionStage` (D3's stage, shared with `MSSQLStagedDml`), runs the MERGE through `ExecuteDmlBatch` with no deadline, drops `#src`, commits; an empty source sends nothing unless a BY SOURCE clause exists. Refused by name, nothing sent: ERROR, RETURNING, an identity column in the INSERT, a subquery, a per-row value in BY SOURCE, Synapse, and (`MSSQLCatalog::PlanMergeInto`) any MERGE with DuckDB's optimizer off -- there is no native MERGE for a catalog table. A table with no usable key binds (`GetRowIdColumns` returns none; UPDATE / DELETE are refused by name at planning, `PlanKeylessDml`), so a MERGE into it runs. The VALUES batches are sent as the rows arrive in a transaction too: UPDATE / DELETE / a staged MERGE count as sinks, so the scan feeding them is materialised, and each batch on the pinned connection holds the transaction's materialize lock (`MSSQLStatementConnection::LockPinned`); `RequireIdle` refuses a batch by name when the connection is still busy; the optimizer that materialises the scan is skipped under `SET enable_optimizer = false`, so `PlanUpdate` / `PlanDelete` look for an unflagged catalog scan of the same catalog under the DML when the connection is shared (`FeedsFromStreamingScan`) and then hold the rows until Finalize -- `defer_to_finalize` on the VALUES path, `hold_until_finalize` on the staged one (review of #423) (spec 080 PR 1; until then they deferred every batch to Finalize). UPDATE / DELETE … RETURNING go through the staged operator whatever the row count (spec 080 PR 2b): the JOIN statement carries `OUTPUT inserted.* / deleted.* INTO #out_<uuid>` (created like the stage), read back with `MSSQLColumnInfo::BuildReadExpression` through a `MSSQLResultStream` into the logical operator's types -- a DELETE's RETURNING chunk appends the table's virtual columns in `GetVirtualColumns()` order (the rowid, scalar or STRUCT, or rung 3's hidden key columns); refused by name without `output_into_table` / a stage (Fabric, Synapse) and for DuckDB's `capture_old_rows`. **An autocommit UPDATE / DELETE / MERGE commits and rolls back with DuckDB** (issue #451): it runs on its catalog as a transaction of one statement, as postgres_scanner / mysql_scanner run every DuckDB transaction -- the sinks' `GetGlobalSinkState` (and `mssql_dml`'s InitGlobal) call `ConnectionProvider::JoinStatementTransaction`, and so does every scan of that catalog at the top of its InitGlobal (`joins_statement`, set by MSSQLOptimizer -- DuckDB may initialise a join's build side or a MERGE's source before the sink, so whichever comes first pins; a pinned connection is recognised by identity, `IsPinnedConnection`, so an unmarked scan's pool connection still goes back), `MSSQLTransaction::IsStatementJoined` makes `IsInTransaction` / `GetConnection` / `MaterializeMutexFor` answer as in a transaction (one pinned connection, scans of that catalog materialised -- MSSQLOptimizer's `joining` catalogs), and `MSSQLTransactionManager::CommitTransaction` / `RollbackTransaction` end the server transaction (COMMIT / ROLLBACK read, not drained; no I/O under `transaction_lock_`; a server-refused ROLLBACK keeps the connection only when `@@TRANCOUNT` is 0). So an error after the write, Ctrl-C, or a result DuckDB aborts (QueryResult::Close before the query ended, DuckDB ef5b57f94ad) undoes it. An INSERT joins under `mssql_insert_use_bcp = false`, a CTAS under `mssql_ctas_use_bcp = false` (decided at planning: `MSSQLInsertConfig::join_statement_transaction`, `CTASConfig::use_bcp`); a COPY never. Error wording follows `MSSQLStatementConnection::InOpenTransaction` (an explicit transaction), not `IsPinned`. **Otherwise every DML statement is atomic in autocommit** (spec 062 W1c/W2, #344): one connection per statement (`MSSQLStatementConnection`), its batches bracketed in a server transaction by `mssql::LoadTransaction`, which captures the ENVCHANGE transaction descriptor a batch-sent `BEGIN TRANSACTION` answers with (every later request must carry it — error 3989 otherwise) and clears it at COMMIT/ROLLBACK. **An INSERT that names the identity column** (spec 077 W2) is bracketed on that same connection with `SET IDENTITY_INSERT … ON` before its first batch and `OFF` on every way out — COMMIT, Fail, the destructor — and a connection on which OFF was not confirmed is discarded rather than pooled; it stays on the statement path (tens of rows — loading many rows with their identity values is COPY's job, which keeps a source column named like the identity column). A NULL in a named identity column is refused before anything is sent: DuckDB hands `DEFAULT` and `NULL` to the extension identically. **INSERT … RETURNING** sends a bare `OUTPUT INSERTED` (`MSSQLReturningParser` keeps only the batch's LAST result set, so a trigger's own result set is not taken for RETURNING rows); refused with 334 beside an enabled trigger (a compile error: nothing ran, the statement's transaction intact), the batch is rebuilt from its kept literals (`MSSQLInsertBatch::row_literals`) as `SELECT … INTO [#mssql_returning_<uuid>]` / `INSERT … OUTPUT … INTO` it / `SELECT *` / `DROP` in one request, and `MSSQLBatchBuilder::UseOutputInto` builds the statement's later batches that way -- only where `DmlCapabilities::output_into_table` (SQL Server; issue #471). The table is typed by `MSSQLColumnInfo::BuildReturningExpression`, shared with the staged UPDATE / DELETE … RETURNING: the read expression, but rowversion as binary(8) (an OUTPUT cannot write a timestamp column) and char(n) as a trimmed NVARCHAR (the read's NCHAR(n) doubles a fixed width past the 8060-byte row). Not the default: a session table per batch measured 1.2 s for 10000 rows against 0.09 s bare.
- **DDL**: `CREATE TABLE IF NOT EXISTS` silently succeeds when table exists; `CREATE OR REPLACE TABLE` drops and recreates. Auto-TABLOCK enabled for new table creation (CTAS/COPY TO). Catalog DDL and CTAS run on a pool connection and autocommit, outside an explicit transaction (spec 057) — except on a pool of ONE connection (issue #380), where a CTAS in a transaction runs whole on the pinned connection (checks, CREATE, rows as INSERT statements) and rolls back with it, and so does any catalog DDL there (`MSSQLCatalog::ExecuteDDL`, issue #419: it used to wait out `mssql_acquire_timeout` for a second connection); on a pool of one in autocommit the optimizer materialises the scans of a catalog the plan sinks into (CTAS counts as a sink, like COPY and INSERT) as it does in a transaction, a raw `mssql_scan` / `mssql_scan_params` of it materialises at init the same way, and a COPY's / CTAS's bulk load keeps BCP but takes its connection on its FIRST chunk (`BulkLoadSession::DeferAdoption` / `AdoptDeferred`), after the source has given the connection back (review of #382: CTAS used to fall back to INSERT statements, and COPY and raw scans waited out the acquire timeout).
- **ORDER BY / TOP pushdown** (`MSSQLOptimizer`, opt-in `mssql_order_pushdown`): removes DuckDB's sort, so a key is pushed only when `MSSQLColumnInfo::OrdersLikeDuckDB()` holds — an allow-list (numeric, bit, date/time types, not `datetime2(7)`, which the codec reads as TIMESTAMP_NS and NULLs past 2262; no string, no nvarchar, binary, uniqueidentifier, json, sql_variant; #362) — or, under a LIMIT only, `OrdersLikeDuckDBAsBytes()`: a bounded UTF-8 `varchar` (not `char(n)`, stored padded and read trimmed; not MAX) ordered as `CAST(col AS varbinary(n))` (as text the server pads with spaces: `ab`+TAB before `ab`; as bytes the only residual is a trailing NUL tie; not sargable, hence LIMIT only). A string-valued function key, and a date part of a `datetimeoffset`, are never pushed. A partial key list pushes nothing (the DuckDB sort stays anyway). Filter pushdown maps no string function (`lower`/`upper`/`trim`/`length` run client-side: the server's case mapping is not DuckDB's, and a pushed `upper(x) = 'ẞ'` lost rows) and no date part of a TIMESTAMP WITH TIME ZONE. A LIKE (and `prefix` / `suffix` / `contains`) over a `char(n)` / `nchar(n)` column is sent as `RTRIM(col) LIKE …` (`MSSQLColumnInfo::IsBlankPadded`: the server matches the padded value, DuckDB the trimmed one it reads), in both writers, and a LIKE over a value computed from one (a CASE over it) is not pushed (FilterEncoder's `HoldsBlankPaddedColumn`, NodeWriter's `CheckStringBranch`: the server's value keeps the padding); a `money` / `smallmoney` operand of `+ - *` in the scan's filters goes as `CAST(col AS DECIMAL(19|10, 4))` (`ExpressionVocabulary::ArithmeticOperand`: the server's money arithmetic stays money and overflowed, 8115; NodeWriter takes no money operand, `KindOf`), and a DECIMAL constant compared with a money column that the money type cannot hold (`sm > 250000`, 8114) is declared as its own decimal (`IsMoneyValue`) (#653, review of #714). A nullable key whose NULL placement differs from the server's (NULL lowest) is pushed only under a LIMIT, with a leading `CASE WHEN k IS NULL …` key; a plain ORDER BY keeps DuckDB's sort. TOP N is not pushed while any non-optional filter stays client-side (the server would take N rows before it). A kNN -- `ORDER BY` a vector distance (`array_cosine_distance` and the others) of a float32 `vector(n)` column `LIMIT k` -- is pushed as `TOP (k)` by `VECTOR_DISTANCE` with DuckDB's TopN kept above the scan (spec 094 P1, DQ-2), rows outside the `norminf` guard ordered after every value; a filter on a distance goes as a superset the scan keeps above itself (`superset_where_clause`, D0; `pushdown/mssql_vector_distance`). So does a spatial predicate of a geometry / geography column and a constant (spec 094 P2, `FilterEncoder::EncodeSpatialPredicate`, `mssql_spatial_pushdown`; `&&` and the spatial extension's ST_Intersects ... ST_DWithin): the row's envelope against the constant's extent as four float parameters (a point by STX / STY, a geography in its planar form), no server index or exact method (DQ-3 (a), owner 2026-12-17), every method that refuses an invalid shape inside a scalar subquery (a CASE's WHEN in a WHERE is not short-circuited, measured). In a statement pushed whole (spec 094 P2b, `mssql_node_writer_spatial.cpp`) a spatial predicate is the server's method (STIntersects ... STRelate for covers, STDistance for ST_DWithin) over a column and a constant or two columns -- SRID-blind (the second rebuilt in the first's SRID), a geography planar, a curve / FullGlobe NULL (its WKB type), an invalid shape MakeValid()'d, both operands read in a derived table with no FROM (no alias captures a column), ST_Crosses vetoed and so is a predicate in an aggregate or a MERGE --, its boundary differences recorded (X4); only as a condition. Of the spatial functions (spec 094 P4, X5) the writer maps `ST_IsEmpty`, `ST_X` / `ST_Y` as values (the `division` flag: NULL on a non-point where DuckDB raises) and `ST_GeometryType` compared with its labels (the stored WKB type: `STGeometryType()` refuses an invalid shape); `ST_NumPoints`, `ST_Area`, `ST_Length` are vetoed. A spatial join's box (spec 094 P3) reaches the probe catalog scan as an optional `st_intersects_extent` dynamic filter -- the spatial extension's join pushes it; for core `&&` without it, `MSSQL_SPATIAL_JOIN_HINT` (`table_scan/mssql_spatial_join_hint.cpp`, inserted by `MSSQLOptimizer::OptimizeRoot` on the build side of an INNER / SEMI / RIGHT any-join, cleared per execution) does -- and `EncodeJoinFilters` renders it through the same arm. In a statement pushed whole (spec 094 P1b, `mssql_node_writer_vectors.cpp`) a distance is a result column -- NULL outside the guard, where DuckDB computes it over a hidden copy of the vector (`WrittenQuery::restored`, projected away by `MSSQLCatalog::VehicleFor`) -- or the ORDER BY key, in the server's order with no TopN (DQ-2); only at the statement's own node, never as an operand or in a condition. Spec 079's remote-pushdown writer uses the same predicate (D4) under **the ORDER BY rule** (owner, 2026-10-21): an ORDER BY whose keys the server orders as DuckDB goes wherever it is written -- nested as `ORDER BY … OFFSET 0 ROWS` (1033 without TOP / OFFSET), the bytes form and the NULL-placing CASE with no LIMIT too (not under DISTINCT: 145) --; a key it orders otherwise, when every key is a result column, leaves that node's ORDER BY and LIMIT / OFFSET to DuckDB above the vehicle (`SQLWriterOptions::sort_in_duckdb`, SELECT parts only; `WrittenQuery::sorted_in_duckdb`; `VehicleNodeFor`), and nested that node goes so while the statement around it stays in DuckDB. The writer breaks the bytes form's zero-padding tie with `DATALENGTH(col)` in the key's direction (`AppendBytesTieBreak`), in a window's and an aggregate's ORDER BY too; on Synapse (no OFFSET: `SQLWriterOptions::offset_fetch`) a nested ORDER BY with no LIMIT and any OFFSET are not pushed. The catalog scan's `mssql_order_pushdown` keeps its LIMIT-only bytes form, and with it the trailing-NUL tie. Every identifier the extension sends goes through `mssql::QuoteIdentifier` (`query/mssql_identifier.hpp`, self-contained); a name inside a string literal through `mssql::NVarcharLiteral` (`query/mssql_sql_params.hpp`).
- **Filter pushdown**: DuckDB filter expressions translated to T-SQL WHERE clauses. A DATE / TIMESTAMP / TIME constant SQL Server cannot hold (`'infinity'`, a year past 9999, `TIME '24:00:00'`; `codec::datetime::ServerHoldsTemporal`), or a FLOAT / DOUBLE NaN or infinity (no literal says one: `codec::ServerHoldsValue`, review of #766), is never pushed, `rowid =` included -- the filter runs in DuckDB, a join's filter is dropped -- and the BCP / RPC encoders refuse such a temporal value by name (a float's NaN / infinity goes as its bits, and the server refuses it: "returned invalid data for column", measured on 2025) (`BCPRowEncoder::RequireServerDay` / `RequireFiniteTimestamp` / `RequireServerTime`, and a 9999-12-31 value that rounds into the next day at the column's scale), as does the statement path's literal (`FormatSqlLiteral`); the error names the column (`ScatterChunk*` / `EncodeToBcp` add it, and since #460 so do the statement path's literals -- `MSSQLValueSerializer::Serialize(…, column)` for INSERT VALUES and the UPDATE / DELETE VALUES join -- and the parameters, `(parameter @d)`, and the `#stage` names the target's column through `BCPColumnMetadata::reported_name`, not its own `n0`; one helper, `codec::ThrowNamingColumn`). The three-byte day count used to wrap it: `'infinity'` to 1969-12-31, TIMESTAMP_NS `±infinity` to 2262-04-11 (#447). Function mapping for common string/date/arithmetic operations. Since spec 076 the constants are `@pN` parameters of `sp_executesql`, declared from the column's SQL Server type (`FilterEncoder::DeclarationForColumn`), and the statement text is one fixed string per filter shape; since spec 083 the call is a TDS RPC request with the values as typed parameters (`SqlParamSet::ExecuteSqlRequest`, encoded from the declared type through the BCP value encoders), not a `DECLARE …; EXEC sp_executesql` batch, whose outer text the server compiled on every call (0.26-0.29 vs 0.06-0.07 ms server CPU per scan). A declaration with no RPC encoding (CLR, alias, `sql_variant`), or a value its declared type cannot take, keeps the batch form for the whole call. `mssql_scan_parameterize_filters = false` restores literals. A constant compared with a `datetime` column is the 1/300 s tick that decides the comparison, declared `datetime` (`=` / `<>` / IN the tick read as it, `>` / `<=` the tick at or below, `>=` / `<` at or above; `DateTimeEncoding::DatetimeTickBound`, the inverse of the read's truncation), so a value read back finds its row (#426: 200 of 603 did); where no tick decides it, a datetime2 value on the right side of every datetime at any compatibility level (below 130 the server converts a datetime to datetime2 at the millisecond). A `datetime` column against anything but constants and other `datetime` columns -- a `datetime2` column, a CASE over it, a constant with it in its IN list -- is not pushed (`LossyOperandsPushable`). `time(7)` / `datetimeoffset(7)` are read with the 100 ns digit truncated (not one-to-one), so a comparison with a constant is rewritten over the range of stored values read as it (`TruncatedReadComparison`: `=` is `[c, c + 1 us)`, `>` is `>= c + 1 us`, `<=` is `< c + 1 us`; at the last microsecond `c + 1 us` is never sent -- `k <> k` / `k = k`), and against any other column they are not pushed. A `uniqueidentifier` (UUID) is ordered by the server's own byte groups and a `binary` / `varbinary` (BLOB) compared with the shorter value padded by zero bytes (`0x01 = 0x0100`; #639): a UUID's `=` / `<>` / IN are pushed and its ranges not, a BLOB's every comparison is pushed in DuckDB's terms -- `=` with the lengths pinned (`DATALENGTH(a) = DATALENGTH(b)`), a range with the lengths deciding a tie, IN as pinned equalities (`ServerComparisonOf` / `ComparisonSql` / `InSql`, the `rowid` of a binary key too) --, and the staged UPDATE / DELETE join pins a binary or string key column's length (`IsPaddedBinary`, `IsCharacterString`: the string's byte match through varbinary pads too; a table with no unique key can hold both values, a unique one cannot: 2627). Two string columns of known, different collations meeting in a comparison, IN or BETWEEN -- read through DuckDB's no-op casts, a CASE by its THEN / ELSE branches -- are the server's 468, and a CASE whose own branches are of two collations its 457: neither is pushed (`StringOperandsShareCollation`, #635; a constant, or an operand of no known collation such as a staged MERGE's `#src` column, refuses nothing), and a keyless UPDATE / DELETE filtered by one is refused by name. `TIME_NS` would keep the digit but on the 2.0 pin it neither compares with `TIME` nor takes INTERVAL / strftime / date_trunc, so `time(7)` stays `TIME`. **A join's filters** (`op.dynamic_filters`, told from the query's own `op.table_filters` by `BuildWhereClause`) go through `FilterEncoder::EncodeJoinFilters` instead (`join_filter_encoder.cpp`, spec 094 P0, `mssql_join_filter_pushdown`): a superset of the rows the join matches, which it re-checks -- IN / equality as written, a range only where the server orders as DuckDB (`SendsJoinRange`), a string's as its UTF-8 bytes (2019+), a prefix range's bounds; what cannot be a superset is dropped, never armed client-side. Never send a join's range under the column's collation (#758: a CI `varchar` lost rows).
- **DuckDB API (2.0 track, spec 069)**: main targets duckdb main only — `mssql_compat.hpp` (spec 051) is retired; 1.5.x compatibility lives on branch `duckdb-v1.5.5`. The 2.0 contracts that bit during migration and MUST be honored by new code: producers filling vectors call `DataChunk::SetChildCardinality` (vectors carry their own size; the deprecated `SetCardinality` sets only the chunk count and every consumer keyed on `Vector::size()` sees an empty vector); scalar functions that throw at runtime declare `SetFallible()`; writes go through `FlatVector::GetDataMutable`/`ValidityMutable` (checked in release — hoist out of row loops; the per-value `DecodeFromTds` bodies use the `*Unsafe` forms, justified in `specs/069-duckdb-v2-migration/bench-results.md`); every TableFilter handed to a `filter_pushdown` scan must be applied by the scan (DuckDB does not re-check — refused filters run client-side via the net in `table_scan.cpp`); `Identifier` stays at the DuckDB API boundary, internal metadata/TDS/SQL text remain `std::string`.

## Windows Build Support

- **ssize_t**: `src/include/tds/tds_platform.hpp` provides Windows-compatible typedef
- **MSVC**: `x64-windows-static-release` vcpkg triplet
- **MinGW**: `x64-mingw-static` triplet (Rtools 4.2, not 4.3 due to linker bugs)
- **CI**: Trigger Windows builds via Actions -> CI -> Run workflow -> Check "Run Windows build jobs"

## Debug Environment Variables

| Variable | Description |
|----------|-------------|
| `MSSQL_DEBUG=1..3` | TDS protocol debug level (1=basic, 3=trace) |
| `MSSQL_DML_DEBUG=1` | DML operation debugging (generated SQL, batch sizes, rowid values) |
| `MSSQL_TEST_BACKUP_STRICT_LAYOUT=1` | **Test-only** (spec 097): `mssql_backup_strict_layout`'s default true, so the backup SQL tests run under the chain walk (`make test-backup-strict-layout`, through `scripts/ci/run_sql_suite.sh`: selected by name, every file counted, issue #212; CI runs both layouts) |
| `MSSQL_TEST_BACKUP_READ_AHEAD=1` | **Test-only** (spec 097 task 4 part 2, task 5): `mssql_backup_scan` reads ahead (DuckDB's `ScanReadAhead`) for a local file too, as it does for a remote one, and so does a log tail read in order (`BoundFile::ReadInOrder`), so the backup SQL tests run through both (`make test-backup-read-ahead`, a CI lane; checked to take effect first). One switch, `ReadsAheadLocally()` |
| `MSSQL_TEST_BACKUP_BY_PAGE=1` | **Test-only** (spec 090 D11 step 1.5b): every table's recovery takes the by-page path (its records kept by page in DuckDB's buffer-managed memory, streamed back a bucket at a time, each page redone once) that only a table whose changed pages' states pass an eighth of `memory_limit` takes otherwise; `make test-backup-by-page` (a CI lane, checked to take effect first: a recovered scan logs "recovered by page") runs the backup SQL tests through it |
| `MSSQL_TEST_BACKUP_CD_ROUNDTRIP=1` | **Test-only** (spec 090 PR 4c): every CD record the backup scan and the system-table reader read is put in ROW form against its page's compression information, written back by `backup_cd_writer` (the CD record writer and the PAGE encoder recovery renders pages with) and compared with the stored bytes to its structural end (E26's prototype check); a difference is a FormatError naming the record and the byte. The oracle lane sets it on every version (`CdRoundTripChecked()`) |
| `MSSQL_COUNTERS=1` | Which way each UPDATE / DELETE went (`dml: pushed / staged / values_join`, spec 080), and per-stream and per-COPY performance counters **without** the logging that distorts them. Use this, not `MSSQL_DEBUG`, whenever a number is going to be quoted. `MSSQL_DEBUG>=1` still enables them for existing scripts, and says so next to the output — but its own logging runs inside the phases being timed: on read, level 2 `fprintf`s every token from inside the parse timer (`parse` measured 22 → 1133 ns/row and the socket wait collapsed, i.e. the numbers inverted); on write, the sink used to log per chunk and the logger flushes, inflating the client CPU it reported about 4×. `make counters-test` runs the SQL suite with them on, which is the only way the counter code path is exercised at all (issue #233 was a crash that lived there). |

## Extension Settings (SET in DuckDB)

The `mssql_*` settings, each with its default, its behaviour and the reason for it, are in
**`CLAUDE_SETTINGS.md`**. It is not loaded into a session, and it can fall behind: a setting with no row
there is still registered in `src/connection/mssql_settings.cpp`. Read it:
- before you add, rename or remove a setting, or change a default;
- before you change code that reads a setting, or code whose behaviour a setting switches;
- when a bug report, a test or a benchmark depends on what a setting does.

A PR that adds or changes a setting updates its row there in the same PR.

## ATTACH Options & Secret Parameters (Catalog Filters)

| Parameter | Type | Description |
|-----------|------|-------------|
| `schema_filter` | VARCHAR | Regex pattern to filter visible schemas (case-insensitive, partial match via `regex_search`) |
| `table_filter` | VARCHAR | Regex pattern to filter visible tables/views (case-insensitive, partial match via `regex_search`) |
| `transaction_isolation` (ADO.NET `TransactionIsolation`) | VARCHAR | Issue #331. Level of the server transaction a DuckDB transaction opens: `default` (unset: send nothing, as before), `read_uncommitted` / `read_committed` / `repeatable_read` / `serializable` / `snapshot` (sent as its own `SET TRANSACTION ISOLATION LEVEL` before BEGIN on the pinned connection), or `auto` (SNAPSHOT when `sys.databases.snapshot_isolation_state` = 1, probed at ATTACH in the collation query -- only for `snapshot`/`auto` off Fabric/Synapse, so everyone else's ATTACH query is unchanged; else nothing). Explicit `snapshot` on a database with it OFF is refused at ATTACH; Fabric Warehouse gets nothing (enforces snapshot); Synapse gets nothing and refuses explicit levels but `read_uncommitted`. **The reset does not clear the isolation level** (measured: SQL Server keeps it across `RESET_CONNECTION`), so a transaction that set one sends `SET ... READ COMMITTED` as its own statement after COMMIT / ROLLBACK -- appended to the ROLLBACK batch it is lost when the server already aborted the transaction (3960 update conflict, stale descriptor) -- and a connection whose level could not be put back is closed. SNAPSHOT makes a concurrently changed row an update conflict (3960) instead of a re-read; its readers are not blocked by a concurrent TABLOCK heap bulk load, READ COMMITTED readers are. |
| `default_schema` (ADO.NET `DefaultSchema`) | VARCHAR | Issue #322. The schema unqualified names resolve against (`db.table`, `USE db`, CTAS into `db.table`, COPY into `db.table` or `mssql://db/table`); empty = `dbo`, as before. The exact name as the server spells it (the catalog's schema lookup is case-sensitive). Not checked against the server at ATTACH -- a missing schema is named at its first unqualified use -- but an explicit default that `schema_filter` hides is refused at ATTACH (an unset `dbo` hidden by the filter is not: existing ATTACHes pairing such a filter with qualified names keep working). Trimmed; empty -- including an explicit `''` that clears a secret's value -- means `dbo`. Deliberately not `SCHEMA_NAME()`: SQL Server resolves unqualified names default-then-`dbo`, DuckDB has one default schema, so following the login's default would break unqualified references to `dbo` objects. |
| `preload` | BOOLEAN | Issue #324. `mssql_preload_catalog(name)` run by the ATTACH itself (`MSSQLCatalog::Preload`, shared with the function), which is where DuckLake's `METADATA_PARAMETERS` can reach it. A failure fails the ATTACH, because it was asked for. It is refused beside `lazy_validation true` and `catalog false`, with each contradiction named. |
| `skip_on_error` | BOOLEAN | Issue #752. DuckDB's listings of every catalog (`duckdb_tables()`, `duckdb_columns()`, SHOW ALL TABLES, information_schema, the binder's "did you mean") walk them in one loop (`Catalog::GetAllSchemas`) that one failure ends, so a catalog whose metadata could not be read failed them all. `MSSQLCatalog::ListGuarded` wraps the catalog's listings (`ScanSchemas`, `GetSchemasForScan`, a schema's `Scan`): an IO / connection error -- a server out of reach, a lost connection, but also a metadata query that failed (a lock wait, `Metadata query failed`) or an exhausted pool, which are IO errors too -- is rethrown naming the catalog, `DETACH` and this option; with it, logged as a WARNING once and the rest of the catalog's listing skipped for the query (`MSSQLBindAnchors::MarkListingFailed`, so an unreachable server is waited for once; what was listed before the failure stays). A statement that lists this catalog alone -- SHOW TABLES FROM it, `EXPORT DATABASE`, `COPY FROM DATABASE` -- cannot be told from the others inside the catalog and is skipped alike: it lists or copies what was read, with the WARNING. Never an interrupt, an internal error, or a failure in a transaction on the catalog's pinned connection (`ConnectionProvider::IsInTransaction`: an explicit one or an autocommit write's own, #451); a lookup by name (`SELECT … FROM db.dbo.t`) fails with the server's error either way. The outermost guard on a thread words it (`listing_guard_depth`): SHOW ALL TABLES fails on two threads at once. An ATTACH option only. |
| `remote_pushdown` | BOOLEAN | Spec 079 PR E2. The catalog's own answer to the remote-pushdown rewriter, over `mssql_remote_pushdown` (which it wins over for this catalog, read at ATTACH like the setting). The way DuckLake's `METADATA_PARAMETERS` -- ATTACH options, not settings -- turns pushdown off for a metadata catalog while the user's catalogs keep it. |
| `client_transcode` | BOOLEAN | `mssql_client_transcode` for this catalog only, over the setting, fixed at ATTACH (spec 092 D4). An ATTACH option only. |
| `datetime2_7_as` (ADO.NET `Datetime2_7_As`) | VARCHAR | `mssql_datetime2_7_as` for this catalog only (`'timestamp_ns'` / `'timestamp'`), over the setting, fixed at ATTACH (spec 093 D8). Also a secret parameter, a connection-string key and a URI parameter (`MSSQLConnectionInfo::datetime2_7_as`); the ATTACH option wins over them. Spec 093 T8c: also an option of `ATTACH … (TYPE mssql_backup)` and a `datetime2_7_as :=` parameter of `mssql_backup_scan` / `mssql_backup_catalog` / the change listing (the call's first). |
| `geometry_as` | VARCHAR | Spec 093 T5 (D6, DQ-45). What this catalog's `geometry` / `geography` columns are read as, fixed at ATTACH (`MSSQLCatalogStartup::geometry_as`, `ParseGeometryAs`; carried on `tds::ColumnMetadata::geometry_as` to the stream, the describe, sp_prepare's answer and the RETURNING parser): `'geometry'` (default) `GEOMETRY` / `GEOMETRY('OGC:CRS84')` for geography, the ISO WKB `codec/clr/ssclrt_wkb` decodes from the bare UDT bytes (Z / M kept, POINT EMPTY a NaN point), a curve or FullGlobe NULL with one WARNING per column per scan (counted in `SpatialColumnNotes::not_geometry` by the kernel -- the stager's `SpatialNotes` and the per-value path's --, not by `ChunkOutOfRange`, which is D8's alone; a value that is not MS-SSCLRT is NULL too, never an error, `malformed` with the first one's status and a WARNING of its own; both logged by `mssql::LogSpatialNotes`, the stream's and INSERT … RETURNING's, with no count: a streaming scan says it at the first chunk that meets one); `'wkb'` a `BLOB` of that WKB, the curves (8 - 10) and FullGlobe (126) included; `'native'` a `BLOB` of the stored MS-SSCLRT bytes, written back as they are (spec 093 T6; T5 refused it). A raw scan follows the catalog's. The kernel keeps one `WkbDecoder` per column-chunk (arrays reused; P / L a path of their own) and writes each WKB straight into the string heap. An ATTACH option only (no setting). Spec 093 T8: also an option of `ATTACH … (TYPE mssql_backup)` and a `geometry_as :=` parameter of `mssql_backup_scan` / `mssql_backup_catalog` / the change listing (the call's first; `backup_type_forms`: `TypeForms`, the record stager describes a CLR system type as the TDS path's UDT so the same HierarchyId / Spatial kernels decode it). |
| `spatial_validate` | BOOLEAN | `mssql_spatial_validate` for this catalog only, over the setting (spec 093 T6); COPY's `SPATIAL_VALIDATE` option wins over it. An ATTACH option only (`MSSQLCatalogStartup::spatial_validate`, `MSSQLCatalog::SpatialValidateOption`). |
| `native_types` | BOOLEAN | `mssql_catalog_native_types` for this catalog only, over the setting (which is GLOBAL), fixed at ATTACH; unset = the setting, read where it always was. An ATTACH option only (not a secret, connection-string or URI key). `MSSQLReportsNativeTypes(catalog)` asks the catalog's option first, so table entries, the scan's types, INSERT column types, remote-pushdown vehicle types (from the entry), `mssql_scan` / `mssql_scan_params` and the describe-cache key all follow it. For DuckLake's metadata catalog, whose catalog-load rows DuckLake reads with `Value::ToString`: an `MSSQL_VARCHAR(n)` value costs a cast lookup each (measured by mssql-ducklake: 400 CREATE TABLEs 45-56 s of DuckDB CPU with native types, 39 s without, postgres's level). |
| `min_connections` | BIGINT | Issue #324. The ATTACH form of `mssql_min_connections`, and it wins over the setting. A string (`'4'`) is accepted as well. |
| `lazy_validation` (or `LazyValidation`) | BOOLEAN | Skip the eager ATTACH-time TCP+LOGIN7 credential check. Default `false` (eager — wrong creds / unreachable host surface as ATTACH errors). Set `true` for container/orchestrator startup where the SQL Server may not yet be reachable; first query then pays the connection-establishment cost as in the pre-spec-047 behaviour. Bounded by `mssql_attach_validation_timeout`. Spec 047 FR-011. |
| `Encrypt` / URI `encrypt` / secret `encrypt` (VARCHAR; the BOOLEAN `use_encrypt` stays) | VARCHAR | Spec 098. `tds::EncryptMode`: `false` / `no` = `Off` (no TLS at all, the login cleartext; NOT the drivers' `Optional`, whose spelling is refused by name), `true` / `yes` / `1` / `mandatory` = `Mandatory` (the default: TDS 7.4, TLS inside PRELOGIN packets); EVERY OTHER WORD IS REFUSED when the options are parsed, an empty value, `on` and `off` too (until spec 098's last PR an unknown word was `Mandatory`, so `Encrypt=Strct` connected TDS 7.4 silently and `Encrypt=off` meant encrypted; the message names the accepted words and does not quote the value), `strict` = `Strict` (TDS 8.0: TLS on the socket before any TDS byte, ALPN `tds/8.0`, LOGIN7 `0x08000000`; SQL Server 2022+). One parser, `MSSQLParseEncryptMode`, for the string, the URI and CREATE SECRET; the secret's `encrypt` decides when given and contradicting `use_encrypt` is refused at CREATE SECRET. The mode travels as `tds::ConnectionSecurity { encrypt, tls }` through `MSSQLConnectionInfo::GetSecurity` -> `TdsConnection::SetSecurity`; `TdsConnection::EstablishSession` is the one place that decides the order of PRELOGIN and TLS, and `tds::DecideEncryption` (`tds/tds_encryption.hpp`, a table, DuckDB-free) what to do with the server's ENCRYPTION answer -- under strict nothing (2025 answers `ENCRYPT_NOT_SUP`, which Mandatory's rows would refuse). Strict + `TrustServerCertificate=true` is refused when parsed; there is NO fallback from strict to TDS 7.4 (a downgrade a network attacker could force). Its failures are worded by cause (`StrictHandshakeError`: silence = a server before 2022; a close = that, or no certificate configured for strict, errorlog 17821; a certificate that does not verify advises `SSL_CERT_FILE`, never `TrustServerCertificate`), and a TDS 7.4 client closed at its PRELOGIN is told about `Encrypt=Strict` (Force Strict Encryption). Measured in `specs/098-tds8-strict-pq-tls/measured/`: TDS 7.4 is TLS 1.2 on 2017-2025, strict on 2025 is TLS 1.3 when the client offers it (it takes strict on TLS 1.2 from a client that allows no more: strict alone guarantees no version, `TlsKeyExchange=pq` does) (and `X25519MLKEM768` once the server's TLS library has ML-KEM); 2022 on Linux took no strict connection. Connection string / URI / secret, not an ATTACH option. |
| `TlsKeyExchange` / URI `tlskeyexchange` / secret `tls_key_exchange` | VARCHAR | Spec 098 D6. A policy for the TLS key exchange: `any` (default), `pq`, or a colon-separated group list. **`pq` is three things, all needed** (`tds::ApplyKeyExchangePolicy` -> `TlsOptions`): `require_tls13` (a group list does not bind a TLS 1.2 key exchange that names no group -- a client offering only the ML-KEM groups completes a TLS 1.2 handshake on DHE-RSA or RSA key transport: measured, and pinned by `TestKeyExchangePolicy`), `groups` = `PQ_KEY_EXCHANGE_GROUPS` (offered: `X25519MLKEM768:SecP256r1MLKEM768:SecP384r1MLKEM1024:MLKEM768:MLKEM1024`), and `required_groups`, checked in `TlsImpl::Handshake` BEFORE it reports success (`TlsErrorCode::KEY_EXCHANGE_REFUSED`), so `EnableTls` cannot return true and no LOGIN7 can follow a handshake that did not meet it. `pq` needs `Encrypt=Strict` and any value needs TLS: refused when parsed (`tds::ValidateKeyExchangePolicy`, one function for the string, the URI and CREATE SECRET). A group list is the escape hatch for a device that drops a large ClientHello; since the review of #732 it is CHECKED too (`required_groups` = the list: the negotiated group must be one of it, OpenSSL's aliases for the NIST curves counted as one group, `CanonicalGroupName`), because unchecked a list the server shared nothing of fell, under TLS 1.2, to DHE or RSA key transport -- weaker than the default -- and connected; it raises no minimum version, which is `pq`'s alone (`KeyExchangePolicyError` tells the two apart by `require_tls13`). Failures are worded under the option's name (`KeyExchangePolicyError`); a group name OpenSSL does not know, and `pq` on a build against an OpenSSL below 3.5, are refused when the options are parsed (`MSSQLValidateTlsKeyExchange` -> `tds::CheckKeyExchangeGroups`, a throwaway `SSL_CTX`), so before anything is dialled; `TlsImpl::Initialize` asks again as a backstop, which is after the TCP connection and before any TLS byte. Not applied to the Azure AD token requests. Connection string / URI / secret, not an ATTACH option. |
| `ServerCertificate` / URI `servercertificate` / secret `server_certificate` | VARCHAR | Spec 098 D3. A file (PEM, or DER) holding the ONE certificate the server may present (SqlClient 5.1's option). It REPLACES the chain and name checks: `TlsImpl::Initialize` turns `verify_certificate` off when `TlsOptions::pinned_certificate_der` is set, and `TlsImpl::Handshake` compares the peer's DER with it byte for byte BEFORE reporting success (`TlsErrorCode::CERT_PIN_MISMATCH`, both SHA-256 fingerprints in the message, no advice to trust it), so no LOGIN7 follows a handshake with another server. It is how `Encrypt=Strict` -- which refuses `TrustServerCertificate` -- reaches a server whose certificate has no CA. **The file is read ONCE, when the connection info is built** (`MSSQLLoadServerCertificate` -> `tds::LoadCertificateFile`, at ATTACH), into `MSSQLConnectionInfo::server_certificate_der`: the pool's later logins compare against those bytes and never read the path again (a replaced file takes effect at the next ATTACH; a secret stores the path, not the certificate, and is read at ATTACH). Refused when parsed with `Encrypt=false` and with `TrustServerCertificate=true` (`MSSQLValidateServerCertificate`, one function for the string, the URI and CREATE SECRET); a file that cannot be opened or holds no certificate fails there too, by name. Since the review of #734: the path must be ABSOLUTE (a relative one and `~` are refused: a stored secret is read in every session, from any working directory); the file must hold exactly ONE certificate (several PEM blocks -- a bundle, a chain, a key beside it -- and DER followed by other bytes are refused, not read for the first); it is read through OpenSSL's file BIO (`BIO_new_file`, which takes a UTF-8 path on Windows; the system's reason in the message, 1 MiB cap), and on POSIX a path that is not a regular file is refused first (`stat`: a FIFO with no writer would block the ATTACH); the pin checks no validity dates; ADO.NET's spaced `Server Certificate` (and `Host Name In Certificate`) are the same keys; `SSL_OP_NO_RENEGOTIATION` is set on every TLS context. Live test on the strict lane only: `attach_server_certificate_live.test` (`MSSQL_TEST_SERVER_CERT`). `HostNameInCertificate` has no effect beside it. It applies to every routing hop, so a redirected server (Azure SQL, Fabric) fails it: for servers connected to directly. Connection string / URI / secret, not an ATTACH option. |
| `TrustServerCertificate` / URI `trustservercertificate` / secret `trust_server_certificate` | BOOLEAN | Spec 074. Default `false`: the server's certificate chain must validate against the platform trust store (Windows ROOT+CA, macOS keychain plus OpenSSL paths, Linux OpenSSL paths plus the distribution's CA bundle file -- `tds/tls/tls_ca_bundle`, Go's list, for the TDS tunnel and the Azure AD token requests alike: Azure Linux keeps no hashed links in /etc/ssl and verified nothing, spec 096's lab --; `SSL_CERT_FILE`/`SSL_CERT_DIR` override, and then no bundle is looked for) and its subject must match the host dialled, else the handshake fails with OpenSSL's reason and both ways out named. `true` accepts any certificate. Independent of `Encrypt` under `Encrypt=true` (the pre-074 alias and its "Conflicting values" error are gone); ignored under `Encrypt=false`; REFUSED beside `Encrypt=Strict` when the options are parsed, and overridden where the strict session is made (`StartStrictTls` sets `verify_certificate`), so no source of it can make an unverified strict session. Every test DSN in the Makefile **and** in `scripts/ci/integration_test.sh` (the CI lane's own copy of those defaults) carries `TrustServerCertificate=yes` -- except on the strict lane (`MSSQL_TEST_STRICT=1`, spec 098: every DSN `Encrypt=Strict`, the server's CA in `SSL_CERT_FILE`, `MSSQL_TEST_EXCLUDE_FILE=test/strict_lane_exclusions.txt`; a preset DSN that is not strict is refused there) --, and the CI smoke secret in `scripts/sql/smoke_test.sql` says `trust_server_certificate true`, because the docker server runs on its self-generated certificate. Connection string / URI / secret, not an ATTACH option. |
| `HostNameInCertificate` (ODBC `HostnameInCertificate`) / URI `hostnameincertificate` / secret `host_name_in_certificate` | VARCHAR | Spec 074. The name the certificate must carry when it differs from the address dialled (IP literal, SSH tunnel, alias). Empty = the host dialled; after a routing hop the routed host, unless set, in which case it applies to every hop (go-mssqldb). An IP literal is matched against iPAddress SANs. Ignored FOR VERIFICATION under `TrustServerCertificate=true`. Since spec 098 (question 10) it is also the SNI when set (go-mssqldb's rule), over the host dialled, the routed host and the Azure AD path's own name, under every Encrypt mode that has TLS. ONE rule for whichever name is sent (`SniHostName` in `tds_tls_impl.cpp`, RFC 6066): a DNS host name only -- no literal address (also not the one DIALLED, which used to go out as SNI), no `*` pattern, no trailing dot (dropped), ASCII, no NUL; a name that fails it is not sent, the caller's is tried, and with none there is no SNI. Carried by `tds::TlsOptions` inside `tds::ConnectionSecurity` through `TdsConnection::SetSecurity` (spec 098: the encryption mode travels with it) -- a setter, not a parameter on the three `Authenticate*` signatures. |
| `azure_tenant_id` (or `azure_tenant`) | VARCHAR | Tenant to acquire the Azure AD token against, overriding the tenant carried by the `azure_secret`. Registered as an MSSQL-secret parameter since spec 032 and **read by nothing** until 2026-08-14 (PR #264 review): with no override, `credential_chain` + `interactive` falls back to `AZURE_DEFAULT_TENANT` = `common` inside `azure_device_code.cpp`, so every interactive ATTACH in a single-tenant org authenticated against `/common/` with no way to say otherwise. `TENANT_ID` on the *azure* secret is not the way to do this — duckdb-azure rejects it on `provider='credential_chain'`. The value is part of the `TokenCache` key, so two tenants do not share a token. |
| `Application Name` / `ApplicationName` / `App Name` / `application_name` | VARCHAR | LOGIN7 `program_name` propagated to SQL Server (visible via `APP_NAME()` / `sys.dm_exec_sessions.program_name`). URI form uses spaceless `applicationname` query parameter; secret form uses `application_name` (canonical) or `applicationname`. Empty falls back to `"DuckDB MSSQL Extension"`; values longer than 128 chars are clamped client-side. Closes [issue #82](https://github.com/hugr-lab/mssql-extension/issues/82) (spec 047 FR-014). |

Available in: ATTACH options, ADO.NET connection strings (`SchemaFilter`/`TableFilter`), URI query parameters, and MSSQL secrets. ATTACH options override secret/connection string values. A boolean ATTACH option (`lazy_validation`, `catalog`, `order_pushdown`, `remote_pushdown`, `native_types`, `client_transcode`, `preload`, `spatial_validate`, `skip_on_error`) also takes a string — `'true'`/`'false'`, `'yes'`/`'no'`, `'1'`/`'0'`, DuckDB's own boolean cast — because DuckLake's `METADATA_PARAMETERS` is a `MAP(VARCHAR, VARCHAR)` and can send nothing else (issue #325); its `META_` options keep their own types (an INTEGER), which the same cast reads. So do `min_connections` (`'4'`) and `ATTACH … (TYPE mssql_backup)`'s `history`, `recovery`, `strict_layout`, `sweep`; a value the cast cannot read is refused naming the option. A NULL never reaches the extension: DuckDB's binder refuses it for every ATTACH option, and DuckLake writes a NULL of its map as `NULL::VARCHAR` (`test/sql/attach/attach_option_text_forms.test`).

## Extension Functions

The scalar and table functions, and `ATTACH … (TYPE mssql_backup)`, each with its signature, its
behaviour and the reason for it, are in **`CLAUDE_FUNCTIONS.md`**. It is not loaded into a session, and
it can fall behind: `duckdb_functions()` lists what is registered. Read it:
- before you add a function, or change one's parameters, result or behaviour;
- before you change code a function runs through (`mssql_scan*`, `mssql_dml`, the backup functions);
- when a bug report or a test depends on what a function does.

A PR that adds or changes a function updates its row there in the same PR.

Every scalar and table function is registered through `mssql::RegisterDocumentedFunction` (`src/mssql_function_docs.cpp`, issue #371), which gives it the description, examples and category `duckdb_functions()` reports, and names the scalar parameters in the signature. Those names are **API**: the binder matches named arguments against them (`mssql_exec(context := 'db', sql := '...')`), so renaming one breaks callers. `test/sql/mssql_function_docs.test` fails a function registered without documentation. A table function's positional parameters stay `col0`, `col1`, … in `duckdb_functions()`: DuckDB names them by position whatever the registration says.

## Azure AD Authentication

The extension supports Azure AD authentication for Azure SQL Database and Microsoft Fabric. Authentication is implemented using DuckDB's bundled **cpp-httplib** (with OpenSSL) for OAuth2 token acquisition (no Azure SDK or libcurl dependency).

**Supported methods:**
- **Service Principal**: Client credentials flow with tenant_id, client_id, client_secret
- **Azure CLI**: Uses `az account get-access-token` for developers with `az login`
- **Device Code Flow**: Interactive authentication for MFA-enabled accounts

**Implementation files:**
- `src/azure/azure_http.cpp` - HTTP client wrapper (single httplib compilation unit)
- `src/azure/azure_token.cpp` - OAuth2 token acquisition
- `src/azure/azure_device_code.cpp` - RFC 8628 device code flow
- `src/azure/azure_secret_reader.cpp` - Reads Azure secrets from DuckDB Azure extension
- `src/azure/azure_test_function.cpp` - `mssql_azure_auth_test()` function

See `AZURE.md` for user documentation.

## Integrated Authentication (Kerberos / SSPI)

POSIX Kerberos and Windows SSPI integrated authentication, shipped via spec 042.

**Supported credential modes (POSIX):**
- **CredCache** (default): uses `kinit` ticket from `KRB5CCNAME` / `/tmp/krb5cc_<uid>`. Works on Linux and macOS.
- **Keytab**: `krb5-keytabfile=/path/to.keytab` + `User Id=svc@REALM`. Linux only (MIT Kerberos extensions required).
- **Raw**: secret-only — cleartext passwords are **never** accepted from a connection string. Linux only.

**Implementation files:**
- `src/include/tds/auth/iauthenticator.hpp` — three-method interface (`InitialBytes` / `NextBytes` / `Free`), modeled on `microsoft/go-mssqldb`'s `integratedauth.IntegratedAuthenticator`
- `src/tds/auth/krb5_authenticator.{hpp,cpp}` — GSSAPI implementation (POSIX, compiled when `MSSQL_ENABLE_KRB5` is defined). All `gss_*`/`krb5_*` calls go through the runtime shim (spec 053).
- `src/tds/auth/gssapi_runtime.{hpp,cpp}` — **spec 053 (#161)**: lazy `dlopen`/`dlsym` loader for GSSAPI/krb5. On Linux the extension carries NO link-time (`DT_NEEDED`) dependency on `libgssapi_krb5.so.2`/`libkrb5.so.3`; the library is loaded on first `authenticator=krb5` use (thread-safe via `std::call_once`). Throws `Krb5RuntimeUnavailable` (names the missing `.so` + install package) when absent. macOS fills the table with direct `&gss_*` addresses (system framework, always present). CMake keeps the GSSAPI/krb5 include dirs but drops `target_link_libraries` on Linux.
- `src/tds/auth/winsspi_authenticator.{hpp,cpp}` — Windows SSPI implementation via `secur32.dll` Negotiate package (compiled when `MSSQL_ENABLE_SSPI` is defined; CMake auto-enables on `_WIN32`)
- `src/include/tds/auth/integrated_auth_strategy.hpp` — adapter wrapping `IAuthenticator` in the existing `AuthenticationStrategy` interface
- `src/tds/auth/auth_strategy_factory.cpp` — `AuthStrategyFactory::Create` dispatches `KRB5` / `WINSSPI` based on `info.auth_method`
- `src/tds/tds_connection.cpp` `AuthenticateIntegrated()` — SPNEGO continuation loop on `0xED` SSPI tokens
- `src/tds/tds_protocol.cpp` `BuildLogin7WithSSPI` + `BuildSSPIMessage` — LOGIN7 with `fIntSecurity` bit (0x80) + SSPI Message packet type 0x11
- `src/connection/mssql_pool_manager.cpp` `GetOrCreatePoolWithIntegratedAuth` — pool factory builds a fresh authenticator per connection so kinit-refreshed tickets are picked up
- `src/tds/auth/krb5_test_function.cpp` — registers `mssql_kerberos_auth_test(host[, port])` and `mssql_kerberos_auth_test_secret(secret_name)` scalar functions. Mirrors `mssql_azure_auth_test` for Azure; exercises `Krb5Authenticator::InitialBytes()` without connecting to SQL Server. Compiled with a no-op fallback so the functions are always registered (returns "compiled without Kerberos support" when `MSSQL_ENABLE_KRB5` is undefined).

**Test infrastructure:** `test/kerberos/` — self-contained docker-compose stack (KDC + SQL Server + test-client). No real Active Directory required:

```bash
cd test/kerberos
docker compose up -d --build
docker compose exec test-client /run-tests.sh
docker compose down -v
```

The test KDC's realm is `EXAMPLE.COM`, principal is `testuser@EXAMPLE.COM` (password `testpass`), SPN is `MSSQLSvc/sql.example.com:1433`. The test-client uses a multi-stage Dockerfile that builds the extension inside Linux, so the stack works on macOS hosts too.

**Platform matrix:**

| Platform | CredCache | Keytab | Raw | Status |
|---|---|---|---|---|
| Linux x86_64 / ARM64 | yes | yes | yes (secret only) | Phase 3 shipped |
| macOS ARM64 | yes | rejected at construction | rejected at construction | Phase 3 shipped |
| Windows x64 | yes (logon session) | n/a | n/a | Phase 4 shipped |

**Connection-string surface (verbatim from `microsoft/go-mssqldb`):**

| Key | Purpose |
|---|---|
| `authenticator=krb5` / `authenticator=winsspi` | Explicit form |
| `Trusted_Connection=yes` | pyodbc alias — resolves to `krb5` on POSIX, `winsspi` on Windows |
| `Integrated Security=SSPI` / `Integrated Security=true` | ADO.NET alias — same resolution |
| `krb5-configfile=/path/to/krb5.conf` | Per-connection krb5.conf override (Linux only, via cred_store `config` element) |
| `krb5-keytabfile=/path/to/file.keytab` | Selects keytab mode |
| `krb5-credcachefile=FILE:/path` | ccache override (Linux only, via cred_store `ccache` element) |
| `krb5-realm=REALM.COM` | Required for keytab when User Id lacks `@REALM` |
| `service_principal_name=MSSQLSvc/host:port` | Override default SPN derivation |

All also accepted on `CREATE SECRET` (with underscore naming: `krb5_keytabfile`, etc.).

**Key design decisions (do NOT re-litigate — these were settled during ultrareview):**
- Raw mode is **SECRET-ONLY**. The validator unconditionally rejects `Password` in any connection string when integrated auth is selected. Defends against cleartext passwords in connection-string logs.
- `User Id` requires either a keytab or a Password (in a secret). CredCache mode rejects bare `User Id` — was silently authenticating as the ambient ccache holder before fix.
- Default SPN form is `MSSQLSvc/<fqdn>:<port>` (canonical Kerberos principal-name form, matches AD default registration). `Krb5Authenticator` picks the `gss_import_name` name type based on whether the SPN contains `/`.
- No `setenv()` for per-connection overrides — uses `gss_acquire_cred_from` with cred_store elements (`ccache`, `config`). Thread-safe vs concurrent `getenv` on worker threads.
- macOS uses `GSS.framework` (Heimdal-derived subset) which lacks MIT extensions for keytab/raw modes; `Krb5Authenticator` constructor rejects those modes on macOS with a clear error pointing at the Linux container path.
- GSSAPI OIDs (SPNEGO, Kerberos, hostbased-service, krb5-principal-name) are **constructed inline** as `gss_OID_desc` literals — macOS's `GSS.framework` declares `GSS_C_NT_HOSTBASED_SERVICE` etc. as `extern gss_OID` in the header but does NOT export the symbols. Inline DER bytes avoid the link dependency on every platform.

See `Kerberos.md` for end-user documentation.

## Build Troubleshooting

### ODR (One Definition Rule) Errors on Linux

**Symptom:** Linux builds fail with "multiple definition of `duckdb::LogicalType::BIGINT`" and similar errors for constexpr static members.

**Root Cause:** DuckDB defaults to C++11. If the extension uses `target_compile_features(... cxx_std_17)`, it gets compiled with C++17 while DuckDB remains C++11. The different handling of `constexpr static` members (external linkage in C++11 vs inline in C++17) causes ODR violations when linking.

**What NOT to do in CMakeLists.txt:**
```cmake
# DO NOT USE - causes ODR errors on Linux when DuckDB is C++11:
set(CMAKE_CXX_STANDARD 17 CACHE STRING "..." FORCE)
target_compile_features(${EXTENSION_NAME} PRIVATE cxx_std_17)
```

**Correct Solution:** Don't force C++17 for the extension. Use DuckDB's default C++ standard (C++11) and avoid C++17-only features like structured bindings. The extension code should be compatible with C++11.

**Note:** This issue only manifests on GCC/Linux, not on Clang/macOS, because Clang is more lenient with ODR for constexpr static members.

## History

What past specs added and changed (the former "Recent Changes" and "Active Technologies" lists) is in
`CLAUDE_HISTORY.md`. It is not loaded into a session. Read it when you need to know which spec introduced
something or what an older spec did; add a finished spec's summary there, not here.


<!-- SPECKIT START -->
No single active spec: several are in progress at a time. See `specs/` and the open pull requests; each
spec's own `spec.md` holds its plan and decisions.
<!-- SPECKIT END -->
