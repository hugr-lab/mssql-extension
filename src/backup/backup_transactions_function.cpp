// Spec 085 task 27 (PR 5, owner 2026-11-20): mssql_backup_transactions and
// mssql_backup_transaction_records, the log a backup carries (backup_transactions_function.hpp). [DuckDB]
//
// Both open the backup's headers and read its log tail (stage 5, OpenedBackup::Fuzzy, kept by the
// opened-file cache); a full backup's catalog too, or a differential's over its full (diff :=) -- stages
// 1-4 and its model, which name the table an allocation unit belongs to and hold the page copies D11's
// flags compare with. A log backup has no pages, and a differential given alone no catalog to read: their
// records name allocation units only, and no change has an effect.

#include "backup/backup_transactions_function.hpp"

#include "backup/backup_bytes.hpp"
#include "backup/backup_cd_record.hpp"
#include "backup/backup_function_common.hpp"
#include "backup/backup_fuzzy.hpp"
#include "backup/backup_log_map.hpp"
#include "backup/backup_log_tail.hpp"
#include "backup/backup_opened.hpp"
#include "backup/backup_record.hpp"
#include "backup/backup_record_stager.hpp"
#include "backup/backup_scan_internal.hpp"
#include "backup/backup_system_tables.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "mssql_function_docs.hpp"

#include <algorithm>
#include <cstdio>
#include <map>
#include <set>
#include <unordered_map>

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

const char *const TRANSACTIONS = "mssql_backup_transactions";
const char *const RECORDS = "mssql_backup_transaction_records";

//! fn_dblog's names of the operations and contexts the reader has met (checked against fn_dump_dblog on
//! the committed samples and the load / fuzzy fixtures); another is spelled by its code.
namespace {

struct CodeName {
	uint8_t code;
	const char *name;
};

const CodeName OPERATION_NAMES[] = {
	{0x01, "LOP_FORMAT_PAGE"},
	{0x02, "LOP_INSERT_ROWS"},
	{0x03, "LOP_DELETE_ROWS"},
	{0x04, "LOP_MODIFY_ROW"},
	{0x05, "LOP_MODIFY_HEADER"},
	{0x06, "LOP_MODIFY_COLUMNS"},
	{0x07, "LOP_SET_BITS"},
	{0x0a, "LOP_SET_FREE_SPACE"},
	{0x0b, "LOP_DELETE_SPLIT"},
	{0x0d, "LOP_EXPUNGE_ROWS"},
	{0x10, "LOP_FILE_HDR_MODIFY"},
	{0x11, "LOP_CLEAR_GAM_BITS"},  // met on 2017 (fn_dump_dblog of log.trn)
	{0x12, "LOP_COUNT_DELTA"},
	{0x13, "LOP_ROOT_CHANGE"},
	{0x14, "LOP_COMPRESSION_INFO"},	 // met on 2017-2025 (page_window: a PAGE page's CI, spec 090 PR 4c)
	{0x15, "LOP_ENCRYPT_PAGE"},		 // spec 101 part 5: TDE's encryption scan (fn_dump_dblog names it, 2025)
	{0x16, "LOP_INSYSXACT"},
	{0x80, "LOP_BEGIN_XACT"},
	{0x81, "LOP_COMMIT_XACT"},
	{0x82, "LOP_ABORT_XACT"},
	{0x83, "LOP_PREP_XACT"},
	{0x84, "LOP_MARK_SAVEPOINT"},  // met on 2025 (fixture tail_window: a SAVE TRANSACTION)
	{0x89, "LOP_HOBT_DDL"},		   // met on 2025 (tail_window: an index rebuilt, a column altered)
	{0x8c, "LOP_HOBT_DELTA"},
	{0x8d, "LOP_LOCK_XACT"},
	{0x8f, "LOP_MIGRATE_LOCKS"},
	{0x96, "LOP_BEGIN_CKPT"},
	{0x98, "LOP_XACT_CKPT"},
	{0x99, "LOP_END_CKPT"},
	{0x9a, "LOP_BUF_WRITE"},  // met on 2019 / 2022 (fn_dump_dblog of the load fixture's log)
	{0xb0, "LOP_CREATE_ALLOCCHAIN"},
	{0xd3, "LOP_SHRINK_NOOP"},			// met on 2017 - 2025 (backup_options: the first log backup of a new database)
	{0xd6, "LOP_BULK_EXT_ALLOCATION"},	// met on 2017, 2022, 2025 (tail_window: rollback_grown)
	{0xdd, "LOP_INVALIDATE_CACHE"},		// met on 2025 (tail_window: DDL)
	{0xdf, "LOP_CSI_ROWGROUP"},			// met on 2019 - 2025 (columnstore_window: a rowgroup's state changed)
};

const CodeName CONTEXT_NAMES[] = {
	{0x00, "LCX_NULL"},
	{0x01, "LCX_HEAP"},
	{0x02, "LCX_CLUSTERED"},
	{0x03, "LCX_INDEX_LEAF"},
	{0x04, "LCX_INDEX_INTERIOR"},
	{0x05, "LCX_TEXT_MIX"},
	{0x06, "LCX_TEXT_TREE"},
	{0x07, "LCX_DIAGNOSTICS"},	// met on 2025 (bulk_logged: fn_dump_dblog names it)
	{0x08, "LCX_GAM"},
	{0x09, "LCX_SGAM"},	 // met on 2022 (fixture tail_window)
	{0x0a, "LCX_IAM"},
	{0x0b, "LCX_PFS"},
	{0x0d, "LCX_OBJECT_ID"},  // met on 2025 (tail_window: an index rebuilt)
	{0x11, "LCX_FILE_HEADER"},
	{0x12, "LCX_SCHEMA_VERSION"},
	{0x13, "LCX_MARK_AS_GHOST"},
	{0x14, "LCX_BOOT_PAGE"},  // met on 2025 (bulk_logged: fn_dump_dblog names it)
	{0x17, "LCX_BOOT_PAGE_CKPT"},
	{0x18, "LCX_DIFF_MAP"},
	{0x19, "LCX_ML_MAP"},				 // met on 2025 (bulk_logged: the bulk-changed map, fn_dump_dblog names it)
	{0x1c, "LCX_UNLINKED_REORG_PAGE"},	 // met on 2017 - 2025 (chain_c05: DBCC SHRINKFILE's LOP_INSYSXACT records)
	{0x1d, "LCX_BULK_OPERATION_PAGE"},	 // met on 2017, 2022, 2025 (tail_window: rollback_grown)
	{0x1f, "LCX_ENCRYPT_UNALLOC_PAGE"},	 // spec 101 part 5: TDE's encryption scan (fn_dump_dblog names it, 2025)
};

//! `code`'s name among `names`, or `prefix` and the code in hex (LOP_0x9B) for one not met.
template <size_t N>
std::string NameOfCode(const CodeName (&names)[N], uint8_t code, const char *prefix) {
	for (const CodeName &n : names) {
		if (n.code == code) {
			return n.name;
		}
	}
	char buf[16];
	snprintf(buf, sizeof(buf), "%s0x%02X", prefix, code);
	return buf;
}

}  // namespace

