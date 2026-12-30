# Fuzzing the mssql-extension TDS wire layer

This extension speaks the Microsoft **TDS wire protocol natively**, in both
directions, and both directions are fuzzed here.

**Inbound** it parses **untrusted, attacker-controllable bytes**: a malicious or
MITM'd SQL Server feeds the client binary token streams, result-set tokens and
type/length fields; a rogue **SQL Browser** (UDP/1434) feeds datagrams. That
parsing surface is the classic bug target, and ASan is the whole oracle for it —
feed it garbage, see whether it reads out of bounds.

**Outbound** it *frames* values for the server, and that half needs a different
oracle. The inputs there are our own values, so ASan catches only the subset of
bugs that overrun a buffer. A declared length that disagrees with the bytes
written is memory-safe and silent: the client exits cleanly and the **server**
desyncs, or stores something truncated. Every framing bug this codebase has had
was of that shape — #489, the review of #490, #181, #91 — and all four were
found by reading code, because nothing automated could see them. So
`fuzz_bcp_encode` carries three explicit oracles of its own (below).

These harnesses drive the codecs directly (in-process, **no network, no real SQL
Server**) under **ASan + UBSan**.

Three modes:

- **Discovery (local, deep):** AFL++ with CmpLog/RedQueen + dictionary + parallel
  cores, in Docker on Linux. Finds new bugs.
- **Regression (CI, short):** ClusterFuzzLite per-PR — fuzz the changed code,
  replay the corpus, **fail on any new crash**.
- **Replay (anywhere, seconds):** `REPLAY=1` links `replay_main.cc` instead of a
  fuzzing engine, so a harness becomes an ordinary executable that replays a
  corpus and fails on the first crash. This is how the libduckdb-linked
  harnesses run outside a manual workflow — ClusterFuzzLite cannot afford a sanitizer build of
  DuckDB and the AFL++ container has no libduckdb — and it is the only way to
  build any harness with **Apple's toolchain, which ships no libFuzzer runtime**.

## Targets

