---
title: What Is Refused
sidebar_label: Limits
sidebar_position: 11
---

# What Is Refused

Each of these is refused by name, before any value is returned:

- **An incomplete striped set.** Given one file of a two-file set, the error names the missing
  family: `… is one family of a media set of 2: the families with FamilySequenceNumber 2 are
  missing (give every file of the set)`.
- **Files of different backups**, or a compressed file mixed with an uncompressed one.
- **An encrypted or TDE backup whose key no secret holds**, for reading (see
  [Encrypted and TDE backups](encryption.md)); `mssql_backup_info` describes it from what it
  says in clear, and a history leaves it out with a WARNING.
- **A `position` past the file's backup sets** (or below 1): the error names how many it holds. A file whose last
  block lists no filemarks (cut short, or still being written) is read up to its last whole set when it is plain;
  a compressed one only at position 1.
- **A backup still being written over an older file** (`WITH INIT` or `FORMAT`): its start is the new backup's and
  its end the old one's until it finishes. A history leaves it out with a WARNING until a later check, or a
  refresh, finds it whole.
- **A compressed format the reader does not know**: refused naming the container's flag word. `MS_XPRESS`, `ZSTD` and
  `QAT_DEFLATE` are read, encrypted or of a TDE database too (both at once under `QAT_DEFLATE`: not checked).
- **A database file of a type other than data, log or the container of a FILESTREAM or memory-optimized filegroup** in
  the file list (a full-text catalog made before SQL Server 2008): refused naming the file id.
- **A file or filegroup backup without the primary data file** (`BACKUP DATABASE … FILEGROUP = 'fg_archive'`), for
  reading alone: the catalog of the database's tables is in the primary file. `mssql_backup_info` reads it, and in a
  history it supplies its files to a partial backup or to a log backup's version. One with the
  primary file, and a partial backup, are read for the tables they carry
  ([Backups that leave data files out](history.md#backups-that-leave-data-files-out)).
- **A differential of the whole database taken after a filegroup or file backup** that was not `COPY_ONLY`, over the
  full alone (`diff :=`): that backup became the base of its files' changes, so `RESTORE` refuses it too. In a history
  that has every one of its bases it is a version like any other
  ([Backups that leave data files out](history.md#backups-that-leave-data-files-out)).
- **A file that is not a well-formed backup.** The headers the reader uses are checked (their
  checksums, lengths and offsets), and one that does not fit is an error naming the file, not a
  guess.