std::string OperationName(uint8_t op) {
	return NameOfCode(OPERATION_NAMES, op, "LOP_");
}

std::string ContextName(uint8_t context) {
	return NameOfCode(CONTEXT_NAMES, context, "LCX_");
}

Value OptionalLsn(const Lsn &lsn) {
	return lsn.IsZero() ? Value(LogicalType::DECIMAL(25, 0)) : LsnValue(lsn);
}

Value Blob(const LogElement &e) {
	return Value::BLOB(const_data_ptr_cast(e.data), e.length);
}

//! Whose an allocation unit is: a table's (or an indexed view's stored rows'), by index and partition.
struct UnitOwner {
	const CatalogTable *table = nullptr;
	int32_t index_id = 0;
	uint8_t type = 0;  // 1 in-row, 2 LOB, 3 row-overflow
	const CatalogPartition *partition = nullptr;
};

std::unordered_map<uint64_t, UnitOwner> OwnersOf(const CatalogModel &model) {
	std::unordered_map<uint64_t, UnitOwner> owners;
	for (const auto *tables : {&model.tables, &model.indexed_views}) {
		for (const auto &t : *tables) {
			for (const auto &u : t.units) {
				UnitOwner owner;
				owner.table = &t;
				owner.index_id = u.index_id;
				owner.type = u.unit.type;
				for (const auto &p : t.partitions) {
					if (p.rowset_id == u.unit.owner_id) {
						owner.partition = &p;
					}
				}
				owners[u.unit.auid] = owner;
			}
		}
	}
	return owners;
}

//! A table's row images decoded as its scan decodes its rows: the image laid on a page of its own and
//! staged by RecordStager into the scan's columns. Not an image whose values are stored off row (their
//! pages are the backup's, not the record's moment), nor a ROW-compressed one (spec 086's CD form): those
//! keep their bytes, and say why.
class RowImageDecoder {
public:
	//! `datetime2_read`: the ATTACH's datetime2_7_as, else the setting (spec 093 T8c), as the scan reads.
	RowImageDecoder(const CatalogTable &table, MSSQLDatetime2Read datetime2_read) : table_(table) {
		// Spec 093 T8: a geometry / geography value as its ISO WKB (a BLOB in the VARIANT), whatever an
		// ATTACH's geometry_as says: no value is lost -- a curve or FullGlobe, which a GEOMETRY cannot hold,
		// would be NULL with nothing to say it, the records having no WARNING of their own.
		TypeForms forms;
		forms.geometry_as = tds::GeometryAs::Wkb;
		forms.datetime2_read = datetime2_read;
		const ScanColumns columns = ScanColumnsOf(table, forms);
		names_ = columns.names;
		stager_.reset(new RecordStager(table, columns.column_ids, forms));
		chunk_.Initialize(Allocator::DefaultAllocator(), stager_->Types());
		page_.assign(PAGE_SIZE, 0);
	}

	//! The image's columns as a STRUCT, or false with `reason` set.
	bool Decode(const RowsetLayout &layout, const LogElement &image, Value &out, std::string &reason) {
		if (layout.compression != 0) {
			reason = "a compressed record (ROW or PAGE): its image is not decoded here yet";
			return false;
		}
		constexpr size_t AT = 96;  // a page header's length: where a page's first record starts
		if (image.length < 4 || AT + image.length + 2 > PAGE_SIZE) {
			reason = "an image of " + std::to_string(image.length) + " bytes is not a record";
			return false;
		}
		try {
			std::fill(page_.begin(), page_.end(), 0);
			std::copy(image.data, image.data + image.length, page_.begin() + AT);
			// Bounded by the image, not the page: a truncated image is refused, not read on into the zeros.
			const RecordView view =
				ReadRecord(page_.data(), PAGE_SIZE, AT + image.length, static_cast<uint16_t>(AT), table_.name.c_str());
			if (view.Type() != RECORD_PRIMARY && view.Type() != RECORD_FORWARDED) {
				reason = "a record of type " + std::to_string(view.Type()) + ", not a row";
				return false;
			}
			// The table's own variable columns only: a forwarded record's last one is its back pointer, complex too,
			// and a sparse vector is complex whatever it holds: its entries say whether a value is off row.
			const RowRecord row = RowRecord::Fixed(view, layout);
			bool off_row = false;
			for (size_t i = 0; i < row.var_count; i++) {
				off_row = off_row || view.VarComplex(i);
			}
			for (const auto &c : layout.columns) {
				off_row =
					off_row || (c.Sparse() && !c.Dropped() && row.sparse.Find(c.hbcolid).state == ValueState::OffRow);
			}
			if (off_row) {
				reason = "a value stored off row: its pages are the backup's, not the record's";
				return false;
			}
			if (layout_ != &layout) {
				stager_->UseLayout(layout);
				layout_ = &layout;
			}
			chunk_.Reset();
			stager_->BeginChunk(chunk_);
			stager_->PrepareRow(row);
			stager_->Append(row);
			const idx_t unread = Unreadable();
			stager_->FinalizeChunk(chunk_);
			// A CLR, sql_variant or vector value its kernel read as NULL (bytes that are not MS-SSCLRT, a
			// hierarchyid's, a sql_variant's or a vector of its column's shape), or a datetime2(7) past TIMESTAMP_NS
			// (spec 093 T8c): the scan says it in a WARNING, the records have none, so the image keeps its bytes and
			// says why (review of #621; spec 093 T8b, T8d).
			if (Unreadable() != unread) {
				reason =
					"a geometry, geography, hierarchyid, sql_variant, vector or json value whose stored bytes cannot "
					"be read "
					"as its type, or a datetime2(7) outside TIMESTAMP_NS's range (datetime2_7_as 'timestamp' "
					"as an ATTACH option, or SET mssql_datetime2_7_as = 'timestamp' before the ATTACH or before a "
					"call over files, reads it)";
				return false;
			}
			child_list_t<Value> values;
			for (idx_t c = 0; c < names_.size(); c++) {
				values.emplace_back(names_[c], chunk_.GetValue(c, 0));
			}
			out = Value::STRUCT(std::move(values));
			return true;
		} catch (std::exception &e) {
			// A stager left mid-row is begun again by the next image's BeginChunk.
			ErrorData error(e);
			reason = error.RawMessage();
			return false;
		}
	}

private:
	//! The values the stager's CLR, sql_variant and vector kernels read as NULL so far, and its datetime2(7)
	//! values that did not fit TIMESTAMP_NS (RecordStager::TypeNotes).
	idx_t Unreadable() const {
		idx_t n = 0;
		for (const auto &note : stager_->TypeNotes()) {
			n += note.Unreadable() + note.out_of_range;
		}
		return n;
	}

