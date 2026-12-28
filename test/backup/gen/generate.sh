#!/usr/bin/env bash
# Spec 085: generate backups of the synthetic database (samples.sql) on a CLEAN, throwaway SQL Server
# instance, with the golden RESTORE HEADERONLY / LABELONLY / FILELISTONLY of each beside it (spec 085
# T4: only synthetic data from an instance of our own).
#
#   OUT=/tmp/bak VERSION=2019 test/backup/gen/generate.sh     # an image of images.txt, by digest
#   OUT=/tmp/bak IMAGE=mcr.microsoft.com/mssql/server:2022-latest test/backup/gen/generate.sh
#   OUT=/tmp/bak FIXTURES=samples test/backup/gen/generate.sh  # samples.sql only (the committed set)
#
# FIXTURES (default "samples catalog partition files load fuzzy lob large rows dbcs cd page sparse names diffs clr_types tail_window ddl_window undo_window columnstore_window variant datetime2 vector backup_options json xml columnstore columnstore_more columnstore_rebuild columnstore_gated bulk_logged boot_change added_files added_mem grown_file chain_fulls chain_bulk chain_shapes chain_damaged undo_keys row_window page_window xml_window chain chain_open_ddl chain_tombstones chain_savepoint bulk_rows sets sets_many keys stripe_tail stripe_trunc init_over diff_base stripe_log_short moves vardecimal xml_compression table_kinds torn_page partial partial_parts file_diff file_logs versioned_chain iam_moves adr adr_versions adr_chain adr_on adr_columnstore adr_columnstore_chain adr_columnstore_bulk adr_forget adr_counts in_memory in_memory_alter in_memory_cci in_memory_chain always_encrypted schema_changes history_break lob_changes switch_in lake_identity lake_ddl lake_partitions lake_modes lake_history lake_keys lake_changes"; vector and json on 2025 only): samples.sql, the database of the
# committed samples; catalog.sql, the catalog fixture (spec 085 PR 2b); partition.sql, E7's partitioning
# database and more boundary types (PR 2c); files.sql, two data files and a second
# filegroup, then (files_remove.sql) a file emptied and removed (multi-page IAM chains, E19); load.sql, backups taken
# while load_workload.sql commits in the background (a live database: pass 2, a fuzzy tail, the file
# outgrowing its recorded Size); large.sql, data past one GAM interval (LARGE_ROWS rows of a page each,
# 530000 by default); rows.sql, the record forms of user tables (E20: version tags, forwarding, the
# uniquifier, ghosts, row-overflow, added columns of a partitioned table); dbcs.sql, varchar under the
# double-byte code pages (PR 2d); lob.sql, values stored off row in every form (PR 3: lob_full plain,
# lob_xpress compressed); cd.sql, ROW-compressed tables (spec 086 PR 1: cd_full plain, cd_xpress compressed); page.sql, PAGE-compressed ones (spec 086 PR 2: page_full, page_xpress); sparse.sql, sparse columns (spec 086 PR 3, E24: sparse_full, then sparse_changes.sql's sparse_diff, both
# compressed, paired as sparse_over; also committed under test/data/backup/sparse, made by its generate.sh); names.sql, a
# case-sensitive database whose tables differ only in case, and names with spaces, quotes, ] and dots (spec 085 PR 4b);
# fuzzy.sql, E3's controls under load (spec 085 PR 5: fuzzy_base, then fuzzy_full, fuzzy_xpress and fuzzy_diff
# taken while three sessions commit and one transaction stays open; fuzzy_over pairs the last with the first);
# bulk_logged.sql, log backups whose log holds bulk-logged changes, which carry the changed extents as a data stream
# (E25: bl_full, bl_log_bulk_copy, bl_log_bulk, bl_log; committed under test/data/backup/bulk_logged, made by its
# generate.sh); boot_change.sql, log backups across ALTER DATABASE's changes of the boot page's fields -- a
# compatibility level, a name, a collation, then the name and the level back (spec 090 C4: bc_full, bc_log_level,
# bc_log_name, bc_log_collation, bc_log_back, chained in chains.txt; committed under test/data/backup/boot_change, made by
# its generate.sh); chain_fulls.sql + chain_fulls_t.sql + chain_fulls_f2.sql, a log chain across two fulls, a
# transaction open across the second, a differential over it (spec 090 C3: cf_full1, cf_log1, cf_log2, cf_full2, cf_log3,
# cf_diff2, cf_log4, chained in chains.txt; committed under test/data/backup/chain_fulls, made by its generate.sh);
# sets.sql, files holding several backup sets, appended with NOINIT (spec 101 part 1: plain, compressed,
# striped and, on 2025, ZSTD media, each set by its position -- positions.txt --, the pairs as sets_*_over; committed
# under test/data/backup/sets, made by its generate.sh); sets_many.sql, 260 log backups in one file, more sets than its
# last SFMB lists (sets 1, 9 and 260 compared; not committed);
# stripe_tail.sql, a striped set's log tail (spec 101 part 4): a transaction held open across a full striped over two
# files, a compressed one over three and a log backup over two, after changes committed inside the tail -- a tail of
# about 1 MB over several small VLFs, every family holding units of each (run by default, its fulls compared under
# recovery; committed under test/data/backup/stripe_tail, made by its generate.sh); stripe_log_short.sql, a log
# backup over two files too short to give the second a unit of its log, which then holds MSTL blocks and no log stream
# (spec 101 part 4, oluies's review of #821; run by default); stripe_log_enc.sql, log backups over two files WITH
# ENCRYPTION under the committed sample certificate sample_enc_cert, one as short, one with units in both files (not
# run by default: the lane holds no key; both committed under test/data/backup/stripe_log, made together by its
# generate.sh); tde_tail.sql, a TDE database's log (spec 101 part 5): the same transaction held open, under
# the committed sample certificate sample_tde_cert, across a full, a compressed full and a log backup whose log runs
# from before TDE across its encryption scan (not run by default: the lane holds no key; committed under
# test/data/backup/tde_tail, made by its generate.sh on 2025);
# in_memory_tde.sql, a memory-optimized table of a TDE database, a plain and a compressed full under the same sample
# certificate, then a plain one after the DEK was regenerated and wrapped by the other, then a full and two log backups,
# in_memory_tde_c_*, checked against their RESTORE (not run by default; committed under test/data/backup/in_memory_tde);
# open_tail.sql, one transaction held open across a full and a differential (PR 5: open_tail_base, _full,
# _diff; not run by default; committed under test/data/backup/open_tail, made by its generate.sh); undo_keys.sql, tables
# of every key form, then one transaction on each held open across a full (spec 090 PR 4a: undo_keys_base, _full; run by
# default, compared in restore mode by compare_rows.sh's RECOVERY; committed under test/data/backup/undo_keys, made by
# its generate.sh);
# diffs.sql, a full and a differential over it after E2's changes (spec 085 PR 4c: diffs_full, diffs_diff and
# diffs_diff_xpress, paired in overlays.txt); schema_changes.sql, truncates, a shrink and a sliding window between a
# full and its differential (PR 4c-3: schema_full, schema_diff); lob_changes.sql, values stored
# off row changed in every form, then a shrink (PR 4c-3: lob_changes_full, lob_changes_diff, lob_changes_shrink; committed under test/data/backup/lob_changes, made by its generate.sh); switch_in.sql, a
# partition switched in with no shrink (PR 4c-3: switch_full, switch_diff; committed under test/data/backup/switch_in, made by its generate.sh);
# history_break.sql, a full restored over its database between two fulls (review of #612: break_before, break_after;
# committed under test/data/backup/history_break, made by its generate.sh);
# lake_identity.sql, a column dropped and added again under its name and type, and a table dropped, then back under its
# object id after a RESTORE of an earlier full (review of #851: li_full1, li_log1, li_full2, li_diff2;
# committed under test/data/backup/lake_identity, made by its generate.sh);
# lake_changes.sql, 58 schema changes, a table each (spec 089 PR 6: lc_full1 ... lc_diff5; not committed);
# lake_ddl.sql, the schema changes the applier turns into a lake table's DDL and the steps it compares rows at (spec 089
# PR 2c: ld_full1, ld_log2 ... ld_log5, ld_diff6; committed under test/data/backup/lake_ddl);
# lake_partitions.sql, the partition functions the applier proposes a lake table's partitioning from (spec 089 D12:
# lp_full1, lp_log2, lp_log3; committed under test/data/backup/lake_partitions);
# lake_modes.sql, what the applier's modes accumulate and retain keep -- deletes, a TRUNCATE, a SWITCH OUT, columns
# dropped, added again and of another type, tables dropped and moved -- (spec 089 PR 2d: lm_full1, lm_log2 ... lm_log6;
# committed under test/data/backup/lake_modes);
# lake_history.sql, what keep_history logs beyond lake_modes -- columns widened in a step the applier compares, a table and
# columns named as a history's -- (spec 089 PR 2d: lh_full1, lh_log2, lh_log3; committed under
# test/data/backup/lake_history); lake_keys.sql, keys hard to match rows by or changed in a step (spec 089 task 13;
# lk_full1, lk_log2, lk_log3; committed under test/data/backup/lake_keys);
# clr.sql, CLR columns of every storage form: a Format.Native user type (test/clr's assembly) stored at a fixed
# offset as binary, a user type past 8000 bytes, hierarchyid and geometry, uncompressed, ROW, PAGE and a heap
# (clr_full; not run by default; committed under test/data/backup/clr, made by its generate.sh); clr_types.sql,
# the CLR system types -- every geometry / geography form T5 reads, hierarchyid's -- in every storage form and
# off row (spec 093 T8: clr_types_full, then clr_types_changes.sql's clr_types_diff, paired as clr_types_over;
# 2025's committed under test/data/backup/clr_types); variant.sql,
# sql_variant of every base type in every storage form and off row, then variant_changes.sql's changes and a
# differential (spec 093 T8b: variant_full, variant_diff, paired as variant_over; 2025's committed under
# test/data/backup/variant); datetime2.sql, datetime2(7) at TIMESTAMP_NS's edges and datetime2's in every
# storage form, a temporal table, then datetime2_changes.sql's changes and a differential (spec 093 T8c:
# datetime2_full, datetime2_diff, paired as datetime2_over; 2025's committed under test/data/backup/datetime2); keys.sql,
# every index form sys.indexes lists and the keys spec 089 D4 picks, then keys_changes.sql's key changes and a
# differential (spec 089 PR 1b: keys_full, keys_diff, paired as keys_over; its indexes compared with the server's
# by compare_catalog.py; 2025's committed under test/data/backup/keys); moves.sql, rows that move between two states (heaps
# rebuilt, shrunk, identical rows, a row deleted while another takes its values, values off row, PAGE and ROW forms, a
# column widened) and rowsets a TRUNCATE empties (one past 128 extents) or a SWITCH OUT takes, then moves_changes.sql's changes, a log backup and a differential (spec
# 089 PR 1c: moves_full, moves_log -- the step's TRUNCATEs read from the log --, moves_diff, paired as moves_over; 2025's
# committed under test/data/backup/moves); table_kinds.sql, kinds of table no other fixture holds -- ledger tables (2022 on)
# with a history, change tracking's and a Service Broker queue's internal tables holding rows, change data capture's
# tables (table_kinds_full), then table_kinds_changes.sql's change-tracked rows set to themselves and a differential
# (table_kinds_diff, paired as table_kinds_over; 2025's committed under test/data/backup/table_kinds); torn_page.sql, a
# database under PAGE_VERIFY TORN_PAGE_DETECTION, some pages written before it was set (torn_plain, uncompressed, and torn_full), then
# torn_page_changes.sql's log backups and differential (torn_log1, torn_diff, paired as torn_over, torn_log2; 2025's
# committed under test/data/backup/torn_page); partial.sql, backups that leave data files
# out -- partial, filegroup and file ones, their differentials, two under an open transaction -- with whole ones at the same
# points (spec 101 E11: pa_*; 2025's committed under test/data/backup/partial); partial_parts.sql, partial backups and those that supply
# the read-only files they leave out, whole ones at the same points (spec 101 E12: pp_*; 2025's committed under
# test/data/backup/partial_parts); partial_parts_tde.sql, a TDE database's (pt_*; not run by default; 2017's committed
# under test/data/backup/partial_parts_tde); partial_fork.sql, such backups of two recovery forks with the same LSNs
# (pf_*; not run by default; 2022's committed under test/data/backup/partial_fork); file_diff.sql, differentials whose files have different
# bases (spec 101 E13: fd_*, fp_*; 2017's committed under test/data/backup/file_diff); file_diff_tde.sql, a TDE database's,
# its DEK changed between two (ft_*; not run by default; 2017's ft_small_* and ft_logs_* committed under
# test/data/backup/file_diff_tde); file_logs.sql, file and filegroup backups at different times, brought to one point by
# the logs (spec 101 E15: fl_*, under file_logs_open.sql's transaction from file_logs_backup.sql on; 2017's committed but
# fl_log_1 under test/data/backup/file_logs); torn_page_tde.sql, such a database under TDE, under the same sample
# certificate (not run by default; committed under test/data/backup/torn_page_tde); tde_regenerate.sql, a TDE database
# whose key change trace flag 5004 stopped half way, its pages under two DEKs (tde_regenerate_full, tde_regenerate_diff;
# not run by default; committed under test/data/backup/tde_regenerate); tde_2017.sql, compressed backups of a TDE database
# WITH MAXTRANSFERSIZE above 64 KB, whose container 2016 and 2017 write in a form of their own (t17_*; to be run on 2017,
# not run by default; committed under test/data/backup/tde_2017); versioned_chain.sql,
# a log chain under READ_COMMITTED_SNAPSHOT: deletes from heaps, a rollback, REORGANIZE, SHRINKFILE, a transaction open at
# a log backup's end (vc_full, vc_log1 to vc_log6; 2025's committed under test/data/backup/versioned_chain); iam_moves.sql,
# a log chain in which SHRINKFILE moves the IAM pages of tables on two data files (im_full, im_log1 to im_log4; 2025's
# committed under test/data/backup/iam_moves); adr.sql, a
# database under accelerated database recovery (2019 on): aborted transactions whose rows stay on the pages, rows,
# values off row and DDL (adr_full), then adr_changes.sql's and a differential (adr_diff, paired as adr_over; 2025's
# committed under test/data/backup/adr); adr_versions.sql, versions of rows adr.sql has none of -- a heap's moved rows,
# rows a transaction loads into an empty table and updates (adr_versions_full; 2019 on; 2019's committed under
# test/data/backup/adr_versions); adr_columnstore.sql, clustered columnstores of such a database (delete
# bitmaps, delta stores, a bulk load and DDL rolled back), a full and adr_columnstore_changes.sql's differential
# (paired as adr_columnstore_over); adr_columnstore_drop.sql, one whose column an aborted transaction dropped, which SQL
# Server itself cannot read afterwards (not run by default; 2025's of both committed under
# test/data/backup/adr_columnstore); adr_columnstore_chain.sql and adr_columnstore_bulk.sql, log chains of clustered
# columnstores under it, a table per case, the second's setting turned on, off and on and its loads under BULK_LOGGED;
# adr_columnstore_log.sql, a small chain of the first's forms (not run by default; 2025's committed under
# test/data/backup/adr_columnstore_log); adr_forget.sql, a full between an aborted transaction and the version cleaner
# (spec 090: ff_full, ff_log1, ff_full2, ff_log2, ff_diff, chained in chains.txt; 2025's committed under
# test/data/backup/adr_forget); adr_counts.sql, a log backup taken right after the version cleaner, whose records alone
# say how it changed the tables' row counts (an_full, an_log1, an_log2, chained; 2025's committed under
# test/data/backup/adr_counts); in_memory.sql, a database with a memory-optimized filegroup beside
# disk-based tables, then in_memory_changes.sql's changes, a log backup and a differential (spec 101 part 2:
# in_memory_full plain, in_memory_xpress compressed, in_memory_log, in_memory_diff paired as in_memory_over; every
# version; 2025's committed under test/data/backup/in_memory); in_memory_alter.sql, rows
# of several versions of their table -- ALTER COLUMN, ADD and DROP, in the checkpoint files and in the log's tail alone --,
# rows updated twice in it, keys of every length, then in_memory_alter_changes.sql's changes and a differential
# (in_memory_alter_full, in_memory_alter_diff, paired as in_memory_alter_over; every version, a_dates and a_late
# from 2022 on; 2022's committed under test/data/backup/in_memory_alter); in_memory_cci.sql, a memory-optimized table with a
# clustered columnstore index, a compressed full the oracle lane does not restore (review of #845: its RESTORE's
# recovery failed now and then on the lane's runners; 2025's committed under test/data/backup/in_memory_cci);
# always_encrypted.sql, columns under Always Encrypted (spec 101, E10): synthetic ciphertext loaded with bcp, copied into
# every storage form by always_encrypted_tables.sql, then always_encrypted_changes.sql's changes and a differential
# (always_encrypted_full, always_encrypted_diff, paired as always_encrypted_over; always_encrypted_mem_full, a
# memory-optimized table; 2025's committed under test/data/backup/always_encrypted);
# in_memory_chain.sql, memory-optimized tables along a history -- a full, five log backups, a differential, a second full
# (in_memory_chain_changes.sql; in_memory_chain_t.sql a transaction open across the first log backup) --, compressed (every
# version; 2022's committed under test/data/backup/in_memory_chain);
# added_files.sql, data files added between a full and its log and differential backups (spec 101 E16: small and growing, past
# the first PFS page, under a removed file's id, under BULK_LOGGED; af_full, af_log1 .. af_log5, af_diff, af_log6), and
# added_mem.sql, a memory-optimized filegroup added so (am_full, am_log1, am_log2, am_diff, am_log3), chained; every version,
# 2017's and 2022's committed under test/data/backup/added_files and added_mem;
# grown_file.sql, a data file of the full grown past its first PFS page's 8,088 pages in the log only (gf_full, gf_log1 ..
# gf_log4, gf_diff, gf_log5), chained; every version, 2017's committed under test/data/backup/grown_file;
# added_reused.sql, a file added under the id of one a partial base leaves out (ar_*; not run by default; 2022's committed
# under test/data/backup/added_reused);
# vector.sql, SQL Server 2025's vector (float32 and float16, at their edges and
# dimension limits) in every storage form and off row, then vector_changes.sql's changes and a differential
# (spec 093 T8d: vector_full, vector_diff, paired as vector_over; skipped before 2025, which has no vector;
# committed under test/data/backup/vector);
# columnstore.sql, clustered columnstore tables (spec 088: OPEN / COMPRESSED / TOMBSTONE rowgroups, a delete bitmap, a
# dropped column, a (max) column, COLUMNSTORE_ARCHIVE, two partitions, every non-string type under encodings 1 / 2 / 4
# beside its rows as a heap (cs_enc_*, spec 088 task 3), every string form under encoding 3 (cs_str, cs_str_local,
# beside cs_str_rows, task 4), encoding 5 (cs_vld beside cs_vld_rows, task 5); the background tuple mover held (trace
# flag 634); columnstore_full, compressed, with the server's
# rowgroups, segments and dictionaries from columnstore_golden.sql; every version (below 2022 rewritten by
# before_2022.py: GENERATE_SERIES, a UTF-8 collation); run by default since
# spec 088 task 8, compared in the oracle lane; committed under test/data/backup/columnstore);
# columnstore_more.sql, spec 088 task 8's cases (the review of #705): columns added after compression, a CCI beside
# B-tree indexes, incompressible (max) values past 64 KB, each beside its heap, then columnstore_more_changes.sql's
# differential (columnstore_more_full, columnstore_more_diff, paired as columnstore_more_over); every version; committed under
# test/data/backup/columnstore); columnstore_rebuild.sql, a clustered columnstore's schema events (spec 088 acceptance
# 8: a REBUILD of a partition and of a table, a heap made a columnstore and one made a heap, a TRUNCATE; none for a
# sliding window, a REORGANIZE, a rowstore's REBUILD), then columnstore_rebuild_changes.sql's differential
# (columnstore_rebuild_full, columnstore_rebuild_diff, paired as columnstore_rebuild_over); every version; committed under
# test/data/backup/columnstore); columnstore_gated.sql, the version matrix's gated cells (spec 088 task 8: an ordered
# clustered columnstore, 2022 on; json and vector in one, 2025; columnstore_gated_full, skipped below 2022, compared in
# the oracle lane, not committed);
# tail_window.sql, changes made at known points of a backup's copy -- the backup written into a FIFO this
# script reads, held in its first data pass and inside its second (review of #591: tail_window_full, compared
# with its RESTORE as compare_rows.sh's FUZZY; committed under test/data/backup/tail_window, made by its
# generate.sh, which sets TAIL_WINDOW_REQUIRED=1: a backup that missed its window fails, where the lane's
# only says so);
# ddl_window.sql, DDL in a backup's tail (spec 090 PR 2) -- held as tail_window's, ddl_window_hold.sql's DDL of each
# kind committed and rolled back inside the last data pass, ddl_window_open.sql's left open past its end
# (ddl_window_full, compared in restore mode as compare_rows.sh's RECOVERY; a table past 128 extents for a TRUNCATE's
# deferred drop unless DDL_WINDOW_DEFERRED=0 -- the sqlcmd variable DDL_DEFERRED --, as the committed
# test/data/backup/ddl_window is made: 20 MB with it);
# undo_window.sql, a rollback still under way at the backup's end, index pages emptied and freed and a TRUNCATE inside its
# last data pass, held as ddl_window's (spec 085 D11: undo_window_full, then undo_window_whole, a whole backup inside another
# rollback, once it undid the small tables; compared as compare_rows.sh's FUZZY and RECOVERY;
# UNDO_WINDOW_ROWS rows, 300000 by default; committed under test/data/backup/undo_window with 50000, UNDO_WINDOW_REQUIRED=1 refusing a set whose rollback ended);
# columnstore_window.sql, clustered columnstore tables changed in a backup's tail (spec 090 PR 4) -- held as
# ddl_window's: delta-store rows, a REORGANIZE, a rowgroup compressed directly, a delta store made, a delete bitmap's
# rows committed inside the last data pass, columnstore_window_open.sql's delta-store rows, bulk load and delete-bitmap
# rows left open past its end (columnstore_window_full, compared in restore mode as compare_rows.sh's RECOVERY); FULL
# recovery, or COLUMNSTORE_WINDOW_RECOVERY (SIMPLE: the segments minimally logged); every version (2017's
# syscsrowgroups, itself compressed, recovered by pass 1 since the ROW / PAGE redo; 2019 on before it); committed under
# test/data/backup/columnstore_window;
# row_window.sql, ROW-compressed tables changed in a backup's tail (spec 090 PR 4b) -- held as columnstore_window's:
# updates, ghosting deletes, inserts, a row inserted into its ghost's slot, rolled-back changes, page splits, a heap's
# rows forwarded, on tables of every key form, committed inside the last data pass, row_window_open.sql's left open
# past its end (row_window_full, compared in restore mode as compare_rows.sh's RECOVERY), then row_window_after, a full
# once that transaction ended (its RESTORE's rows, for the SQL test); every version; committed under
# test/data/backup/row_window;
# page_window.sql, row_window's scripts on PAGE-compressed tables (spec 090 PR 4c: :setvar WINDOW page_window and
# WINDOW_COMPRESSION PAGE, then :r row_window*.sql; the same case below) -- a split's moves in PAGE form after a
# Copy_CompressionInfo, Compress_Page and Reset_PageModCnt in the tail, inside the open transaction too, a heap's rows
# grown on pages with a CI and with none --; page_window_full compared in restore mode, page_window_after the RESTORE's
# rows; every version; committed under test/data/backup/page_window;
# xml_window.sql, a primary XML index REBUILT in a backup's tail (issue #813) -- held as row_window's: its nodes, an
# internal table restore mode does not recover, given new units there (unrecoverable read as copied: JudgeAsCopied),
# another's nodes changed by committed rows and by xml_window_open.sql's transaction, left open past the end, a third's
# untouched; xml_window_full compared in restore mode, xml_window_after the RESTORE's rows; every version; committed
# under test/data/backup/xml_window; ddl_window, columnstore_window, row_window, page_window and xml_window each made
# again when its backup missed its window, up to WINDOW_ATTEMPTS backups (default 3: window_again);
# chain.sql, spec 089 PR 1a's chain fixture: one database under FULL recovery changed point by point (chain_c00 ...
# chain_c14), a BACKUP LOG at every point and a differential over c00's full at c03, c06, c09, c10 and c14 --
# transactions open across points (T0's TABLOCK load at the full, T1 committed after c03, T2 rolled back after c09, T3
# a bitmap delete committed after c13), a heap rebuilt three times, a shrink, a heap's freed slots filled, a clustered
# columnstore's tuple mover; from c11 spec 090 chain mode's columnstore cases (097): a delete bitmap's first rows and a
# delta store made inside a log backup, a BULK_LOGGED window loading compressed rowgroups, a delta store open across
# four log backups -- so the change feed's check compares every pair of its data versions and spec 090's chain mode
# reads its log backups; every version; committed under test/data/backup/chain;
# chain_open_ddl.sql, a chain variant for spec 090's row counts (roborev job 3045 on #827): a transaction that
# REBUILDs a clustered table and a heap and TRUNCATEs a third open across a log backup and committed in the next, no
# automatic checkpoint between (trace flag 3505, this container's), so a version read over the redo stage of the one
# before it decides the counts that transaction set again; every version; committed under
# test/data/backup/chain_open_ddl;
# chain_tombstones.sql, clustered columnstores whose rowgroups a REORGANIZE merges in a log chain (spec 090 row counts, the
# review of #922): their tombstones there at one log backup, dropped by the next, under the same trace flag; every
# version; 2017's, whose log sets no later count of the delete bitmap, committed under test/data/backup/chain_tombstones;
# chain_savepoint.sql + chain_savepoint_t.sql + chain_savepoint_l1.sql + chain_savepoint_l2.sql, TRUNCATEs rolled back
# whole, and to a savepoint by a transaction open across a log backup (spec 090 C5's row counts, read at times inside the
# log backups by compare_rows.sh's STOPAT_CHAIN); every version; committed under test/data/backup/chain_savepoint;
# bulk_rows.sql + bulk_rows_t.sql + bulk_rows_l1.sql + bulk_rows_l2.sql, loads whose rows the log both holds one by one
# and counts in a LOP_HOBT_DELTA (spec 090 row counts): committed, rolled back whole and to a savepoint, failed, open
# across a log backup, with and without a checkpoint after them; every version; committed under
# test/data/backup/bulk_rows;
# encrypted.sql, spec 087's matrix -- backup encryption of every algorithm, compression and CHECKSUM, striped, a
# second certificate, a differential; TDE under AES_256 / AES_128, uncompressed and compressed (E4c), an encrypted
# backup of a TDE database, the DEK rotated; a tiny TDE database three ways -- with the certificates exported
# (<name>.cer / .pvk, enc_cert.pfx where the version writes one) and the PVK password in pvk_password (0600; this
# run's own, for the reader's secrets; not run by default: compare_info --keys reads it, compare_rows takes no secret yet);
# encrypted_blocksize.sql, encrypted and TDE containers at 4 / 16 / 64 KB blocks under the committed sample
# certificates (not run by default; a subset committed under test/data/backup/encryption/blocksize);
# encryption_samples.sql, the committed ones (spec 087 task 9: enc_sample, tde_sample, tde_sample_xpress,
# tde_sample_enc, tde_sample_enc_zstd, by test-only certificates committed with their keys and password; not run by default;
# committed under test/data/backup/encryption, made by its generate.sh);
# backup_options.sql, the options of BACKUP that may change the file's layout, one at a time (BLOCKSIZE of every
# size the server takes, MAXTRANSFERSIZE, BUFFERCOUNT, names, NO_CHECKSUM, a stripe, MIRROR TO, a differential and a
# log in 64 KB blocks, ZSTD's levels on 2025; the sets are msdb's, a refused one in backup_options.refused.txt);
# blocksize.sql, containers in 4 / 16 / 64 KB blocks (not run by default; committed under test/data/backup/blocksize);
# blocksize_512.sql, backups in 512-byte blocks, on a disk of such sectors made for it (a privileged container; not run
# by default; committed under test/data/backup/blocksize_512);
# bench_changes.sql, a benchmark of 10 million rows and differentials of 10k / 110k / 1.1M changes and an index rebuild
# (PR 4c-3: bench_full, bench_diff_*, each also compressed as *_x; not run by default). A fixture's backups come with the server's own catalog of them where it holds
# still (<set>.tables.txt / .columns.txt / .views.txt: catalog_golden.sql, run by golden() below).
#
# Writes into OUT: the backups, <set>.headeronly.txt / .labelonly.txt / .filelistonly.txt, sets.txt
# (one line per backup set: name|file[,file] -- what test/backup/compare_info.py reads), positions.txt (name|n: a set
# read by its position in files of several, spec 101; its HEADERONLY / FILELISTONLY taken WITH FILE = n),
# chains.txt (name|set,set,...: every set of one history -- a full, its differentials and log backups --, whose
# versions compare_rows.sh's RECOVERY_CHAIN restores one by one along the reader's paths, spec 090 C4) and server.txt (the server's version). What a version lacks is not generated: MS_XPRESS is asked for
# by name from 2022 (before, plain WITH COMPRESSION, the same algorithm), ZSTD from 2025.
#
# It starts a container of its own (CONTAINER, default mssql-bak-gen; refused if one of that name
# exists), with an SA password generated here and never printed or written to a file, and removes
# it however the script ends. Nothing else is touched.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
: "${OUT:?set OUT to the directory the backups go to}"
VERSION="${VERSION:-2025}"
FIXTURES="${FIXTURES:-samples catalog partition files load fuzzy lob large rows dbcs cd page sparse names diffs clr_types tail_window ddl_window undo_window columnstore_window variant datetime2 vector backup_options json xml columnstore columnstore_more columnstore_rebuild columnstore_gated bulk_logged boot_change added_files added_mem grown_file chain_fulls chain_bulk chain_shapes chain_damaged undo_keys row_window page_window xml_window chain chain_open_ddl chain_tombstones chain_savepoint bulk_rows sets sets_many keys stripe_tail stripe_trunc init_over diff_base stripe_log_short moves vardecimal xml_compression table_kinds torn_page partial partial_parts file_diff file_logs versioned_chain iam_moves adr adr_versions adr_chain adr_on adr_columnstore adr_columnstore_chain adr_columnstore_bulk adr_forget adr_counts in_memory in_memory_alter in_memory_cci in_memory_chain always_encrypted schema_changes history_break lob_changes switch_in lake_identity lake_ddl lake_partitions lake_modes lake_history lake_keys lake_changes}"
LARGE_ROWS="${LARGE_ROWS:-530000}"
if [ -z "${IMAGE:-}" ]; then
	IMAGE="$(awk -v v="${VERSION}" '$1 == v { print $2 }' "${HERE}/images.txt")"
	[ -n "${IMAGE}" ] || { echo "ERROR: no image for VERSION=${VERSION} in images.txt" >&2; exit 1; }
