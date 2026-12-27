#!/usr/bin/env bash
# Spec 085 task 10: regenerate the committed backup samples here, on SQL Server 2025 (the reader's
# first verified version), with test/backup/gen/generate.sh: a throwaway container, synthetic data
# only (spec 085 T4). The oracle lane runs the same generator on every version (spec 085 PR 2a).
#
# VERSION is 2025 or unset: the committed samples, their golden files and the SQL tests over them
# (test/sql/backup/) are 2025's, and the generator writes only what a version makes -- an older one
# would leave 2025's ZSTD backups beside its own sets. Another version goes to a directory of its
# own: OUT=/tmp/bak VERSION=2019 test/backup/gen/generate.sh. IMAGE (a newer 2025 image) is passed
# through; the comparison (make test-backup-golden, --expect-major 17) refuses one of another version.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
VERSION="${VERSION:-2025}"
if [ "${VERSION}" != 2025 ]; then
	echo "ERROR: the committed samples are SQL Server 2025's; VERSION=${VERSION} is refused here." >&2
	echo "       Generate another version elsewhere: OUT=/tmp/bak VERSION=${VERSION} test/backup/gen/generate.sh" >&2
	exit 1
fi
OUT="${HERE}" VERSION="${VERSION}" FIXTURES=samples "${HERE}/../../backup/gen/generate.sh"
# A database of its own, in a directory of its own (the samples' history globs *.bak, one database):
# a partition switched in from another table (spec 085 PR 4c-3, review of #580).
OUT="${HERE}/switch_in" VERSION="${VERSION}" FIXTURES=switch_in "${HERE}/../../backup/gen/generate.sh"
# Keys hard to match by, or changed in a step: the backup applier's (spec 089 task 13).
OUT="${HERE}/lake_keys" VERSION="${VERSION}" FIXTURES=lake_keys "${HERE}/../../backup/gen/generate.sh"
# One transaction held open across a full and a differential (spec 085 PR 5: D11's status, the log functions).
OUT="${HERE}/open_tail" VERSION="${VERSION}" FIXTURES=open_tail "${HERE}/../../backup/gen/generate.sh"
# A transaction open across a full on tables of every clustered key form: undo by key (spec 090 PR 4a, E27).
OUT="${HERE}/undo_keys" VERSION="${VERSION}" FIXTURES=undo_keys "${HERE}/../../backup/gen/generate.sh"
# Log backups whose log holds bulk-logged changes: a data stream in a log backup (E25).
OUT="${HERE}/bulk_logged" VERSION="${VERSION}" FIXTURES=bulk_logged "${HERE}/../../backup/gen/generate.sh"
# Minimally logged operations of every kind in a log chain across two fulls (spec 090 C3's speed-ups, PR 6).
OUT="${HERE}/chain_bulk" VERSION="${VERSION}" FIXTURES=chain_bulk "${HERE}/../../backup/gen/generate.sh"
# A full restored over its database between two fulls: a history break (review of #612).
OUT="${HERE}/history_break" VERSION="${VERSION}" FIXTURES=history_break "${HERE}/../../backup/gen/generate.sh"
# A column dropped and added again under its name, a table dropped and back after a RESTORE: the applier's (#851).
OUT="${HERE}/lake_identity" VERSION="${VERSION}" FIXTURES=lake_identity "${HERE}/../../backup/gen/generate.sh"
# CLR columns of every storage form: a Format.Native user type stored at a fixed offset as binary (spec 093).
OUT="${HERE}/clr" VERSION="${VERSION}" FIXTURES=clr "${HERE}/../../backup/gen/generate.sh"
# The CLR system types in every storage form, read by the TDS path's kernels (spec 093 T8).
OUT="${HERE}/clr_types" VERSION="${VERSION}" FIXTURES=clr_types "${HERE}/../../backup/gen/generate.sh"
# Sparse columns: the record's sparse vector, every type, ALTER ... ADD / DROP SPARSE, a column set (spec 086 PR 3).
OUT="${HERE}/sparse" VERSION="${VERSION}" FIXTURES=sparse "${HERE}/../../backup/gen/generate.sh"
# Changes at known points of a backup's copy, the backup written into a FIFO (review of #591: D11's status).
# Committed, so it must have caught its window (the lane's, regenerated, is compared as fuzzy whatever it
# caught): generate.sh fails rather than write one that did not.
OUT="${HERE}/tail_window" VERSION="${VERSION}" FIXTURES=tail_window TAIL_WINDOW_REQUIRED=1 \
	"${HERE}/../../backup/gen/generate.sh"