	const CatalogTable &table_;
	std::vector<std::string> names_;
	std::unique_ptr<RecordStager> stager_;
	const RowsetLayout *layout_ = nullptr;
	DataChunk chunk_;
	std::vector<uint8_t> page_;
};

//! Spec 090 D11 step 1.5a: the units a query's filters keep mssql_backup_transaction_records' rows to, seen by its
//! pushdown_complex_filter (the filters themselves stay DuckDB's to apply): the read goes through the tail's log map,
//! those units' spans alone. Each kind ANDed: every `allocation_unit = c` / `IN (…)` filter, every `schema_name = …`,
//! every `table_name = …`.
struct RecordFilters {
	std::vector<std::set<uint64_t>> units;	// each allocation_unit filter's values
	std::vector<std::string> schemas;		// each schema_name = filter's value
	std::vector<std::string> tables;		// each table_name = filter's value

	bool Any() const {
		return !units.empty() || !schemas.empty() || !tables.empty();
	}
	bool operator==(const RecordFilters &o) const {
		return units == o.units && schemas == o.schemas && tables == o.tables;
	}
};

struct LogBindData : public TableFunctionData {
	vector<std::string> paths;
	vector<std::string> diff;
	BackupAt at;
	bool records = false;
	//! Spec 093 T8c: how a row image's datetime2(7) is read -- the ATTACH's datetime2_7_as, else the setting.
	MSSQLDatetime2Read datetime2_read = MSSQLDatetime2Read::Nanoseconds;
	RecordFilters filters;

	unique_ptr<FunctionData> Copy() const override {
		auto copy = make_uniq<LogBindData>();
		copy->paths = paths;
		copy->diff = diff;
		copy->at = at;
		copy->records = records;
		copy->datetime2_read = datetime2_read;
		copy->filters = filters;
		return std::move(copy);
	}
	bool Equals(const FunctionData &other_p) const override {
		const auto &other = other_p.Cast<LogBindData>();
		return paths == other.paths && diff == other.diff && at.Same(other.at) && records == other.records &&
			   datetime2_read == other.datetime2_read && filters == other.filters;
	}
	//! As the listings: an attached name's version is pinned again by every EXECUTE.
	bool SupportStatementCache() const override {
		return at.key.empty();
	}
};

//! Per transaction, per allocation unit it changed: whether a change had D11's effect (the copy holds an open
//! transaction's change: dirty; it lacks a finished one's: stale). How many pages it changed is not kept (spec 090
//! D11, owner 2026-12-08): mssql_backup_transaction_records lists every record's page.
struct UnitEffect {
	bool effect = false;
};

struct LogState : public GlobalTableFunctionState {
	OpenedForStatement opened;				 // a log backup's (no catalog)
	std::unique_ptr<OpenedCatalog> catalog;	 // a data backup's
	const OpenedHeaders *headers = nullptr;	 // either's
	const FuzzySummary *tail = nullptr;
	std::unordered_map<uint64_t, UnitOwner> owners;
	// mssql_backup_transactions: the transactions in the order they are listed, and their effects by unit,
	// put at init; each row built as it is returned (review of #591: every row's values were built at init).
	std::vector<std::pair<uint64_t, const FuzzySummary::Transaction *>> order;
	std::map<uint64_t, std::map<uint64_t, UnitEffect>> effects;
	size_t next = 0;
	// mssql_backup_transaction_records: the tail read one record at a time.
	std::vector<column_t> column_ids;  // the columns asked for (projection pushdown)
	Lsn last;						   // the set's LastLSN: records from it on are not the backup's
	std::unique_ptr<LogTailReader> reader;
	std::unique_ptr<LogTailCursor> cursor;
	//! Spec 090 D11 step 1.5a: with a unit or table filter, the records of those units only, read through the tail's
	//! log map (`cursor` then null); `none` when the filters keep no unit.
	std::unique_ptr<MapRecordCursor> units_cursor;
	bool none = false;
	std::unique_ptr<ReservedBytes> cursor_memory;  // the cursor's chunk, reserved with DuckDB (D17)
	std::map<const CatalogTable *, std::unique_ptr<RowImageDecoder>> decoders;
	MSSQLDatetime2Read datetime2_read = MSSQLDatetime2Read::Nanoseconds;  // the bind's (spec 093 T8c)

	const FileBinding &Binding() const {
		return catalog ? catalog->Binding() : opened.binding;
	}
	const PageStore *Pages() const {
		return catalog ? catalog->pages->store.get() : nullptr;
	}
};