fi
CONTAINER="${CONTAINER:-mssql-bak-gen}"
DIR=/var/opt/mssql/backup/gen
mkdir -p "${OUT}"
OUT="$(cd "${OUT}" && pwd)"

if docker ps -a --format '{{.Names}}' | grep -qx "${CONTAINER}"; then
	echo "ERROR: a container named ${CONTAINER} exists; remove it or set CONTAINER." >&2
	exit 1
fi

# A password of our own, held in this shell's environment only: docker is given the variable's NAME
# (`-e NAME`, which docker reads from its own environment), so the value is on no command line.
SA_PASSWORD="Bk$(openssl rand -hex 16)!a1"
export MSSQL_SA_PASSWORD="${SA_PASSWORD}" SQLCMDPASSWORD="${SA_PASSWORD}"
# Spec 087: the master key's password and the exported keys' (encrypted.sql's $(MKPASS) / $(PVKPASS), which
# sqlcmd reads from its environment), this run's own; the PVK one is written beside the keys it protects.
MKPASS="Mk$(openssl rand -hex 16)!a1"
PVKPASS="Pv$(openssl rand -hex 16)!a1"
export MKPASS PVKPASS

echo ">> starting ${IMAGE} as ${CONTAINER}"
# Created, then started: the trap is set on the container we created (by its id, so a container of
# that name that is not ours is never removed), before a start that may fail.
# MSSQL_MEMORY_LIMIT_MB, when set, caps the server's memory (SQL Server's own variable): on a host whose Docker memory
# other containers hold, a server sized at 80% of it was killed mid-script (exit 137). Unset, as in CI: its default.
memory=()
[ -z "${MSSQL_MEMORY_LIMIT_MB:-}" ] || memory=(-e MSSQL_MEMORY_LIMIT_MB)
# blocksize_512's disk of 512-byte sectors is a loop device, which only a privileged container makes.
privileged=()
for fixture in ${FIXTURES}; do [ "${fixture}" != blocksize_512 ] || privileged=(--privileged); done
id="$(docker create --name "${CONTAINER}" -e ACCEPT_EULA=Y -e MSSQL_SA_PASSWORD ${memory[@]+"${memory[@]}"} \
	${privileged[@]+"${privileged[@]}"} "${IMAGE}")"
cleanup() { docker rm -f "${id}" >/dev/null 2>&1 || true; }
trap cleanup EXIT
docker start "${id}" >/dev/null

# The 2017 image ships the old tools (no -C: they do not check the certificate); later ones
# mssql-tools18, which do unless told -C (the container's certificate is self-signed). Which one the
# image has is asked inside the readiness loop, until one answers, as detect_sqlcmd in
# test/compat/mssql_version_matrix.sh does: `docker start` returns before `docker exec` necessarily
# sees the container's files, and a probe asked once, too early, finds neither and picks a path the
# image does not have -- every later call then fails and the wait below reads as a server that never
# started.
SQLCMD=()
find_sqlcmd() {
	local p
	for p in /opt/mssql-tools18/bin/sqlcmd /opt/mssql-tools/bin/sqlcmd; do
		if docker exec "${CONTAINER}" test -x "${p}" 2>/dev/null; then
			SQLCMD=("${p}")
			if [[ "${p}" == *tools18* ]]; then SQLCMD+=(-C); fi
			return 0
		fi
	done
	return 1
}
sql() {	# $@ = sqlcmd arguments
	docker exec -e SQLCMDPASSWORD -e MKPASS -e PVKPASS "${CONTAINER}" "${SQLCMD[@]}" -S localhost -U sa -b "$@"
}

echo ">> waiting for the server"
ready=0
for _ in $(seq 1 90); do
	if [ "${#SQLCMD[@]}" -gt 0 ] || find_sqlcmd; then
		if sql -Q "SELECT 1" >/dev/null 2>&1; then
			ready=1
			break
		fi
	fi
	if [ "$(docker inspect -f '{{.State.Running}}' "${CONTAINER}")" != true ]; then
		break
	fi
	sleep 2
done
if [ "${#SQLCMD[@]}" -eq 0 ]; then
	echo "ERROR: no sqlcmd in ${IMAGE}: neither /opt/mssql-tools18/bin/sqlcmd nor /opt/mssql-tools/bin/sqlcmd (or the container stopped first); its log:" >&2
	docker logs "${CONTAINER}" 2>&1 | tail -20 >&2
	exit 1
fi
if [ "${ready}" != 1 ]; then
	echo "ERROR: the server in ${IMAGE} did not start (asked through ${SQLCMD[0]}); its log:" >&2
	docker logs "${CONTAINER}" 2>&1 | tail -20 >&2
	exit 1
fi
# A plain redirect, its first line read afterwards: `| head -1` under pipefail can kill sqlcmd with
# SIGPIPE, and an empty or odd version would make the `-ge 17` tests below silently false (a failed
# test inside an `if` does not trip set -e), dropping the ZSTD sets with nothing said.
sql -h -1 -W -Q "SET NOCOUNT ON; SELECT CAST(SERVERPROPERTY('ProductVersion') AS varchar(32))" >"${OUT}/server.txt"
version=""
IFS= read -r version <"${OUT}/server.txt" || true
version="${version//[[:space:]]/}"
major="${version%%.*}"
if ! [[ ${major} =~ ^[0-9]+$ ]]; then
	echo "ERROR: the server's ProductVersion reads '${version}', not <major>.<minor>.<build>: no major version to choose the sets by" >&2
	exit 1
fi
echo "${version}" >"${OUT}/server.txt"
echo ">> server ${version}"