# Index pages emptied and freed inside a backup's copy, a TRUNCATE beside them, a rollback still under way at each backup's
# end (D11's status): 50000 rows, the fewest of those tried it outlasts them with (20000: ended; the oracle lane's: 300000).
OUT="${HERE}/undo_window" VERSION="${VERSION}" FIXTURES=undo_window UNDO_WINDOW_ROWS=50000 UNDO_WINDOW_REQUIRED=1 \
	"${HERE}/../../backup/gen/generate.sh"
# sql_variant of every base type in every storage form, a full and a differential (spec 093 T8b).
OUT="${HERE}/variant" VERSION="${VERSION}" FIXTURES=variant "${HERE}/../../backup/gen/generate.sh"
# datetime2(7) at TIMESTAMP_NS's edges and datetime2's, a temporal table, a full and a differential (spec 093 T8c).
OUT="${HERE}/datetime2" VERSION="${VERSION}" FIXTURES=datetime2 "${HERE}/../../backup/gen/generate.sh"
# SQL Server 2025's vector, float32 and float16, in every storage form, a full and a differential (spec 093 T8d).
OUT="${HERE}/vector" VERSION="${VERSION}" FIXTURES=vector "${HERE}/../../backup/gen/generate.sh"
# Spec 087 task 9: an encrypted backup and a TDE database's backups (uncompressed, compressed, and encrypted
# too), by test-only certificates committed with their keys (encryption_samples.sql names their password).
OUT="${HERE}/encryption" VERSION="${VERSION}" FIXTURES=encryption_samples "${HERE}/../../backup/gen/generate.sh"
# SQL Server 2025's json type: the E9 corpora in every storage form, changed in place, a full and a differential
# (spec 086 PR 6).
OUT="${HERE}/json" VERSION="${VERSION}" FIXTURES=json "${HERE}/../../backup/gen/generate.sh"
# xml in its stored MS-BINXML form: untyped and typed (a schema collection), every storage form, changed in place, a
# full and a differential (spec 086 PR 4).
OUT="${HERE}/xml" VERSION="${VERSION}" FIXTURES=xml "${HERE}/../../backup/gen/generate.sh"
# Clustered columnstore tables changed in a backup's tail, held as ddl_window's: restore mode recovers their delta
# stores, a REORGANIZE's and a bulk load's segments, an open transaction's rows (spec 090 PR 4).
OUT="${HERE}/columnstore_window" VERSION="${VERSION}" FIXTURES=columnstore_window "${HERE}/../../backup/gen/generate.sh"
# ROW-compressed tables changed in a backup's tail and by a transaction open at its end (spec 090 PR 4b, E26).
OUT="${HERE}/row_window" VERSION="${VERSION}" FIXTURES=row_window "${HERE}/../../backup/gen/generate.sh"
# A primary XML index REBUILT in a backup's tail, its nodes an internal table restore mode does not recover (#813).
OUT="${HERE}/xml_window" VERSION="${VERSION}" FIXTURES=xml_window "${HERE}/../../backup/gen/generate.sh"
# One database changed point by point under FULL recovery, a log backup at every point and a differential at some,
# transactions open across points: the change feed's chain (spec 089 PR 1a; spec 090's chain mode reads its logs).
OUT="${HERE}/chain" VERSION="${VERSION}" FIXTURES=chain "${HERE}/../../backup/gen/generate.sh"
# A chain's shapes: a copy-only log backup, a mid-chain full and its differential, a RESTORE starting a new recovery
# fork, a tail-log backup, a TRUNCATE in a transaction open across two log backups (spec 090 C4b).
OUT="${HERE}/chain_shapes" VERSION="${VERSION}" FIXTURES=chain_shapes "${HERE}/../../backup/gen/generate.sh"
# A tail-log backup of a damaged database (its data file gone): HasIncompleteMetaData (spec 090 C4b-2).
OUT="${HERE}/chain_damaged" VERSION="${VERSION}" FIXTURES=chain_damaged "${HERE}/../../backup/gen/generate.sh"
# Every index form and the keys spec 089 D4 picks, a full and a differential that changes keys (spec 089 PR 1b).
OUT="${HERE}/keys" VERSION="${VERSION}" FIXTURES=keys "${HERE}/../../backup/gen/generate.sh"
# Decimals in the vardecimal storage format, a log chain over them, and decimal defaults added over rows.
OUT="${HERE}/vardecimal" VERSION="${VERSION}" FIXTURES=vardecimal "${HERE}/../../backup/gen/generate.sh"
# xml under XML_COMPRESSION in every storage form, a full and a differential.
OUT="${HERE}/xml_compression" VERSION="${VERSION}" FIXTURES=xml_compression "${HERE}/../../backup/gen/generate.sh"
# Kinds of table no other fixture holds: ledger tables with a history, change tracking's and a Service Broker queue's
# internal tables holding rows, change data capture's tables (table_kinds PR 1a).
OUT="${HERE}/table_kinds" VERSION="${VERSION}" FIXTURES=table_kinds "${HERE}/../../backup/gen/generate.sh"
# A database under accelerated database recovery, aborted transactions' rows left on its pages, a full and a differential.
OUT="${HERE}/adr" VERSION="${VERSION}" FIXTURES=adr "${HERE}/../../backup/gen/generate.sh"
# Clustered columnstores of such databases; one whose column an aborted transaction dropped in a database of its own.
OUT="${HERE}/adr_columnstore" VERSION="${VERSION}" FIXTURES="adr_columnstore adr_columnstore_drop" "${HERE}/../../backup/gen/generate.sh"
# Log chains of such databases: the setting turned on and off, clustered columnstores, a full before the version cleaner.
OUT="${HERE}/adr_on" VERSION="${VERSION}" FIXTURES=adr_on "${HERE}/../../backup/gen/generate.sh"
OUT="${HERE}/adr_columnstore_log" VERSION="${VERSION}" FIXTURES=adr_columnstore_log "${HERE}/../../backup/gen/generate.sh"
OUT="${HERE}/adr_forget" VERSION="${VERSION}" FIXTURES=adr_forget "${HERE}/../../backup/gen/generate.sh"
OUT="${HERE}/adr_counts" VERSION="${VERSION}" FIXTURES=adr_counts "${HERE}/../../backup/gen/generate.sh"
# Rows that move between two states and rowsets a TRUNCATE empties or a SWITCH OUT takes, a full and a differential
# (spec 089 PR 1c).
OUT="${HERE}/moves" VERSION="${VERSION}" FIXTURES=moves "${HERE}/../../backup/gen/generate.sh"
# A database with a memory-optimized filegroup beside disk-based tables, a plain and a compressed full, a log backup
# and a differential (spec 101 part 2: its container a PH6S block of its own).
OUT="${HERE}/in_memory" VERSION="${VERSION}" FIXTURES=in_memory "${HERE}/../../backup/gen/generate.sh"
# A memory-optimized table with a clustered columnstore index, a compressed full the oracle lane does not restore.
OUT="${HERE}/in_memory_cci" VERSION="${VERSION}" FIXTURES=in_memory_cci "${HERE}/../../backup/gen/generate.sh"
# A differential whose base is the files' own backup, not the last full (diff_base.sql).
OUT="${HERE}/diff_base" VERSION="${VERSION}" FIXTURES=diff_base "${HERE}/../../backup/gen/generate.sh"
# Memory-optimized tables along a history: log backups, a differential, a second full, compressed (spec 101 part 2 step
# B-3). On 2022: 2025's server does not run In-Memory OLTP under emulation (an arm64 host).
OUT="${HERE}/in_memory_chain" VERSION=2022 FIXTURES=in_memory_chain "${HERE}/../../backup/gen/generate.sh"
# Data files and a memory-optimized filegroup added between a full and its log and differential backups (spec 101 E16).
OUT="${HERE}/added_files" VERSION=2017 FIXTURES=added_files "${HERE}/../../backup/gen/generate.sh"
OUT="${HERE}/added_mem" VERSION=2022 FIXTURES=added_mem "${HERE}/../../backup/gen/generate.sh"
OUT="${HERE}/added_reused" VERSION=2022 FIXTURES=added_reused "${HERE}/../../backup/gen/generate.sh"
# A data file of the full grown past its first PFS page's pages in the log only.
OUT="${HERE}/grown_file" VERSION=2017 FIXTURES=grown_file "${HERE}/../../backup/gen/generate.sh"
# Values stored off row changed every way, then a shrink (spec 085 PR 4c-3, the LOB tail).
OUT="${HERE}/lob_changes" VERSION="${VERSION}" FIXTURES=lob_changes exec "${HERE}/../../backup/gen/generate.sh"