LogicalType TableStructType() {
	child_list_t<LogicalType> f;
	f.emplace_back("schema_name", LogicalType::VARCHAR);
	f.emplace_back("table_name", LogicalType::VARCHAR);
	f.emplace_back("index_id", LogicalType::INTEGER);
	f.emplace_back("allocation_unit", LogicalType::BIGINT);
	f.emplace_back("effect", LogicalType::VARCHAR);
	return LogicalType::STRUCT(std::move(f));
}

struct Column {
	const char *name;
	LogicalType type;
};

std::vector<Column> TransactionColumns() {
	return {{"transaction_id", LogicalType::VARCHAR},
			{"name", LogicalType::VARCHAR},
			{"status", LogicalType::VARCHAR},
			{"begin_lsn", LogicalType::DECIMAL(25, 0)},
			{"end_lsn", LogicalType::DECIMAL(25, 0)},
			{"records", LogicalType::INTEGER},
			{"row_operations", LogicalType::INTEGER},
			{"after_checkpoint", LogicalType::BOOLEAN},
			{"tables", LogicalType::LIST(TableStructType())}};
}

std::vector<Column> RecordColumns() {
	return {{"lsn", LogicalType::DECIMAL(25, 0)},	  {"previous_lsn", LogicalType::DECIMAL(25, 0)},
			{"operation", LogicalType::VARCHAR},	  {"context", LogicalType::VARCHAR},
			{"transaction_id", LogicalType::VARCHAR}, {"transaction_status", LogicalType::VARCHAR},
			{"page", LogicalType::VARCHAR},			  {"slot", LogicalType::INTEGER},
			{"allocation_unit", LogicalType::BIGINT}, {"schema_name", LogicalType::VARCHAR},
			{"table_name", LogicalType::VARCHAR},	  {"index_id", LogicalType::INTEGER},
			{"contents", LogicalType::VARIANT()},	  {"record", LogicalType::BLOB}};
}
//! TransactionColumns' `tables`: each transaction's units and their effect, the whole tail read again.
constexpr column_t TRANSACTION_TABLES = 8;
//! RecordColumns' two that cost more than a record's header: the summary of the whole log, the decode.
constexpr column_t RECORD_TRANSACTION_STATUS = 5;
constexpr column_t RECORD_ALLOCATION_UNIT = 8;
constexpr column_t RECORD_SCHEMA_NAME = 9;
constexpr column_t RECORD_TABLE_NAME = 10;
constexpr column_t RECORD_CONTENTS = 12;
//! Spec 090 D11 step 1.5a: the record as the log holds it (its header and contents), copied only when asked for.
constexpr column_t RECORD_RAW = 13;

template <bool RECORDS_FUNCTION>
unique_ptr<FunctionData> Bind(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &return_types,
							  vector<Identifier> &names) {
	const char *function = RECORDS_FUNCTION ? RECORDS : TRANSACTIONS;
	auto data = make_uniq<LogBindData>();
	data->records = RECORDS_FUNCTION;
	data->paths = PathsOf(input.inputs[0], function);
	data->diff = DiffPathsOf(input.named_parameters, function);
	data->at = BackupAtOf(input.named_parameters, function);
	if (data->paths.size() == 1) {
		PinAttachedVersion(context, data->paths.front(), data->at);
	}
	data->datetime2_read =
		TypeFormsOf(TypeFormOptionsOf(context, input.named_parameters, data->paths, function), function).datetime2_read;
	for (const auto &column : RECORDS_FUNCTION ? RecordColumns() : TransactionColumns()) {
		names.emplace_back(column.name);
		return_types.push_back(column.type);
	}
	return std::move(data);
}

//! Each transaction's units and D11's effect on each, by ShowingOf over the whole tail's records (spec 090 D11,
//! 2026-12-08: the summary keeps no change per page). A log backup (no `pages`) has no copy to compare with: no
//! effect.
std::map<uint64_t, std::map<uint64_t, UnitEffect>> EffectsOf(const FuzzySummary &tail, const PageStore *pages,
															 const RecordStream &records, uint64_t page_budget,
															 const std::function<void(uint64_t)> &hold) {
	std::map<uint64_t, std::map<uint64_t, UnitEffect>> effects;	 // by transaction, then unit
	if (!pages) {
		// A log backup: no copy to judge against, the units each transaction changed alone -- one read of the log
		// (review: ShowingOf read it once a pass for nothing).
		uint64_t pairs = 0;
		records([&](const LogRecord &r) {
			if ((!tail.last.IsZero() && tail.last <= r.lsn) || r.transaction == 0 || !IsTailRowChange(r) ||
				!tail.transactions.count(r.transaction)) {
				return;
			}
			if (effects[r.transaction].emplace(r.allocation_unit, UnitEffect()).second &&
				++pairs % SHOWING_POLL_RECORDS == 0 && hold) {
				hold(pairs * 96);
			}
		});
		return effects;
	}
	for (const auto &unit : ShowingOf(tail, nullptr, records, CopiesOf(*pages), page_budget, true, hold)) {
		for (uint64_t transaction : unit.second.touched) {
			effects[transaction][unit.first].effect =
				unit.second.dirty.count(transaction) || unit.second.stale.count(transaction);
		}
	}
	return effects;
}

//! The records function's column `e` is, when it is one of its own (not a virtual column); -1 otherwise.
int64_t RecordColumnOf(const LogicalGet &get, const Expression &e) {
	if (e.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
		return -1;
	}
	const auto &ref = e.Cast<BoundColumnRefExpression>();
	const auto &ids = get.GetColumnIds();
	if (!(ref.Binding().table_index == get.table_index) || ref.Binding().column_index.GetIndex() >= ids.size()) {
		return -1;
	}
	const auto &id = ids[ref.Binding().column_index.GetIndex()];
	return id.IsVirtualColumn() ? -1 : static_cast<int64_t>(id.GetPrimaryIndex());
}