docker exec -u 0 "${CONTAINER}" mkdir -p "${DIR}"
# The server runs as mssql from the 2019 image on; the 2017 image runs it as root and has no such
# user, so there the directory is the server's already.
docker exec -u 0 "${CONTAINER}" sh -c "if id mssql >/dev/null 2>&1; then chown mssql '${DIR}'; fi"
docker exec -u 0 "${CONTAINER}" mkdir -p /tmp/gen
for f in "${HERE}"/*.sql; do
	# Spec 088 task 8: below 2022 the columnstore scripts' GENERATE_SERIES (and below 2019 their UTF-8 collation)
	# rewritten (before_2022.py), so their sets are made on 2017 and 2019 too; from 2022 on copied as they are, byte for
	# byte (the review of #765: not through python, its locale or its newlines). Not columnstore_window's (spec 090 PR
	# 4), written for every version as they are: no python on the host for them (the review of #765, after its
	# rebase). Nor columnstore_gated.sql (task 8's leftover), which runs from 2022 on only, its 2025 part dynamic SQL
	# that the rewrite would refuse (every script is copied, the ones not run too). Written straight into the
	# container, as clr_assembly.sql is (no file beside the fixtures; pipefail stops the run where the rewrite
	# refuses).
	rewrite=0
	case "$(basename "${f}")" in
	columnstore_window*.sql | columnstore_gated.sql) ;;
	columnstore*.sql) [ "${major}" -ge 16 ] || rewrite=1 ;;
	esac
	if [ "${rewrite}" = 1 ]; then
		python3 -I "${HERE}/before_2022.py" "${major}" <"${f}" |
			docker exec -i -u 0 "${CONTAINER}" sh -c "cat >'/tmp/gen/$(basename "${f}")' && chmod 644 '/tmp/gen/$(basename "${f}")'"
	else
		docker cp "${f}" "${CONTAINER}:/tmp/gen/$(basename "${f}")"
	fi
done
load_ciphertext() {	# $1 = database, $2 = a table of varbinary(max) columns, $3 = the one of encrypted columns it goes into
	# bcp sends varbinary for a column whatever it is declared as only with a format file, made of the source's; as
	# ae_loader, since a sysadmin is dbo, a user without ALLOW_ENCRYPTED_VALUE_MODIFICATIONS.
	docker exec -w /tmp -e MKPASS -e BCP="${SQLCMD[0]%sqlcmd}bcp" "${CONTAINER}" bash -c '
		set -e -o pipefail
		trust=(); [[ "$BCP" != *tools18* ]] || trust=(-u)
		run() { "$BCP" "$@" -S localhost -U ae_loader "${trust[@]}" <<<"$MKPASS"; }
		rm -f /tmp/ae.fmt /tmp/ae.dat
		run "$1.dbo.$2" format nul -n -f /tmp/ae.fmt
		run "$1.dbo.$2" out /tmp/ae.dat -n
		run "$1.dbo.$3" in /tmp/ae.dat -f /tmp/ae.fmt -b 1000 | tee /tmp/ae.log
		grep -q "120 rows copied" /tmp/ae.log' sh "$@" >"${OUT}/load.log" 2>&1 ||
		{ cat "${OUT}/load.log" >&2; echo "ERROR: the ciphertext of $1.dbo.$2 was not loaded" >&2; exit 1; }
	rm -f "${OUT}/load.log"
}
run_sql() {	# $1 = a script of /tmp/gen
	sql -v DIR="${DIR}" GEN=/tmp/gen LARGE_ROWS="${LARGE_ROWS}" DDL_DEFERRED="${DDL_WINDOW_DEFERRED:-1}" UNDO_ROWS="${UNDO_WINDOW_ROWS:-300000}" \
		LONG_TAIL_MB="${LONG_TAIL_MB:-256}" LONG_TAIL_ROWS="${LONG_TAIL_ROWS:-200000}" \
		CS_WINDOW_RECOVERY="${COLUMNSTORE_WINDOW_RECOVERY:-FULL}" WINDOW=row_window WINDOW_COMPRESSION=ROW \
		-s '|' -W -i "/tmp/gen/$1"
}
# A script whose backups the background version cleaner must not come before (accelerated database recovery): it wakes on its
# own, now and then in the second between the transactions and the last backup that needs them, and the script says so by one
# of two errors. The script makes its database again, so it is run again; any other error, and a third miss, fail the fixture.
run_sql_before_cleaner() {	# $1 = a script of /tmp/gen
	local attempt out status
	for attempt in 1 2 3; do
		status=0
		out="$(run_sql "$1" 2>&1)" || status=$?
		printf '%s\n' "${out}"
		[ "${status}" -ne 0 ] || return 0
		case "${out}" in
		*"the version cleaner came before"* | *"no aborted transaction is kept"*) ;;
		*) return "${status}" ;;
		esac
		echo ">> $1: the version cleaner came first (attempt ${attempt} of 3)"
		[ -z "${GITHUB_ACTIONS:-}" ] || echo "::warning::$1: the version cleaner came first on attempt ${attempt}"
	done
	echo "ERROR: $1: the version cleaner came first in every one of 3 attempts; generate it again" >&2
	return 1
}
# The server's own catalog of database $1 as set $2's backup holds it (run right after that backup,
# nothing changed since): $2.tables.txt / .columns.txt / .views.txt / .modules.txt / .indexes.txt, through catalog_golden.sql's
# :OUT. The path goes in whole, as ONE -v variable: in an :OUT path sqlcmd substitutes no variable
# :setvar defines, and of -v variables only the first ("$(DIR)/$(SET).x" kept "$(SET)" literally;
# measured, mssql-tools18 on 2022).
golden_query() {	# $1 = database, $2 = set
	sql -d "$1" -v OUTPREFIX="${DIR}/$2" -s '|' -W -i /tmp/gen/catalog_golden.sql
}
golden_files() {	# $1 = set: golden_query's files, among those copied out
	local kind
	for kind in tables columns views modules partitioning boundaries partitions schemas indexes; do extras+=("$1.${kind}.txt"); done
}
golden() {	# $1 = database, $2 = set
	golden_query "$1" "$2"
	golden_files "$2"
}
scalar() {	# $1 = a query answering one value
	sql -h -1 -W -Q "SET NOCOUNT ON; $1" | head -1 | tr -d ' \r'
}
# golden for a database under accelerated database recovery. A rollback leaves the row counts it changed as they were at
# its end, and a background task of the server, once a minute, puts them right: run between the backup and the golden, it
# made the two differ (measured on 2022: 1445 rows, then 1500, in the backup-oracle run of #905). $3 keeps the counts it
# saw just before its backup in tempdb.dbo.row_counts, one table for every such fixture -- they run one after another --
# (heaps and clustered indexes: a columnstore's are not compared);
# where they have changed since, $3 is run again.
steady_golden() {	# $1 = database, $2 = set, $3 = the script that made it
	local try changed
	for try in 1 2 3; do
		golden_query "$1" "$2"
		changed=$(scalar "SELECT COUNT(*) FROM tempdb.dbo.row_counts c FULL JOIN (SELECT p.* FROM [$1].sys.partitions p JOIN [$1].sys.tables t ON t.object_id = p.object_id JOIN [$1].sys.indexes i ON i.object_id = p.object_id AND i.index_id = p.index_id WHERE i.type IN (0, 1)) p ON p.partition_id = c.partition_id WHERE c.rows <> p.rows OR c.rows IS NULL OR p.rows IS NULL")
		if [ "${changed}" = 0 ]; then
			golden_files "$2"
			return
		fi
		echo ">> $2: ${changed} row counts changed after its backup (try ${try})"
		[ "${try}" = 3 ] || run_sql "$3"
	done
	echo "ERROR: $2: the server's row counts changed after its backup three times" >&2
	exit 1
}
sets=()
extras=()
overlays=()	# name|full set|differential set: what compare_rows restores as a pair
positions=()	# name|n: a set other than its files' first (spec 101: RESTORE's FILE = n), positions.txt
chains=()	# name|set,set,...: every set of one history, chains.txt (spec 090 C4)
# Spec 101 parts 4 and 5: $2's transaction held open in the background ($1_open.sql: 400 rows inserted into dbo.wide and
# 40 updated, then waiting), $1_backup.sql run while it waits, then the transaction let roll back; its program's output
# to a log in /tmp, shown when it did not run.
# With $3, a query of the transaction's own table, and $4, what it answers once every change is made.
hold_open() {	# $1 = fixture, $2 = database[, $3 = query, $4 = its answer]
	local ready="${3:-SELECT COUNT(*) FROM $2.dbo.wide WITH (READUNCOMMITTED) WHERE id > 1000 OR pad = 'open update'}"
	local want="${4:-440}"
	docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c '"$@" >/tmp/'"$1"'.log 2>&1' sh \
		"${SQLCMD[@]}" -S localhost -U sa -b -i "/tmp/gen/$1_open.sql"
	held_failed() {	# $1 = fixture, $2 = what went wrong
		echo "ERROR: the $1 fixture $2; its log:" >&2
		docker exec "${CONTAINER}" cat "/tmp/$1.log" >&2 || true
		exit 1
	}
	# Its 40 updates come after its 400 inserts: both made, the backups may start.
	local opened=""
	for _ in $(seq 1 60); do
		opened="$(scalar "${ready}" || true)"
		[ "${opened}" = "${want}" ] && break
		sleep 1
	done
	[ "${opened}" = "${want}" ] || held_failed "$1" "transaction did not make its changes in 60 s"
	run_sql "$1_backup.sql"
	local left=""
	for _ in $(seq 1 60); do
		left="$(scalar "SELECT COUNT(*) FROM sys.dm_exec_sessions WHERE database_id = DB_ID('$2') AND session_id <> @@SPID" || true)"
		[ "${left}" = 0 ] && break
		sleep 1
	done
	[ "${left}" = 0 ] || held_failed "$1" "transaction did not end 60 s after it was asked to"
}
# Spec 090: a window fixture (ddl_window, columnstore_window, row_window, page_window, xml_window) whose backup missed its
# window -- its last data pass checkpointed after the changes it was to hold in its tail began: the runner's timing, the
# fixture's own check says so -- is made again, its database too, before it fails: up to WINDOW_ATTEMPTS backups
# (default 3; a miss is seen now and then on 2019 / 2022 runners, main's lane too). The transaction the fixture left
# open across the backup's end is ended as the fixture ends it, its sessions waited out, its FIFO's files removed, and
# $1.sql run again (it drops and makes its databases). Test-only: WINDOW_FORCE_MISSES=n takes each such fixture's first
# n backups for misses, so the way back is run where the windows hold.
[[ "${WINDOW_ATTEMPTS:-3}" =~ ^[1-9][0-9]*$ ]] || { echo "ERROR: WINDOW_ATTEMPTS=${WINDOW_ATTEMPTS}: a number from 1" >&2; exit 2; }
[[ "${WINDOW_FORCE_MISSES:-0}" =~ ^[0-9]+$ ]] || { echo "ERROR: WINDOW_FORCE_MISSES=${WINDOW_FORCE_MISSES}: a number from 0" >&2; exit 2; }
window_again() {	# $1 = fixture, $2 = its database, $3 = its control database, $4 = its FIFO's name, $5 = the miss, $6 = attempt
	echo ">> $1: missed its window (attempt $6 of ${WINDOW_ATTEMPTS:-3}): $5; making it again"
	[ -z "${GITHUB_ACTIONS:-}" ] || echo "::warning::$1 missed its window on attempt $6: $5"
	sql -Q "UPDATE $3.dbo.phase SET n = 3" >/dev/null || true
	local left=""
	for _ in $(seq 1 60); do
		left="$(scalar "SELECT COUNT(*) FROM sys.dm_exec_sessions WHERE database_id IN (DB_ID('$2'), DB_ID('$3')) AND session_id <> @@SPID" || true)"
		[ "${left}" = 0 ] && break
		sleep 1
	done
	if [ "${left}" != 0 ]; then
		echo ">> $1: ${left:-unknown} sessions still in its databases after 60 s: ended"
		sql -Q "ALTER DATABASE $2 SET SINGLE_USER WITH ROLLBACK IMMEDIATE; ALTER DATABASE $3 SET SINGLE_USER WITH ROLLBACK IMMEDIATE" ||
			echo ">> $1: its sessions could not be ended" >&2
	fi
	# The attempt's logs go too: a later failure shows its own.
	docker exec "${CONTAINER}" rm -f "${DIR}/$4.fifo" "${DIR}/$4.h1" "${DIR}/$4.g1" "${DIR}/$4.h2" "${DIR}/$4.g2" "${DIR}/$1_full.bak" \
		"/tmp/$1_open.log" "/tmp/$1_backup.log"
	run_sql "$1.sql" || { echo "ERROR: the $1 fixture could not be made again after it missed its window ($5)" >&2; exit 1; }
}
for fixture in ${FIXTURES}; do
	if [ "${fixture}" = large ]; then
		# Its 4.4 GB data file beside the others' databases and backups is close to a runner's disk:
		# the databases whose backups are made go first (the backups stay).
		sql -Q "IF DB_ID('bak_load') IS NOT NULL DROP DATABASE bak_load; IF DB_ID('bak_files') IS NOT NULL DROP DATABASE bak_files" >/dev/null
		df -h / || true
	fi
	if [ "${fixture}" = clr ]; then
		# The user CLR types' assembly (test/clr/build.sh), trusted by its SHA-512 and created in the database
		# clr.sql makes: a script of its own, which clr.sql reads with :r (10 KB of hex in no command line),
		# written straight into the container (no file beside the fixture).
		hex="$(tr -d ' \n' <"${HERE}/../../data/clr/mssql_test_udt.dll.hex")"
		printf "DECLARE @b varbinary(max) = 0x%s;\nDECLARE @h varbinary(64) = HASHBYTES('SHA2_512', @b);\nIF NOT EXISTS (SELECT 1 FROM sys.trusted_assemblies WHERE hash = @h) EXEC sys.sp_add_trusted_assembly @h, N'mssql_test_udt';\nCREATE ASSEMBLY MssqlTestUdt FROM @b WITH PERMISSION_SET = SAFE;\n" \
			"${hex}" | docker exec -i -u 0 "${CONTAINER}" sh -c 'cat >/tmp/gen/clr_assembly.sql && chmod 644 /tmp/gen/clr_assembly.sql'
	fi
	if [ "${major}" -lt 15 ] && [[ "${fixture}" = adr* ]]; then
		echo ">> skipping ${fixture}.sql: SQL Server ${major} has no accelerated database recovery (2019 on)"
		continue
	fi
	if [ "${major}" -lt 16 ] && [ "${fixture}" = columnstore_gated ]; then
		# Spec 088 task 8's leftover: the version matrix's gated cells -- an ordered columnstore (2022 on), json and
		# vector in one (2025, inside the script): an older server has none.
		echo ">> skipping ${fixture}.sql: SQL Server ${major} has no ordered columnstore (2022 on)"
		continue
	fi
	if [ "${major}" -lt 16 ] && [ "${fixture}" = xml_compression ]; then
		echo ">> skipping ${fixture}.sql: SQL Server ${major} has no XML_COMPRESSION (2022 on)"
		continue
	fi
	if [ "${major}" -lt 17 ] && { [ "${fixture}" = vector ] || [ "${fixture}" = json ]; }; then
		# SQL Server 2025's vector (spec 093 T8d) and json (spec 086 PR 6) types: an older server has none.
		echo ">> skipping ${fixture}.sql: SQL Server ${major} has no ${fixture} type (2025 on)"
		continue
	fi
	if [ "${fixture}" = blocksize_512 ]; then
		docker exec -u 0 "${CONTAINER}" sh -c 'set -e; mkdir -p /bak512; dd if=/dev/zero of=/bak512.img bs=1M count=128 status=none
			mkfs.ext4 -q -b 1024 /bak512.img; mount -o loop /bak512.img /bak512
			if id mssql >/dev/null 2>&1; then chown mssql /bak512; fi
			[ "$(blockdev --getss "$(findmnt -n -o SOURCE /bak512)")" = 512 ]' ||
			{ echo "ERROR: no disk of 512-byte sectors for ${fixture}.sql" >&2; exit 1; }
	fi
	if [ "${fixture}" = blocksize_512 ] || [ "${fixture}" = encrypted_blocksize ] || [ "${fixture}" = stripe_log_enc ] || [ "${fixture}" = tde_tail ] ||
		[ "${fixture}" = in_memory_tde ] || [ "${fixture}" = torn_page_tde ] || [ "${fixture}" = tde_regenerate ] ||
		[ "${fixture}" = tde_2017 ] || [ "${fixture}" = partial_parts_tde ] || [ "${fixture}" = file_diff_tde ]; then
		for k in sample_enc_cert.cer sample_enc_cert.pvk sample_tde_cert.cer sample_tde_cert.pvk; do
			docker cp "${HERE}/../../data/backup/encryption/${k}" "${CONTAINER}:/tmp/gen/${k}"
		done
		docker exec -u 0 "${CONTAINER}" sh -c 'chmod 644 /tmp/gen/sample_*'
	fi
	echo ">> running ${fixture}.sql"
	case "${fixture}" in
	adr_forget | adr_counts) run_sql_before_cleaner "${fixture}.sql" ;;
	*) run_sql "${fixture}.sql" ;;
	esac
	case "${fixture}" in
	samples)
		# The sets samples.sql made on this version, in its order. test/backup/compare_info.py's
		# samples_sets() states the same list as what to expect of a version (--expect-major): change both.
		sets+=("full|full.bak" "full_xpress|full_xpress.bak")
		if [ "${major}" -ge 17 ]; then sets+=("full_zstd|full_zstd.bak"); fi
		sets+=("stripe|stripe_1.bak,stripe_2.bak")
		if [ "${major}" -ge 17 ]; then sets+=("stripe_zstd|stripe_zstd_1.bak,stripe_zstd_2.bak"); fi
		sets+=("diff|diff.bak" "log|log.trn")
		;;
	catalog)
		golden bak_catalog catalog_full
		sets+=("catalog_full|catalog_full.bak")
		;;
	partition)
		golden bak_partition partition_full
		sets+=("partition_full|partition_full.bak")
		;;
	files)
		# Two states of one database: the golden of each is taken right after its backup.
		golden bak_files files_full
		run_sql files_remove.sql
		golden bak_files files_removed
		sets+=("files_full|files_full.bak" "files_removed|files_removed.bak")
		;;
	load)
		# The workload in the background, the backups once it is committing, then it is stopped and
		# waited for (its session gone). Its output goes to a log, shown when it did not run: in /tmp,
		# which the server's user can write (from the 2019 image on it is mssql; /tmp/gen is root's).
		docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c '"$@" >/tmp/workload.log 2>&1' sh \
			"${SQLCMD[@]}" -S localhost -U sa -b -i /tmp/gen/load_workload.sql
		# A failed query answers empty, so the checks below name it (under set -e a bare assignment of a
		# failed substitution would end the script with no word).
		ticks() { scalar "SELECT ticks FROM bak_load.dbo.control" || true; }
		workload_failed() {	# $1 = what went wrong
			echo "ERROR: the load fixture's workload $1; its log:" >&2
			docker exec "${CONTAINER}" cat /tmp/workload.log >&2 || true
			exit 1
		}
		for _ in $(seq 1 60); do
			[ "$(ticks)" -ge 20 ] 2>/dev/null && break
			sleep 1
		done
		before="$(ticks)"
		[ "${before}" -ge 20 ] 2>/dev/null || workload_failed "did not commit 20 transactions in 60 s (at '${before}')"
		echo ">> workload at ${before} transactions; backing up under it"
		run_sql load_backup.sql
		after="$(ticks)"
		echo ">> backups done at ${after} transactions"
		# The backups overlapped the workload only if it went on committing through them.
		[ "${after}" -gt "${before}" ] 2>/dev/null || workload_failed "stopped before the backups ended (${before} -> ${after})"
		sql -Q "UPDATE bak_load.dbo.control SET stop_requested = 1" >/dev/null
		left=""
		for _ in $(seq 1 60); do
			left="$(scalar "SELECT COUNT(*) FROM sys.dm_exec_sessions WHERE database_id = DB_ID('bak_load') AND session_id <> @@SPID" || true)"
			[ "${left}" = 0 ] && break
			sleep 1
		done
		[ "${left}" = 0 ] || workload_failed "did not end 60 s after it was asked to stop (${left} session(s) left)"
		sets+=("load_base|load_base.bak" "load_full|load_full.bak" "load_xpress|load_xpress.bak" "load_diff|load_diff.bak" "load_log|load_log.trn"
			"load_live|load_live.bak" "load_live_diff|load_live_diff.bak")
		# Restore mode over a pair (spec 090 PR 3): the differential taken under the workload over the last full
		# before it (load_full / _xpress are COPY_ONLY), and over a full taken under it too, whose own tail changes
		# pages -- the pair that tests that its redo can be skipped.
		overlays+=("load_over|load_base|load_diff" "load_live_over|load_live|load_live_diff")
		chains+=("load|load_base,load_full,load_xpress,load_diff,load_log,load_live,load_live_diff")
		;;
	fuzzy)
		# Spec 085 PR 5: E3's controls under load. The workload in the background (three sessions), then the open transaction
		# once it commits, then a committed change of pre_commit, then the backups (which end by setting
		# backups_done, so the open transaction rolls back), then the workload stopped. Each program's output
		# goes to its own log in /tmp, shown when it did not run.
		for session in 0 1 2; do
			docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c '"$@" >>/tmp/fuzzy_workload.log 2>&1' sh \
				"${SQLCMD[@]}" -S localhost -U sa -b -v SESSION="${session}" -i /tmp/gen/fuzzy_workload.sql
		done
		fuzzy_ticks() { scalar "SELECT ticks FROM bak_fuzzy.dbo.control WITH (READUNCOMMITTED)" || true; }
		fuzzy_failed() {	# $1 = what went wrong
			echo "ERROR: the fuzzy fixture $1; its logs:" >&2
			docker exec "${CONTAINER}" sh -c 'cat /tmp/fuzzy_workload.log /tmp/fuzzy_open.log 2>/dev/null' >&2 || true
			exit 1
		}
		for _ in $(seq 1 60); do
			[ "$(fuzzy_ticks)" -ge 20 ] 2>/dev/null && break
			sleep 1
		done
		[ "$(fuzzy_ticks)" -ge 20 ] 2>/dev/null || fuzzy_failed "workload did not commit 20 transactions in 60 s"
		docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c '"$@" >/tmp/fuzzy_open.log 2>&1' sh \
			"${SQLCMD[@]}" -S localhost -U sa -b -i /tmp/gen/fuzzy_open.sql
		opened=""
		for _ in $(seq 1 60); do
			opened="$(scalar "SELECT COUNT(*) FROM bak_fuzzy.dbo.open_only WITH (READUNCOMMITTED) WHERE id > 100000" || true)"
			[ "${opened}" -gt 0 ] 2>/dev/null && break
			sleep 1
		done
		[ "${opened}" -gt 0 ] 2>/dev/null || fuzzy_failed "open transaction did not make its changes in 60 s"
		sql -Q "UPDATE bak_fuzzy.dbo.pre_commit SET v = v + 1 WHERE id % 2 = 0" >/dev/null
		before="$(fuzzy_ticks)"
		echo ">> fuzzy: workload at ${before} transactions, a transaction open; backing up under them"
		run_sql fuzzy_backup.sql
		after="$(fuzzy_ticks)"
		echo ">> fuzzy: backups done at ${after} transactions"
		[ "${after}" -gt "${before}" ] 2>/dev/null || fuzzy_failed "workload stopped before the backups ended (${before} -> ${after})"
		sql -Q "UPDATE bak_fuzzy.dbo.control SET stop_requested = 1" >/dev/null
		left=""
		for _ in $(seq 1 60); do
			left="$(scalar "SELECT COUNT(*) FROM sys.dm_exec_sessions WHERE database_id = DB_ID('bak_fuzzy') AND session_id <> @@SPID" || true)"
			[ "${left}" = 0 ] && break
			sleep 1
		done
		[ "${left}" = 0 ] || fuzzy_failed "programs did not end 60 s after they were asked to (${left} session(s) left)"
		sets+=("fuzzy_base|fuzzy_base.bak" "fuzzy_full|fuzzy_full.bak" "fuzzy_xpress|fuzzy_xpress.bak" "fuzzy_diff|fuzzy_diff.bak")
		overlays+=("fuzzy_over|fuzzy_base|fuzzy_diff")
		;;
	open_tail)
		# Spec 085 PR 5: one transaction held open across a full and a differential (committed under
		# test/data/backup/open_tail by its generate.sh; not run by default). Its program's output goes to a
		# log in /tmp, shown when it did not run.
		docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c '"$@" >/tmp/open_tail.log 2>&1' sh \
			"${SQLCMD[@]}" -S localhost -U sa -b -i /tmp/gen/open_tail_open.sql
		open_tail_failed() {	# $1 = what went wrong
			echo "ERROR: the open_tail fixture $1; its log:" >&2
			docker exec "${CONTAINER}" cat /tmp/open_tail.log >&2 || true
			exit 1
		}
		opened=""
		for _ in $(seq 1 60); do
			opened="$(scalar "SELECT COUNT(*) FROM bak_open_tail.dbo.changed WITH (READUNCOMMITTED) WHERE id > 200" || true)"
			[ "${opened}" = 3 ] && break
			sleep 1
		done
		[ "${opened}" = 3 ] || open_tail_failed "transaction did not make its changes in 60 s"
		run_sql open_tail_backup.sql
		left=""
		for _ in $(seq 1 60); do
			left="$(scalar "SELECT COUNT(*) FROM sys.dm_exec_sessions WHERE database_id = DB_ID('bak_open_tail') AND session_id <> @@SPID" || true)"
			[ "${left}" = 0 ] && break
			sleep 1
		done
		[ "${left}" = 0 ] || open_tail_failed "transaction did not end 60 s after it was asked to"
		sets+=("open_tail_base|open_tail_base.bak" "open_tail_full|open_tail_full.bak" "open_tail_diff|open_tail_diff.bak")
		overlays+=("open_tail_over|open_tail_base|open_tail_diff")
		;;
	chain)
		# Spec 089 PR 1a (task 1): one database under FULL recovery changed point by point, a BACKUP LOG at every point and
		# a differential at the points the change feed's check compares (chain.sql; committed under test/data/backup/chain
		# by its generate.sh; run by default). T0, T1, T2 and T3 run in the background, each holding a transaction open
		# across points; the point scripts wait for them and signal them (THROW past 60 s). Their programs' output goes
		# to logs in /tmp, shown when a point failed. c11-c14 are spec 090 chain mode's columnstore part (097: a delete
		# bitmap made in a log backup, a BULK_LOGGED window loading compressed rowgroups, T3's bitmap delete open across a
		# log backup, a delta store open across all four); spec 090's C4b appends its points after c14.
		chain_failed() {	# $1 = the point
			echo "ERROR: the chain fixture failed at $1; the background transactions' logs:" >&2
			docker exec "${CONTAINER}" sh -c 'cat /tmp/chain_t0.log /tmp/chain_t1.log /tmp/chain_t2.log /tmp/chain_t3.log 2>/dev/null' >&2 ||
				true
			exit 1
		}
		chain_background() {	# $1 = t0, t1, t2 or t3
			docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c '"$@" >/tmp/chain_'"$1"'.log 2>&1' sh \
				"${SQLCMD[@]}" -S localhost -U sa -b -i "/tmp/gen/chain_$1.sql"
		}
		run_sql chain.sql || chain_failed "its tables"
		chain_background t0
		for point in c00 c01; do
			run_sql "chain_${point}.sql" || chain_failed "${point}"
		done
		chain_background t1
		for point in c02 c03 c04 c05 c06 c07; do
			run_sql "chain_${point}.sql" || chain_failed "${point}"
		done
		chain_background t2
		for point in c08 c09 c10 c11 c12; do
			run_sql "chain_${point}.sql" || chain_failed "${point}"
		done
		chain_background t3
		for point in c13 c14; do
			run_sql "chain_${point}.sql" || chain_failed "${point}"
		done
		sets+=("chain_c00_full|chain_c00_full.bak")
		members="chain_c00_full"	# spec 090 C4: every set one history, its versions compared with RESTORE
		for point in c00 c01 c02 c03 c04 c05 c06 c07 c08 c09 c10 c11 c12 c13 c14; do
			case "${point}" in
			c03 | c06 | c09 | c10 | c14)
				sets+=("chain_${point}_diff|chain_${point}_diff.bak")
				overlays+=("chain_${point}_over|chain_c00_full|chain_${point}_diff")
				members="${members},chain_${point}_diff"
				;;
			esac
			sets+=("chain_${point}_log|chain_${point}_log.trn")
			members="${members},chain_${point}_log"
		done
		chains+=("chain|${members}")
		;;
	versioned_chain)
		# A log chain under row versioning, its last transaction T in the background (versioned_chain_t.sql).
		vc_failed() {	# $1 = the step
			echo "ERROR: the versioned_chain fixture failed at $1; T's log:" >&2
			docker exec "${CONTAINER}" cat /tmp/versioned_chain_t.log >&2 || true
			exit 1
		}
		docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c '"$@" >/tmp/versioned_chain_t.log 2>&1' sh \
			"${SQLCMD[@]}" -S localhost -U sa -b -i /tmp/gen/versioned_chain_t.sql
		run_sql versioned_chain_l5.sql || vc_failed "vc_log5 and vc_log6"
		sets+=("vc_full|vc_full.bak")
		for i in 1 2 3 4 5 6; do sets+=("vc_log${i}|vc_log${i}.trn"); done
		chains+=("versioned_chain|vc_full,vc_log1,vc_log2,vc_log3,vc_log4,vc_log5,vc_log6")
		;;
	iam_moves)
		run_sql iam_moves.sql
		sets+=("im_full|im_full.bak")
		for i in 1 2 3 4; do sets+=("im_log${i}|im_log${i}.trn"); done
		chains+=("iam_moves|im_full,im_log1,im_log2,im_log3,im_log4")
		;;
	chain_open_ddl)
		# Spec 090 (row counts, roborev job 3045 on #827): a transaction that changes sysrowsets (two REBUILDs, a
		# TRUNCATE) open across cod_log1 and committed in cod_log2 (chain_open_ddl.sql; committed under
		# test/data/backup/chain_open_ddl; run by default). T runs in the background, its output in /tmp.
		cod_failed() {	# $1 = the step
			echo "ERROR: the chain_open_ddl fixture failed at $1; T's log:" >&2
			docker exec "${CONTAINER}" cat /tmp/chain_open_ddl_t.log >&2 || true
			exit 1
		}
		run_sql chain_open_ddl.sql || cod_failed "its tables and full"
		docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c '"$@" >/tmp/chain_open_ddl_t.log 2>&1' sh \
			"${SQLCMD[@]}" -S localhost -U sa -b -i /tmp/gen/chain_open_ddl_t.sql
		run_sql chain_open_ddl_l1.sql || cod_failed "cod_log1"
		run_sql chain_open_ddl_l2.sql || cod_failed "cod_log2"
		sets+=("cod_full|cod_full.bak" "cod_log1|cod_log1.trn" "cod_log2|cod_log2.trn")
		chains+=("chain_open_ddl|cod_full,cod_log1,cod_log2")
		;;
	chain_tombstones)
		# Spec 090 (row counts): a columnstore's merged rowgroups, their tombstones and what the delete bitmap keeps of them
		# (chain_tombstones.sql; committed under test/data/backup/chain_tombstones; run by default).
		run_sql chain_tombstones.sql
		sets+=("ct_full|ct_full.bak" "ct_log1|ct_log1.trn" "ct_log2|ct_log2.trn" "ct_diff|ct_diff.bak")
		chains+=("chain_tombstones|ct_full,ct_log1,ct_log2,ct_diff")
		;;
	chain_savepoint)
		# Spec 090 (C5, row counts): TRUNCATEs rolled back whole, and to a savepoint by T, open across csp_log1 and
		# committed in csp_log2 (chain_savepoint.sql; committed under test/data/backup/chain_savepoint; run by default).
		# T's output goes to /tmp.
		csp_failed() {	# $1 = the step
			echo "ERROR: the chain_savepoint fixture failed at $1; T's log:" >&2
			docker exec "${CONTAINER}" cat /tmp/chain_savepoint_t.log >&2 || true
			exit 1
		}
		run_sql chain_savepoint.sql || csp_failed "its tables and full"
		docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c '"$@" >/tmp/chain_savepoint_t.log 2>&1' sh \
			"${SQLCMD[@]}" -S localhost -U sa -b -i /tmp/gen/chain_savepoint_t.sql
		run_sql chain_savepoint_l1.sql || csp_failed "csp_log1"
		run_sql chain_savepoint_l2.sql || csp_failed "csp_log2 and csp_log3"
		sets+=("csp_full|csp_full.bak" "csp_log1|csp_log1.trn" "csp_log2|csp_log2.trn" "csp_log3|csp_log3.trn")
		chains+=("chain_savepoint|csp_full,csp_log1,csp_log2,csp_log3")
		;;
	bulk_rows)
		# Spec 090 (row counts): INSERT ... SELECTs counted by their LOP_HOBT_DELTA, one transaction's open across br_log1
		# (bulk_rows.sql; committed under test/data/backup/bulk_rows; run by default). T's output goes to /tmp.
		br_failed() {	# $1 = the step
			echo "ERROR: the bulk_rows fixture failed at $1; T's log:" >&2
			docker exec "${CONTAINER}" cat /tmp/bulk_rows_t.log >&2 || true
			exit 1
		}
		run_sql bulk_rows.sql || br_failed "its tables and full"
		docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c '"$@" >/tmp/bulk_rows_t.log 2>&1' sh \
			"${SQLCMD[@]}" -S localhost -U sa -b -i /tmp/gen/bulk_rows_t.sql
		run_sql bulk_rows_l1.sql || br_failed "br_log1"
		run_sql bulk_rows_l2.sql || br_failed "br_log2"
		sets+=("br_full|br_full.bak" "br_log1|br_log1.trn" "br_log2|br_log2.trn")
		chains+=("bulk_rows|br_full,br_log1,br_log2")
		;;
	undo_keys)
		# Spec 090 PR 4a: one transaction on tables of every key form held open across a full (committed under
		# test/data/backup/undo_keys by its generate.sh; run by default: compare_rows.sh's RECOVERY on every version).
		docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c '"$@" >/tmp/undo_keys.log 2>&1' sh \
			"${SQLCMD[@]}" -S localhost -U sa -b -i /tmp/gen/undo_keys_open.sql
		undo_keys_failed() {	# $1 = what went wrong
			echo "ERROR: the undo_keys fixture $1; its log:" >&2
			docker exec "${CONTAINER}" cat /tmp/undo_keys.log >&2 || true
			exit 1
		}
		opened=""
		for _ in $(seq 1 60); do
			opened="$(scalar "SELECT COUNT(*) FROM bak_undo_keys.dbo.progress WITH (READUNCOMMITTED)" || true)"
			[ "${opened}" = 1 ] && break
			sleep 1
		done
		[ "${opened}" = 1 ] || undo_keys_failed "transaction did not make its changes in 60 s"
		run_sql undo_keys_backup.sql
		left=""
		for _ in $(seq 1 60); do
			left="$(scalar "SELECT COUNT(*) FROM sys.dm_exec_sessions WHERE database_id = DB_ID('bak_undo_keys') AND session_id <> @@SPID" || true)"
			[ "${left}" = 0 ] && break
			sleep 1
		done
		[ "${left}" = 0 ] || undo_keys_failed "transaction did not end 60 s after it was asked to"
		sets+=("undo_keys_base|undo_keys_base.bak" "undo_keys_full|undo_keys_full.bak")
		;;
	rows)
		golden bak_rows rows_full
		sets+=("rows_full|rows_full.bak")
		;;
	dbcs)
		golden bak_dbcs dbcs_full
		sets+=("dbcs_full|dbcs_full.bak")
		;;
	lob)
		# The compressed set is a copy-only backup taken after the plain one, nothing changed between.
		golden bak_lob lob_full
		sets+=("lob_full|lob_full.bak" "lob_xpress|lob_xpress.bak")
		;;
	large)
		golden bak_large large_xpress
		sets+=("large_xpress|large_xpress.bak")
		;;
	cd)
		# ROW compression (spec 086 PR 1); the compressed set a copy-only backup taken after the plain one.
		golden bak_cd cd_full
		sets+=("cd_full|cd_full.bak" "cd_xpress|cd_xpress.bak")
		;;
	page)
		# PAGE compression (spec 086 PR 2: anchor records and page dictionaries); the compressed set a copy-only
		# backup taken after the plain one. Two states of one database, as files': the golden of page_full taken
		# right after its backups, then page_changes.sql's changes and differential.
		golden bak_page page_full
		run_sql page_changes.sql
		sets+=("page_full|page_full.bak" "page_xpress|page_xpress.bak" "page_diff|page_diff.bak")
		overlays+=("page_over|page_full|page_diff")
		;;
	sparse)
		# Sparse columns (spec 086 PR 3: the record's sparse vector, E24), compressed; then sparse_changes.sql's
		# changes and differential, as page's.
		golden bak_sparse sparse_full
		run_sql sparse_changes.sql
		sets+=("sparse_full|sparse_full.bak" "sparse_diff|sparse_diff.bak")
		overlays+=("sparse_over|sparse_full|sparse_diff")
		;;
	columnstore)
		# Clustered columnstore tables (spec 088): OPEN / COMPRESSED / TOMBSTONE rowgroups, a delete bitmap, a dropped column, a
		# (max) column, ARCHIVE, partitions, every non-string type under encodings 1 / 2 / 4 beside its heap; compressed. The server's rowgroups, segments and dictionaries right
		# after its backup (columnstore_golden.sql, through one -v variable as golden()'s).
		golden bak_columnstore columnstore_full
		sql -d bak_columnstore -v OUTPREFIX="${DIR}/columnstore_full" -s '|' -W -i /tmp/gen/columnstore_golden.sql
		for kind in rowgroups segments dictionaries; do extras+=("columnstore_full.${kind}.txt"); done
		sets+=("columnstore_full|columnstore_full.bak")
		;;
	columnstore_more)
		# Spec 088 task 8 (the review of #705): columns added after compression, a CCI with a nonclustered primary key,
		# incompressible (max) values past 64 KB, each beside its heap; the server's rowgroups, segments and dictionaries
		# right after the full backup; then a differential over it (columnstore_more_changes.sql), paired as an overlay.
		golden bak_cs_more columnstore_more_full
		sql -d bak_cs_more -v OUTPREFIX="${DIR}/columnstore_more_full" -s '|' -W -i /tmp/gen/columnstore_golden.sql
		for kind in rowgroups segments dictionaries; do extras+=("columnstore_more_full.${kind}.txt"); done
		run_sql columnstore_more_changes.sql
		sets+=("columnstore_more_full|columnstore_more_full.bak" "columnstore_more_diff|columnstore_more_diff.bak")
		overlays+=("columnstore_more_over|columnstore_more_full|columnstore_more_diff")
		;;
	columnstore_rebuild)
		# A clustered columnstore's schema events (spec 088 acceptance 8): REBUILDs, a heap made one and one made a heap,
		# a TRUNCATE, and what is none -- a sliding window, a REORGANIZE, a rowstore's REBUILD; then the changes and a
		# differential, paired as an overlay (review of #717: compared with its RESTORE).
		run_sql columnstore_rebuild_changes.sql
		sets+=("columnstore_rebuild_full|columnstore_rebuild_full.bak" "columnstore_rebuild_diff|columnstore_rebuild_diff.bak")
		overlays+=("columnstore_rebuild_over|columnstore_rebuild_full|columnstore_rebuild_diff")
		chains+=("columnstore_rebuild|columnstore_rebuild_full,columnstore_rebuild_diff")
		;;
	columnstore_gated)
		# Spec 088 task 8's leftover: an ordered clustered columnstore (2022 on), json and vector ones (2025); compared
		# with its RESTORE in the oracle lane (compare_rows.sh's QUIET_GATED), not committed.
		sets+=("columnstore_gated_full|columnstore_gated_full.bak")
		;;
	xml_compression)
		# xml under XML_COMPRESSION (table_kinds PR 3), 2022 on; then xml_compression_changes.sql's changes and
		# differential. Compared with RESTORE; 2025's committed under test/data/backup/xml_compression.
		golden bak_xml_compression xml_compression_full
		run_sql xml_compression_changes.sql
		sets+=("xml_compression_full|xml_compression_full.bak" "xml_compression_diff|xml_compression_diff.bak")
		overlays+=("xml_compression_over|xml_compression_full|xml_compression_diff")
		;;
	names)
		# Names DuckDB holds otherwise (spec 085 PR 4b): a case-sensitive database, spaces, quotes.
		golden bak_names names_full
		sets+=("names_full|names_full.bak")
		;;
	diffs)
		# A differential over its full (spec 085 PR 4c), plain and compressed; compare_rows restores each pair.
		sets+=("diffs_full|diffs_full.bak" "diffs_diff|diffs_diff.bak" "diffs_diff_xpress|diffs_diff_xpress.bak")
		overlays+=("diffs_over|diffs_full|diffs_diff" "diffs_over_xpress|diffs_full|diffs_diff_xpress")
		;;
	schema_changes)
		# What the catalog alone shows between a full and its differential (spec 085 PR 4c-3): truncates, a
		# delete of every row, pages moved by a shrink, a sliding window. Not an overlay compare_rows takes.
		sets+=("schema_full|schema_full.bak" "schema_diff|schema_diff.bak")
		chains+=("schema_changes|schema_full,schema_diff")
		;;
	lob_changes)
		# Values stored off row changed in every form (spec 085 PR 4c-3, the LOB tail): a differential with no
		# shrink, then one after a shrink that moves the LOB pages, both over the full.
		sets+=("lob_changes_full|lob_changes_full.bak" "lob_changes_diff|lob_changes_diff.bak"
			"lob_changes_shrink|lob_changes_shrink.bak")
		chains+=("lob_changes|lob_changes_full,lob_changes_diff,lob_changes_shrink")
		;;
	diff_layouts)
		# Differentials over a striped full of a database of three data files: to one file, in two stripes, and
		# in two stripes compressed, and of one filegroup (DQ-41 revisited: the DCM-computed map). Not run by default.
		sets+=("dlayout_full|dlayout_full_1.bak,dlayout_full_2.bak" "dlayout_diff|dlayout_diff.bak"
			"dlayout_diff_striped|dlayout_diff_s1.bak,dlayout_diff_s2.bak"
			"dlayout_diff_xpress|dlayout_diff_x1.bak,dlayout_diff_x2.bak" "dlayout_fg2_diff|dlayout_fg2_diff.bak"
			"dlayout_fg2_diff_striped|dlayout_fg2_s1.bak,dlayout_fg2_s2.bak")
		;;
	switch_in)
		# A partition switched in with no shrink after it (spec 085 PR 4c-3): only the catalog tells.
		sets+=("switch_full|switch_full.bak" "switch_diff|switch_diff.bak")
		chains+=("switch_in|switch_full,switch_diff")
		;;
	clr_types)
		# Then clr_types_changes.sql's changes and differential (review of #621: the change listing on two states).
		run_sql clr_types_changes.sql
		sets+=("clr_types_full|clr_types_full.bak" "clr_types_diff|clr_types_diff.bak")
		overlays+=("clr_types_over|clr_types_full|clr_types_diff")
		;;
	always_encrypted)
		# Columns under Always Encrypted (spec 101, E10): dbo.src's synthetic ciphertext loaded into them as ae_loader,
		# then copied into every storage form, compressed; then always_encrypted_changes.sql's changes and differential.
		# The memory-optimized table is in a database of its own, which the oracle lane does not restore.
		load_ciphertext bak_always_encrypted src ae_heap
		load_ciphertext bak_always_encrypted_mem m_load m_ae
		run_sql always_encrypted_tables.sql
		golden bak_always_encrypted always_encrypted_full
		run_sql always_encrypted_changes.sql
		sets+=("always_encrypted_full|always_encrypted_full.bak" "always_encrypted_diff|always_encrypted_diff.bak"
			"always_encrypted_mem_full|always_encrypted_mem_full.bak")
		overlays+=("always_encrypted_over|always_encrypted_full|always_encrypted_diff")
		;;
	variant)
		# sql_variant (spec 093 T8b), compressed; then variant_changes.sql's changes and differential.
		golden bak_variant variant_full
		run_sql variant_changes.sql
		sets+=("variant_full|variant_full.bak" "variant_diff|variant_diff.bak")
		overlays+=("variant_over|variant_full|variant_diff")
		;;
	vector)
		# vector (spec 093 T8d), compressed; then vector_changes.sql's changes and differential. 2025 on.
		golden bak_vector vector_full
		run_sql vector_changes.sql
		sets+=("vector_full|vector_full.bak" "vector_diff|vector_diff.bak")
		overlays+=("vector_over|vector_full|vector_diff")
		;;
	datetime2)
		# datetime2(7) at TIMESTAMP_NS's edges and datetime2's (spec 093 T8c), compressed; then
		# datetime2_changes.sql's changes and differential.
		golden bak_datetime2 datetime2_full
		run_sql datetime2_changes.sql
		sets+=("datetime2_full|datetime2_full.bak" "datetime2_diff|datetime2_diff.bak")
		overlays+=("datetime2_over|datetime2_full|datetime2_diff")
		;;
	adr_chain)
		# Spec 090: a log chain under accelerated database recovery (adr_chain.sql's tables), two transactions open across
		# ac_full and two across ac_log2 and ac_diff, one of each rolled back and one committed (in the background, their
		# output in /tmp).
		ac_failed() {	# $1 = the step
			echo "ERROR: the adr_chain fixture failed at $1; the open transactions' logs:" >&2
			docker exec "${CONTAINER}" sh -c 'cat /tmp/adr_chain_*.log' >&2 || true
			exit 1
		}
		ac_background() {
			for t in "$@"; do
				docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c 'log=$1; shift; "$@" >"${log}" 2>&1' sh \
					"/tmp/adr_chain_${t}.log" "${SQLCMD[@]}" -S localhost -U sa -b -i "/tmp/gen/adr_chain_${t}.sql"
			done
		}
		ac_background early early_rb
		run_sql adr_chain_p1.sql || ac_failed "ac_full, ac_log1"
		ac_background rb com
		run_sql adr_chain_p2.sql || ac_failed "ac_log2 to ac_diff2"
		sets+=("ac_full|ac_full.bak" "ac_log1|ac_log1.trn" "ac_log2|ac_log2.trn" "ac_diff|ac_diff.bak"
			"ac_log3|ac_log3.trn" "ac_log4|ac_log4.trn" "ac_log5|ac_log5.trn" "ac_diff2|ac_diff2.bak")
		chains+=("adr_chain|ac_full,ac_log1,ac_log2,ac_diff,ac_log3,ac_log4,ac_log5,ac_diff2")
		;;
	adr_on)
		# Spec 090: accelerated database recovery turned on, and off again, between a chain's log backups.
		# ao_log4 with a transaction open, accelerated database recovery off.
		docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c 'log=$1; shift; "$@" >"${log}" 2>&1' sh \
			/tmp/adr_on_open.log "${SQLCMD[@]}" -S localhost -U sa -b -i /tmp/gen/adr_on_open.sql
		run_sql adr_on_p2.sql || { docker exec "${CONTAINER}" cat /tmp/adr_on_open.log >&2; exit 1; }
		sets+=("ao_full|ao_full.bak" "ao_log1|ao_log1.trn" "ao_log2|ao_log2.trn" "ao_log3|ao_log3.trn"
			"ao_log4|ao_log4.trn")
		chains+=("adr_on|ao_full,ao_log1,ao_log2,ao_log3,ao_log4")
		;;
	adr_columnstore_chain | adr_columnstore_bulk)
		# Spec 090: log chains of clustered columnstores under accelerated database recovery: adr_columnstore_chain, a
		# table per case; adr_columnstore_bulk, the setting turned on, off and on, loads under BULK_LOGGED. Transactions
		# open across backups in the background (adr_columnstore_open.sql), their output in /tmp.
		kc_failed() {	# $1 = the step
			echo "ERROR: the ${fixture} fixture failed at $1; the open transactions' logs:" >&2
			docker exec "${CONTAINER}" sh -c 'cat /tmp/adr_columnstore_open_*.log' >&2 || true
			exit 1
		}
		kc_open() {	# $1 = the dbo.go value they end at; the tables, *_com committed and *_rb rolled back
			local at="$1" t ends
			shift
			for t in "$@"; do
				ends=COMMIT
				[[ "${t}" != *_rb ]] || ends=ROLLBACK
				docker exec -d -e SQLCMDPASSWORD -e DB="bak_${fixture}" -e WHO="${t}" -e ENDS="${ends}" -e AT="${at}" "${CONTAINER}" \
					sh -c 'log=$1; shift; "$@" >"${log}" 2>&1' sh "/tmp/adr_columnstore_open_${t}.log" \
					"${SQLCMD[@]}" -S localhost -U sa -b -i /tmp/gen/adr_columnstore_open.sql
			done
		}
		if [ "${fixture}" = adr_columnstore_chain ]; then
			kc_open 1 open_full_com open_full_rb
			run_sql adr_columnstore_chain_p1.sql || kc_failed "kc_full, kc_log1"
			kc_open 2 open_log_com open_log_rb load_open_com load_open_rb
			run_sql adr_columnstore_chain_p2.sql || kc_failed "kc_log2 to kc_full2"
			sets+=("kc_full|kc_full.bak" "kc_log1|kc_log1.trn" "kc_log2|kc_log2.trn" "kc_diff|kc_diff.bak"
				"kc_log3|kc_log3.trn" "kc_log4|kc_log4.trn" "kc_log5|kc_log5.trn" "kc_diff2|kc_diff2.bak"
				"kc_full2|kc_full2.bak")
			chains+=("adr_columnstore_chain|kc_full,kc_log1,kc_log2,kc_diff,kc_log3,kc_log4,kc_log5,kc_diff2,kc_full2")
		else
			kc_open 1 load_open_com load_open_rb
			run_sql adr_columnstore_bulk_p2.sql || kc_failed "kb_log2 to kb_full2"
			sets+=("kb_full|kb_full.bak" "kb_log1|kb_log1.trn" "kb_log2|kb_log2.trn" "kb_log3|kb_log3.trn"
				"kb_log4|kb_log4.trn" "kb_log5|kb_log5.trn" "kb_log6|kb_log6.trn" "kb_diff|kb_diff.bak"
				"kb_full2|kb_full2.bak")
			chains+=("adr_columnstore_bulk|kb_full,kb_log1,kb_log2,kb_log3,kb_log4,kb_log5,kb_log6,kb_diff,kb_full2")
		fi
		;;
	adr_forget)
		# Spec 090: a transaction the log after a full names by its LOP_FORGET_XACT alone.
		sets+=("ff_full|ff_full.bak" "ff_log1|ff_log1.trn" "ff_full2|ff_full2.bak" "ff_log2|ff_log2.trn" "ff_diff|ff_diff.bak")
		chains+=("adr_forget|ff_full,ff_log1,ff_full2,ff_log2,ff_diff")
		;;
	adr_counts)
		# Spec 090: a table's count as the version cleaner's records change it.
		sets+=("an_full|an_full.bak" "an_log1|an_log1.trn" "an_log2|an_log2.trn")
		chains+=("adr_counts|an_full,an_log1,an_log2")
		;;
	adr_columnstore_log)
		# The small chain of adr_columnstore_chain's forms the SQL test reads (not run by default).
		sets+=("kl_full|kl_full.bak" "kl_log1|kl_log1.trn" "kl_log2|kl_log2.trn" "kl_log3|kl_log3.trn"
			"kl_log4|kl_log4.trn" "kl_diff|kl_diff.bak")
		chains+=("adr_columnstore_log|kl_full,kl_log1,kl_log2,kl_log3,kl_log4,kl_diff")
		;;
	adr)
		# Rows of aborted transactions under accelerated database recovery, resolved through their versions; then
		# adr_changes.sql and a differential.
		steady_golden bak_adr adr_full adr.sql
		run_sql adr_changes.sql
		sets+=("adr_full|adr_full.bak" "adr_diff|adr_diff.bak")
		overlays+=("adr_over|adr_full|adr_diff")
		;;
	adr_versions)
		# Aborted changes of a heap's moved rows, and of rows their own transaction loaded into an empty table.
		sets+=("adr_versions_full|adr_versions_full.bak")
		;;
	adr_columnstore)
		# Clustered columnstores under accelerated database recovery; then adr_columnstore_changes.sql and a differential.
		steady_golden bak_adr_columnstore adr_columnstore_full adr_columnstore.sql
		run_sql adr_columnstore_changes.sql
		sets+=("adr_columnstore_full|adr_columnstore_full.bak" "adr_columnstore_diff|adr_columnstore_diff.bak")
		overlays+=("adr_columnstore_over|adr_columnstore_full|adr_columnstore_diff")
		;;
	torn_page)
		# PAGE_VERIFY TORN_PAGE_DETECTION, some pages written before it was set; then torn_page_changes.sql's log backups and
		# differential.
		golden bak_torn torn_full
		run_sql torn_page_changes.sql
		sets+=("torn_plain|torn_plain.bak" "torn_full|torn_full.bak" "torn_log1|torn_log1.trn" "torn_diff|torn_diff.bak" "torn_log2|torn_log2.trn")
		overlays+=("torn_over|torn_full|torn_diff")
		chains+=("torn_page|torn_full,torn_log1,torn_diff,torn_log2")
		;;
	partial)
		# Spec 101 E11: backups that leave data files out, whole ones at the same points beside them; partial_changes.sql's;
		# then two under partial_open.sql's transaction.
		golden bak_partial pa_full
		run_sql partial_changes.sql
		hold_open partial bak_partial "SELECT COUNT(*) FROM bak_partial.dbo.opened WITH (READUNCOMMITTED)" 1
		sets+=("pa_full|pa_full.bak" "pa_fg_ro|pa_fg_ro.bak" "pa_partial_ro|pa_partial_ro.bak" "pa_partial|pa_partial.bak"
			"pa_primary|pa_primary.bak" "pa_files|pa_files.bak" "pa_partial_diff|pa_partial_diff.bak" "pa_full_2|pa_full_2.bak" "pa_fg_rw|pa_fg_rw.bak"
			"pa_fg_rw_diff|pa_fg_rw_diff.bak" "pa_file_rw2|pa_file_rw2.bak" "pa_log|pa_log.trn" "pa_full_3|pa_full_3.bak"
			"pa_open_primary|pa_open_primary.bak" "pa_open_partial|pa_open_partial.bak" "pa_moved_1|pa_moved_1.bak"
			"pa_moved_2|pa_moved_2.bak" "pa_cross_1|pa_cross_1.bak" "pa_cross_2|pa_cross_2.bak" "pa_cross_3|pa_cross_3.bak" "pa_merged|pa_merged.bak")
		;;
	partial_parts)
		# Spec 101 E12: partial backups and those that supply the files they leave out, whole ones at the same points.
		sets+=("pp_full|pp_full.bak" "pp_diff|pp_diff.bak" "pp_partial_1|pp_partial_1.bak" "pp_whole_1|pp_whole_1.bak"
			"pp_old|pp_old_1.bak,pp_old_2.bak" "pp_partial_2|pp_partial_2.bak" "pp_whole_2|pp_whole_2.bak"
			"pp_log|pp_log.trn" "pp_whole_3|pp_whole_3.bak"
			"pp_old_own|pp_old_own.bak" "pp_diff_own|pp_diff_own.bak")
		overlays+=("pp_over|pp_full|pp_diff")
		;;
	file_diff)
		# Spec 101 E13: differentials whose files have different bases, whole backups at the same points.
		sets+=("fd_full|fd_full.bak" "fd_a_base|fd_a_base.bak" "fd_diff_2|fd_diff_2.bak" "fd_whole_2|fd_whole_2.bak"
			"fd_b_base|fd_b_base.bak" "fd_diff_3|fd_diff_3.bak" "fd_diff_3s|fd_diff_3s_1.bak,fd_diff_3s_2.bak"
			"fd_whole_3|fd_whole_3.bak" "fd_log|fd_log.trn" "fd_whole_4|fd_whole_4.bak" "fd_main_base|fd_main_base.bak"
			"fd_diff_5|fd_diff_5.bak" "fd_whole_5|fd_whole_5.bak"
			"fp_full|fp_full.bak" "fp_1|fp_1.bak" "fp_2|fp_2.bak" "fp_diff|fp_diff.bak" "fp_whole|fp_whole.bak")
		;;
	file_logs)
		# Spec 101 E15: file backups at different times and the logs that bring them to one point, whole ones there.
		hold_open file_logs bak_filelogs "SELECT COUNT(*) FROM bak_filelogs.dbo.opened WITH (READUNCOMMITTED)" 1
		sets+=("fl_full|fl_full.bak" "fl_log_1|fl_log_1.trn" "fl_a|fl_a.bak" "fl_log_2|fl_log_2.trn" "fl_main|fl_main.bak"
			"fl_b|fl_b.bak" "fl_log_3|fl_log_3.trn" "fl_whole_3|fl_whole_3.bak" "fl_a_diff|fl_a_diff.bak"
			"fl_log_4|fl_log_4.trn" "fl_whole_4|fl_whole_4.bak" "fl_a_2|fl_a_2.bak" "fl_log_5|fl_log_5.trn"
			"fl_whole_5|fl_whole_5.bak"
			"fl_p_1|fl_p_1.bak" "fl_p_2|fl_p_2.bak" "fl_p_log|fl_p_log.trn" "fl_p_whole|fl_p_whole.bak"
			"fl_n_a|fl_n_a.bak" "fl_n_log_1|fl_n_log_1.trn" "fl_n_1|fl_n_1.bak" "fl_n_2|fl_n_2.bak"
			"fl_n_a_diff|fl_n_a_diff.bak" "fl_n_log_2|fl_n_log_2.trn" "fl_n_whole|fl_n_whole.bak")
		;;
	adr_columnstore_drop)
		# An aborted DROP COLUMN of a clustered columnstore, which a restored database cannot read (see the script).
		extras+=("adr_columnstore_drop_full.before.txt")
		sets+=("adr_columnstore_drop_full|adr_columnstore_drop_full.bak")
		;;
	table_kinds)
		# Kinds of table no other fixture holds (owner, 2026-12-21; PR 1a): ledger tables (2022 on), the internal tables of
		# change tracking and a Service Broker queue holding messages, change data capture's tables; a quiet full,
		# compressed. Run by default; its rows compared with RESTORE (compare_rows.sh's QUIET, cdc's tables too), its
		# other tables read whole (compare_catalog.py); 2025's committed under test/data/backup/table_kinds. Then
		# table_kinds_changes.sql's change-tracked rows set to themselves beside a real change, and a differential
		# (table_kinds_over; #850's review).
		golden bak_table_kinds table_kinds_full
		run_sql table_kinds_changes.sql
		sets+=("table_kinds_full|table_kinds_full.bak" "table_kinds_diff|table_kinds_diff.bak")
		overlays+=("table_kinds_over|table_kinds_full|table_kinds_diff")
		;;
	vardecimal)
		# Decimals in the vardecimal storage format, and decimal defaults added over rows (table_kinds PR 2), compressed;
		# then vardecimal_changes.sql's changes and differential. Run by default, compared with RESTORE; 2025's
		# committed under test/data/backup/vardecimal.
		golden bak_vardecimal vardecimal_full
		docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c '"$@" >/tmp/vardecimal_t.log 2>&1' sh \
			"${SQLCMD[@]}" -S localhost -U sa -b -i /tmp/gen/vardecimal_t.sql
		if ! run_sql vardecimal_changes.sql; then
			echo "ERROR: the vardecimal fixture failed; its transaction's log:" >&2
			docker exec "${CONTAINER}" cat /tmp/vardecimal_t.log >&2 || true
			exit 1
		fi
		sets+=("vardecimal_full|vardecimal_full.bak" "vardecimal_diff|vardecimal_diff.bak"
			"vardecimal_log1|vardecimal_log1.trn" "vardecimal_log2|vardecimal_log2.trn")
		overlays+=("vardecimal_over|vardecimal_full|vardecimal_diff")
		chains+=("vardecimal_chain|vardecimal_full,vardecimal_log1,vardecimal_log2,vardecimal_diff")
		;;
	keys)
		# Every index form and the keys spec 089 D4 picks (PR 1b), compressed; then keys_changes.sql's key changes and
		# differential.
		golden bak_keys keys_full
		run_sql keys_changes.sql
		sets+=("keys_full|keys_full.bak" "keys_diff|keys_diff.bak")
		overlays+=("keys_over|keys_full|keys_diff")
		;;
	moves)
		# Rows that move and rowsets read whole (spec 089 PR 1c), compressed; then moves_changes.sql's changes and
		# differential.
		golden bak_moves moves_full
		run_sql moves_changes.sql
		sets+=("moves_full|moves_full.bak" "moves_log|moves_log.trn" "moves_diff|moves_diff.bak")
		overlays+=("moves_over|moves_full|moves_diff")
		;;
	in_memory)
		# A memory-optimized filegroup's container (spec 101 part 2, E4) beside disk-based tables, a plain and a
		# compressed full; then in_memory_changes.sql's changes, a log backup and a differential.
		golden bak_in_memory in_memory_full
		run_sql in_memory_changes.sql
		sets+=("in_memory_full|in_memory_full.bak" "in_memory_xpress|in_memory_xpress.bak"
			"in_memory_log|in_memory_log.trn" "in_memory_diff|in_memory_diff.bak")
		overlays+=("in_memory_over|in_memory_full|in_memory_diff")
		;;
	in_memory_alter)
		# Memory-optimized rows of several versions of their table, and changes in the tail alone (spec 101 part 2 step
		# B); then in_memory_alter_changes.sql's and a differential.
		golden bak_in_memory_alter in_memory_alter_full
		run_sql in_memory_alter_changes.sql
		sets+=("in_memory_alter_full|in_memory_alter_full.bak" "in_memory_alter_diff|in_memory_alter_diff.bak")
		overlays+=("in_memory_alter_over|in_memory_alter_full|in_memory_alter_diff")
		;;
	in_memory_chain)
		# Spec 101 part 2 step B-3: in_memory_chain.sql's full, a transaction in the background open across the first log
		# backup (its output in /tmp, shown when the step failed), then the history's rest.
		docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c '"$@" >/tmp/in_memory_chain_t.log 2>&1' sh \
			"${SQLCMD[@]}" -S localhost -U sa -b -i /tmp/gen/in_memory_chain_t.sql
		run_sql in_memory_chain_changes.sql || {
			echo "ERROR: the in_memory_chain fixture failed past imc_full1; its background transaction's log:" >&2
			docker exec "${CONTAINER}" cat /tmp/in_memory_chain_t.log >&2 || true
			exit 1
		}
		sets+=("imc_full1|imc_full1.bak" "imc_log1|imc_log1.trn" "imc_log2|imc_log2.trn" "imc_diff1|imc_diff1.bak"
			"imc_log3|imc_log3.trn" "imc_log4|imc_log4.trn" "imc_full2|imc_full2.bak" "imc_log5|imc_log5.trn")
		chains+=("in_memory_chain|imc_full1,imc_log1,imc_log2,imc_diff1,imc_log3,imc_log4,imc_full2,imc_log5")
		;;
	in_memory_cci)
		# A memory-optimized table with a clustered columnstore index (review of #845), a compressed full; not in
		# compare_rows.sh's lists (its RESTORE's recovery failed now and then on the lane's runners).
		golden bak_in_memory_cci in_memory_cci_full
		sets+=("in_memory_cci_full|in_memory_cci_full.bak")
		;;
	xml)
		# xml in a backup (spec 086 PR 4, MS-BINXML), compressed; then xml_changes.sql's changes and differential.
		golden bak_xml xml_full
		run_sql xml_changes.sql
		sets+=("xml_full|xml_full.bak" "xml_diff|xml_diff.bak")
		overlays+=("xml_over|xml_full|xml_diff")
		;;
	json)
		# SQL Server 2025's json type (spec 086 PR 6, E9 / E9b), compressed; then json_changes.sql's changes and
		# differential (skipped above below major 17).
		golden bak_json json_full
		run_sql json_changes.sql
		sets+=("json_full|json_full.bak" "json_diff|json_diff.bak")
		overlays+=("json_over|json_full|json_diff")
		;;
	tail_window)
		# Changes at known points of a backup's data copy (spec 085 D11, review of #591; run by default, so the
		# lane checks it on every version; 2025's committed under test/data/backup/tail_window by its
		# generate.sh). The two open transactions first, in the background; their output to logs in /tmp,
		# which the server's user can write.
		for s in open parallel; do
			docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c '"$@" >/tmp/tail_window_'"${s}"'.log 2>&1' sh \
				"${SQLCMD[@]}" -S localhost -U sa -b -i "/tmp/gen/tail_window_${s}.sql"
		done
		tw_failed() {	# $1 = what went wrong
			echo "ERROR: the tail_window fixture $1; its logs:" >&2
			docker exec "${CONTAINER}" sh -c 'cat /tmp/tail_window_*.log 2>/dev/null' >&2 || true
			exit 1
		}
		tw_wait() {	# $1 = a query answering 1 when what is waited for holds
			local _
			for _ in $(seq 1 300); do
				[ "$(scalar "$1" || true)" = 1 ] && return 0
				sleep 0.2
			done
			return 1
		}
		tw_lsn() {	# the log's end, in RESTORE HEADERONLY's numeric form (VLF * 10^15 + offset * 10^5 + slot):
			# sys.dm_db_log_stats takes no lock (fn_dblog in the database waited out its lock timeout, 1222,
			# beside the open transactions)
			scalar "SELECT CAST(CONVERT(bigint, CONVERT(varbinary(4), LEFT(l, 8), 2)) AS decimal(25, 0))
				* 1000000000000000 + CONVERT(bigint, CONVERT(varbinary(4), SUBSTRING(l, 10, 8), 2)) * 100000
				+ CONVERT(int, CONVERT(varbinary(2), RIGHT(l, 4), 2))
				FROM (SELECT log_end_lsn AS l FROM sys.dm_db_log_stats(DB_ID(N'bak_tail_window'))) d"
		}
		lsn_le() {	# $1 <= $2, two LSNs of that form (digits: past bash's integers)
			[ "${#1}" -lt "${#2}" ] || { [ "${#1}" -eq "${#2}" ] && [[ ! "$1" > "$2" ]]; }
		}
		tw_wait "SELECT CASE WHEN (SELECT COUNT(*) FROM bak_tail_window.dbo.rollback_insert WITH (READUNCOMMITTED)) = 150
			AND (SELECT COUNT(*) FROM bak_tail_window.dbo.rollback_delete WITH (READUNCOMMITTED)) = 50
			AND (SELECT n FROM tw_control.dbo.opened WITH (READUNCOMMITTED)) = 1
			AND (SELECT COUNT(*) FROM bak_tail_window.dbo.parallel_open WITH (READUNCOMMITTED)) = 2000 THEN 1 ELSE 0 END" ||
			tw_failed "open transactions did not make their changes in 60 s"
		# A trial backup of the same layout: where its second data pass starts is where the real one's does (a
		# stream header, so at a multiple of 512 -- an MSDA of the filler's random bytes is not), and where its
		# log (MQTL) does.
		tw_with="CHECKSUM, BUFFERCOUNT = 2, MAXTRANSFERSIZE = 65536, NAME = 'tail_window_full'"
		sql -Q "BACKUP DATABASE bak_tail_window TO DISK = '${DIR}/tail_window_trial.bak' WITH FORMAT, INIT, COPY_ONLY, ${tw_with}" >/dev/null
		pass2="$(docker exec "${CONTAINER}" sh -c "grep -obUa MSDA '${DIR}/tail_window_trial.bak' | awk -F: '\$1 % 512 == 0 { n++; if (n == 2) print \$1 }'")"
		log_at="$(docker exec "${CONTAINER}" sh -c "grep -obUa MQTL '${DIR}/tail_window_trial.bak' | awk -F: '\$1 % 4 == 0 { print \$1; exit }'")"
		docker exec "${CONTAINER}" rm -f "${DIR}/tail_window_trial.bak" "${DIR}/tail_window_chain.bak" "${DIR}/tail_window_chain.trn"
		# The reader holds twice. With a second data pass (2019 on): 512 KiB in (within the first pass), then
		# 256 KiB or more past the second pass's start (tail_window_pass1.sql at the first, pass2.sql at the
		# second). SQL Server 2017 copies the data once (its pages changed meanwhile are in the log only: the
		# lane's 2017 backups): one hold, 512 KiB before its log -- inside the filler, the file's last extents,
		# past the other tables' pages -- for pass2.sql, the first hold's script skipped. The holds place the
		# scripts only roughly: the server reads ahead of its writes by more than its buffers (measured on 2019,
		# #631's lane: a run held at 512 KiB had already copied the filler, megabytes on; another started its
		# second pass after every change of pass2.sql). So what the copy caught is checked below, from the
		# server's own answer, not assumed; the lane compares the set as fuzzy whatever it caught.
		if [ -n "${pass2}" ]; then
			hold1=8
			hold2=$(((pass2 + 65535) / 65536 + 4 - hold1))
			first_script=tail_window_pass1.sql
			[ "${hold2}" -gt 0 ] || tw_failed "second data pass at ${pass2}, before the first hold"
			echo ">> tail_window: the second data pass at ${pass2}; the reader holds at ${hold1} and $((hold1 + hold2)) blocks of 64 KiB"
		else
			[ -n "${log_at}" ] || tw_failed "trial backup has neither a second data pass nor a log stream"
			hold1=$(((log_at - 524288) / 65536))
			hold2=0
			first_script=""
			[ "${hold1}" -gt 8 ] || tw_failed "log stream at ${log_at}, too close to the data's start"
			echo ">> tail_window: one data pass, its log at ${log_at}; the reader holds at ${hold1} blocks of 64 KiB"
		fi
		docker exec "${CONTAINER}" sh -c "rm -f ${DIR}/tw.fifo ${DIR}/tw.h1 ${DIR}/tw.g1 ${DIR}/tw.h2 ${DIR}/tw.g2 && mkfifo ${DIR}/tw.fifo"
		docker exec -d "${CONTAINER}" sh -c "{ dd bs=65536 count=${hold1} iflag=fullblock 2>/dev/null; touch ${DIR}/tw.h1;
			while [ ! -e ${DIR}/tw.g1 ]; do sleep 0.2; done; dd bs=65536 count=${hold2} iflag=fullblock 2>/dev/null;
			touch ${DIR}/tw.h2; while [ ! -e ${DIR}/tw.g2 ]; do sleep 0.2; done; cat; } <${DIR}/tw.fifo >${DIR}/tail_window_full.bak"
		# The backup through the FIFO. It writes every block, then fails to set the file's size (error 31 in
		# DiskChangeFileSize, 3013; measured on 2022 and 2025): a FIFO has none. The file is whole -- RESTORE
		# VERIFYONLY below. A version that sets no size ends it with its success line, also taken.
		docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c '"$@" >/tmp/tail_window_backup.log 2>&1' sh \
			"${SQLCMD[@]}" -S localhost -U sa -Q "BACKUP DATABASE bak_tail_window TO DISK = '${DIR}/tw.fifo' WITH FORMAT, INIT, ${tw_with}"
		backing_up="SELECT CASE WHEN EXISTS (SELECT 1 FROM sys.dm_exec_requests WHERE command LIKE 'BACKUP%') THEN 1 ELSE 0 END"
		for hold in 1 2; do
			for _ in $(seq 1 300); do
				docker exec "${CONTAINER}" test -e "${DIR}/tw.h${hold}" && break
				sleep 0.2
			done
			docker exec "${CONTAINER}" test -e "${DIR}/tw.h${hold}" || tw_failed "reader did not reach hold ${hold} in 60 s"
			[ "$(scalar "${backing_up}" || true)" = 1 ] || tw_failed "backup was not running at hold ${hold}"
			echo ">> tail_window: held $(scalar "SELECT CAST(percent_complete AS int) FROM sys.dm_exec_requests WHERE command LIKE 'BACKUP%'")% into the backup"
			if [ "${hold}" = 2 ]; then
				tw_before_pass2="$(tw_lsn)" || tw_failed "could not read the log's end before pass2.sql"
				run_sql tail_window_pass2.sql
			elif [ -n "${first_script}" ]; then
				run_sql "${first_script}"
				tw_after_pass1="$(tw_lsn)" || tw_failed "could not read the log's end after ${first_script}"
			fi
			docker exec "${CONTAINER}" touch "${DIR}/tw.g${hold}"
		done
		tw_wait "SELECT 1 - (${backing_up#SELECT })" || tw_failed "backup did not end 60 s after the reader went on"
		if docker exec "${CONTAINER}" grep -v -e DiskChangeFileSize -e '^Processed ' -e '^Msg 3634' -e '^Msg 3013' -e 'successfully processed' -e 'terminating abnormally' -e '^ *$' /tmp/tail_window_backup.log; then
			tw_failed "backup said more than its FIFO's size error"
		fi
		sql -Q "RESTORE VERIFYONLY FROM DISK = '${DIR}/tail_window_full.bak'" >/dev/null || tw_failed "backup does not verify"
		# The window, from the server's answer: a full backup checkpoints where its last data pass starts
		# (CheckpointLSN; the second pass's, measured: #631's lane). pass2.sql's changes must come after it,
		# else they are in the copy and its tables read consistent; with a second pass, pass1.sql's before it,
		# else the filler is stale. A necessary condition only (where the last pass was when pass2.sql ran is
		# not in the header): the committed set's scenarios are checked by mssql_backup_tail_window.test.
		# Whether log_end_lsn is the last record's LSN or the next one's, a checkpoint equal to it was written
		# after every record before it, so it holds on both sides: a miss is CheckpointLSN > the log's end
		# before pass2.sql, or < the log's end after pass1.sql.
		tw_checkpoint="$(sql -Q "SET NOCOUNT ON; RESTORE HEADERONLY FROM DISK = '${DIR}/tail_window_full.bak'" -s '|' -W |
			awk -F'|' 'NR == 1 { for (i = 1; i <= NF; i++) if ($i == "CheckpointLSN") c = i } NR == 3 && c { print $c }')"
		for v in "${tw_checkpoint}" "${tw_before_pass2}" ${first_script:+"${tw_after_pass1}"}; do
			[[ "${v}" =~ ^[0-9]+$ ]] || tw_failed "an LSN of its window check is not a number: '${v}'"
		done
		tw_missed=""
		if ! lsn_le "${tw_checkpoint}" "${tw_before_pass2}"; then
			tw_missed="its last data pass checkpointed at ${tw_checkpoint}, after pass2.sql began (${tw_before_pass2})"
		elif [ -n "${first_script}" ] && ! lsn_le "${tw_after_pass1}" "${tw_checkpoint}"; then
			tw_missed="its second data pass checkpointed at ${tw_checkpoint}, before pass1.sql ended (${tw_after_pass1})"
		fi
		if [ -z "${tw_missed}" ]; then
			echo ">> tail_window: the window held (CheckpointLSN ${tw_checkpoint})"
		elif [ "${TAIL_WINDOW_REQUIRED:-0}" = 1 ]; then
			tw_failed "missed its window: ${tw_missed}; generate it again"
		else
			echo ">> tail_window: WARNING: missed its window: ${tw_missed} (compared as fuzzy all the same)"
			# On the run's summary too: a lane that misses it every time no longer exercises the dirty cases.
			[ -z "${GITHUB_ACTIONS:-}" ] || echo "::warning::tail_window missed its window: ${tw_missed}"
		fi
		sql -Q "UPDATE tw_control.dbo.phase SET n = 3" >/dev/null
		tw_wait "SELECT CASE WHEN (SELECT COUNT(*) FROM bak_tail_window.dbo.parallel_open WITH (READUNCOMMITTED)) = 0 THEN 1 ELSE 0 END" ||
			tw_failed "open transaction did not end 60 s after it was asked to"
		docker exec "${CONTAINER}" rm -f "${DIR}/tw.fifo" "${DIR}/tw.h1" "${DIR}/tw.g1" "${DIR}/tw.h2" "${DIR}/tw.g2"
		run_sql tail_window_report.sql
		sets+=("tail_window_full|tail_window_full.bak")
		;;
	ddl_window)
		# Spec 090 PR 2 (D10): DDL in a backup's tail, made as tail_window is -- the backup written into a FIFO this
		# script reads, held inside its last data pass while ddl_window_hold.sql commits and rolls back DDL, and
		# ddl_window_open.sql's transaction, begun right after (an open DDL holds metadata locks the hold's would wait
		# for: measured on 2025, 1222), open across the backup's end. Run by default: the oracle lane compares it in
		# restore mode on every version (compare_rows.sh RECOVERY; measured equal on 2019, 2022 and 2025).
		dw_failed() {	# $1 = what went wrong
			echo "ERROR: the ddl_window fixture $1; its logs:" >&2
			docker exec "${CONTAINER}" sh -c 'cat /tmp/ddl_window_*.log 2>/dev/null' >&2 || true
			exit 1
		}
		dw_wait() {	# $1 = a query answering 1 when what is waited for holds
			local _
			for _ in $(seq 1 300); do
				[ "$(scalar "$1" || true)" = 1 ] && return 0
				sleep 0.2
			done
			return 1
		}
		dw_lsn() {	# the log's end, as tail_window's tw_lsn reads it (RESTORE HEADERONLY's numeric form)
			scalar "SELECT CAST(CONVERT(bigint, CONVERT(varbinary(4), LEFT(l, 8), 2)) AS decimal(25, 0))
				* 1000000000000000 + CONVERT(bigint, CONVERT(varbinary(4), SUBSTRING(l, 10, 8), 2)) * 100000
				+ CONVERT(int, CONVERT(varbinary(2), RIGHT(l, 4), 2))
				FROM (SELECT log_end_lsn AS l FROM sys.dm_db_log_stats(DB_ID(N'bak_ddl_window'))) d"
		}
		dw_lsn_le() {	# $1 <= $2, two LSNs of that form (digits: past bash's integers)
			[ "${#1}" -lt "${#2}" ] || { [ "${#1}" -eq "${#2}" ] && [[ ! "$1" > "$2" ]]; }
		}
		# Spec 090: up to WINDOW_ATTEMPTS backups (window_again): a miss is a matter of the runner's timing.
		for attempt in $(seq 1 "${WINDOW_ATTEMPTS:-3}"); do
			dw_with="CHECKSUM, BUFFERCOUNT = 2, MAXTRANSFERSIZE = 65536, NAME = 'ddl_window_full'"
			sql -Q "BACKUP DATABASE bak_ddl_window TO DISK = '${DIR}/ddl_window_trial.bak' WITH FORMAT, INIT, COPY_ONLY, ${dw_with}" >/dev/null
			pass2="$(docker exec "${CONTAINER}" sh -c "grep -obUa MSDA '${DIR}/ddl_window_trial.bak' | awk -F: '\$1 % 512 == 0 { n++; if (n == 2) print \$1 }'")"
			log_at="$(docker exec "${CONTAINER}" sh -c "grep -obUa MQTL '${DIR}/ddl_window_trial.bak' | awk -F: '\$1 % 4 == 0 { print \$1; exit }'")"
			docker exec "${CONTAINER}" rm -f "${DIR}/ddl_window_trial.bak" "${DIR}/ddl_window_chain.bak" "${DIR}/ddl_window_chain.trn"
			# Two holds, as tail_window's: 512 KiB in (the first data pass), where the filler is changed so the second pass
			# copies its extents again, then 256 KiB past the second pass's start, where ddl_window_hold.sql runs, the
			# catalog's pages copied already. 2017 copies the data once: one hold, 512 KiB before its log.
			if [ -n "${pass2}" ]; then
				hold1=8
				hold2=$(((pass2 + 65535) / 65536 + 4 - hold1))
				[ "${hold2}" -gt 0 ] || dw_failed "second data pass at ${pass2}, before the first hold"
			else
				[ -n "${log_at}" ] || dw_failed "trial backup has neither a second data pass nor a log stream"
				hold1=$(((log_at - 524288) / 65536))
				hold2=0
				[ "${hold1}" -gt 8 ] || dw_failed "log stream at ${log_at}, too close to the data's start"
			fi
			echo ">> ddl_window: the reader holds at ${hold1} and $((hold1 + hold2)) blocks of 64 KiB"
			docker exec "${CONTAINER}" sh -c "rm -f ${DIR}/dw.fifo ${DIR}/dw.h1 ${DIR}/dw.g1 ${DIR}/dw.h2 ${DIR}/dw.g2 && mkfifo ${DIR}/dw.fifo"
			docker exec -d "${CONTAINER}" sh -c "{ dd bs=65536 count=${hold1} iflag=fullblock 2>/dev/null; touch ${DIR}/dw.h1;
				while [ ! -e ${DIR}/dw.g1 ]; do sleep 0.2; done; dd bs=65536 count=${hold2} iflag=fullblock 2>/dev/null;
				touch ${DIR}/dw.h2; while [ ! -e ${DIR}/dw.g2 ]; do sleep 0.2; done; cat; } <${DIR}/dw.fifo >${DIR}/ddl_window_full.bak"
			docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c '"$@" >/tmp/ddl_window_backup.log 2>&1' sh \
				"${SQLCMD[@]}" -S localhost -U sa -Q "BACKUP DATABASE bak_ddl_window TO DISK = '${DIR}/dw.fifo' WITH FORMAT, INIT, ${dw_with}"
			backing_up="SELECT CASE WHEN EXISTS (SELECT 1 FROM sys.dm_exec_requests WHERE command LIKE 'BACKUP%') THEN 1 ELSE 0 END"
			for hold in 1 2; do
				for _ in $(seq 1 300); do
					docker exec "${CONTAINER}" test -e "${DIR}/dw.h${hold}" && break
					sleep 0.2
				done
				docker exec "${CONTAINER}" test -e "${DIR}/dw.h${hold}" || dw_failed "reader did not reach hold ${hold} in 60 s"
				[ "$(scalar "${backing_up}" || true)" = 1 ] || dw_failed "backup was not running at hold ${hold}"
				if [ "${hold}" = 2 ] || [ -z "${pass2}" ]; then
					dw_before_hold="$(dw_lsn)" || dw_failed "could not read the log's end before ddl_window_hold.sql"
					run_sql ddl_window_hold.sql
					docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c '"$@" >/tmp/ddl_window_open.log 2>&1' sh \
						"${SQLCMD[@]}" -S localhost -U sa -b -i /tmp/gen/ddl_window_open.sql
					dw_wait "SELECT CASE WHEN (SELECT n FROM dw_control.dbo.opened WITH (READUNCOMMITTED)) = 1 THEN 1 ELSE 0 END" ||
						dw_failed "open transaction did not make its changes in 60 s"
				else
					sql -Q "USE bak_ddl_window; UPDATE dbo.filler SET n = n + 1; CHECKPOINT" >/dev/null
				fi
				docker exec "${CONTAINER}" touch "${DIR}/dw.g${hold}"
				[ -n "${pass2}" ] || docker exec "${CONTAINER}" touch "${DIR}/dw.g2"
				[ -n "${pass2}" ] || break
			done
			dw_wait "SELECT 1 - (${backing_up#SELECT })" || dw_failed "backup did not end 60 s after the reader went on"
			if docker exec "${CONTAINER}" grep -v -e DiskChangeFileSize -e '^Processed ' -e '^Msg 3634' -e '^Msg 3013' -e 'successfully processed' -e 'terminating abnormally' -e '^ *$' /tmp/ddl_window_backup.log; then
				dw_failed "backup said more than its FIFO's size error"
			fi
			sql -Q "RESTORE VERIFYONLY FROM DISK = '${DIR}/ddl_window_full.bak'" >/dev/null || dw_failed "backup does not verify"
			# The window, as tail_window's check reads it: the last data pass checkpoints where it starts (CheckpointLSN),
			# and ddl_window_hold.sql's DDL must come after it, else the copy holds it and the set tests no DDL in the
			# tail. Refused: a lane that missed it would pass without the case.
			dw_checkpoint="$(sql -Q "SET NOCOUNT ON; RESTORE HEADERONLY FROM DISK = '${DIR}/ddl_window_full.bak'" -s '|' -W |
				awk -F'|' 'NR == 1 { for (i = 1; i <= NF; i++) if ($i == "CheckpointLSN") c = i } NR == 3 && c { print $c }')"
			for v in "${dw_checkpoint}" "${dw_before_hold}"; do
				[[ "${v}" =~ ^[0-9]+$ ]] || dw_failed "an LSN of its window check is not a number: '${v}'"
			done
			if [ "${attempt}" -gt "${WINDOW_FORCE_MISSES:-0}" ] && dw_lsn_le "${dw_checkpoint}" "${dw_before_hold}"; then
				break
			fi
			missed="its last data pass checkpointed at ${dw_checkpoint}, after ddl_window_hold.sql began (${dw_before_hold})"
			[ "${attempt}" -gt "${WINDOW_FORCE_MISSES:-0}" ] || missed="WINDOW_FORCE_MISSES takes attempt ${attempt} for a miss"
			[ "${attempt}" -lt "${WINDOW_ATTEMPTS:-3}" ] ||
				dw_failed "missed its window in every one of ${attempt} attempts, the last: ${missed}; generate it again"
			window_again "ddl_window" "bak_ddl_window" "dw_control" "dw" "${missed}" "${attempt}"
		done
		echo ">> ddl_window: the window held (CheckpointLSN ${dw_checkpoint})"
		sql -Q "UPDATE dw_control.dbo.phase SET n = 3" >/dev/null
		dw_wait "SELECT CASE WHEN (SELECT n FROM dw_control.dbo.opened) = 2 THEN 1 ELSE 0 END" ||
			dw_failed "open transaction did not end 60 s after it was asked to"
		docker exec "${CONTAINER}" rm -f "${DIR}/dw.fifo" "${DIR}/dw.h1" "${DIR}/dw.g1" "${DIR}/dw.h2" "${DIR}/dw.g2"
		sets+=("ddl_window_full|ddl_window_full.bak")
		;;
	undo_window)
		# Spec 085 D11: a rollback under way at the backup's end, and index pages emptied and freed while it copies, held as
		# ddl_window's (undo_window.sql says what each table is). Run by default, compared as compare_rows.sh's FUZZY and
		# RECOVERY; committed with UNDO_WINDOW_ROWS=50000. Below that the rollback may end inside the backup.
		uw_failed() {	# $1 = what went wrong
			echo "ERROR: the undo_window fixture $1; its logs:" >&2
			docker exec "${CONTAINER}" sh -c 'cat /tmp/undo_window_*.log 2>/dev/null' >&2 || true
			exit 1
		}
		uw_wait() {	# $1 = a query answering 1 when what is waited for holds
			local _
			for _ in $(seq 1 300); do
				[ "$(scalar "$1" || true)" = 1 ] && return 0
				sleep 0.2
			done
			return 1
		}
		uw_lsn() {	# the log's end, as tail_window's tw_lsn reads it (RESTORE HEADERONLY's numeric form)
			scalar "SELECT CAST(CONVERT(bigint, CONVERT(varbinary(4), LEFT(l, 8), 2)) AS decimal(25, 0))
				* 1000000000000000 + CONVERT(bigint, CONVERT(varbinary(4), SUBSTRING(l, 10, 8), 2)) * 100000
				+ CONVERT(int, CONVERT(varbinary(2), RIGHT(l, 4), 2))
				FROM (SELECT log_end_lsn AS l FROM sys.dm_db_log_stats(DB_ID(N'bak_undo_window'))) d"
		}
		uw_lsn_le() {	# $1 <= $2, two LSNs of that form (digits: past bash's integers)
			[ "${#1}" -lt "${#2}" ] || { [ "${#1}" -eq "${#2}" ] && [[ ! "$1" > "$2" ]]; }
		}
		uw_undo() {	# starts the rollback, then $1 (a shell command) or $2 (T-SQL) the moment the small tables are undone: the
			# rollback has a second or two left, so from the same docker exec, or the same batch
			docker exec -e SQLCMDPASSWORD -e THEN="$1" "${CONTAINER}" sh -c '"$@" >/tmp/undo_window_hold.log 2>&1 && eval "${THEN}"' sh \
				"${SQLCMD[@]}" -S localhost -U sa -b -Q "SET NOCOUNT ON; UPDATE uw_control.dbo.phase SET n = 2; DECLARE @n int = 0;
					WHILE (SELECT SUM(v) FROM bak_undo_window.dbo.small_heap WITH (READUNCOMMITTED)) <> 0
						OR (SELECT SUM(v) FROM bak_undo_window.dbo.small_tree WITH (READUNCOMMITTED)) <> 0
					BEGIN
						SET @n += 1;
						IF @n > 3000 THROW 50000, 'the small tables were not undone in 30 s', 1;
						WAITFOR DELAY '00:00:00.010';
					END; ${2:-}" || uw_failed "small tables were not undone"
		}
		uw_field() {	# $1 = a backup, $2 = a column of its RESTORE HEADERONLY
			sql -Q "SET NOCOUNT ON; RESTORE HEADERONLY FROM DISK = '${DIR}/$1.bak'" -s '|' -W |
				awk -F'|' -v f="$2" 'NR == 1 { for (i = 1; i <= NF; i++) if ($i == f) c = i } NR == 3 && c { print $c }'
		}
		uw_open() {	# $1 = a script of the background transactions'
			docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c '"$@" >/tmp/undo_window_'"$1"'.log 2>&1' sh \
				"${SQLCMD[@]}" -S localhost -U sa -b -i "/tmp/gen/undo_window_$1.sql"
			uw_wait "SELECT n FROM uw_control.dbo.opened WITH (READUNCOMMITTED) WHERE who = '$1'" ||
				uw_failed "open transactions did not make their changes in 60 s"
		}
		uw_under_way() {	# whether $1's log ends inside the rollback, which is waited for
			uw_wait "SELECT CASE WHEN (SELECT n FROM uw_control.dbo.opened WHERE who = 'open') = 2 THEN 1 ELSE 0 END" ||
				uw_failed "rollback did not end 60 s after the backup"
			uw_undone="$(scalar "SELECT undone FROM uw_control.dbo.phase")"
			uw_last="$(uw_field "$1" LastLSN)"
			[[ "${uw_undone}" =~ ^[0-9]+$ && "${uw_last}" =~ ^[0-9]+$ ]] ||
				uw_failed "an LSN of its rollback is not a number: '${uw_undone}', '${uw_last}'"
			! uw_lsn_le "${uw_undone}" "${uw_last}"
		}
		for attempt in $(seq 1 "${WINDOW_ATTEMPTS:-3}"); do
			uw_open open
			uw_open delete
			uw_with="CHECKSUM, BUFFERCOUNT = 2, MAXTRANSFERSIZE = 65536, NAME = 'undo_window_full'"
			sql -Q "BACKUP DATABASE bak_undo_window TO DISK = '${DIR}/undo_window_trial.bak' WITH FORMAT, INIT, COPY_ONLY, ${uw_with}" >/dev/null
			pass2="$(docker exec "${CONTAINER}" sh -c "grep -obUa MSDA '${DIR}/undo_window_trial.bak' | awk -F: '\$1 % 512 == 0 { n++; if (n == 2) print \$1 }'")"
			log_at="$(docker exec "${CONTAINER}" sh -c "grep -obUa MQTL '${DIR}/undo_window_trial.bak' | awk -F: '\$1 % 4 == 0 { print \$1; exit }'")"
			docker exec "${CONTAINER}" rm -f "${DIR}/undo_window_trial.bak"
			# Two holds, as tail_window's: 512 KiB in (the first data pass), where the filler is changed so the second pass
			# copies its extents again, then 256 KiB past the second pass's start, the changed tables' pages copied
			# already. 2017 copies the data once: one hold, 512 KiB before its log.
			if [ -n "${pass2}" ]; then
				hold1=8
				hold2=$(((pass2 + 65535) / 65536 + 4 - hold1))
				[ "${hold2}" -gt 0 ] || uw_failed "second data pass at ${pass2}, before the first hold"
			else
				[ -n "${log_at}" ] || uw_failed "trial backup has neither a second data pass nor a log stream"
				hold1=$(((log_at - 524288) / 65536))
				hold2=0
				[ "${hold1}" -gt 8 ] || uw_failed "log stream at ${log_at}, too close to the data's start"
			fi
			echo ">> undo_window: the reader holds at ${hold1} and $((hold1 + hold2)) blocks of 64 KiB"
			docker exec "${CONTAINER}" sh -c "rm -f ${DIR}/uw.fifo ${DIR}/uw.h1 ${DIR}/uw.g1 ${DIR}/uw.h2 ${DIR}/uw.g2 && mkfifo ${DIR}/uw.fifo"
			docker exec -d "${CONTAINER}" sh -c "{ dd bs=65536 count=${hold1} iflag=fullblock 2>/dev/null; touch ${DIR}/uw.h1;
				while [ ! -e ${DIR}/uw.g1 ]; do sleep 0.2; done; dd bs=65536 count=${hold2} iflag=fullblock 2>/dev/null;
				touch ${DIR}/uw.h2; while [ ! -e ${DIR}/uw.g2 ]; do sleep 0.02; done; cat; } <${DIR}/uw.fifo >${DIR}/undo_window_full.bak"
			docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c '"$@" >/tmp/undo_window_backup.log 2>&1' sh \
				"${SQLCMD[@]}" -S localhost -U sa -Q "BACKUP DATABASE bak_undo_window TO DISK = '${DIR}/uw.fifo' WITH FORMAT, INIT, ${uw_with}"
			backing_up="SELECT CASE WHEN EXISTS (SELECT 1 FROM sys.dm_exec_requests WHERE command LIKE 'BACKUP%') THEN 1 ELSE 0 END"
			for hold in 1 2; do
				for _ in $(seq 1 300); do
					docker exec "${CONTAINER}" test -e "${DIR}/uw.h${hold}" && break
					sleep 0.2
				done
				docker exec "${CONTAINER}" test -e "${DIR}/uw.h${hold}" || uw_failed "reader did not reach hold ${hold} in 60 s"
				[ "$(scalar "${backing_up}" || true)" = 1 ] || uw_failed "backup was not running at hold ${hold}"
				if [ "${hold}" = 2 ] || [ -z "${pass2}" ]; then
					uw_before_hold="$(uw_lsn)" || uw_failed "could not read the log's end before the hold's changes"
					sql -Q "UPDATE uw_control.dbo.phase SET n = 1" >/dev/null
					# The deleted rows' removal is the server's ghost cleanup, every 5 to 10 s (sp_clean_db_free_space would
					# wait for the open transaction's page locks).
					for _ in $(seq 1 60); do
						left="$(scalar "SELECT reserved_page_count FROM bak_undo_window.sys.dm_db_partition_stats WHERE object_id = OBJECT_ID('bak_undo_window.dbo.emptied')" || true)"
						[ "${left:-999}" -lt 60 ] && break
						sleep 1
					done
					[ "${left:-999}" -lt 60 ] || uw_failed "emptied pages were not freed in 60 s (${left:-?} left)"
					sql -Q "TRUNCATE TABLE bak_undo_window.dbo.truncated" >/dev/null
					uw_undo "touch '${DIR}/uw.g1' '${DIR}/uw.g2'"
				else
					sql -Q "USE bak_undo_window; UPDATE dbo.filler SET n = n + 1; CHECKPOINT" >/dev/null
				fi
				docker exec "${CONTAINER}" touch "${DIR}/uw.g${hold}"
				[ -n "${pass2}" ] || docker exec "${CONTAINER}" touch "${DIR}/uw.g2"
				[ -n "${pass2}" ] || break
			done
			uw_wait "SELECT 1 - (${backing_up#SELECT })" || uw_failed "backup did not end 60 s after the reader went on"
			if docker exec "${CONTAINER}" grep -v -e DiskChangeFileSize -e '^Processed ' -e '^Msg 3634' -e '^Msg 3013' -e 'successfully processed' -e 'terminating abnormally' -e '^ *$' /tmp/undo_window_backup.log; then
				uw_failed "backup said more than its FIFO's size error"
			fi
			sql -Q "RESTORE VERIFYONLY FROM DISK = '${DIR}/undo_window_full.bak'" >/dev/null || uw_failed "backup does not verify"
			# The window, as tail_window's check reads it: the last data pass checkpoints where it starts (CheckpointLSN),
			# and the hold's changes must come after it; and the rollback must outlast the backup when it has the rows for
			# it. Refused: a lane that missed it would pass without the case.
			uw_checkpoint="$(uw_field undo_window_full CheckpointLSN)"
			undoing=0
			! uw_under_way undo_window_full || undoing=1
			for v in "${uw_checkpoint}" "${uw_before_hold}"; do
				[[ "${v}" =~ ^[0-9]+$ ]] || uw_failed "an LSN of its window check is not a number: '${v}'"
			done
			missed="its rollback ended before the backup did"
			uw_lsn_le "${uw_checkpoint}" "${uw_before_hold}" ||
				missed="its last data pass checkpointed at ${uw_checkpoint}, after the hold's changes began (${uw_before_hold})"
			if [ "${attempt}" -gt "${WINDOW_FORCE_MISSES:-0}" ] && uw_lsn_le "${uw_checkpoint}" "${uw_before_hold}" &&
				{ [ "${undoing}" = 1 ] || [ "${UNDO_WINDOW_ROWS:-300000}" -lt 50000 ]; }; then
				break
			fi
			[ "${attempt}" -gt "${WINDOW_FORCE_MISSES:-0}" ] || missed="WINDOW_FORCE_MISSES takes attempt ${attempt} for a miss"
			[ "${attempt}" -lt "${WINDOW_ATTEMPTS:-3}" ] ||
				uw_failed "missed its window in every one of ${attempt} attempts, the last: ${missed}; generate it again"
			window_again "undo_window" "bak_undo_window" "uw_control" "uw" "${missed}" "${attempt}"
		done
		echo ">> undo_window: the window held (CheckpointLSN ${uw_checkpoint}; its rollback $([ "${undoing}" = 1 ] && echo "under way" || echo "ended"))"
		docker exec "${CONTAINER}" rm -f "${DIR}/uw.fifo" "${DIR}/uw.h1" "${DIR}/uw.g1" "${DIR}/uw.h2" "${DIR}/uw.g2"
		sets+=("undo_window_full|undo_window_full.bak")
		# The rollback again, a whole backup taken once the small tables are undone: their pages' copies hold every change
		# and its undo, big's do not.
		for attempt in $(seq 1 "${WINDOW_ATTEMPTS:-3}"); do
			sql -Q "UPDATE uw_control.dbo.phase SET n = 0, undone = NULL; UPDATE uw_control.dbo.opened SET n = 0" >/dev/null
			uw_open open
			uw_undo true "BACKUP DATABASE bak_undo_window TO DISK = '${DIR}/undo_window_whole.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'undo_window_whole'"
			if uw_under_way undo_window_whole; then
				echo ">> undo_window: undo_window_whole's rollback under way"
				break
			fi
			[ "${UNDO_WINDOW_ROWS:-300000}" -ge 50000 ] || break
			[ "${attempt}" -lt "${WINDOW_ATTEMPTS:-3}" ] && continue
			[ "${UNDO_WINDOW_REQUIRED:-0}" != 1 ] ||
				uw_failed "rollback ended before undo_window_whole's backup in ${attempt} attempts; generate it again"
			# Compared all the same (every table consistent): undo_window_full has the rollback under way.
			echo ">> undo_window: WARNING: the rollback ended before undo_window_whole's backup in ${attempt} attempts"
			[ -z "${GITHUB_ACTIONS:-}" ] || echo "::warning::undo_window_whole missed its rollback under way"
		done
		sets+=("undo_window_whole|undo_window_whole.bak")
		;;
	columnstore_window)
		# Spec 090 PR 4 (the columnstore part): clustered columnstore tables changed in a backup's tail, made as ddl_window's
		# is -- the backup written into a FIFO this script reads, held inside its last data pass while
		# columnstore_window_hold.sql commits its changes, and columnstore_window_open.sql's transaction, begun right after,
		# open across the backup's end. Run by default: the oracle lane compares it in restore mode (compare_rows.sh
		# RECOVERY).
		cw_failed() {	# $1 = what went wrong
			echo "ERROR: the columnstore_window fixture $1; its logs:" >&2
			docker exec "${CONTAINER}" sh -c 'cat /tmp/columnstore_window_*.log 2>/dev/null' >&2 || true
			exit 1
		}
		cw_wait() {	# $1 = a query answering 1 when what is waited for holds
			local _
			for _ in $(seq 1 300); do
				[ "$(scalar "$1" || true)" = 1 ] && return 0
				sleep 0.2
			done
			return 1
		}
		cw_lsn() {	# the log's end, as tail_window's tw_lsn reads it (RESTORE HEADERONLY's numeric form)
			scalar "SELECT CAST(CONVERT(bigint, CONVERT(varbinary(4), LEFT(l, 8), 2)) AS decimal(25, 0))
				* 1000000000000000 + CONVERT(bigint, CONVERT(varbinary(4), SUBSTRING(l, 10, 8), 2)) * 100000
				+ CONVERT(int, CONVERT(varbinary(2), RIGHT(l, 4), 2))
				FROM (SELECT log_end_lsn AS l FROM sys.dm_db_log_stats(DB_ID(N'bak_cs_window'))) d"
		}
		cw_lsn_le() {	# $1 <= $2, two LSNs of that form (digits: past bash's integers)
			[ "${#1}" -lt "${#2}" ] || { [ "${#1}" -eq "${#2}" ] && [[ ! "$1" > "$2" ]]; }
		}
		# Spec 090: up to WINDOW_ATTEMPTS backups (window_again): a miss is a matter of the runner's timing.
		for attempt in $(seq 1 "${WINDOW_ATTEMPTS:-3}"); do
			cw_with="CHECKSUM, BUFFERCOUNT = 2, MAXTRANSFERSIZE = 65536, NAME = 'columnstore_window_full'"
			sql -Q "BACKUP DATABASE bak_cs_window TO DISK = '${DIR}/columnstore_window_trial.bak' WITH FORMAT, INIT, COPY_ONLY, ${cw_with}" >/dev/null
			pass2="$(docker exec "${CONTAINER}" sh -c "grep -obUa MSDA '${DIR}/columnstore_window_trial.bak' | awk -F: '\$1 % 512 == 0 { n++; if (n == 2) print \$1 }'")"
			log_at="$(docker exec "${CONTAINER}" sh -c "grep -obUa MQTL '${DIR}/columnstore_window_trial.bak' | awk -F: '\$1 % 4 == 0 { print \$1; exit }'")"
			docker exec "${CONTAINER}" rm -f "${DIR}/columnstore_window_trial.bak" "${DIR}/columnstore_window_chain.bak" "${DIR}/columnstore_window_chain.trn"
			# Two holds, as tail_window's: 512 KiB in (the first data pass), where the filler is changed so the second pass
			# copies its extents again, then 256 KiB past the second pass's start, where columnstore_window_hold.sql runs,
			# the tables' pages copied already (the second pass copies only the extents the first saw change: the
			# filler's). 2017 copies the data once: one hold, 512 KiB before its log.
			if [ -n "${pass2}" ]; then
				hold1=8
				hold2=$(((pass2 + 65535) / 65536 + 4 - hold1))
				[ "${hold2}" -gt 0 ] || cw_failed "second data pass at ${pass2}, before the first hold"
			else
				[ -n "${log_at}" ] || cw_failed "trial backup has neither a second data pass nor a log stream"
				hold1=$(((log_at - 524288) / 65536))
				hold2=0
				[ "${hold1}" -gt 8 ] || cw_failed "log stream at ${log_at}, too close to the data's start"
			fi
			echo ">> columnstore_window: the reader holds at ${hold1} and $((hold1 + hold2)) blocks of 64 KiB"
			docker exec "${CONTAINER}" sh -c "rm -f ${DIR}/cw.fifo ${DIR}/cw.h1 ${DIR}/cw.g1 ${DIR}/cw.h2 ${DIR}/cw.g2 && mkfifo ${DIR}/cw.fifo"
			docker exec -d "${CONTAINER}" sh -c "{ dd bs=65536 count=${hold1} iflag=fullblock 2>/dev/null; touch ${DIR}/cw.h1;
				while [ ! -e ${DIR}/cw.g1 ]; do sleep 0.2; done; dd bs=65536 count=${hold2} iflag=fullblock 2>/dev/null;
				touch ${DIR}/cw.h2; while [ ! -e ${DIR}/cw.g2 ]; do sleep 0.2; done; cat; } <${DIR}/cw.fifo >${DIR}/columnstore_window_full.bak"
			docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c '"$@" >/tmp/columnstore_window_backup.log 2>&1' sh \
				"${SQLCMD[@]}" -S localhost -U sa -Q "BACKUP DATABASE bak_cs_window TO DISK = '${DIR}/cw.fifo' WITH FORMAT, INIT, ${cw_with}"
			backing_up="SELECT CASE WHEN EXISTS (SELECT 1 FROM sys.dm_exec_requests WHERE command LIKE 'BACKUP%') THEN 1 ELSE 0 END"
			for hold in 1 2; do
				for _ in $(seq 1 300); do
					docker exec "${CONTAINER}" test -e "${DIR}/cw.h${hold}" && break
					sleep 0.2
				done
				docker exec "${CONTAINER}" test -e "${DIR}/cw.h${hold}" || cw_failed "reader did not reach hold ${hold} in 60 s"
				[ "$(scalar "${backing_up}" || true)" = 1 ] || cw_failed "backup was not running at hold ${hold}"
				if [ "${hold}" = 2 ] || [ -z "${pass2}" ]; then
					cw_before_hold="$(cw_lsn)" || cw_failed "could not read the log's end before columnstore_window_hold.sql"
					run_sql columnstore_window_hold.sql
					docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c '"$@" >/tmp/columnstore_window_open.log 2>&1' sh \
						"${SQLCMD[@]}" -S localhost -U sa -b -i /tmp/gen/columnstore_window_open.sql
					cw_wait "SELECT CASE WHEN (SELECT n FROM cw_control.dbo.opened WITH (READUNCOMMITTED)) = 1 THEN 1 ELSE 0 END" ||
						cw_failed "open transaction did not make its changes in 60 s"
				else
					sql -Q "USE bak_cs_window; UPDATE dbo.filler SET n = n + 1; CHECKPOINT" >/dev/null
				fi
				docker exec "${CONTAINER}" touch "${DIR}/cw.g${hold}"
				[ -n "${pass2}" ] || docker exec "${CONTAINER}" touch "${DIR}/cw.g2"
				[ -n "${pass2}" ] || break
			done
			cw_wait "SELECT 1 - (${backing_up#SELECT })" || cw_failed "backup did not end 60 s after the reader went on"
			if docker exec "${CONTAINER}" grep -v -e DiskChangeFileSize -e '^Processed ' -e '^Msg 3634' -e '^Msg 3013' -e 'successfully processed' -e 'terminating abnormally' -e '^ *$' /tmp/columnstore_window_backup.log; then
				cw_failed "backup said more than its FIFO's size error"
			fi
			sql -Q "RESTORE VERIFYONLY FROM DISK = '${DIR}/columnstore_window_full.bak'" >/dev/null || cw_failed "backup does not verify"
			# The window, as tail_window's check reads it: the last data pass checkpoints where it starts (CheckpointLSN),
			# and columnstore_window_hold.sql's changes must come after it, else the copy holds them and the set tests no
			# columnstore change in the tail. Refused: a lane that missed it would pass without the case.
			cw_checkpoint="$(sql -Q "SET NOCOUNT ON; RESTORE HEADERONLY FROM DISK = '${DIR}/columnstore_window_full.bak'" -s '|' -W |
				awk -F'|' 'NR == 1 { for (i = 1; i <= NF; i++) if ($i == "CheckpointLSN") c = i } NR == 3 && c { print $c }')"
			for v in "${cw_checkpoint}" "${cw_before_hold}"; do
				[[ "${v}" =~ ^[0-9]+$ ]] || cw_failed "an LSN of its window check is not a number: '${v}'"
			done
			if [ "${attempt}" -gt "${WINDOW_FORCE_MISSES:-0}" ] && cw_lsn_le "${cw_checkpoint}" "${cw_before_hold}"; then
				break
			fi
			missed="its last data pass checkpointed at ${cw_checkpoint}, after columnstore_window_hold.sql began (${cw_before_hold})"
			[ "${attempt}" -gt "${WINDOW_FORCE_MISSES:-0}" ] || missed="WINDOW_FORCE_MISSES takes attempt ${attempt} for a miss"
			[ "${attempt}" -lt "${WINDOW_ATTEMPTS:-3}" ] ||
				cw_failed "missed its window in every one of ${attempt} attempts, the last: ${missed}; generate it again"
			window_again "columnstore_window" "bak_cs_window" "cw_control" "cw" "${missed}" "${attempt}"
		done
		echo ">> columnstore_window: the window held (CheckpointLSN ${cw_checkpoint})"
		sql -Q "UPDATE cw_control.dbo.phase SET n = 3" >/dev/null
		cw_wait "SELECT CASE WHEN (SELECT n FROM cw_control.dbo.opened) = 2 THEN 1 ELSE 0 END" ||
			cw_failed "open transaction did not end 60 s after it was asked to"
		docker exec "${CONTAINER}" rm -f "${DIR}/cw.fifo" "${DIR}/cw.h1" "${DIR}/cw.g1" "${DIR}/cw.h2" "${DIR}/cw.g2"
		sql -Q "DBCC TRACEOFF (634, -1) WITH NO_INFOMSGS" >/dev/null	# columnstore_window.sql held the tuple mover
		sets+=("columnstore_window_full|columnstore_window_full.bak")
		;;
	row_window | page_window | xml_window)
		# Spec 090 PR 4b: ROW-compressed tables (page_window, PR 4c: PAGE; xml_window, issue #813: a primary XML index
		# REBUILT) changed in a backup's tail, made as columnstore_window's is -- the backup written into a FIFO this script reads, held inside its last data pass
		# while ${fixture}_hold.sql commits its changes, and ${fixture}_open.sql's transaction, begun right after, open
		# across the backup's end -- then ${fixture}_after, a full once that transaction rolled back (nothing changed
		# since: the RESTORE's rows). Run by default: the oracle lane compares ${fixture}_full in restore mode
		# (compare_rows.sh RECOVERY).
		rw_failed() {	# $1 = what went wrong
			echo "ERROR: the ${fixture} fixture $1; its logs:" >&2
			docker exec "${CONTAINER}" sh -c "cat /tmp/${fixture}_*.log 2>/dev/null" >&2 || true
			exit 1
		}
		rw_wait() {	# $1 = a query answering 1 when what is waited for holds
			local _
			for _ in $(seq 1 300); do
				[ "$(scalar "$1" || true)" = 1 ] && return 0
				sleep 0.2
			done
			return 1
		}
		rw_lsn() {	# the log's end, as columnstore_window's cw_lsn reads it
			scalar "SELECT CAST(CONVERT(bigint, CONVERT(varbinary(4), LEFT(l, 8), 2)) AS decimal(25, 0))
				* 1000000000000000 + CONVERT(bigint, CONVERT(varbinary(4), SUBSTRING(l, 10, 8), 2)) * 100000
				+ CONVERT(int, CONVERT(varbinary(2), RIGHT(l, 4), 2))
				FROM (SELECT log_end_lsn AS l FROM sys.dm_db_log_stats(DB_ID(N'bak_${fixture}'))) d"
		}
		rw_lsn_le() {	# $1 <= $2, two LSNs of that form (digits: past bash's integers)
			[ "${#1}" -lt "${#2}" ] || { [ "${#1}" -eq "${#2}" ] && [[ ! "$1" > "$2" ]]; }
		}
		# Spec 090: up to WINDOW_ATTEMPTS backups (window_again): a miss is a matter of the runner's timing.
		for attempt in $(seq 1 "${WINDOW_ATTEMPTS:-3}"); do
			rw_with="CHECKSUM, BUFFERCOUNT = 2, MAXTRANSFERSIZE = 65536, NAME = '${fixture}_full'"
			sql -Q "BACKUP DATABASE bak_${fixture} TO DISK = '${DIR}/${fixture}_trial.bak' WITH FORMAT, INIT, COPY_ONLY, ${rw_with}" >/dev/null
			pass2="$(docker exec "${CONTAINER}" sh -c "grep -obUa MSDA '${DIR}/${fixture}_trial.bak' | awk -F: '\$1 % 512 == 0 { n++; if (n == 2) print \$1 }'")"
			log_at="$(docker exec "${CONTAINER}" sh -c "grep -obUa MQTL '${DIR}/${fixture}_trial.bak' | awk -F: '\$1 % 4 == 0 { print \$1; exit }'")"
			docker exec "${CONTAINER}" rm -f "${DIR}/${fixture}_trial.bak" "${DIR}/${fixture}_chain.bak"
			# Two holds, as columnstore_window's: 512 KiB in (the first data pass), where the filler is changed so the second
			# pass copies its extents again, then 256 KiB past the second pass's start, where ${fixture}_hold.sql runs, the
			# tables' pages copied already. 2017 copies the data once: one hold, 512 KiB before its log.
			if [ -n "${pass2}" ]; then
				hold1=8
				hold2=$(((pass2 + 65535) / 65536 + 4 - hold1))
				[ "${hold2}" -gt 0 ] || rw_failed "second data pass at ${pass2}, before the first hold"
			else
				[ -n "${log_at}" ] || rw_failed "trial backup has neither a second data pass nor a log stream"
				hold1=$(((log_at - 524288) / 65536))
				hold2=0
				[ "${hold1}" -gt 8 ] || rw_failed "log stream at ${log_at}, too close to the data's start"
			fi
			echo ">> ${fixture}: the reader holds at ${hold1} and $((hold1 + hold2)) blocks of 64 KiB"
			docker exec "${CONTAINER}" sh -c "rm -f ${DIR}/${fixture}.fifo ${DIR}/${fixture}.h1 ${DIR}/${fixture}.g1 ${DIR}/${fixture}.h2 ${DIR}/${fixture}.g2 && mkfifo ${DIR}/${fixture}.fifo"
			docker exec -d "${CONTAINER}" sh -c "{ dd bs=65536 count=${hold1} iflag=fullblock 2>/dev/null; touch ${DIR}/${fixture}.h1;
				while [ ! -e ${DIR}/${fixture}.g1 ]; do sleep 0.2; done; dd bs=65536 count=${hold2} iflag=fullblock 2>/dev/null;
				touch ${DIR}/${fixture}.h2; while [ ! -e ${DIR}/${fixture}.g2 ]; do sleep 0.2; done; cat; } <${DIR}/${fixture}.fifo >${DIR}/${fixture}_full.bak"
			docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c "\"\$@\" >/tmp/${fixture}_backup.log 2>&1" sh \
				"${SQLCMD[@]}" -S localhost -U sa -Q "BACKUP DATABASE bak_${fixture} TO DISK = '${DIR}/${fixture}.fifo' WITH FORMAT, INIT, ${rw_with}"
			backing_up="SELECT CASE WHEN EXISTS (SELECT 1 FROM sys.dm_exec_requests WHERE command LIKE 'BACKUP%') THEN 1 ELSE 0 END"
			for hold in 1 2; do
				for _ in $(seq 1 300); do
					docker exec "${CONTAINER}" test -e "${DIR}/${fixture}.h${hold}" && break
					sleep 0.2
				done
				docker exec "${CONTAINER}" test -e "${DIR}/${fixture}.h${hold}" || rw_failed "reader did not reach hold ${hold} in 60 s"
				[ "$(scalar "${backing_up}" || true)" = 1 ] || rw_failed "backup was not running at hold ${hold}"
				if [ "${hold}" = 2 ] || [ -z "${pass2}" ]; then
					rw_before_hold="$(rw_lsn)" || rw_failed "could not read the log's end before ${fixture}_hold.sql"
					run_sql "${fixture}_hold.sql"
					docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c "\"\$@\" >/tmp/${fixture}_open.log 2>&1" sh \
						"${SQLCMD[@]}" -S localhost -U sa -b -v GEN=/tmp/gen WINDOW=row_window WINDOW_COMPRESSION=ROW -i "/tmp/gen/${fixture}_open.sql"
					rw_wait "SELECT CASE WHEN (SELECT n FROM ${fixture}_control.dbo.opened WITH (READUNCOMMITTED)) = 1 THEN 1 ELSE 0 END" ||
						rw_failed "open transaction did not make its changes in 60 s"
				else
					sql -Q "USE bak_${fixture}; UPDATE dbo.filler SET n = n + 1; CHECKPOINT" >/dev/null
				fi
				docker exec "${CONTAINER}" touch "${DIR}/${fixture}.g${hold}"
				[ -n "${pass2}" ] || docker exec "${CONTAINER}" touch "${DIR}/${fixture}.g2"
				[ -n "${pass2}" ] || break
			done
			rw_wait "SELECT 1 - (${backing_up#SELECT })" || rw_failed "backup did not end 60 s after the reader went on"
			if docker exec "${CONTAINER}" grep -v -e DiskChangeFileSize -e '^Processed ' -e '^Msg 3634' -e '^Msg 3013' -e 'successfully processed' -e 'terminating abnormally' -e '^ *$' "/tmp/${fixture}_backup.log"; then
				rw_failed "backup said more than its FIFO's size error"
			fi
			sql -Q "RESTORE VERIFYONLY FROM DISK = '${DIR}/${fixture}_full.bak'" >/dev/null || rw_failed "backup does not verify"
			# The window, as columnstore_window's: ${fixture}_hold.sql's changes after the last data pass's checkpoint, else
			# the copy holds them and the set tests no redo of ROW (page_window: PAGE) records. Refused: a lane that missed
			# it would pass without the case.
			rw_checkpoint="$(sql -Q "SET NOCOUNT ON; RESTORE HEADERONLY FROM DISK = '${DIR}/${fixture}_full.bak'" -s '|' -W |
				awk -F'|' 'NR == 1 { for (i = 1; i <= NF; i++) if ($i == "CheckpointLSN") c = i } NR == 3 && c { print $c }')"
			for v in "${rw_checkpoint}" "${rw_before_hold}"; do
				[[ "${v}" =~ ^[0-9]+$ ]] || rw_failed "an LSN of its window check is not a number: '${v}'"
			done
			if [ "${attempt}" -gt "${WINDOW_FORCE_MISSES:-0}" ] && rw_lsn_le "${rw_checkpoint}" "${rw_before_hold}"; then
				break
			fi
			missed="its last data pass checkpointed at ${rw_checkpoint}, after ${fixture}_hold.sql began (${rw_before_hold})"
			[ "${attempt}" -gt "${WINDOW_FORCE_MISSES:-0}" ] || missed="WINDOW_FORCE_MISSES takes attempt ${attempt} for a miss"
			[ "${attempt}" -lt "${WINDOW_ATTEMPTS:-3}" ] ||
				rw_failed "missed its window in every one of ${attempt} attempts, the last: ${missed}; generate it again"
			window_again "${fixture}" "bak_${fixture}" "${fixture}_control" "${fixture}" "${missed}" "${attempt}"
		done
		echo ">> ${fixture}: the window held (CheckpointLSN ${rw_checkpoint})"
		sql -Q "UPDATE ${fixture}_control.dbo.phase SET n = 3" >/dev/null
		rw_wait "SELECT CASE WHEN (SELECT n FROM ${fixture}_control.dbo.opened) = 2 THEN 1 ELSE 0 END" ||
			rw_failed "open transaction did not end 60 s after it was asked to"
		docker exec "${CONTAINER}" rm -f "${DIR}/${fixture}.fifo" "${DIR}/${fixture}.h1" "${DIR}/${fixture}.g1" "${DIR}/${fixture}.h2" "${DIR}/${fixture}.g2"
		# The RESTORE's rows: a full once the transaction rolled back, nothing changed since (copy-only, compressed).
		sql -Q "BACKUP DATABASE bak_${fixture} TO DISK = '${DIR}/${fixture}_after.bak' WITH FORMAT, INIT, COPY_ONLY, COMPRESSION, NAME = '${fixture}_after'" >/dev/null
		sets+=("${fixture}_full|${fixture}_full.bak" "${fixture}_after|${fixture}_after.bak")
		;;
	long_tail)
		# Spec 090 D11 step 1.5's measurements (not run by default, never committed): long_tail.sql's database backed up
		# into a FIFO this script reads, held inside its last data pass (before its log on 2017) while
		# long_tail_open.sql opens a transaction across the backup's end and long_tail_work.sql grows the log by
		# LONG_TAIL_MB (default 256) under a sustained workload on one hot table of LONG_TAIL_ROWS rows.
		lt_failed() {	# $1 = what went wrong
			echo "ERROR: the long_tail fixture $1; its logs:" >&2
			docker exec "${CONTAINER}" sh -c 'cat /tmp/long_tail_*.log 2>/dev/null' >&2 || true
			exit 1
		}
		lt_wait() {	# $1 = a query answering 1 when what is waited for holds; $2 = tries of 0.2 s (300)
			local _
			for _ in $(seq 1 "${2:-300}"); do
				[ "$(scalar "$1" || true)" = 1 ] && return 0
				sleep 0.2
			done
			return 1
		}
		lt_lsn() {	# the log's end, as ddl_window's dw_lsn reads it
			scalar "SELECT CAST(CONVERT(bigint, CONVERT(varbinary(4), LEFT(l, 8), 2)) AS decimal(25, 0))
				* 1000000000000000 + CONVERT(bigint, CONVERT(varbinary(4), SUBSTRING(l, 10, 8), 2)) * 100000
				+ CONVERT(int, CONVERT(varbinary(2), RIGHT(l, 4), 2))
				FROM (SELECT log_end_lsn AS l FROM sys.dm_db_log_stats(DB_ID(N'bak_long_tail'))) d"
		}
		lt_with="CHECKSUM, BUFFERCOUNT = 2, MAXTRANSFERSIZE = 65536, NAME = 'long_tail_full'"
		sql -Q "BACKUP DATABASE bak_long_tail TO DISK = '${DIR}/long_tail_trial.bak' WITH FORMAT, INIT, COPY_ONLY, ${lt_with}" >/dev/null
		pass2="$(docker exec "${CONTAINER}" sh -c "grep -obUa MSDA '${DIR}/long_tail_trial.bak' | awk -F: '\$1 % 512 == 0 { n++; if (n == 2) print \$1 }'")"
		log_at="$(docker exec "${CONTAINER}" sh -c "grep -obUa MQTL '${DIR}/long_tail_trial.bak' | awk -F: '\$1 % 4 == 0 { print \$1; exit }'")"
		docker exec "${CONTAINER}" rm -f "${DIR}/long_tail_trial.bak" "${DIR}/long_tail_chain.bak"
		# Two holds, as ddl_window's: 512 KiB in (the first data pass), where the hot table is changed so the second
		# pass copies its extents again, then 256 KiB past the second pass's start, where the workload runs (the quiet
		# trial's second pass is next to empty). 2017 copies the data once: one hold, 512 KiB before its log.
		if [ -n "${pass2}" ]; then
			hold1=8
			hold2=$(((pass2 + 65535) / 65536 + 4 - hold1))
			[ "${hold2}" -gt 0 ] || lt_failed "second data pass at ${pass2}, before the first hold"
		else
			[ -n "${log_at}" ] || lt_failed "trial backup has neither a second data pass nor a log stream"
			hold1=$(((log_at - 524288) / 65536))
			hold2=0
			[ "${hold1}" -gt 8 ] || lt_failed "log stream at ${log_at}, too close to the data's start"
		fi
		echo ">> long_tail: the reader holds at ${hold1} and $((hold1 + hold2)) blocks of 64 KiB"
		docker exec "${CONTAINER}" sh -c "rm -f ${DIR}/lt.fifo ${DIR}/lt.h1 ${DIR}/lt.g1 ${DIR}/lt.h2 ${DIR}/lt.g2 && mkfifo ${DIR}/lt.fifo"
		docker exec -d "${CONTAINER}" sh -c "{ dd bs=65536 count=${hold1} iflag=fullblock 2>/dev/null; touch ${DIR}/lt.h1;
			while [ ! -e ${DIR}/lt.g1 ]; do sleep 0.2; done; dd bs=65536 count=${hold2} iflag=fullblock 2>/dev/null;
			touch ${DIR}/lt.h2; while [ ! -e ${DIR}/lt.g2 ]; do sleep 0.2; done; cat; } <${DIR}/lt.fifo >${DIR}/long_tail_full.bak"
		docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c '"$@" >/tmp/long_tail_backup.log 2>&1' sh \
			"${SQLCMD[@]}" -S localhost -U sa -Q "BACKUP DATABASE bak_long_tail TO DISK = '${DIR}/lt.fifo' WITH FORMAT, INIT, ${lt_with}"
		backing_up="SELECT CASE WHEN EXISTS (SELECT 1 FROM sys.dm_exec_requests WHERE command LIKE 'BACKUP%') THEN 1 ELSE 0 END"
		for hold in 1 2; do
			for _ in $(seq 1 300); do
				docker exec "${CONTAINER}" test -e "${DIR}/lt.h${hold}" && break
				sleep 0.2
			done
			docker exec "${CONTAINER}" test -e "${DIR}/lt.h${hold}" || lt_failed "reader did not reach hold ${hold} in 60 s"
			[ "$(scalar "${backing_up}" || true)" = 1 ] || lt_failed "backup was not running at hold ${hold}"
			if [ "${hold}" = 2 ] || [ -z "${pass2}" ]; then
				docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c '"$@" >/tmp/long_tail_open.log 2>&1' sh \
					"${SQLCMD[@]}" -S localhost -U sa -b -v LONG_TAIL_ROWS="${LONG_TAIL_ROWS:-200000}" -i /tmp/gen/long_tail_open.sql
				lt_wait "SELECT CASE WHEN (SELECT n FROM lt_control.dbo.opened WITH (READUNCOMMITTED)) = 1 THEN 1 ELSE 0 END" ||
					lt_failed "open transaction did not make its changes in 60 s"
				lt_before_work="$(lt_lsn)" || lt_failed "could not read the log's end before long_tail_work.sql"
				run_sql long_tail_work.sql
			else
				sql -Q "USE bak_long_tail; UPDATE dbo.hot SET v = v + 1 WHERE id % 64 = 0; CHECKPOINT" >/dev/null
			fi
			docker exec "${CONTAINER}" touch "${DIR}/lt.g${hold}"
			[ -n "${pass2}" ] || docker exec "${CONTAINER}" touch "${DIR}/lt.g2"
			[ -n "${pass2}" ] || break
		done
		lt_wait "SELECT 1 - (${backing_up#SELECT })" 3000 || lt_failed "backup did not end 600 s after the reader went on"
		if docker exec "${CONTAINER}" grep -v -e DiskChangeFileSize -e '^Processed ' -e '^Msg 3634' -e '^Msg 3013' -e 'successfully processed' -e 'terminating abnormally' -e '^ *$' /tmp/long_tail_backup.log; then
			lt_failed "backup said more than its FIFO's size error"
		fi
		sql -Q "RESTORE VERIFYONLY FROM DISK = '${DIR}/long_tail_full.bak'" >/dev/null || lt_failed "backup does not verify"
		# The window, as ddl_window's: the workload must come after the last data pass's checkpoint (CheckpointLSN),
		# else the copies hold it and the tail is not the one measured.
		lt_checkpoint="$(sql -Q "SET NOCOUNT ON; RESTORE HEADERONLY FROM DISK = '${DIR}/long_tail_full.bak'" -s '|' -W |
			awk -F'|' 'NR == 1 { for (i = 1; i <= NF; i++) if ($i == "CheckpointLSN") c = i } NR == 3 && c { print $c }')"
		for v in "${lt_checkpoint}" "${lt_before_work}"; do
			[[ "${v}" =~ ^[0-9]+$ ]] || lt_failed "an LSN of its window check is not a number: '${v}'"
		done
		{ [ "${#lt_checkpoint}" -lt "${#lt_before_work}" ] || { [ "${#lt_checkpoint}" -eq "${#lt_before_work}" ] &&
			[[ ! "${lt_checkpoint}" > "${lt_before_work}" ]]; }; } ||
			lt_failed "missed its window: its last data pass checkpointed at ${lt_checkpoint}, after the workload began (${lt_before_work})"
		echo ">> long_tail: the window held (CheckpointLSN ${lt_checkpoint})"
		sql -Q "UPDATE lt_control.dbo.phase SET n = 3" >/dev/null
		lt_wait "SELECT CASE WHEN (SELECT n FROM lt_control.dbo.opened) = 2 THEN 1 ELSE 0 END" ||
			lt_failed "open transaction did not end 60 s after it was asked to"
		docker exec "${CONTAINER}" rm -f "${DIR}/lt.fifo" "${DIR}/lt.h1" "${DIR}/lt.g1" "${DIR}/lt.h2" "${DIR}/lt.g2"
		sets+=("long_tail_full|long_tail_full.bak")
		;;
	bulk_logged)
		# Log backups of a bulk-logged window, a data stream in each (E25), and one after it. A server that logged
		# the loads in full would make two plain log backups, and the lane would pass without the case: refused.
		bulk="$(scalar "SELECT count(DISTINCT name) FROM msdb.dbo.backupset WHERE database_name = 'bak_bulk_logged'
			AND name IN ('bl_log_bulk', 'bl_log_bulk_copy') AND has_bulk_logged_data = 1")"
		if [ "${bulk}" != 2 ]; then
			echo "ERROR: the bulk_logged fixture: ${bulk:-no} of bl_log_bulk / bl_log_bulk_copy hold bulk-logged data, not 2" >&2
			exit 1
		fi
		sets+=("bl_full|bl_full.bak" "bl_log_bulk_copy|bl_log_bulk_copy.trn" "bl_log_bulk|bl_log_bulk.trn" "bl_log|bl_log.trn")
		chains+=("bulk_logged|bl_full,bl_log_bulk_copy,bl_log_bulk,bl_log")	# spec 090 C4: a copy-only log beside the path
		;;
	chain_bulk)
		# Spec 090 C3's speed-ups (PR 6): minimally logged operations in a chain across two fulls, one transaction's open
		# across cb_log1 (chain_bulk.sql; committed under test/data/backup/chain_bulk; run by default). T's output goes
		# to /tmp.
		cb_failed() {	# $1 = the step
			echo "ERROR: the chain_bulk fixture failed at $1; T's log:" >&2
			docker exec "${CONTAINER}" cat /tmp/chain_bulk_t.log >&2 || true
			exit 1
		}
		docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c '"$@" >/tmp/chain_bulk_t.log 2>&1' sh \
			"${SQLCMD[@]}" -S localhost -U sa -b -i /tmp/gen/chain_bulk_t.sql
		run_sql chain_bulk_l1.sql || cb_failed "cb_log1"
		run_sql chain_bulk_l2.sql || cb_failed "cb_log2 to cb_log4"
		bulk="$(scalar "SELECT count(DISTINCT name) FROM msdb.dbo.backupset WHERE database_name = 'bak_chain_bulk'
			AND name IN ('cb_log1', 'cb_log2', 'cb_log3') AND has_bulk_logged_data = 1")"
		if [ "${bulk}" != 3 ]; then
			cb_failed "its check: ${bulk:-no} of cb_log1 / cb_log2 / cb_log3 hold bulk-logged data, not 3"
		fi
		sets+=("cb_full1|cb_full1.bak" "cb_log1|cb_log1_1.trn,cb_log1_2.trn" "cb_log2|cb_log2.trn"
			"cb_full2|cb_full2.bak" "cb_log3|cb_log3.trn" "cb_log4|cb_log4.trn")
		chains+=("chain_bulk|cb_full1,cb_log1,cb_log2,cb_full2,cb_log3,cb_log4")
		;;
	chain_fulls)
		# Spec 090 C3 (owner, 2026-12-20): a log chain across two fulls, T open across the second (chain_fulls.sql up
		# to cf_log2, T in the background, chain_fulls_f2.sql from cf_full2 on; committed under test/data/backup/
		# chain_fulls; run by default). T's output goes to /tmp, shown when a step failed.
		cf_failed() {	# $1 = the step
			echo "ERROR: the chain_fulls fixture failed at $1; T's log:" >&2
			docker exec "${CONTAINER}" cat /tmp/chain_fulls_t.log >&2 || true
			exit 1
		}
		run_sql chain_fulls.sql || cf_failed "its tables, cf_full1 to cf_log2"
		docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c '"$@" >/tmp/chain_fulls_t.log 2>&1' sh \
			"${SQLCMD[@]}" -S localhost -U sa -b -i /tmp/gen/chain_fulls_t.sql
		run_sql chain_fulls_f2.sql || cf_failed "cf_full2 to cf_log4"
		sets+=("cf_full1|cf_full1.bak" "cf_log1|cf_log1.trn" "cf_log2|cf_log2.trn" "cf_full2|cf_full2.bak"
			"cf_log3|cf_log3.trn" "cf_diff2|cf_diff2.bak" "cf_log4|cf_log4.trn")
		chains+=("chain_fulls|cf_full1,cf_log1,cf_log2,cf_full2,cf_log3,cf_diff2,cf_log4")
		;;
	chain_damaged)
		# Spec 090 C4b-2: chain_damaged.sql took cdm_full and cdm_log1 and left the database offline; its data file removed
		# here, chain_damaged_tail.sql takes the tail-log backup of the damaged database (HasIncompleteMetaData) and drops
		# it (committed under test/data/backup/chain_damaged; run by default).
		docker exec -u 0 "${CONTAINER}" sh -c 'rm -f /var/opt/mssql/data/bak_chain_damaged.mdf'
		run_sql chain_damaged_tail.sql || { echo "ERROR: the chain_damaged fixture failed at its tail-log backup" >&2; exit 1; }
		sets+=("cdm_full|cdm_full.bak" "cdm_log1|cdm_log1.trn" "cdm_tail|cdm_tail.trn")
		chains+=("chain_damaged|cdm_full,cdm_log1,cdm_tail")
		;;
	chain_shapes)
		# Spec 090 C4b (owner, 2026-12-20): a chain's shapes -- a transaction open across two log backups that TRUNCATEs
		# after the second (C3's reach-back), a copy-only log backup, a full in the middle and a differential over it, a
		# RESTORE of that full starting a new recovery fork, the log backup spanning the fork point, the new fork's full
		# and log backup, a tail-log backup -- DDL on the steps (chain_shapes.sql up to csh_full1, T in the background,
		# chain_shapes_p2.sql from csh_log1 on; committed under test/data/backup/chain_shapes; run by default). T's output
		# goes to /tmp, shown when a step failed. csh_log7, spanning the fork point, is no version (D12): a set, not a
		# member of the history compare_rows compares.
		csh_failed() {	# $1 = the step
			echo "ERROR: the chain_shapes fixture failed at $1; T's log:" >&2
			docker exec "${CONTAINER}" cat /tmp/chain_shapes_t.log >&2 || true
			exit 1
		}
		docker exec -d -e SQLCMDPASSWORD "${CONTAINER}" sh -c '"$@" >/tmp/chain_shapes_t.log 2>&1' sh \
			"${SQLCMD[@]}" -S localhost -U sa -b -i /tmp/gen/chain_shapes_t.sql
		run_sql chain_shapes_p2.sql || csh_failed "csh_log1 to csh_tail"
		sets+=("csh_full1|csh_full1.bak" "csh_log1|csh_log1.trn" "csh_log2|csh_log2.trn" "csh_log3|csh_log3.trn"
			"csh_copy|csh_copy.trn" "csh_log4|csh_log4.trn" "csh_full2|csh_full2.bak" "csh_log5|csh_log5.trn"
			"csh_diff2|csh_diff2.bak" "csh_log6|csh_log6.trn" "csh_log7|csh_log7.trn" "csh_full3|csh_full3.bak"
			"csh_log8|csh_log8.trn" "csh_tail|csh_tail.trn")
		chains+=("chain_shapes|csh_full1,csh_log1,csh_log2,csh_log3,csh_copy,csh_log4,csh_full2,csh_log5,csh_diff2,csh_log6,csh_full3,csh_log8,csh_tail")
		;;
	added_reused)
		# Spec 101 E16: a file added under the id of one the partial base leaves out.
		sets+=("ar_partial|ar_partial.bak" "ar_log1|ar_log1.trn" "ar_log2|ar_log2.trn" "ar_log3|ar_log3.trn" "ar_whole|ar_whole.bak")
		;;
	added_files)
		# Spec 101 E16: data files added between a full and its log and differential backups.
		sets+=("af_full|af_full.bak" "af_log1|af_log1.trn" "af_log2|af_log2.trn" "af_log3|af_log3.trn"
			"af_log4|af_log4.trn" "af_log5|af_log5.trn" "af_diff|af_diff.bak" "af_log6|af_log6.trn")
		chains+=("added_files|af_full,af_log1,af_log2,af_log3,af_log4,af_log5,af_diff,af_log6")
		;;
	grown_file)
		# A data file of the full grown past its first PFS page's pages in the log only.
		sets+=("gf_full|gf_full.bak" "gf_log1|gf_log1.trn" "gf_log2|gf_log2.trn" "gf_log3|gf_log3.trn"
			"gf_log4|gf_log4.trn" "gf_diff|gf_diff.bak" "gf_log5|gf_log5.trn")
		chains+=("grown_file|gf_full,gf_log1,gf_log2,gf_log3,gf_log4,gf_diff,gf_log5")
		;;
	added_mem)
		# And a memory-optimized filegroup.
		sets+=("am_full|am_full.bak" "am_log1|am_log1.trn" "am_log2|am_log2.trn" "am_diff|am_diff.bak" "am_log3|am_log3.trn")
		chains+=("added_mem|am_full,am_log1,am_log2,am_diff,am_log3")
		;;
	boot_change)
		# Spec 090 C4: log backups across ALTER DATABASE's changes of the boot page's fields. Each log backup's trailer
		# must say the change, or the case is not there: refused (a server that took one of them otherwise).
		got="$(scalar "SELECT CONCAT(MAX(CASE WHEN name = 'bc_log_level' THEN CONCAT(database_name, '/', compatibility_level)
			END), '|', MAX(CASE WHEN name = 'bc_log_name' THEN database_name END), '|', MAX(CASE WHEN name = 'bc_log_collation'
			THEN collation_name END), '|', MAX(CASE WHEN name = 'bc_log_back' THEN CONCAT(database_name, '/',
			IIF(compatibility_level = d.model, 'model', 'other')) END)) FROM msdb.dbo.backupset CROSS JOIN
			(SELECT compatibility_level AS model FROM sys.databases WHERE name = 'model') d WHERE name LIKE 'bc[_]log[_]%'")"
		if [ "${got}" != "bak_boot_change/130|bak_boot_renamed|Cyrillic_General_100_CI_AS|bak_boot_change/model" ]; then
			echo "ERROR: the boot_change fixture: its log backups record '${got}', not the level, the name, the collation" \
				"and both back" >&2
			exit 1
		fi
		sets+=("bc_full|bc_full.bak" "bc_log_level|bc_log_level.trn" "bc_log_name|bc_log_name.trn"
			"bc_log_collation|bc_log_collation.trn" "bc_log_back|bc_log_back.trn")
		chains+=("boot_change|bc_full,bc_log_level,bc_log_name,bc_log_collation,bc_log_back")
		;;
	sets)
		# Spec 101 part 1: files of several backup sets (NOINIT), each set its own entry by position; a file's sets
		# share its files. The ZSTD file on 2025 only (sets.sql).
		for n in 1 2 3 4; do
			sets+=("sets_plain_${n}|sets_plain.bak")
		done
		for n in 1 2 3; do
			sets+=("sets_comp_${n}|sets_comp.bak")
		done
		sets+=("sets_stripe_1|sets_stripe_1.bak,sets_stripe_2.bak" "sets_stripe_2|sets_stripe_1.bak,sets_stripe_2.bak")
		# Every set of these files by its position, the first too: HEADERONLY of a file of several sets lists them all.
		positions+=("sets_plain_1|1" "sets_plain_2|2" "sets_plain_3|3" "sets_plain_4|4" "sets_comp_1|1" "sets_comp_2|2"
			"sets_comp_3|3" "sets_stripe_1|1" "sets_stripe_2|2")
		overlays+=("sets_plain_over|sets_plain_1|sets_plain_2" "sets_comp_over|sets_comp_1|sets_comp_2"
			"sets_stripe_over|sets_stripe_1|sets_stripe_2")
		if [ "${major}" -ge 17 ]; then
			sets+=("sets_zstd_1|sets_zstd.bak" "sets_zstd_2|sets_zstd.bak")
			positions+=("sets_zstd_1|1" "sets_zstd_2|2")
			overlays+=("sets_zstd_over|sets_zstd_1|sets_zstd_2")
		fi
		;;
	sets_many)
		# Spec 101 (review): more sets than the last SFMB has room to list (503 of 520 filemarks): the first and the ninth
		# (its filemark before it only in the SFMB the list hops back to) and the last compared, by position.
		for n in 1 9 260; do
			sets+=("sets_many_${n}|sets_many.trn")
			positions+=("sets_many_${n}|${n}")
		done
		;;
	stripe_tail)
		# Spec 101 part 4: a striped set's tail (stripe_tail.sql), its transaction held open in the background.
		hold_open stripe_tail bak_stripe_tail
		sets+=("stripe_tail_base|stripe_tail_base.bak" "stripe_tail|stripe_tail_1.bak,stripe_tail_2.bak"
			"stripe_tail_x|stripe_tail_x_1.bak,stripe_tail_x_2.bak,stripe_tail_x_3.bak"
			"stripe_tail_log|stripe_tail_log_1.trn,stripe_tail_log_2.trn")
		;;
	init_over)
		# Backups WITH INIT over files that are there: the BackupSize recorded leaves the media's header out
		# (init_over.sql; committed under test/data/backup/init_over; run by default).
		run_sql init_over.sql
		sets+=("init_over_full|init_over_full.bak" "init_over_diff|init_over_diff.bak"
			"init_over_log|init_over_log_1.trn,init_over_log_2.trn")
		overlays+=("init_over_over|init_over_full|init_over_diff")
		;;
	diff_base)
		# A differential over the files' own backup, not the last full (diff_base.sql; committed under
		# test/data/backup/diff_base; run by default). No overlay: RESTORE refuses it over that full.
		run_sql diff_base.sql
		sets+=("diff_base_full|diff_base_full.bak" "diff_base_files|diff_base_files.bak"
			"diff_base_diff|diff_base_diff.bak" "diff_base_log|diff_base_log.trn")
		;;
	stripe_trunc)
		# Review of #823 (roborev job 3047): a TRUNCATE whose reload took back its page, read from a log backup striped
		# over two files (stripe_trunc.sql; committed under test/data/backup/stripe_trunc; run by default).
		run_sql stripe_trunc.sql
		sets+=("stripe_trunc_full|stripe_trunc_full.bak" "stripe_trunc_log|stripe_trunc_log_1.trn,stripe_trunc_log_2.trn"
			"stripe_trunc_diff|stripe_trunc_diff.bak")
		;;
	stripe_log_short)
		# Spec 101 part 4 (oluies's review of #821): a striped log backup whose second file holds no unit of the log --
		# checked, so a version whose log came out longer does not quietly test something else. It came out
		# longer once (2025, 2026-12-27): then the script again, which makes its database anew, 3 times at most.
		for attempt in 1 2 3; do
			[ "${attempt}" = 1 ] || run_sql stripe_log_short.sql
			streams="$(docker exec "${CONTAINER}" sh -c "grep -c MQTL '${DIR}/stripe_log_short_2.trn'" || true)"
			[ "${streams}" != 0 ] || break
			echo "stripe_log_short_2.trn holds a log stream: the log backup was not short enough (attempt ${attempt})" >&2
		done
		if [ "${streams}" != 0 ]; then
			echo "ERROR: stripe_log_short: no short log backup in 3 attempts" >&2
			exit 1
		fi
		sets+=("stripe_log_short|stripe_log_short_1.trn,stripe_log_short_2.trn")
		;;
	stripe_log_enc)
		# Spec 101 part 4 (oluies's review of #821): striped log backups, encrypted. The test-only certificate, its key
		# and its password (public by design) beside them, for compare_info.py --keys.
		sets+=("stripe_log_enc_short|stripe_log_enc_short_1.trn,stripe_log_enc_short_2.trn"
			"stripe_log_enc|stripe_log_enc_1.trn,stripe_log_enc_2.trn")
		cp "${HERE}/../../data/backup/encryption/sample_enc_cert.cer" "${HERE}/../../data/backup/encryption/sample_enc_cert.pvk" \
			"${OUT}/"
		printf '%s\n' 'test-only sample key 087!' >"${OUT}/pvk_password"
		;;
	tde_tail)
		# Spec 101 part 5: a TDE database's log (tde_tail.sql), its transaction held open in the background.
		hold_open tde_tail bak_tde_tail
		sets+=("tde_tail_base|tde_tail_base.bak" "tde_tail_full|tde_tail_full.bak" "tde_tail_x|tde_tail_x.bak"
			"tde_tail_log|tde_tail_log.trn")
		# The test-only certificate, its key and its password (public by design, tde_tail.sql) beside the backups, for
		# compare_info.py --keys.
		cp "${HERE}/../../data/backup/encryption/sample_tde_cert.cer" "${HERE}/../../data/backup/encryption/sample_tde_cert.pvk" \
			"${OUT}/"
		printf '%s\n' 'test-only sample key 087!' >"${OUT}/pvk_password"
		;;
	in_memory_tde)
		# Spec 101 part 2: a memory-optimized table of a TDE database, plain and compressed (in_memory_tde.sql).
		sets+=("in_memory_tde_full|in_memory_tde_full.bak" "in_memory_tde_xpress|in_memory_tde_xpress.bak"
			"in_memory_tde_rotated|in_memory_tde_rotated.bak" "in_memory_tde_c_full|in_memory_tde_c_full.bak"
			"in_memory_tde_c_log1|in_memory_tde_c_log1.trn" "in_memory_tde_c_log2|in_memory_tde_c_log2.trn")
		for k in sample_enc_cert.cer sample_enc_cert.pvk sample_tde_cert.cer sample_tde_cert.pvk; do
			cp "${HERE}/../../data/backup/encryption/${k}" "${OUT}/"
		done
		printf '%s\n' 'test-only sample key 087!' >"${OUT}/pvk_password"
		;;
	partial_fork)
		# Spec 101 E12: two recovery forks whose backups have the same LSNs.
		sets+=("pf_full|pf_full.bak" "pf_early|pf_early.bak" "pf_log|pf_log.trn" "pf_old_a|pf_old_a.bak"
			"pf_partial_a|pf_partial_a.bak" "pf_old_b|pf_old_b.bak" "pf_partial_b|pf_partial_b.bak"
			"pf_whole_b|pf_whole_b.bak")
		;;
	partial_parts_tde)
		# Spec 101 E12: the same of a TDE database, uncompressed and compressed both ways.
		sets+=("pt_old_plain|pt_old_plain.bak" "pt_old_small|pt_old_small.bak" "pt_old_large|pt_old_large.bak"
			"pt_partial_plain|pt_partial_plain.bak" "pt_partial_small|pt_partial_small.bak"
			"pt_partial_large|pt_partial_large.bak" "pt_whole|pt_whole.bak")
		cp "${HERE}/../../data/backup/encryption/sample_tde_cert.cer" "${HERE}/../../data/backup/encryption/sample_tde_cert.pvk" \
			"${OUT}/"
		printf '%s\n' 'test-only sample key 087!' >"${OUT}/pvk_password"
		;;
	file_diff_tde)
		# Spec 101 E13: the same of a TDE database, its DEK changed between two differentials.
		for x in plain small large; do
			for n in full base diff_1 whole_1 diff_2 whole_2; do
				sets+=("ft_${x}_${n}|ft_${x}_${n}.bak")
			done
		done
		sets+=("ft_logs_a|ft_logs_a.bak" "ft_logs_1|ft_logs_1.trn" "ft_logs_main|ft_logs_main.bak"
			"ft_logs_2|ft_logs_2.trn" "ft_logs_whole|ft_logs_whole.bak")
		cp "${HERE}/../../data/backup/encryption/sample_tde_cert.cer" "${HERE}/../../data/backup/encryption/sample_tde_cert.pvk" \
			"${OUT}/"
		printf '%s\n' 'test-only sample key 087!' >"${OUT}/pvk_password"
		;;
	torn_page_tde)
		# A TDE database under TORN_PAGE_DETECTION (torn_page_tde.sql), uncompressed.
		sets+=("torn_tde_full|torn_tde_full.bak")
		cp "${HERE}/../../data/backup/encryption/sample_tde_cert.cer" "${HERE}/../../data/backup/encryption/sample_tde_cert.pvk" \
			"${OUT}/"
		printf '%s\n' 'test-only sample key 087!' >"${OUT}/pvk_password"
		;;
	tde_2017)
		# Spec 101 E14: 2017's container of a TDE database's compressed backup (tde_2017.sql).
		sets+=("t17_full|t17_full.bak" "t17_enc|t17_enc.bak" "t17_block|t17_block.bak"
			"t17_str|t17_str_1.bak,t17_str_2.bak" "t17_diff|t17_diff.bak" "t17_log|t17_log.trn")
		for n in 1 2 3 4; do
			if [ "${n}" -lt 4 ] || [ "${major}" -lt 15 ]; then
				sets+=("t17_sets_${n}|t17_sets.bak")
				positions+=("t17_sets_${n}|${n}")
			fi
		done
		overlays+=("t17_over|t17_full|t17_diff")
		for k in sample_enc_cert.cer sample_enc_cert.pvk sample_tde_cert.cer sample_tde_cert.pvk; do
			cp "${HERE}/../../data/backup/encryption/${k}" "${OUT}/"
		done
		printf '%s\n' 'test-only sample key 087!' >"${OUT}/pvk_password"
		;;
	tde_regenerate)
		# Spec 101 E7: a TDE database backed up in the middle of a key change (tde_regenerate.sql), uncompressed.
		sets+=("tde_regenerate_full|tde_regenerate_full.bak" "tde_regenerate_diff|tde_regenerate_diff.bak")
		overlays+=("tde_regenerate_over|tde_regenerate_full|tde_regenerate_diff")
		cp "${HERE}/../../data/backup/encryption/sample_tde_cert.cer" "${HERE}/../../data/backup/encryption/sample_tde_cert.pvk" \
			"${OUT}/"
		printf '%s\n' 'test-only sample key 087!' >"${OUT}/pvk_password"
		;;
	history_break)
		# A full restored over its database between two fulls (review of #612): a new recovery fork.
		sets+=("break_before|break_before.bak" "break_after|break_after.bak")
		chains+=("history_break|break_before,break_after")
		;;
	lake_identity)
		# A column dropped and added again under its name, a table dropped and back after a RESTORE (review of #851).
		sets+=("li_full1|li_full1.bak" "li_log1|li_log1.trn" "li_full2|li_full2.bak" "li_diff2|li_diff2.bak")
		chains+=("lake_identity|li_full1,li_log1,li_full2,li_diff2")
		;;
	lake_ddl)
		# D5's DDL and D7's compares, a kind or several a log backup (spec 089 PR 2c).
		sets+=("ld_full1|ld_full1.bak" "ld_log2|ld_log2.trn" "ld_log3|ld_log3.trn" "ld_log4|ld_log4.trn"
			"ld_log5|ld_log5.trn" "ld_diff6|ld_diff6.bak")
		chains+=("lake_ddl|ld_full1,ld_log2,ld_log3,ld_log4,ld_log5,ld_diff6")
		;;
	lake_partitions)
		# Partitioned tables the applier proposes a DuckLake partitioning for (spec 089 D12).
		sets+=("lp_full1|lp_full1.bak" "lp_log2|lp_log2.trn" "lp_log3|lp_log3.trn")
		chains+=("lake_partitions|lp_full1,lp_log2,lp_log3")
		;;
	lake_modes)
		# What the applier's modes accumulate and retain keep (spec 089 PR 2d).
		sets+=("lm_full1|lm_full1.bak" "lm_log2|lm_log2.trn" "lm_log3|lm_log3.trn" "lm_log4|lm_log4.trn"
			"lm_log5|lm_log5.trn" "lm_log6|lm_log6.trn")
		chains+=("lake_modes|lm_full1,lm_log2,lm_log3,lm_log4,lm_log5,lm_log6")
		;;
	lake_keys)
		# Keys hard to match, or changed in the step (spec 089 task 13).
		sets+=("lk_full1|lk_full1.bak" "lk_log2|lk_log2.trn" "lk_log3|lk_log3.trn")
		chains+=("lake_keys|lk_full1,lk_log2,lk_log3")
		;;
	lake_changes)
		# 58 schema changes, a table each (spec 089 PR 6).
		sets+=("lc_full1|lc_full1.bak" "lc_log2|lc_log2.trn" "lc_log3|lc_log3.trn" "lc_log4|lc_log4.trn"
			"lc_diff5|lc_diff5.bak")
		chains+=("lake_changes|lc_full1,lc_log2,lc_log3,lc_log4,lc_diff5")
		;;
	lake_history)
		# What keep_history logs beyond lake_modes (spec 089 PR 2d).
		sets+=("lh_full1|lh_full1.bak" "lh_log2|lh_log2.trn" "lh_log3|lh_log3.trn")
		chains+=("lake_history|lh_full1,lh_log2,lh_log3")
		;;
	clr)
		# CLR columns of every storage form (a Format.Native user type at a fixed offset, described as binary).
		sets+=("clr_full|clr_full.bak")
		;;
	encrypted)
		# What the version wrote (a refused combination is printed by the script: ZSTD before 2025, the PFX form),
		# by name; the striped pair one set. The keys beside them.
		for f in $(docker exec "${CONTAINER}" sh -c "cd '${DIR}' && ls plain_full.bak enc_*.bak tde*.bak 2>/dev/null"); do
			name="${f%.bak}"
			case "${name}" in
			enc_striped_2) ;;
			enc_striped_1) sets+=("enc_striped|enc_striped_1.bak,enc_striped_2.bak") ;;
			*) sets+=("${name}|${f}") ;;
			esac
		done
		for f in $(docker exec "${CONTAINER}" sh -c "cd '${DIR}' && ls *_cert*.cer *_cert*.pvk *_cert*.pfx 2>/dev/null"); do
			extras+=("${f}")
		done
		overlays+=("enc_over|enc_cert2_full|enc_diff" "tde256_rotated_over|tde256_rotated_full|tde256_rotated_diff")
		(umask 077 && printf '%s\n' "${PVKPASS}" >"${OUT}/pvk_password")
		;;
	encrypted_blocksize)
		for f in $(docker exec "${CONTAINER}" sh -c "cd '${DIR}' && ls eb_*.bak 2>/dev/null"); do
			name="${f%.bak}"
			case "${name}" in
			eb_enc_stripe_64k_2) ;;
			eb_enc_stripe_64k_1) sets+=("eb_enc_stripe_64k|eb_enc_stripe_64k_1.bak,eb_enc_stripe_64k_2.bak") ;;
			*) sets+=("${name}|${f}") ;;
			esac
		done
		overlays+=("eb_enc_over|eb_enc_xpress_4k|eb_enc_diff_64k")
		printf '%s\n' 'test-only sample key 087!' >"${OUT}/pvk_password"
		;;
	encryption_samples)
		sets+=("enc_sample|enc_sample.bak" "tde_sample|tde_sample.bak" "tde_sample_xpress|tde_sample_xpress.bak"
			"tde_sample_enc|tde_sample_enc.bak" "tde_sample_enc_zstd|tde_sample_enc_zstd.bak")
		extras+=("sample_enc_cert.cer" "sample_enc_cert.pvk" "sample_tde_cert.cer" "sample_tde_cert.pvk")
		# The test-only keys' password, public by design (encryption_samples.sql), for compare_info.py --keys.
		printf '%s\n' 'test-only sample key 087!' >"${OUT}/pvk_password"
		;;
	blocksize)
		# Containers in 4 / 16 / 64 KB blocks (blocksize.sql; committed under test/data/backup/blocksize, 2025's).
		sets+=("bs_full_4k|bs_full_4k.bak" "bs_full_16k|bs_full_16k.bak" "bs_full_64k|bs_full_64k.bak"
			"bs_zstd_64k|bs_zstd_64k.bak" "bs_stripe_64k|bs_stripe_64k_1.bak,bs_stripe_64k_2.bak"
			"bs_diff_64k|bs_diff_64k.bak" "bs_log_64k|bs_log_64k.trn")
		overlays+=("bs_over|bs_full_4k|bs_diff_64k")
		;;
	blocksize_512)
		# Spec 101 E17: backups in 512-byte blocks (blocksize_512.sql; committed under test/data/backup/blocksize_512,
		# 2025's). Out of their disk first: docker cp does not see it, and RESTORE reads them from any.
		docker exec -u 0 "${CONTAINER}" sh -c "cp -p /bak512/s512_* '${DIR}/'"
		sets+=("s512_full_x|s512_full_x.bak" "s512_diff_plain|s512_diff_plain.bak" "s512_diff_enc|s512_diff_enc.bak"
			"s512_log_1|s512_log.trn" "s512_log_2|s512_log.trn" "s512_tde_x|s512_tde_x.bak")
		positions+=("s512_log_1|1" "s512_log_2|2")
		overlays+=("s512_over|s512_full_x|s512_diff_plain" "s512_enc_over|s512_full_x|s512_diff_enc")
		for k in sample_enc_cert.cer sample_enc_cert.pvk sample_tde_cert.cer sample_tde_cert.pvk; do
			docker exec -u 0 "${CONTAINER}" cp "/tmp/gen/${k}" "${DIR}/${k}"
			extras+=("${k}")
		done
		# The test-only keys' password, public by design, for compare_info.py --keys.
		printf '%s\n' 'test-only sample key 087!' >"${OUT}/pvk_password"
		;;
	backup_options)
		# The options of BACKUP that may change the file's layout (backup_options.sql), the sets the server took, from
		# msdb (a refused one is in opt_control.dbo.refused): each set's families, its mirror's copy left out (read
		# by itself as opt_mirror_x_copy). Beside them what msdb and the server said of each, for the comparison.
		while IFS='|' read -r name files; do
			[ -n "${name}" ] && sets+=("${name}|${files}")
		done < <(sql -h -1 -W -s '|' -Q "SET NOCOUNT ON; SELECT b.name, STRING_AGG(RIGHT(f.physical_device_name,
			CHARINDEX('/', REVERSE(f.physical_device_name)) - 1), ',') WITHIN GROUP (ORDER BY f.family_sequence_number)
			FROM msdb.dbo.backupset b JOIN msdb.dbo.backupmediafamily f ON f.media_set_id = b.media_set_id AND f.mirror = 0
			WHERE b.database_name = 'bak_options' GROUP BY b.backup_set_id, b.name ORDER BY b.backup_set_id" | tr -d '\r')
		if [ -n "$(scalar "SELECT TOP (1) 1 FROM msdb.dbo.backupmediafamily f JOIN msdb.dbo.backupset b ON b.media_set_id = f.media_set_id WHERE b.name = 'opt_mirror_x' AND f.mirror = 1")" ]; then
			sets+=("opt_mirror_x_copy|opt_mirror_x_copy.bak")
		fi
		sql -s '|' -W -Q "SET NOCOUNT ON; SELECT b.name, b.type, b.is_copy_only, b.has_backup_checksums, b.compressed_backup_size,
			b.backup_size, b.key_algorithm, m.is_compressed, m.mirror_count, m.software_name, m.name AS media_name,
			m.description AS media_description, f.family_sequence_number, f.mirror, f.physical_block_size,
			f.physical_device_name FROM msdb.dbo.backupset b JOIN msdb.dbo.backupmediaset m ON m.media_set_id = b.media_set_id
			JOIN msdb.dbo.backupmediafamily f ON f.media_set_id = b.media_set_id WHERE b.database_name = 'bak_options'
			ORDER BY b.backup_set_id, f.mirror, f.family_sequence_number" >"${OUT}/backup_options.msdb.txt"
		sql -s '|' -W -Q "SET NOCOUNT ON; SELECT set_name, number, message FROM opt_control.dbo.refused ORDER BY set_name" \
			>"${OUT}/backup_options.refused.txt"
		overlays+=("opt_over|opt_base|opt_diff64k_x")
		;;
	bench_changes)
		# A benchmark (spec 085 PR 4c-3): 10 million rows, then differentials of 10k / 110k / 1.1M changes, and
		# one after an index rebuild; each also compressed (_x: the full copy-only, the differentials over bench_full).
		sets+=("bench_full|bench_full.bak" "bench_diff_10k|bench_diff_10k.bak" "bench_diff_110k|bench_diff_110k.bak"
			"bench_diff_1m|bench_diff_1m.bak" "bench_diff_rebuild|bench_diff_rebuild.bak" "bench_full_x|bench_full_x.bak"
			"bench_diff_10k_x|bench_diff_10k_x.bak" "bench_diff_110k_x|bench_diff_110k_x.bak"
			"bench_diff_1m_x|bench_diff_1m_x.bak" "bench_diff_rebuild_x|bench_diff_rebuild_x.bak")
		;;
	*)
		echo "ERROR: unknown fixture ${fixture}" >&2
		exit 1
		;;
	esac
	# Two fixtures with one name for a set write over each other's file: said here, not by a comparison hours later.
	if [ "${#sets[@]}" -gt 0 ]; then
		twice=$(printf '%s\n' "${sets[@]%%|*}" | sort | uniq -d)
		if [ -n "${twice}" ]; then
			echo "ERROR: set names already taken when ${fixture} was made:" ${twice} >&2
			exit 1
		fi
	fi
done

: >"${OUT}/sets.txt"
for entry in "${sets[@]}"; do
	name="${entry%%|*}"
	files="${entry#*|}"
	from=""
	IFS=, read -r -a parts <<<"${files}"
	for f in "${parts[@]}"; do
		from="${from:+${from}, }DISK = '${DIR}/${f}'"
		docker cp "${CONTAINER}:${DIR}/${f}" "${OUT}/${f}"
	done
	# Spec 101: a set past its files' first, by its position -- HEADERONLY and FILELISTONLY of that set alone
	# (LABELONLY is the media's).
	file_n=""
	for p in "${positions[@]+"${positions[@]}"}"; do
		[ "${p%%|*}" = "${name}" ] && file_n=" WITH FILE = ${p#*|}"
	done
	for kind in HEADERONLY LABELONLY FILELISTONLY; do
		with="${file_n}"
		[ "${kind}" = LABELONLY ] && with=""
		sql -Q "SET NOCOUNT ON; RESTORE ${kind} FROM ${from}${with}" -s '|' -W \
			>"${OUT}/${name}.$(echo "${kind}" | tr '[:upper:]' '[:lower:]').txt"
	done
	echo "${entry}" >>"${OUT}/sets.txt"
done
: >"${OUT}/positions.txt"
for entry in "${positions[@]+"${positions[@]}"}"; do
	echo "${entry}" >>"${OUT}/positions.txt"
done
for f in "${extras[@]+"${extras[@]}"}"; do
	docker cp "${CONTAINER}:${DIR}/${f}" "${OUT}/${f}"
done
: >"${OUT}/overlays.txt"
for entry in "${overlays[@]+"${overlays[@]}"}"; do
	echo "${entry}" >>"${OUT}/overlays.txt"
done
: >"${OUT}/chains.txt"
for entry in "${chains[@]+"${chains[@]}"}"; do
	echo "${entry}" >>"${OUT}/chains.txt"
done

echo ">> done: $(wc -l <"${OUT}/sets.txt" | tr -d ' ') sets in ${OUT}"
