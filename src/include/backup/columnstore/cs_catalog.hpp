//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/columnstore/cs_catalog.hpp
//
// Spec 088 task 1: a clustered columnstore index (CCI) as the backup's catalog describes it (E5§3). Per
// partition, its rowsets by role (sysrowsets.ownertype: 1 the columnstore -- no pages of its own, its segments
// and dictionaries in its LOB allocation unit --, 2 the delete bitmap, 3 a delta store per OPEN / CLOSED /
// TOMBSTONE rowgroup); its rowgroups (syscsrowgroups, obj 35), segments (syscscolsegments, 62) and dictionaries
// (syscsdictionaries, 63), all keyed by the columnstore rowset's hobt id; a partition's stored columns mapped onto
// its rowset's hbcolids (sysrscols: rscolid 0 a hidden int with no segment, table column k rscolid k, hbcolid
// k + 1 on the fixture; read from sysrscols, per partition, since a SWITCH can bring a rowset of another history).
//
// The three base tables are decoded through their own description (085 D5) and their fields read by name:
// collation_id, min_deep_data and max_deep_data exist from 2022 only (E5b), and are optional (D5). Pinned on
// test/data/backup/columnstore (2022), against the server's views (columnstore_golden.sql):
//  - a rowgroup's state is status & 0xFF (1 OPEN, 2 CLOSED, 3 COMPRESSED, 4 TOMBSTONE; the high byte varies with
//    how it was made, E11);
//  - syscsrowgroups.row_count is a COMPRESSED rowgroup's rows; an OPEN / TOMBSTONE one's is 0 there (CLOSED's
//    presumed alike, not measured), its rows its delta store's (sysrowsets.rcrows of ds_hobtid), what
//    sys.column_store_row_groups.total_rows says;
//  - a segment's / dictionary's column_id is the hbcolid (the views' column_id + 1); version bit 31 says its blob
//    is wrapped in the blob container (cs_container);
//  - a column dropped after compression keeps its sysrscols row (status 0x2) and loses its segments: the server
//    deletes them (none for its hbcolid in syscscolsegments).
// A row the catalog cannot place keeps what it can: a data_ptr that is NULL or not 16 bytes is left empty, for the
// scan to answer with NULLs and a WARNING (D5), never every columnstore's rowgroups.
// DuckDB-free (085 D15).
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_system_tables.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {
class PageStore;

namespace columnstore {

//! sysrowsets.ownertype of a CCI's rowsets.
static constexpr uint8_t OWNER_COLUMNSTORE = 1;
static constexpr uint8_t OWNER_DELETE_BITMAP = 2;
static constexpr uint8_t OWNER_DELTA_STORE = 3;

//! syscsrowgroups.status & 0xFF.
enum class RowgroupState : uint8_t { Invisible = 0, Open = 1, Closed = 2, Compressed = 3, Tombstone = 4 };

//! A segment's or dictionary's version: bit 31 set, its blob is wrapped in the blob container.
static constexpr uint32_t BLOB_WRAPPED = 0x80000000u;

struct Rowgroup {
	int32_t id = 0;	 // segment_id
	int32_t version = 0;
	int32_t status = 0;
	int32_t flags = 0;
	uint64_t delta_store = 0;  // ds_hobtid: an OPEN / CLOSED / TOMBSTONE rowgroup's delta store rowset, 0 none
	//! A COMPRESSED rowgroup's rows (syscsrowgroups.row_count); an OPEN / CLOSED / TOMBSTONE one's its delta store's
	//! rcrows, -1 when that rowset is not listed.
	int64_t row_count = 0;

	RowgroupState State() const {
		return static_cast<RowgroupState>(status & 0xFF);
	}
};

struct Segment {
	int32_t hbcolid = 0;   // column_id
	int32_t rowgroup = 0;  // segment_id
	uint32_t version = 0;
	int32_t encoding = 0;
	int64_t row_count = 0;
	bool has_nulls = false;	 // status bit 0
	int64_t base_id = 0;
	double magnitude = 0;
	int32_t primary_dictionary = -1;
	int32_t secondary_dictionary = -1;
	int64_t min_data_id = 0;
	int64_t max_data_id = 0;
	int64_t null_value = 0;
	int64_t on_disk_size = 0;  // the blob's stored bytes (wrapped when version has BLOB_WRAPPED)
	//! 16 bytes: u64 blob id, then the LOB root's RID (u32 page, u16 file, u16 slot); empty when the row's is NULL or
	//! of another size (D5: the scan's NULLs, not the catalog's error).
	std::string data_ptr;
	bool has_collation = false;	 // collation_id: from 2022 (D5)
	int32_t collation = 0;
};

struct Dictionary {
	int32_t hbcolid = 0;  // column_id
	int32_t id = 0;		  // dictionary_id
	uint32_t version = 0;
	int32_t type = 0;  // 1 integer, 3 string, 4 float (E5§3.4)
	int64_t flags = 0;
	int64_t last_id = 0;
	int64_t entry_count = 0;
	int64_t on_disk_size = 0;
	std::string data_ptr;
};

//! A table column of the index, mapped onto the columnstore rowset.
struct ColumnMapping {
	int32_t column_id = 0;	// syscolpars.colid (sys.columns.column_id)
	std::string name;
	int32_t rscolid = 0;
	int32_t hbcolid = 0;  // what its segments and dictionaries name
};

//! One partition of a CCI: its rowsets by role, and its columnstore rowset's metadata.
struct ColumnstorePartition {
	int32_t partition_number = 0;
	uint64_t columnstore = 0;			   // ownertype 1
	uint64_t lob_unit = 0;				   // the columnstore rowset's LOB_DATA unit, where its blobs are; 0 none
	uint8_t compression = 0;			   // 3 COLUMNSTORE, 4 COLUMNSTORE_ARCHIVE
	uint64_t delete_bitmap = 0;			   // ownertype 2; 0 none
	std::vector<uint64_t> delta_stores;	   // ownertype 3, in sysrowsets' order
	std::vector<Rowgroup> rowgroups;	   // by id
	std::vector<Segment> segments;		   // by (rowgroup, hbcolid); empty unless read (Read's `segments`)
	std::vector<Dictionary> dictionaries;  // by (hbcolid, id); likewise

	//! The segment of column `hbcolid` in rowgroup `rowgroup`, or null.
	const Segment *FindSegment(int32_t rowgroup, int32_t hbcolid) const;
	//! Dictionary `id` of column `hbcolid`, or null.
	const Dictionary *FindDictionary(int32_t hbcolid, int32_t id) const;
};

struct ColumnstoreIndex {
	int32_t object_id = 0;
	std::vector<ColumnstorePartition> partitions;  // by partition number
};

//! The table's stored columns on rowset `columnstore`'s hbcolids, by column id (sysrscols, rscolid = syscolpars
//! colid; per partition, since a SWITCH can bring a rowset of another column history). A column the rowset does not
//! hold -- computed and not persisted -- is not listed, nor is a dropped one.
std::vector<ColumnMapping> ColumnsOf(const BootstrapTables &tables, int32_t object_id, uint64_t columnstore);

//! The base tables, read once and grouped by the columnstore rowset (hobt id).
class ColumnstoreMetadata {
public:
	//! Reads syscsrowgroups, and with `segments` syscscolsegments and syscsdictionaries too (what a scan needs; a
	//! listing does not). A database with no columnstore lists none.
	static ColumnstoreMetadata Read(const PageStore &store, const BootstrapTables &tables, bool segments);

	//! Object `object_id`'s clustered columnstore index: its partitions' rowsets by role (a live rowset -- one with
	//! an in-row unit -- of index 1, ownertype 1 and cmprlevel 3 / 4 is a partition's columnstore), their rowgroups,
	//! and their segments and dictionaries when read. A FormatError naming the table when it has no columnstore
	//! rowset, or two in one partition.
	ColumnstoreIndex IndexOf(const BootstrapTables &tables, int32_t object_id, const std::string &table) const;
	//! What it holds, roughly (spec 088 task 7b: kept by the opened backup, reserved with DuckDB, weighed).
	size_t MemoryBytes() const;

private:
	std::unordered_map<uint64_t, std::vector<Rowgroup>> rowgroups_;
	std::unordered_map<uint64_t, std::vector<Segment>> segments_;
	std::unordered_map<uint64_t, std::vector<Dictionary>> dictionaries_;
};

}  // namespace columnstore
}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