//! A constant of `e` as `type`; false for anything else (a NULL, a value of no such cast).
bool ConstantOf(const Expression &e, const LogicalType &type, Value &out) {
	if (e.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
		return false;
	}
	const Value &v = e.Cast<BoundConstantExpression>().GetValue();
	if (v.IsNull()) {
		return false;
	}
	auto cast = v.DefaultTryCastAs(type);
	if (!cast) {
		return false;
	}
	out = *cast;
	return true;
}

//! Spec 090 D11 step 1.5a: the unit and table filters of a query over mssql_backup_transaction_records, noted for its
//! read (RecordFilters); every filter stays in `filters` for DuckDB to apply, so what is noted only narrows what is
//! read, never what is returned.
void RecordsComplexFilter(ClientContext &, LogicalGet &get, FunctionData *bind_data,
						  vector<unique_ptr<Expression>> &filters) {
	auto &data = bind_data->Cast<LogBindData>();
	for (const auto &filter : filters) {
		if (filter->GetExpressionType() == ExpressionType::COMPARE_EQUAL &&
			BoundComparisonExpression::IsComparison(*filter)) {
			const auto &cmp = filter->Cast<BoundFunctionExpression>();
			const Expression &left = BoundComparisonExpression::Left(cmp);
			const Expression &right = BoundComparisonExpression::Right(cmp);
			for (int side = 0; side < 2; side++) {
				const int64_t column = RecordColumnOf(get, side ? right : left);
				const Expression &other = side ? left : right;
				Value v;
				if (column == RECORD_ALLOCATION_UNIT && ConstantOf(other, LogicalType::BIGINT, v)) {
					data.filters.units.push_back({static_cast<uint64_t>(v.GetValue<int64_t>())});
				} else if (column == RECORD_SCHEMA_NAME && ConstantOf(other, LogicalType::VARCHAR, v)) {
					data.filters.schemas.push_back(v.GetValue<std::string>());
				} else if (column == RECORD_TABLE_NAME && ConstantOf(other, LogicalType::VARCHAR, v)) {
					data.filters.tables.push_back(v.GetValue<std::string>());
				}
			}
		} else if (filter->GetExpressionType() == ExpressionType::COMPARE_IN &&
				   filter->GetExpressionClass() == ExpressionClass::BOUND_OPERATOR) {
			const auto &children = filter->Cast<BoundOperatorExpression>().GetChildren();
			if (children.empty() || RecordColumnOf(get, *children[0]) != RECORD_ALLOCATION_UNIT) {
				continue;
			}
			std::set<uint64_t> units;
			bool constants = true;
			for (size_t i = 1; i < children.size() && constants; i++) {
				Value v;
				constants = ConstantOf(*children[i], LogicalType::BIGINT, v);
				if (constants) {
					units.insert(static_cast<uint64_t>(v.GetValue<int64_t>()));
				}
			}
			if (constants) {
				data.filters.units.push_back(std::move(units));
			}
		}
	}
}

//! The units `filters` keep: in every allocation_unit filter's values, and owned by a table every name filter names
//! (a unit no table owns only when no name filter is given).
std::vector<uint64_t> FilteredUnits(const RecordFilters &filters, const std::unordered_map<uint64_t, UnitOwner> &owners,
									const LogMap &map) {
	std::vector<uint64_t> out;
	auto kept = [&](uint64_t unit) {
		for (const auto &values : filters.units) {
			if (!values.count(unit)) {
				return false;
			}
		}
		if (filters.schemas.empty() && filters.tables.empty()) {
			return true;
		}
		auto o = owners.find(unit);
		if (o == owners.end() || !o->second.table) {
			return false;
		}
		for (const auto &s : filters.schemas) {
			if (o->second.table->schema_name != s) {
				return false;
			}
		}
		for (const auto &t : filters.tables) {
			if (o->second.table->name != t) {
				return false;
			}
		}
		return true;
	};
	for (const auto &u : map.units) {
		if (kept(u.first)) {
			out.push_back(u.first);
		}
	}
	std::sort(out.begin(), out.end());
	return out;
}