| Harness | Entry point | Source | DuckDB-free? |
|---|---|---|---|
| `fuzz_browser_response` | `mssql::ParseBrowserResponse(const uint8_t*, size_t)` | `src/connection/instance_resolver.cpp` | ✅ standalone (PoC) |
| `fuzz_tds_tokens` | `tds::TokenParser::Feed` + `TryParseNext()` loop | `src/tds/tds_token_parser.cpp` (+ row reader, column metadata, types, utf16) | ✅ |
| `fuzz_utf16` | `tds::encoding::Utf16LEDecode`, `Utf16LEEncode` / `Utf16LEEncodeDirect` / `Utf16LEByteLength` | `src/tds/encoding/utf16.cpp` | ✅ (uses simdutf) |
| `fuzz_envchange_txn` | `tds::FindBeginTxnDescriptor` | `src/tds/tds_token_parser.cpp` | ✅ |
| `fuzz_login_response` | `tds::TdsProtocol::ParseLoginResponse` | `src/tds/tds_protocol.cpp` (+ packet, types, utf16) | ✅ |
| `fuzz_code_page` | `codec::code_page::DecodeToUtf8` / `DecodeToUtf16` / `DecodeValues` / `ExactUtf8Length` / `CopyAscii` / `DecodeToUtf8Block` (block by block, a lone lead carried: the whole input's bytes), each against the others | `src/codec/code_page/code_page.cpp` (+ the generated tables) | ✅ (simdutf for its UTF-8 / UTF-16 oracles) |
| `fuzz_row_stager` | `codec::staging::RowStager::StageRow` / `StageNBCRow` | `src/codec/staging/row_stager.cpp` | ❌ links libduckdb |
| `fuzz_returning_parser` | `INSERT … RETURNING`'s rows (spec 103 D1): `MSSQLReturningParser::TakeResult` over a COLMETADATA and rows, into the catalog types the input names -- the wire's own or any other. Two oracles: DuckDB's buffers are guarded and checked when they are freed, and the same rows through `RowStager` give the same values. Seeds: `gen_type_seeds.py` | `src/dml/insert/mssql_returning_parser.cpp`, `src/tds/encoding/type_converter.cpp` | ❌ links libduckdb |
| `fuzz_bcp_encode` | `codec::string::PlanColumn` + `ScatterVarBlock` vs `EncodeToBcp` | `src/codec/string_codec.cpp` | ❌ links libduckdb |
| `fuzz_backup_mtf` | `backup::WalkMtf` + `ReadBackupSet`, `WalkMtfTape` + `ReadMediaFields`, `WalkMtfDataSet`; spec 101: `WalkMtfSet` at positions 1-3 + `ReadBackupSet`, `LocateMtfSets` (the last block's filemark list, whatever it says) | `src/backup/` (spec 085, 101) | ✅ |
| `fuzz_backup_container` | the MSSQLBAK container: header, `WalkChain` / `OpenChainFromTail` (spec 101: of the first set and of a second, `LocateFilemarks` by position), `ReadSeekIndex`, `ReadContainerTape`, `ContainerStream`, and its page index both ways (`BuildPageIndex`: the gallop through the walked chain and trust_layout's resync search), `ReadPage`, `AllocationMap` | `src/backup/` | ✅ (ZSTD blocks to a copying decoder: zstd is fuzzed upstream) |
| `fuzz_backup_xpress` | `backup::XpressHuffmanDecode` (output size from the first two bytes) | `src/backup/backup_xpress.cpp` | ✅ |
| `fuzz_backup_deflate` | `backup::GzipDecode` (output size from the first two bytes): gzip members end to end, over libdeflate itself | `src/backup/backup_deflate.cpp` (spec 101) | ✅ |
| `fuzz_backup_page` | `BuildPassMap`, `BuildRankedPassMap`, `BuildPageIndex` (`Locate` / `ReadPage`, searches and their fallback), `AllocationMap`, a galloping `PassSearch`, over a pass expanded from 64-byte chunks tiled into units | `src/backup/` | ✅ |
| `fuzz_backup_catalog` | the catalog reader over up to 16 pages: `ReadBootPage`, `ReadIamPage`, FixedVar records through the bootstrap tables' literal layouts and the layouts their rows describe (`ForEachPageRow`, `DecodeRecord`), `AddBootstrapRow`, `BuildIndexes`, `BaseLayout`, `CheckBootstrapLayouts`, every value's accessor, `ParseSqlVariant`, `ModuleText`, and `ReadLobValue` over the same pages | `src/backup/` (spec 085 PR 2b) | ✅ |
| `fuzz_backup_lob` | values stored off row: `ParseOffRowPointer`, `WalkLob` assembled and map-only over up to 16 pages (the bytes handed over are the data nodes' records' bytes, covering the value in order; the nodes tile it as a tree; where the assembled walk succeeds the map-only walk agrees node for node and hands over no bytes), the value's `_mssql_lob` entry through `AppendLobMap` / `ParseLobMap`, and any map `ParseLobMap` takes written back byte for byte. Not fuzzed: the scan's UTF-16 block decode (`DecodeUtf16Block`, carrying a cut surrogate pair), which links DuckDB | `src/backup/` (spec 085 PR 3) | ✅ |
| `fuzz_backup_cd` | ROW-compressed (CD) records: `ReadCdRecord` (the header, the column count in both forms, the CD array, the cluster array checked against the short region, the long region with its per-cluster counts, the back pointer of a forwarded record), `CdRow::Read` over the layout (every value put in its uncompressed form: the sign-flipped integers, vardecimal, the trimmed floats, datetime, the padded types, SCSU), and `DecodeCompressedUnicode` / `DecodeVardecimal` over every stored value whatever its column | `src/backup/` (spec 086 PR 1) | ✅ |
| `fuzz_backup_log` | a backup's log tail (spec 085 PR 5): one log block (`RestoreSectorParity`, `ParseLogBlock`: the slot array, each record's header and bounds) and one MQTL stream (`LogTailCursor` over its blocks, a zero header its end), every record's row-log elements (`RowLogElements`), and D11's summary (`SummarizeLogTail`); spec 101 part 4: an MSTL block's range (`ReadLogRange`) and its units as one family and as two, read through `StripedLog` (whole, in pieces, by a tail cursor). Seeds: blocks of the committed samples' tails, and an MSTL with one unit of log.trn's log | `src/backup/` (spec 085 PR 5) | ✅ |
| `fuzz_vector` | a SQL Server vector(n) value (spec 093 T3): its bytes (`CheckValue`, `WidenElements`, `EncodeValue` -- an accepted value with finite elements encodes back to exactly its bytes, float16 included) and its JSON text (`ParseText` -- the column's count of elements, float16 round trips). Seeds: experiments V1, V2, V4 | `src/codec/sql_vector/` | ✅ |
| `fuzz_backup_page_ci` | PAGE compression (spec 086 PR 2): fuzz_backup_cd's input read as a PAGE rowset's page -- `ReadPageCompression` (the flags, the size, the anchor record within the record, the dictionary's count and ascending ends), every anchor value's and entry's bytes read, and every slot's `CdRow::Read` with and without that compression information (symbols, prefixes of one and two bytes, EMPTY as the anchor's value). Seeds: E23's measured pages | `src/backup/` (spec 086 PR 2) | ✅ |
| `fuzz_backup_versions` | a row's versions under accelerated database recovery: `VersionResolver::Resolve` over every slot of a page as a FixedVar, a CD or a LOB record -- the version tag of every kind, a difference's parts, rows of the version store on a second page and the ones they point to, a moved row's stub --, `PageHolds`, and the rebuilt record read again |
| `fuzz_backup_pvk` | a Microsoft PVK private key (spec 087), as `mssql_backup_key` reads one: `ReadPrivateKey`'s PVK path -- the header's lengths, the BLOBHEADER, RC4 under SHA1(salt ‖ password)[:16], the PRIVATEKEYBLOB's components into an OpenSSL RSA key -- with no password and with the seeds' (`password`). The magic is the harness's, so OpenSSL's own PEM / PFX parsers (fuzzed upstream; a PFX names its own PBKDF2 iteration count) are never reached. Seeds: a generated 1024-bit key, encrypted and not | `src/backup/backup_crypto.cpp` (spec 087) | ✅ (links libcrypto) |
| `fuzz_backup_keyblob` | the PLAINTEXTKEYBLOB an unwrap decrypts to (spec 087): `ReadPlaintextKeyBlob` (bType, version, aiKeyAlg, the key's length against its algorithm's), then `DecryptCbc` with the key over a block of the input. Seeds: a blob of each algorithm | `src/backup/backup_crypto.cpp` | ✅ (links libcrypto) |
| `fuzz_backup_enc_chain` | an encrypted MSSQLBAK container (spec 087): backup encryption (flags 5 / 7 / 0x87, blocks 0x31 / 0x33) and a TDE database's compressed backup (E4c: 0x2B / 0xAB / 0x2F, blocks 0x61 / 0x71, the DEK at 0x214, the label at 0x438) -- the header's key fields, `ChainStart`, the chain walked and from its tail (a seek index naming offsets inside its last block), the label, the data set with every block decrypted (both layers, the length on disk checked), MTF, the page index both ways and `ReadPage` with a page key (flag 0x0800 deciding). Fixed AES-256 keys (the seeds' blocks are encrypted with them); a copying decoder | `src/backup/` (spec 087) | ✅ (links libcrypto) |
| `fuzz_backup_cs_segment` | a columnstore segment of encodings 1-4 into its data ids (spec 088 task 2): `SegmentReader` -- a segment taken yields exactly its row count of ids (capped at 2^20 rows), a bit-packed run's ids equal a value-at-a-time reading of the same words, a refusal is a FormatError. Seeds: E5's segments and the columnstore fixture's (`fuzz/corpus/backup_cs_segment`) | `src/backup/columnstore/cs_segment.cpp` | ✅ |
| `fuzz_backup_cs_dictionary` | a columnstore's string dictionary (spec 088 task 4): `StringDictionary` -- plain and Huffman pages (blob types 1 / 2), the length prefix, the canonical code (Kraft sum exactly 1); a dictionary taken has its entries within what it decoded, under the bound, decodes the same twice, each entry a (max) value or refused; `StringSlots` of ids around its entries each an entry, the empty or the NULL slot, or refused. Seeds: E5's dictionaries and the columnstore fixture's (`fuzz/corpus/backup_cs_dictionary`) | `src/backup/columnstore/cs_dictionary.cpp` | ✅ |
| `fuzz_backup_cs_vld` | a columnstore segment of encoding 5 (spec 088 task 5): `VldReader` -- the head, RLE runs of both kinds, pages raw and MS-XCA compressed, fixed and variable width, canonical (a decimal(19) / (28) / (38)'s, the input's first byte) -- a segment taken reads its row count of values a chunk at a time, and the same again from its head alone through a source copying just the page asked for (ASan sees a read past it). Seeds: E5's segments and the columnstore fixture's (`fuzz/corpus/backup_cs_vld`) | `src/backup/columnstore/cs_vld.cpp` | ✅ |
| `fuzz_backup_cs_container` | a columnstore blob's container (spec 088 task 8, the review of #705's B4): `UnwrapBlob` -- its first word, the frame table, each frame's MS-XCA stream or raw bytes -- an unwrapped blob no larger than its bound or than its frames can make, the same twice, refused (never cut) under a smaller bound; seeds the fixture's wrapped blobs and `stored_two_frames` (two frames stored as they are, B5's incompressible values: the copy the fixture's small blobs never reach) | `src/backup/columnstore/cs_container.cpp` | ✅ |
| `fuzz_backup_in_memory` | a memory-optimized table's bytes (spec 101 part 2): a LOP_HK record's operations, a checkpoint file's rows and off-row pieces, a table's description and a row read through it, a value converted between two types -- what they point at lies in the input, a conversion gives the same twice and a fixed type its width |
| `fuzz_variant_envelope` | a sql_variant value's TDS envelope as a DuckDB VARIANT payload (spec 093 T1): `SplitTdsVariant`, `EncodeVariant` -- a value split is encoded or refused with a reason, its payload well-formed for its tag, a VARCHAR valid UTF-8. Seeds: experiment S1's values | `src/codec/variant/` | ✅ |
| `fuzz_hierarchyid` | a hierarchyid's MS-SSCLRT 2.2.2 bit string as its `ToString()` text (spec 093 T4, D5): `Decode` -- a value decoded is a path of integer labels, and `Encode` of that text gives back exactly the input (one encoding per value, padding included); past 892 bytes refused. Seeds: G2's server bytes and H1's shapes | `src/codec/clr/hierarchyid.cpp` | ✅ |
| `fuzz_ssclrt` | a geometry / geography value's MS-SSCLRT bytes as ISO WKB (spec 093 T5, D6): `ToWkb`, as geometry and as geography, with and without curves -- a refusal writes nothing; WKB written is read to its last byte by an ISO WKB walker (little-endian, one Z / M flag, each MULTI* its own member type, the curves and 126 only when asked for, collections within DuckDB's depth otherwise); the GEOMETRY form, when written, is the WKB form's bytes; the output within 16 bytes an input byte. Seeds: G1's stored values | `src/codec/clr/ssclrt_wkb.cpp` | ✅ |
| `fuzz_ssclrt_write` | a DuckDB GEOMETRY's ISO WKB as the MS-SSCLRT bytes SQL Server stores (spec 093 T6): `SsclrtEncoder`, as geometry and as geography (the input's first byte) -- a refusal on read writes nothing; a value is written into exactly `Size()` bytes, within a bound of the input; what it writes the read kernel takes as a GEOMETRY, and reading it back and writing it again gives the same bytes; an encoder kept across inputs answers as a fresh one. Seeds: G1's values' WKB and the fuzzer's regressions (`fuzz/corpus/ssclrt_write`); a column's records, the input among other values, are the values' own bytes | `src/codec/clr/ssclrt_write.cpp` | ✅ |
| `fuzz_binxml` | an xml value's stored MS-BINXML form rendered as the server's text (spec 086 PR 4): `RenderBinXml` -- a refusal says why and writes nothing; a rendering is whole UTF-16 code units within the 2^31 - 1 limit and a function of the bytes alone (rendered twice, equal). Seeds: values of the xml fixture (`fuzz/corpus/binxml`). |
| `fuzz_backup_record` | a user table's records through a layout the input gives (types, `sysrscols.ti`, offsets, null bits, bit positions, dropped / uniquifier / added-with-default flags) over one page: `ReadSlot`, `RowVarCount`, `ForwardedFrom`, `LocateValue` (every byte it names read, and required to lie in the page or the default), `FindSparseVector` (a sparse column's value inside the record's sparse vector, spec 086 PR 3), `DecodeRecord`, `FixedLength`, `KnownFixedXtype` | `src/backup/` (spec 085 PR 2d) | ✅ |

`fuzz_code_page` (spec 091) is in the default `TARGETS`, so it shares the per-PR
job's one fuzzing budget with the other default targets. Its oracles are the
module's own entry points checked against each other: valid UTF-8, nothing written
past the returned length + `STORE_SLACK` (a canary), stage 1 then UTF-16 → UTF-8
equal to the direct decode, `ExactUtf8Length` equal to the decode's length, and
`DecodeValues` over the input cut into 0–70-byte values (so both its NEON path and
its 16-byte path run on arm64) equal, value by value, to `DecodeToUtf8` of each,
laid out contiguously and summing to its return value. Replay locally:

```bash
c++ -std=c++17 -O1 -fsanitize=undefined -I src/include -I build/release/vcpkg_installed/arm64-osx/include \
  fuzz/fuzz_code_page.cc fuzz/replay_main.cc src/codec/code_page/code_page.cpp \
  src/codec/code_page/code_page_tables.cpp -L build/release/vcpkg_installed/arm64-osx/lib -lsimdutf \
  -o /tmp/fuzz_code_page && /tmp/fuzz_code_page <corpus-dir>
```

The three that link libduckdb are **not in the default `TARGETS`** and do not run in
the per-PR ClusterFuzzLite job: they read and write `duckdb::Vector`, and a sanitizer
build of DuckDB is far too heavy for a time-boxed lane. Build them against a libduckdb
that already exists, and run them in replay mode:

```bash
REPLAY=1 MSSQL_DUCKDB_INC=duckdb/src/include MSSQL_DUCKDB_LIB=build/release/src \
  TARGETS="bcp_encode row_stager returning_parser" fuzz/build.sh
DYLD_LIBRARY_PATH=build/release/src fuzz/out/fuzz_returning_parser fuzz/corpus/returning_parser
# Linux: LD_LIBRARY_PATH instead of DYLD_LIBRARY_PATH
```

`make fuzz-encode-replay` does that for all three (`fuzz_row_stager` over `tds_tokens`' corpus
too), and so does `ci.yml`'s Linux build on every pull request, without sanitizers. They share one
list of sources in `build.sh`. A libduckdb of a release build here holds this extension and would
supply, uninstrumented, whatever the list lacks; so the build fails when a harness takes a symbol of
ours from it. Discovery is the workflow "Fuzz row_stager (manual)", against a plain libduckdb.

`gen_type_seeds.py` writes the seeds of every width a wire type has and of its refused neighbours;
with `--matrix DIR`, every wire type into every catalog type (560 streams, not committed).

The backup harnesses (`backup_*`) are **not in the default `TARGETS`**, so the
per-PR ClusterFuzzLite budget stays the TDS layer's. Their corpora are written by `fuzz/gen_backup_seeds.cc`:
from the unit tests' builders, for `backup_record` the record forms E20 measured, and for
`backup_catalog` and `backup_record` pages of the committed sample
`test/data/backup/full.bak` (a real backup of a database of generated rows, made on a throwaway
instance) beside a built LOB tree, and for `backup_lob` every off-row form over synthetic text pages -- never a backup of a server whose data is not ours to publish
(spec 085 T4). `make fuzz-backup-replay` replays them; the Linux leak-check lane
(`scripts/ci/leak_check.sh`) replays them under ASan + LSan; the weekly ClusterFuzzLite UBSan run
(`ubsan-weekly` in `cflite-pr.yml`) fuzzes them beside the default targets, which it adds through
`.clusterfuzzlite/extra_targets` (read by `.clusterfuzzlite/build.sh` as `TARGETS_EXTRA`); local
discovery is `fuzz/run.sh <target>`, which builds a backup target, `variant_envelope`, `hierarchyid`, `ssclrt`, `ssclrt_write`, `json_binary` or `binxml` on its own (`fuzz/run.sh backup_lob 600 6`).
On macOS, where ASan hangs at the process's start, replay with `make fuzz-backup-replay FUZZ_REPLAY_SANITIZE=0`.

### `fuzz_bcp_encode`'s three oracles

ASan alone is not an oracle on the write path, so this harness checks the wire
format itself. Each oracle has been shown to fire by planting a canary in the
production code (and each canary reverted):

| Oracle | What it requires | The bug class it catches |
|---|---|---|
| **A. Framing** | the frame accounts for itself: a PLP value is an 8-byte UNKNOWN-length header, a 4-byte chunk length, that many payload bytes, a 4-byte terminator; the declared length equals `plan.lengths[r]` and the frame consumes exactly `plan.wire[r]` | **#489** — a declared length that disagrees with the bytes written. Needs no 2 GiB value to express |
| **B. Differential** | the row path and the columnar path produce **byte-identical** frames for every non-NULL row — which `string_codec.cpp` states as an invariant: *"the columnar path clamps during planning; this keeps the two producing the same bytes"* | **review of #490** — guards added to one path and not the other. The oracle does not care which path is wrong, which is the point |
| **C. Round trip** | the payload decodes back to a **prefix** of the source (a prefix, not equal: clamping to a bounded column is documented truncation, spec 057 §3g) | silent truncation where declaration and payload agree with each other and both are wrong; `Utf8PrefixForUtf16Limit` at a bound that falls inside a surrogate pair (**#91**) |

B and C are complements, not duplicates: a bug in a function **both** paths call
produces the same wrong bytes twice, so B passes and only C sees it. Verified —
the canary for C had to be placed in `Utf16LEEncodeValidDirect` and run against a
*non-ASCII* value, because for ASCII the columnar path takes `WidenAscii` instead
and B catches it first.

**What it found on its first campaign** (issue #496): a PLP value whose UTF-16
encode produced no payload was framed in **16 bytes** where the value ends at
**12**, leaving four stray bytes for the server to read as the next column or
the next token. Reduced from 6000 structured-random inputs to a **single `0xFF`
byte** into `nvarchar(max)`:

```
empty value     input=0 ->  12 bytes:  FE FF FF FF FF FF FF FF | 00 00 00 00
valid 'ab'      input=2 ->  20 bytes:  FE FF FF FF FF FF FF FF | 04 00 00 00 | 61 00 62 00 00 00 00 00
single 0xFF     input=1 ->  16 bytes:  FE FF FF FF FF FF FF FF | 00 00 00 00 | 00 00 00 00   <-- before
single 0xFF     input=1 ->  12 bytes:  FE FF FF FF FF FF FF FF | 00 00 00 00                 <-- after
```

`AppendNVarcharPlp`'s zero-guard tested the *input* length; only the encode
knows the *payload* length, and the converter for invalid UTF-8 emitted nothing
at all for an invalid or truncated lead byte (since spec 103 D7 it is a U+FFFD). Oracle A caught it because
a zero chunk length **is** the PLP terminator, so a 16-byte frame cannot account
for itself. Pinned by `TestPlpEmptyFrameIsTwelveBytes` in
`test/cpp/codec/test_string_codec.cpp` and by three seeds named
`nvarchar_plp_encodes_to_zero_*`.

**What it cannot do, stated plainly:** it cannot build the >2 GiB value #489 and
#490 needed, so it will not rediscover those two instances — it fuzzes their
class at reachable sizes. The 2 GiB arithmetic itself stays covered by the unit
tests on `PlanOneLength` / `PlannedNVarcharBytes` / `RequirePlpWireBytes`, which
drive it with plain numbers precisely because no test can allocate the value.

**Isolation finding:** the whole `src/tds/` parsing layer and
`instance_resolver.cpp` have **zero DuckDB includes** (`grep -L duckdb/`), so the
harnesses link a *minimal* set of `.cpp` files — they do **not** build or link
DuckDB. The only external dependency is **simdutf** (used by `Utf16LEDecode`),
which `build.sh` fetches as a pinned single-header amalgamation and compiles with
the same sanitizer flags. The existing extension build is untouched.

Each harness wraps the parser in `try/catch (const std::exception&)` — malformed
input is *expected* to throw and that is **benign**. Only an ASan/UBSan report or
a signal is a real bug; the harnesses never `catch(...)`, so a sanitizer abort
propagates and crashes the process.

## Priority audit targets

1. **TDS token-stream decoder** (`fuzz_tds_tokens`) — COLMETADATA → ROW
   type+length decoding. The main attack surface.
2. **`ParseBrowserResponse`** (`fuzz_browser_response`) — clean `(data,len)`
   seam, the pipeline PoC.
3. **ENVCHANGE transaction-descriptor scan** (`fuzz_envchange_txn`) — the
   manual `offset`/`token_len` loop (incl. `offset += token_len - 1`, a
   `uint16_t` underflow shape) was extracted from
   `mssql_connection_provider.cpp` into the pure, hardened
   `tds::FindBeginTxnDescriptor(data, len, out[8])` so it is fuzzable. The new
   version keeps `offset` monotonic and bounds every read by `len`; fuzzing
   confirms no server-advertised length causes an OOB or a hang.
4. **`Utf16LEEncodeDirect`** — `fuzz_utf16`, on input that need not be valid UTF-8.

## Build & run locally (Docker, Linux)

> Fuzz on Linux, not the macOS host. The image is multi-arch (runs natively on
> Apple Silicon).

```bash
# Build the discovery image (AFL++ + clang/LLVM)
docker build -t mssql-fuzz -f fuzz/Dockerfile .

# Run a campaign (CmpLog + dict + all cores). Findings persist on the host.
docker run --rm -it -v "$PWD/fuzz/findings:/repo/fuzz/findings" mssql-fuzz \
    fuzz/run.sh tds_tokens          # or: browser_response | utf16 | envchange_txn | login_response | code_page | backup_* | variant_envelope | hierarchyid | ssclrt | ssclrt_write | json_binary | binxml
#   fuzz/run.sh tds_tokens 600 4    # 600s/core, 4 cores
```

`fuzz/run.sh <target> [seconds] [cores]`:
1. builds the harness with `afl-clang-fast` (ASan+UBSan) **and** a `AFL_LLVM_CMPLOG=1`
   build (RedQueen — auto-solves magic-byte / length guards),
2. launches `cores` `afl-fuzz` instances (`-M`/`-S`) with `-c <cmplog>` and
   `-x fuzz/tds.dict`,
3. persists `fuzz/findings/<target>/fuzzer*/queue` (corpus) and `.../crashes`.

### Plain libFuzzer build (no AFL++)

`fuzz/build.sh` also produces libFuzzer binaries directly:

```bash
docker run --rm -it -v "$PWD:/repo" -w /repo aflplusplus/aflplusplus \
    bash -c 'CC=clang CXX=clang++ fuzz/build.sh && \
             fuzz/out/fuzz_browser_response -runs=1000000 fuzz/corpus/browser_response'
```

## CI regression (ClusterFuzzLite)

`.github/workflows/cflite-pr.yml` runs on PRs that touch the parsing surface or
`fuzz/`. For each sanitizer (`address`, `undefined`) it builds via
`.clusterfuzzlite/{Dockerfile,build.sh}` (which calls the same `fuzz/build.sh`),
fuzzes the **changed** code for 300s (`mode: code-change`), replays the seed
corpus, dedups, and **fails the PR on a new crash**.

## Triage

When a campaign produces a crash:

```bash
# Reproduce
fuzz/out/fuzz_tds_tokens <crash-file>

# Minimize (libFuzzer)
fuzz/out/fuzz_tds_tokens -minimize_crash=1 -runs=100000 <crash-file>
# …or AFL++:
afl-tmin -i <crash-file> -o min.bin -- fuzz/out/fuzz_tds_tokens

# Hexdump for the report
xxd min.bin
```

Report a real crash with: the crashing input (hex), the minimized repro, the
sanitizer stack trace, the `file:line` source location, and a one-line root cause.

## Layout

```
fuzz/
  fuzz_browser_response.cc   fuzz_tds_tokens.cc   fuzz_utf16.cc   fuzz_code_page.cc   …
  build.sh        # single shared builder (libFuzzer / AFL++ / ClusterFuzzLite)
  run.sh          # local AFL++ CmpLog campaign
  Dockerfile      # local discovery image (AFL++)
  tds.dict        # token/type/length dictionary
  corpus/<target> # seed inputs
.clusterfuzzlite/ # CI build image + build.sh (delegates to fuzz/build.sh)
.github/workflows/cflite-pr.yml
```