unique_ptr<GlobalTableFunctionState> Init(ClientContext &context, TableFunctionInitInput &input) {
	const auto &data = input.bind_data->Cast<LogBindData>();
	const char *function = data.records ? RECORDS : TRANSACTIONS;
	auto state = make_uniq<LogState>();
	state->datetime2_read = data.datetime2_read;
	const std::vector<std::string> paths(data.paths.begin(), data.paths.end());
	const std::vector<std::string> diff(data.diff.begin(), data.diff.end());
	try {
		state->opened = OpenBackup(context, paths, diff, data.at);
		// A log backup has no pages, and a differential given alone none to read its catalog through (its full
		// is not there): their records are read without names or effects.
		const BackupKind kind = state->opened.backup->Headers().Set().kind;
		// A differential over its full -- diff :=, an attached one, a history's version -- is an overlay.
		if (kind == BackupKind::Full || (kind == BackupKind::Differential && state->opened.backup->Base())) {
			state->catalog = OpenBackupCatalog(context, paths, true, CatalogScope(), diff, data.at);
			state->headers = state->catalog->headers;
			state->owners = OwnersOf(state->catalog->Model());
		} else {
			state->headers = &state->opened.backup->Headers();
		}
		BindFiles bound(state->Binding());
		state->last = state->headers->Set().last_lsn;
		if (data.records) {
			// The records stream. Only a transaction's state at the backup's end needs the whole log read
			// first (the summary, stage 5): it is read when `transaction_status` is asked for, and not for a
			// listing without it (review of #591: `… LIMIT 5` over a log backup read all of it before its
			// first row, whatever it selected).
			state->column_ids = input.column_ids;
			const auto asked = [&](column_t column) {
				return std::find(state->column_ids.begin(), state->column_ids.end(), column) != state->column_ids.end();
			};
			if (asked(RECORD_TRANSACTION_STATUS)) {
				state->tail = &StatementTail(context, state->catalog ? state->catalog->opened : state->opened);
			}
			// Spec 101 part 5: a TDE database's log decrypted under its DEK (MissingBackupKey when no secret holds it).
			(state->catalog ? state->catalog->opened : state->opened).backup->RequireLogKey(context);
			state->cursor_memory.reset(new ReservedBytes(BufferManager::GetBufferManager(context),
														 std::string(RECORDS) + ": the log's reader"));
			if (data.filters.Any()) {
				// Spec 090 D11 step 1.5a: a unit or table filter reads those units' records alone, through the tail's
				// log map (built once per opened backup by its first read, with the summary), the rest of the log
				// passed over. Records of no unit (a BEGIN, a COMMIT) are none of them.
				// The summary first, through StatementTail, so the entry hands what it reserved to the cache (review of
				// step 1.5a: read by TailMap alone, the cached entry kept its reservation past the BufferManager's
				// end). A tail the summary refuses is listed as without the filter: streamed, DuckDB's filter
				// applied.
				const auto &opened = state->catalog ? state->catalog->opened : state->opened;
				const LogMap *map = nullptr;
				try {
					StatementTail(context, opened);
					map = &opened.backup->TailMap(context);
				} catch (FileChangedError &) {
					throw;
				} catch (FormatError &) {
					map = nullptr;
				}
				if (map) {
					const auto units = FilteredUnits(data.filters, state->owners, *map);
					if (units.empty()) {
						state->none = true;
						return std::move(state);
					}
					state->cursor_memory->Hold(MapRecordCursor::MemoryBound(false));
					state->units_cursor.reset(
						new MapRecordCursor(state->headers->LogStream(), *map,
											LogBlockHeaderBytes(state->headers->Set().software_major), units, false));
					return std::move(state);
				}
			}
			state->cursor_memory->Hold(LOG_CURSOR_BYTES);
			state->reader.reset(new LogTailReader(state->headers->LogTail()));
			state->cursor.reset(new LogTailCursor(*state->reader));
			return std::move(state);
		}
		state->tail = &StatementTail(context, state->catalog ? state->catalog->opened : state->opened);
		// One row per transaction, in the order they began (those with no BEGIN last, by id).
		auto &order = state->order;
		for (const auto &t : state->tail->transactions) {
			order.emplace_back(t.first, &t.second);
		}
		std::sort(order.begin(), order.end(),
				  [](const std::pair<uint64_t, const FuzzySummary::Transaction *> &a,
					 const std::pair<uint64_t, const FuzzySummary::Transaction *> &b) {
					  const bool a_begun = !a.second->begin.IsZero(), b_begun = !b.second->begin.IsZero();
					  if (a_begun != b_begun) {
						  return a_begun;
					  }
					  if (a_begun && !(a.second->begin <= b.second->begin && b.second->begin <= a.second->begin)) {
						  return a.second->begin <= b.second->begin;
					  }
					  return a.first < b.first;
				  });
		// Each transaction's tables only when `tables` is asked for: the whole tail read again (ShowingOf).
		state->column_ids = input.column_ids;
		if (std::find(state->column_ids.begin(), state->column_ids.end(), TRANSACTION_TABLES) !=
			state->column_ids.end()) {
			const auto &opened = state->catalog ? state->catalog->opened : state->opened;
			ReservedBytes memory(BufferManager::GetBufferManager(context), std::string(function) + ": the effects");
			state->effects =
				EffectsOf(*state->tail, state->Pages(), opened.backup->TailRecordsOf(context),
						  OpenedBackup::ShowingPageBudget(context), OpenedBackup::ShowingHold(context, memory));
		}
	} catch (FormatError &e) {
		throw InvalidInputException("%s: %s", function, e.what());
	}
	return std::move(state);
}

//! mssql_backup_transactions' row of one transaction: its fields, and the units it changed with their effect.
std::vector<Value> TransactionRow(const LogState &state, uint64_t id, const FuzzySummary::Transaction &t) {
	vector<Value> tables;
	auto found = state.effects.find(id);
	if (found != state.effects.end()) {
		for (const auto &unit : found->second) {
			auto owner = state.owners.find(unit.first);
			const bool known = owner != state.owners.end();
			const char *effect = nullptr;
			if (unit.second.effect) {
				effect = t.state == FuzzySummary::State::Open ? "dirty" : "stale";
			}
			child_list_t<Value> f;
			f.emplace_back("schema_name",
						   known ? Value(owner->second.table->schema_name) : Value(LogicalType::VARCHAR));
			f.emplace_back("table_name", known ? Value(owner->second.table->name) : Value(LogicalType::VARCHAR));
			f.emplace_back("index_id", known ? Value::INTEGER(owner->second.index_id) : Value(LogicalType::INTEGER));
			f.emplace_back("allocation_unit", Value::BIGINT(static_cast<int64_t>(unit.first)));
			f.emplace_back("effect", effect ? Value(effect) : Value(LogicalType::VARCHAR));
			tables.push_back(Value::STRUCT(std::move(f)));
		}
	}
	std::vector<Value> row;
	row.push_back(Value(TransactionIdText(id)));
	row.push_back(t.name.empty() ? Value(LogicalType::VARCHAR) : Value(t.name));
	row.push_back(Value(TransactionStateName(t.state)));
	row.push_back(OptionalLsn(t.begin));
	row.push_back(OptionalLsn(t.end));
	row.push_back(Value::INTEGER(static_cast<int32_t>(t.records)));
	row.push_back(Value::INTEGER(static_cast<int32_t>(t.row_operations)));
	row.push_back(Value::BOOLEAN(t.after_checkpoint));
	row.push_back(Value::LIST(TableStructType(), std::move(tables)));
	return row;
}

void TransactionsExecute(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<LogState>();
	idx_t count = 0;
	while (state.next < state.order.size() && count < STANDARD_VECTOR_SIZE) {
		const auto &entry = state.order[state.next++];
		const auto row = TransactionRow(state, entry.first, *entry.second);
		for (idx_t c = 0; c < state.column_ids.size(); c++) {
			const column_t id = state.column_ids[c];
			output.data[c].SetValue(count, id < row.size() ? row[id] : Value());
		}
		count++;
	}
	output.SetChildCardinality(count);
}

//! A row image's value: its columns where the table's decoder takes it, else its bytes; `reason` set
//! for the record when one does not decode.
Value RowValue(LogState &state, const UnitOwner *owner, const LogRecord &r, const LogElement &image,
			   std::string &reason) {
	if (image.length == 0) {
		return Value(LogicalType::BLOB);  // no image logged (a delete that logs none)
	}
	// A clustered columnstore's row images (its delta stores') stay bytes: its partitions have no rowstore layout.
	if (!owner || !owner->table || !owner->partition || owner->index_id > 1 || owner->type != 1 ||
		!owner->table->decodable || owner->table->shape == TableShape::Columnstore ||
		(r.context != 0x01 && r.context != 0x02 && r.context != 0x13)) {
		return Blob(image);	 // not a base table's row (an index's, a LOB fragment, an unknown unit)
	}
	auto &decoder = state.decoders[owner->table];
	if (!decoder) {
		decoder.reset(new RowImageDecoder(*owner->table, state.datetime2_read));
	}
	Value out;
	std::string why;
	if (decoder->Decode(owner->table->Layout(*owner->partition), image, out, why)) {
		return out;
	}
	reason = why;
	return Blob(image);
}

//! What a record holds, by its operation (E3§6): a row operation's row images and byte ranges, a
//! transaction's name, else its elements as bytes.
Value Contents(LogState &state, const UnitOwner *owner, const LogRecord &r, const std::vector<LogElement> &e) {
	child_list_t<Value> f;
	std::string reason;
	auto u16 = [&](size_t at) -> Value {
		return at + 2 <= r.fixed_length ? Value::INTEGER(static_cast<int32_t>(r.bytes[at] | (r.bytes[at + 1] << 8)))
										: Value(LogicalType::INTEGER);
	};
	if (r.op == log_op::INSERT_ROWS && !e.empty()) {
		// The row images: all elements but the last two (a split moves many rows in one record), one at least.
		const size_t n = e.size() > 2 ? e.size() - 2 : 1;
		vector<Value> rows;
		for (size_t i = 0; i < n; i++) {
			rows.push_back(RowValue(state, owner, r, e[i], reason));
		}
		bool structs = false, others = false;
		for (const auto &v : rows) {
			(v.type().id() == LogicalTypeId::STRUCT ? structs : others) = true;
		}
		if (!reason.empty() || (structs && others)) {
			// One list holds one type: every image as its bytes when one does not decode (or is not logged).
			if (reason.empty()) {
				reason = "an image not logged beside images decoded";
			}
			rows.clear();
			for (size_t i = 0; i < n; i++) {
				rows.push_back(Blob(e[i]));
			}
		}
		f.emplace_back("rows",
					   structs && !others ? Value::LIST(rows) : Value::LIST(LogicalType::BLOB, std::move(rows)));
	} else if (r.op == log_op::DELETE_ROWS && !e.empty()) {
		f.emplace_back("row", RowValue(state, owner, r, e[0], reason));	 // the before-image
	} else if (r.op == log_op::MODIFY_ROW && e.size() >= 2) {
		f.emplace_back("offset", u16(56));
		f.emplace_back("size", u16(58));
		f.emplace_back("before", Blob(e[0]));
		f.emplace_back("after", Blob(e[1]));
	} else if (r.op == log_op::MODIFY_COLUMNS && e.size() >= 4) {
		// Element 0 the ranges' offsets (pairs), 1 their lengths, from 4 on each range's before and after.
		vector<Value> ranges;
		for (size_t i = 0; 4 + 2 * i + 1 < e.size(); i++) {
			child_list_t<Value> range;
			range.emplace_back(
				"offset", 4 * i + 2 <= e[0].length
							  ? Value::INTEGER(static_cast<int32_t>(e[0].data[4 * i] | (e[0].data[4 * i + 1] << 8)))
							  : Value(LogicalType::INTEGER));
			range.emplace_back("before", Blob(e[4 + 2 * i]));
			range.emplace_back("after", Blob(e[5 + 2 * i]));
			ranges.push_back(Value::STRUCT(std::move(range)));
		}
		child_list_t<LogicalType> range_type;
		range_type.emplace_back("offset", LogicalType::INTEGER);
		range_type.emplace_back("before", LogicalType::BLOB);
		range_type.emplace_back("after", LogicalType::BLOB);
		f.emplace_back("ranges", Value::LIST(LogicalType::STRUCT(std::move(range_type)), std::move(ranges)));
	} else if (r.op == log_op::BEGIN_XACT && !e.empty()) {
		f.emplace_back("name", Value(Utf16LeToUtf8(e[0].data, e[0].length)));
	} else {
		vector<Value> elements;
		for (const auto &x : e) {
			elements.push_back(Blob(x));
		}
		f.emplace_back("elements", Value::LIST(LogicalType::BLOB, std::move(elements)));
	}
	if (!reason.empty()) {
		f.emplace_back("undecoded", Value(reason));
	}
	return Value::STRUCT(std::move(f)).DefaultCastAs(LogicalType::VARIANT());
}

//! Column `id` of record `r`'s row (`t` its transaction's summary when asked for, `o` its unit's owner).
Value RecordValue(LogState &state, column_t id, const LogRecord &r, const FuzzySummary::Transaction *t,
				  const UnitOwner *o) {
	switch (id) {
	case 0:
		return LsnValue(r.lsn);
	case 1:
		return OptionalLsn(r.previous);
	case 2:
		return Value(OperationName(r.op));
	case 3:
		return Value(ContextName(r.context));
	case 4:
		return r.transaction ? Value(TransactionIdText(r.transaction)) : Value(LogicalType::VARCHAR);
	case RECORD_TRANSACTION_STATUS:
		return t ? Value(TransactionStateName(t->state)) : Value(LogicalType::VARCHAR);
	case 6:
		return r.has_page ? Value(std::to_string(r.file) + ":" + std::to_string(r.page)) : Value(LogicalType::VARCHAR);
	case 7:
		return r.has_slot ? Value::INTEGER(r.slot) : Value(LogicalType::INTEGER);
	case RECORD_ALLOCATION_UNIT:
		return r.has_allocation_unit ? Value::BIGINT(static_cast<int64_t>(r.allocation_unit))
									 : Value(LogicalType::BIGINT);
	case RECORD_SCHEMA_NAME:
		return o ? Value(o->table->schema_name) : Value(LogicalType::VARCHAR);
	case RECORD_TABLE_NAME:
		return o ? Value(o->table->name) : Value(LogicalType::VARCHAR);
	case 11:
		return o ? Value::INTEGER(o->index_id) : Value(LogicalType::INTEGER);
	case RECORD_CONTENTS:
		try {
			return Contents(state, o, r, RowLogElements(r, "the log record " + r.lsn.ToDecimal()));
		} catch (FormatError &e) {
			// Contents of another layout than row-log elements: the bytes after the fixed part, and why.
			child_list_t<Value> f;
			const size_t fixed = std::min<size_t>(r.fixed_length, r.length);
			f.emplace_back("bytes", Value::BLOB(const_data_ptr_cast(r.bytes + fixed), r.length - fixed));
			f.emplace_back("undecoded", Value(e.what()));
			return Value::STRUCT(std::move(f)).DefaultCastAs(LogicalType::VARIANT());
		}
	case RECORD_RAW:
		return Value::BLOB(const_data_ptr_cast(r.bytes), r.length);
	default:
		return Value();
	}
}

void RecordsExecute(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<LogState>();
	BindFiles bound(state.Binding());
	const FuzzySummary *tail = state.tail;	// null when transaction_status is not asked for
	idx_t count = 0;
	LogRecord r;
	if (state.none) {
		output.SetChildCardinality(0);
		return;
	}
	const auto next = [&state](LogRecord &record) {
		return state.units_cursor ? state.units_cursor->Next(record) : state.cursor->Next(record);
	};
	try {
		while (count < STANDARD_VECTOR_SIZE && next(r)) {
			if (!state.last.IsZero() && state.last <= r.lsn) {
				continue;  // LastLSN is the next record after the backup's (HEADERONLY): not the backup's
			}
			const FuzzySummary::Transaction *t = nullptr;
			if (tail && r.transaction) {
				auto found = tail->transactions.find(r.transaction);
				t = found == tail->transactions.end() ? nullptr : &found->second;
			}
			auto owner = r.has_allocation_unit ? state.owners.find(r.allocation_unit) : state.owners.end();
			const UnitOwner *o = owner == state.owners.end() ? nullptr : &owner->second;
			// Each column the query asked for, and no other (projection pushdown: the decode, the summary and the
			// record's bytes cost what the header's fields do not).
			for (idx_t c = 0; c < state.column_ids.size(); c++) {
				output.data[c].SetValue(count, RecordValue(state, state.column_ids[c], r, t, o));
			}
			count++;
		}
	} catch (FormatError &e) {
		throw InvalidInputException("%s: %s", RECORDS, e.what());
	}
	output.SetChildCardinality(count);
}

}  // namespace

void RegisterBackupTransactionsFunctions(ExtensionLoader &loader) {
	const vector<LogicalType> arguments{LogicalType(LogicalType::VARCHAR), LogicalType::LIST(LogicalType::VARCHAR)};
	{
		TableFunctionSet set(TRANSACTIONS);
		for (const auto &argument : arguments) {
			TableFunction f(TRANSACTIONS, {argument}, TransactionsExecute, Bind<false>, Init);
			f.projection_pushdown = true;  // `tables` reads the whole tail again (ShowingOf)
			AddDiffParameter(f);
			AddVersionParameters(f);
			set.AddFunction(f);
		}
		mssql::RegisterDocumentedFunction(
			loader, std::move(set),
			{{},
			 "Lists the transactions in the log a SQL Server backup carries, with no SQL Server: a data backup's "
			 "tail (FirstLSN to LastLSN) or a log backup's whole log. Each with its state at the backup's end "
			 "(open, committed, rolled back, or no begin in the log: the system's work), its records, and the "
			 "tables it changed with what its changes did to the backup's rows: dirty (an open transaction's "
			 "change the page copies hold) or stale (a finished transaction's change they lack) -- why "
			 "mssql_backup_tables reports a table as it does.",
			 {"SELECT transaction_id, name, status, after_checkpoint FROM "
			  "mssql_backup_transactions('/backups/busy.bak')",
			  "SELECT t.status, u.table_name, u.effect FROM mssql_backup_transactions('bk') t, unnest(t.tables) "
			  "AS x(u) WHERE u.effect IS NOT NULL"},
			 {"backup"}});
	}
	{
		TableFunctionSet set(RECORDS);
		for (const auto &argument : arguments) {
			TableFunction f(RECORDS, {argument}, RecordsExecute, Bind<true>, Init);
			f.projection_pushdown = true;  // transaction_status, contents and record cost what the others do not
			f.pushdown_complex_filter = RecordsComplexFilter;  // spec 090 D11 step 1.5a: a unit's / table's records
			AddDiffParameter(f);
			AddVersionParameters(f);
			set.AddFunction(f);
		}
		mssql::RegisterDocumentedFunction(
			loader, std::move(set),
			{{},
			 "Lists the records of the log a SQL Server backup carries, as fn_dump_dblog does, with no SQL Server: "
			 "each record's LSN, operation, context, transaction (and its state at the backup's end), page, slot "
			 "and allocation unit, the table it belongs to, its contents as a VARIANT -- an inserted or "
			 "deleted row's columns decoded as mssql_backup_scan reads them, a modified row's byte ranges, a "
			 "transaction's name, else the record's elements as bytes --, and the record itself as bytes. Only "
			 "the columns selected are computed; a filter on allocation_unit, schema_name or table_name reads "
			 "those units' records alone, through the log's map.",
			 {"SELECT lsn, operation, table_name, contents FROM mssql_backup_transaction_records('/backups/sales.trn')",
			  "SELECT contents.rows FROM mssql_backup_transaction_records('bk') WHERE operation = 'LOP_INSERT_ROWS'",
			  "SELECT lsn, page, record FROM mssql_backup_transaction_records('bk') WHERE table_name = 'orders'"},
			 {"backup"}});
	}
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
