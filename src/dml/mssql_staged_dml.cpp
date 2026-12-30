#include "dml/mssql_staged_dml.hpp"

#include <algorithm>

#include "catalog/mssql_catalog.hpp"
#include "catalog/mssql_table_entry.hpp"
#include "dml/mssql_rowid_extractor.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/uuid.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "mssql_counters.hpp"
#include "mssql_reserved_bytes.hpp"
#include "query/mssql_identifier.hpp"
#include "query/mssql_query_hints.hpp"
#include "query/mssql_result_stream.hpp"
#include "query/mssql_simple_query.hpp"

namespace duckdb {

//! mssql_query_timeout in ms for MSSQLSimpleQuery (0 = none), clamped to int.
static int QueryTimeoutMs(const MSSQLStagedDmlTarget &target) {
	const int64_t ms = static_cast<int64_t>(target.query_timeout_seconds) * 1000;
	return ms > NumericLimits<int32_t>::Maximum() ? NumericLimits<int32_t>::Maximum() : static_cast<int>(ms);
}

static string KeyName(idx_t i) {
	return "k" + std::to_string(i);
}

static string NewValueName(idx_t i) {
	return "n" + std::to_string(i);
}

//! rowversion / timestamp: a stage column of that type would refuse the value
//! INSERT BULK sends, so the stage holds it as the binary(8) it is.
static bool IsRowVersion(const MSSQLColumnInfo &col) {
	const auto t = StringUtil::Lower(col.sql_type_name);
	return t == "timestamp" || t == "rowversion";
}

//! A column as the stage's SELECT INTO copies it.
static string StageColumnSource(const MSSQLColumnInfo &col) {
	const auto ref = "t." + mssql::QuoteIdentifier(col.name);
	return IsRowVersion(col) ? "CAST(" + ref + " AS binary(8))" : ref;
}

string MSSQLStagedDml::CreateStageSql(const MSSQLStagedDmlTarget &target, const string &stage_name) {
	// SELECT INTO copies each column's type, length and collation exactly, so
	// the stage compares like the target. The UNION ALL drops the IDENTITY
	// property SELECT INTO would otherwise carry over (INSERT BULK would then
	// refuse explicit values); computed columns become plain ones.
	string list;
	for (idx_t i = 0; i < target.key_columns.size(); i++) {
		list += (list.empty() ? "" : ", ") + StageColumnSource(target.key_columns[i]) + " AS " +
				mssql::QuoteIdentifier(KeyName(i));
	}
	for (idx_t i = 0; i < target.set_columns.size(); i++) {
		list += ", " + StageColumnSource(target.set_columns[i]) + " AS " + mssql::QuoteIdentifier(NewValueName(i));
	}
	const auto from = " FROM " + mssql::QuoteIdentifier(target.schema_name) + "." +
					  mssql::QuoteIdentifier(target.table_name) + " AS t WHERE 1 = 0";
	return "SELECT " + list + " INTO " + mssql::QuoteIdentifier(stage_name) + from + " UNION ALL SELECT " + list + from;
}

static bool IsCharacterString(const MSSQLColumnInfo &col) {
	const auto t = StringUtil::Lower(col.sql_type_name);
	return t == "char" || t == "varchar" || t == "nchar" || t == "nvarchar" || t == "sysname";
}

//! Issue #639: a binary / varbinary, which the server compares with the shorter value padded by zero
//! bytes (`0x01 = 0x0100`), so a match by it also pins the lengths. rowversion is 8 bytes always.
static bool IsPaddedBinary(const MSSQLColumnInfo &col) {
	const auto t = StringUtil::Lower(col.sql_type_name);
	return t == "binary" || t == "varbinary";
}

static string OutName(idx_t i) {
	return "c" + std::to_string(i);
}

//! A table column as RETURNING reads it, from `qualifier` (t. / inserted. /
//! deleted.), named cN: the scan's own read expression (BuildReadExpression:
//! spatial as WKB, legacy LOBs and CLR / alias types cast), so #out holds
//! only what the read path decodes -- no UDT or schema-bound type has to exist
//! in tempdb (review of 2b) -- and rowversion as binary(8), since OUTPUT
//! cannot write a rowversion column.
static string ReturningExpression(const MSSQLStagedDmlTarget &target, idx_t i, const string &qualifier) {
	const auto &col = target.table_columns[i];
	return MSSQLColumnInfo::BuildReturningExpression(col.name, col.sql_type_name, col.max_length, col.collation_name,
													 target.convert_varchar_max, target.client_transcode, qualifier,
													 OutName(i));
}

string MSSQLStagedDml::CreateOutSql(const MSSQLStagedDmlTarget &target, const string &out_name) {
	// Typed by SELECT INTO from the read expressions; the UNION ALL drops the
	// IDENTITY property a bare column would carry over.
	string list;
	for (idx_t i = 0; i < target.table_columns.size(); i++) {
		list += (i ? ", " : "") + ReturningExpression(target, i, "t.");
	}
	const auto from = " FROM " + mssql::QuoteIdentifier(target.schema_name) + "." +
					  mssql::QuoteIdentifier(target.table_name) + " AS t WHERE 1 = 0";
	return "SELECT " + list + " INTO " + mssql::QuoteIdentifier(out_name) + from + " UNION ALL SELECT " + list + from;
}

//! The stage-to-target match, every key column (see JoinStatementSql):
//! `tq` / `sq` qualify the target's and the stage's columns.
static string MatchCondition(const MSSQLStagedDmlTarget &target, const string &tq, const string &sq) {
	string on;
	string intersect_target;
	string intersect_stage;
	auto add = [&](const string &term) { on += (on.empty() ? "" : " AND ") + term; };
	for (idx_t i = 0; i < target.key_columns.size(); i++) {
		const auto &col = target.key_columns[i];
		const auto t = tq + mssql::QuoteIdentifier(col.name);
		const auto s = sq + mssql::QuoteIdentifier(KeyName(i));
		string t_value = t;
		string s_value = s;
		if (IsRowVersion(col)) {
			t_value = "CAST(" + t + " AS binary(8))";
		} else if (IsCharacterString(col)) {
			t_value = "CAST(" + t + " AS varbinary(max))";
			s_value = "CAST(" + s + " AS varbinary(max))";
		}
		// #639: a table with no unique key (D3 rung 3) can hold 0x01 beside 0x0100, which `=` ties, and a
		// string beside itself with trailing NULs, which the byte match (varbinary, padded too: measured
		// for varchar and nvarchar) ties. The stage has the target's types, so a true match has equal lengths.
		const bool pinned = IsPaddedBinary(col) || IsCharacterString(col);
		const auto t_length = "DATALENGTH(" + t + ")";
		const auto s_length = "DATALENGTH(" + s + ")";
		if (!col.is_nullable) {
			if (IsCharacterString(col)) {
				add(t + " = " + s);
			}
			add(t_value + " = " + s_value);
			if (pinned) {
				add(t_length + " = " + s_length);
			}
		} else if (target.null_safe_operator) {
			add(t_value + " IS NOT DISTINCT FROM " + s_value);
			if (pinned) {
				add(t_length + " IS NOT DISTINCT FROM " + s_length);
			}
		} else {
			intersect_target += (intersect_target.empty() ? "" : ", ") + t_value;
			intersect_stage += (intersect_stage.empty() ? "" : ", ") + s_value;
			if (pinned) {
				intersect_target += ", " + t_length;
				intersect_stage += ", " + s_length;
			}
		}
	}
	if (!intersect_target.empty()) {
		add("EXISTS (SELECT " + intersect_target + " INTERSECT SELECT " + intersect_stage + ")");
	}
	return on;
}

//! Spec 080 D0: a platform without UPDATE / DELETE ... FROM ... JOIN (Fabric
//! Warehouse). DELETE through WHERE EXISTS; UPDATE through a correlated
//! subquery per SET column, each TOP (1) under the SAME total order over the
//! new values, so every column of a target row comes from one stage row --
//! DuckDB can stage one rowid twice with different values (UPDATE ... FROM with
//! two matching source rows), and the JOIN form picks one of them for the whole
//! row too (review of the Fabric DML work). The order is a byte order, and
//! varbinary compares with trailing 0x00 ignored: two stage rows for one
//! target row differing only in trailing NULs of a new value could still be
//! picked apart per column -- equal as DuckDB strings they are not, so the
//! residue is that one. A legacy text / ntext / image SET
//! column cannot be a subquery's value (error 279): Fabric has none, and the
//! planner keeps one off this form under the emulation (StageCanCarry, #444).
//! Not MERGE: MERGE refuses a target row matched twice (8672), so it needs a
//! deduplicated stage, and a DISTINCT under the column's collation folds rows
//! the byte-exact match keeps apart -- 'a' and 'a ' even under Fabric's default
//! Latin1_General_100_BIN2_UTF8 (BIN2 ignores trailing spaces), 'Ab' and 'ab'
//! on a case-insensitive warehouse -- into one stage row that matches only one
//! of them, leaving the other unwritten.
static string SubqueryStatementSql(const MSSQLStagedDmlTarget &target, const string &stage_name) {
	const auto table = mssql::QuoteIdentifier(target.schema_name) + "." + mssql::QuoteIdentifier(target.table_name);
	// The target is named, not aliased: neither statement takes a FROM here.
	// The stage's alias must differ from that name, or the stage's columns
	// would shadow the target's -- with a key column k0 the match would read
	// `[stg__].[k0] = [stg__].[k0]` and take every row.
	const auto tq = mssql::QuoteIdentifier(target.table_name) + ".";
	string alias = "stg__";
	while (StringUtil::CIEquals(alias, target.table_name)) {
		alias += "_";
	}
	const auto sq = mssql::QuoteIdentifier(alias) + ".";
	const auto stage = mssql::QuoteIdentifier(stage_name) + " AS " + mssql::QuoteIdentifier(alias);
	const auto on = MatchCondition(target, tq, sq);
	const auto exists = " WHERE EXISTS (SELECT 1 FROM " + stage + " WHERE " + on + ")";
	if (target.kind == MSSQLStagedDmlKind::DELETE_ROWS) {
		return "DELETE FROM " + table + exists;
	}
	string order;
	for (idx_t i = 0; i < target.set_columns.size(); i++) {
		order +=
			(i ? ", " : "") + string("CAST(") + sq + mssql::QuoteIdentifier(NewValueName(i)) + " AS varbinary(max))";
	}
	string set;
	for (idx_t i = 0; i < target.set_columns.size(); i++) {
		set += (set.empty() ? "" : ", ") + mssql::QuoteIdentifier(target.set_columns[i].name) + " = (SELECT TOP (1) " +
			   sq + mssql::QuoteIdentifier(NewValueName(i)) + " FROM " + stage + " WHERE " + on + " ORDER BY " + order +
			   ")";
	}
	return "UPDATE " + table + " SET " + set + exists;
}

string MSSQLStagedDml::JoinStatementSql(const MSSQLStagedDmlTarget &target, const string &stage_name,
										const string &out_name) {
	// A stage row must match exactly the rows equal to it in every byte. A
	// string compares under its collation -- case, accents, trailing spaces --
	// so 'Ab' and 'ab' (on a _CI_ collation), or 'a' and 'a ', would each match
	// the other's stage row: an UPDATE could write one row's new value into the
	// other, and a DELETE whose pushed LIKE told them apart would remove both.
	// A string column is therefore compared as its bytes (stage and target share
	// type and collation, so the encodings agree), with the collation `=` kept
	// beside it on a NOT NULL column so an index on it can still seek.
	//
	// NOT NULL columns compare with `=`; the nullable ones with IS NOT DISTINCT
	// FROM where the server has it, else together through one
	// EXISTS (… INTERSECT …), which treats NULL as equal to NULL everywhere.
	const auto table = mssql::QuoteIdentifier(target.schema_name) + "." + mssql::QuoteIdentifier(target.table_name);
	if (target.join_by_subquery) {
		return SubqueryStatementSql(target, stage_name);
	}
	const auto on = MatchCondition(target, "t.", "s.");
	const auto join = " FROM " + table + " AS t INNER JOIN " + mssql::QuoteIdentifier(stage_name) + " AS s ON " + on;
	string output;
	if (!out_name.empty()) {
		const char *image = target.kind == MSSQLStagedDmlKind::DELETE_ROWS ? "deleted." : "inserted.";
		string values;
		string names;
		for (idx_t i = 0; i < target.table_columns.size(); i++) {
			values += (i ? ", " : "") + ReturningExpression(target, i, image);
			names += (i ? ", " : "") + mssql::QuoteIdentifier(OutName(i));
		}
		output = " OUTPUT " + values + " INTO " + mssql::QuoteIdentifier(out_name) + " (" + names + ")";
	}
	if (target.kind == MSSQLStagedDmlKind::DELETE_ROWS) {
		return "DELETE t" + output + join;
	}
	string set;
	for (idx_t i = 0; i < target.set_columns.size(); i++) {
		set += (set.empty() ? "" : ", ") + string("t.") + mssql::QuoteIdentifier(target.set_columns[i].name) + " = s." +
			   mssql::QuoteIdentifier(NewValueName(i));
	}
	return "UPDATE t SET " + set + output + join;
}

static const char *VerbOf(const MSSQLStagedDmlTarget &target) {
	return target.kind == MSSQLStagedDmlKind::UPDATE_ROWS ? "UPDATE" : "DELETE";
}

MSSQLStagedDml::MSSQLStagedDml(ClientContext &context, MSSQLStagedDmlTarget target)
	: target_(std::move(target)),
	  stage_(Catalog::GetCatalog(context, Identifier(target_.catalog_name)).Cast<MSSQLCatalog>(),
			 StringUtil::Format("MSSQL %s on '%s.%s'", VerbOf(target_), target_.schema_name, target_.table_name)) {
	auto uuid = UUID::ToString(UUID::GenerateRandomUUID());
	uuid.erase(std::remove(uuid.begin(), uuid.end(), '-'), uuid.end());
	stage_name_ = "#stage_" + uuid;
	out_name_ = "#out_" + uuid;
}

MSSQLStagedDml::~MSSQLStagedDml() = default;

void MSSQLStagedDml::Start(ClientContext &context) {
	// The stage's columns, in the order BuildFillChunk lays them out: the key,
	// then the new values.
	vector<mssql::BCPColumnMetadata> columns;
	const string database_collation =
		Catalog::GetCatalog(context, Identifier(target_.catalog_name)).Cast<MSSQLCatalog>().GetDatabaseCollation();
	auto add_column = [&](const MSSQLColumnInfo &col, const string &name) {
		if (IsRowVersion(col)) {
			columns.push_back(mssql::BCPColumnMetadata::FromServerColumn(name, "binary", 8, 0, 0, true, string()));
		} else {
			columns.push_back(mssql::BCPColumnMetadata::FromServerColumn(name, col.sql_type_name, col.max_length,
																		 col.precision, col.scale, col.is_nullable,
																		 col.BulkCollationName(database_collation)));
		}
		// A refused value names the target's column, not the stage's (#460).
		columns.back().reported_name = col.name;
	};
	for (idx_t i = 0; i < target_.key_columns.size(); i++) {
		add_column(target_.key_columns[i], KeyName(i));
	}
	for (idx_t i = 0; i < target_.set_columns.size(); i++) {
		add_column(target_.set_columns[i], NewValueName(i));
		if (columns.back().IsSpatial()) {
			// Spec 093 T6: the stage's value carries the target's SRID (the bytes are copied by the JOIN as they are),
			// and a catalog read under geometry_as 'native' holds the stored bytes.
			if (i < target_.set_srids.size()) {
				columns.back().srid = target_.set_srids[i];
			}
			columns.back().validator = target_.spatial_validator;
			columns.back().spatial_native =
				target_.set_columns[i].duckdb_type.id() == LogicalTypeId::BLOB &&
				Catalog::GetCatalog(context, Identifier(target_.catalog_name)).Cast<MSSQLCatalog>().GeometryAs() ==
					tds::GeometryAs::Native;
		}
	}
	stage_.Open(context, VerbOf(target_), CreateStageSql(target_, stage_name_), stage_name_, std::move(columns),
				target_.flush_rows, QueryTimeoutMs(target_));
}

void MSSQLStagedDml::BuildFillChunk(DataChunk &chunk) {
	const idx_t key_count = target_.key_columns.size();
	vector<reference<Vector>> columns;
	// The plan's key positions must fit the chunk and the key (issue #439):
	// a drift between the two lists would stage the wrong columns silently.
	if (!target_.key_chunk_index.empty()) {
		const idx_t expected = target_.key_source == MSSQLStagedKeySource::TRAILING_COLUMNS ? key_count : 1;
		if (target_.key_chunk_index.size() != expected) {
			throw InternalException("MSSQL staged DML: %llu key position(s) for a key of %llu",
									(unsigned long long)target_.key_chunk_index.size(), (unsigned long long)expected);
		}
		for (auto index : target_.key_chunk_index) {
			if (index >= chunk.ColumnCount()) {
				throw InternalException("MSSQL staged DML: key position %llu past the chunk's %llu columns",
										(unsigned long long)index, (unsigned long long)chunk.ColumnCount());
			}
		}
	}
	if (target_.key_source == MSSQLStagedKeySource::TRAILING_COLUMNS && !target_.key_chunk_index.empty()) {
		for (auto index : target_.key_chunk_index) {
			columns.push_back(chunk.data[index]);
		}
	} else if (target_.key_source == MSSQLStagedKeySource::TRAILING_COLUMNS) {
		if (chunk.ColumnCount() < key_count) {
			throw InternalException("MSSQL staged DML: chunk has %llu columns, the key %llu",
									(unsigned long long)chunk.ColumnCount(), (unsigned long long)key_count);
		}
		for (idx_t i = chunk.ColumnCount() - key_count; i < chunk.ColumnCount(); i++) {
			columns.push_back(chunk.data[i]);
		}
	} else if (!target_.key_chunk_index.empty()) {
		// Where the plan put the key (a DELETE's rowid is not always last:
		// `WHERE rowid = …` binds it first, review of 2b).
		auto &rowid = chunk.data[target_.key_chunk_index[0]];
		if (key_count == 1) {
			columns.push_back(rowid);
		} else {
			rowid.Flatten();
			auto &entries = StructVector::GetEntries(rowid);
			if (entries.size() != key_count) {
				throw InternalException("MSSQL staged DML: rowid has %llu fields, the key %llu",
										(unsigned long long)entries.size(), (unsigned long long)key_count);
			}
			for (auto &entry : entries) {
				columns.push_back(entry);
			}
		}
	} else {
		auto &rowid = chunk.data.back();
		if (key_count == 1) {
			columns.push_back(rowid);
		} else {
			// A composite key's rowid is a STRUCT of the key columns, in key order.
			rowid.Flatten();
			auto &entries = StructVector::GetEntries(rowid);
			if (entries.size() != key_count) {
				throw InternalException("MSSQL staged DML: rowid has %llu fields, the key %llu",
										(unsigned long long)entries.size(), (unsigned long long)key_count);
			}
			for (auto &entry : entries) {
				columns.push_back(entry);
			}
		}
	}
	for (auto index : target_.set_chunk_index) {
		columns.push_back(chunk.data[index]);
	}
	vector<LogicalType> types;
	for (auto &column : columns) {
		types.push_back(column.get().GetType());
	}
	fill_.Destroy();
	fill_.InitializeEmpty(types);
	for (idx_t i = 0; i < columns.size(); i++) {
		fill_.data[i].Reference(columns[i].get());
	}
	fill_.SetCardinalityUnsafe(chunk.size());
}

void MSSQLStagedDml::Execute(ClientContext &context, DataChunk &chunk) {
	if (finalized_) {
		throw InternalException("MSSQLStagedDml::Execute called after Finalize");
	}
	if (chunk.size() == 0) {
		return;
	}
	// Deliberately before the stage is opened: the first chunk's NULL key component is refused
	// before INSERT BULK starts, with nothing sent. BuildFillChunk builds fill_ on its own, and
	// Start does not touch it, so the order is free to be this one.
	BuildFillChunk(chunk);
	if (target_.key_source == MSSQLStagedKeySource::ROWID) {
		// Issue #559: a rowid key column is NOT NULL, so a NULL is a value the read could not hold;
		// refused by name. Once the stage is open (INSERT BULK in flight on the statement's
		// connection), through its own failure path, which abandons that connection first.
		for (idx_t k = 0; k < target_.key_columns.size(); k++) {
			UnifiedVectorFormat format;
			fill_.data[k].ToUnifiedFormat(chunk.size(), format);
			if (format.validity.CannotHaveNull()) {
				continue;
			}
			for (idx_t r = 0; r < chunk.size(); r++) {
				if (format.validity.RowIsValid(format.sel->get_index(r))) {
					continue;
				}
				if (stage_.IsOpen()) {
					stage_.FailAndThrow(context, NullKeyValueMessage(target_.key_columns[k].name));
				}
				RefuseNullKeyValue(target_.key_columns[k].name);
			}
		}
	}
	if (!stage_.IsOpen()) {
		Start(context);
	}
	stage_.Write(context, fill_);
}

void MSSQLStagedDml::CheckMatchedEverything(ClientContext &context, idx_t matched) {
	// Review of #425: "never a statement that changes nothing" is otherwise
	// only enforced statically, by the key-type table and the plan shape. A
	// staged row the JOIN does not find means its value did not come back as
	// read for a reason that table does not name, or another session changed
	// or removed the row since the scan -- either way the count would be
	// silently short. Checked before the commit, so nothing is written.
	const char *verb = VerbOf(target_);
	idx_t expected = 0;
	if (target_.key_source == MSSQLStagedKeySource::ROWID) {
		// A unique key: every distinct staged key is one row. DuckDB may hand
		// a rowid over twice (UPDATE ... FROM with two matching source rows),
		// so the distinct count is asked only when the plain one falls short.
		if (matched >= stage_.RowsStaged()) {
			return;
		}
		string keys;
		for (idx_t i = 0; i < target_.key_columns.size(); i++) {
			keys += (i ? ", " : "") + mssql::QuoteIdentifier(KeyName(i));
			if (IsPaddedBinary(target_.key_columns[i])) {
				// #639: 0x01 and 0x0100 are two keys, which DISTINCT alone would fold.
				keys += ", DATALENGTH(" + mssql::QuoteIdentifier(KeyName(i)) + ") AS " +
						mssql::QuoteIdentifier(KeyName(i) + "_length");
			}
		}
		auto distinct = MSSQLSimpleQuery::ExecuteScalar(stage_.GetConnection(),
														"SELECT COUNT_BIG(*) FROM (SELECT DISTINCT " + keys + " FROM " +
															mssql::QuoteIdentifier(stage_name_) + ") AS d",
														QueryTimeoutMs(target_));
		expected = static_cast<idx_t>(std::stoull(distinct.empty() ? string("0") : distinct));
		if (matched >= expected) {
			return;
		}
	} else {
		// Every column: rows identical in all of them are one match, so the
		// count can be below the staged rows legitimately; none at all cannot.
		if (stage_.RowsStaged() == 0 || matched > 0) {
			return;
		}
		expected = 1;
	}
	stage_.FailAndThrow(
		context, StringUtil::Format("MSSQL %s on '%s.%s': %llu row(s) were selected, but the server found only %llu of "
									"them. Another session changed or removed them since they were read, or a key "
									"value did not come back exactly as it was read (please report the column types)",
									verb, target_.schema_name, target_.table_name, (unsigned long long)expected,
									(unsigned long long)matched));
}

//! `dst` shows `src`'s data in `dst`'s own type: a rowid component is typed
//! from the plain duckdb_type, the column it repeats from the entry's (an
//! MSSQL_NVARCHAR(n) under native types), and a typed Reference asserts on
//! that in a debug build (issue #369). Same bytes, no cast: the
//! extension-type rule, as CopyKeyColumn in table_scan.cpp.
static void ReferenceAs(Vector &dst, Vector &src) {
	if (dst.GetType() == src.GetType()) {
		dst.Reference(src);
		return;
	}
	D_ASSERT(dst.GetType().InternalType() == src.GetType().InternalType());
	Vector view(dst.GetType(), nullptr);
	view.Reinterpret(src);
	dst.Reference(view);
}

void MSSQLStagedDml::ReadReturned(ClientContext &context) {
	const char *verb = VerbOf(target_);
	// Read #out as the scan reads the table (the same expressions, so the
	// same types): BuildReadExpression is what the INSERT ... RETURNING
	// OUTPUT list uses too.
	// #out already holds the read expressions' results (ReturningExpression).
	string list;
	for (idx_t i = 0; i < target_.table_columns.size(); i++) {
		list += (i ? ", " : "") + mssql::QuoteIdentifier(OutName(i));
	}
	const auto sql = "SELECT " + list + " FROM " + mssql::QuoteIdentifier(out_name_);
	mssql::SpillingRows returned(context, target_.returning_types);
	try {
		// The statement's own connection, held by it: "pinned" to the stream so
		// the stream never releases it.
		MSSQLResultStream stream(stage_.GetConnectionPtr(), sql, target_.catalog_name, target_.client_transcode,
								 target_.geometry_as, weak_ptr<tds::ConnectionPool>(), true,
								 target_.query_timeout_seconds);
		stream.AccountMemory(BufferManager::GetBufferManager(context), mssql::OperatorBudget(context),
							 context.db->NumberOfThreads());
		if (!stream.Initialize()) {
			throw IOException("reading the RETURNING rows failed");
		}
		DataChunk read;
		read.Initialize(context, target_.table_types);
		DataChunk out;
		out.InitializeEmpty(target_.returning_types);
		while (true) {
			read.Reset();
			const auto count = stream.FillChunk(read);
			if (count == 0) {
				break;
			}
			if (stream.HasPendingWarnings()) {
				stream.SurfaceWarnings(context);  // the messages: what is held of them is bounded
			}
			const idx_t ncols = target_.table_types.size();
			for (idx_t i = 0; i < ncols; i++) {
				out.data[i].Reference(read.data[i]);
			}
			for (idx_t v = 0; v < target_.virtual_sources.size(); v++) {
				auto &dst = out.data[ncols + v];
				const auto source = target_.virtual_sources[v];
				if (source >= 0) {
					ReferenceAs(dst, read.data[static_cast<idx_t>(source)]);
				} else if (target_.key_table_index.size() == 1) {
					ReferenceAs(dst, read.data[target_.key_table_index[0]]);
				} else {
					// A composite key's rowid: a STRUCT of the key columns.
					Vector rowid(target_.rowid_type, count);
					auto &entries = StructVector::GetEntries(rowid);
					for (idx_t k = 0; k < entries.size(); k++) {
						ReferenceAs(entries[k], read.data[target_.key_table_index[k]]);
					}
					dst.Reference(rowid);
				}
			}
			out.SetChildCardinality(count);
			returned.Append(out);
		}
		// The server's notices, and a datetime2(7) value read as NULL (spec 093 D8).
		stream.SurfaceWarnings(context);
		returned_ = returned.Finish();
	} catch (std::exception &ex) {
		ErrorData error(ex);
		stage_.FailAndThrow(context,
							StringUtil::Format("MSSQL %s ... RETURNING on '%s.%s': reading the rows failed: %s", verb,
											   target_.schema_name, target_.table_name, error.RawMessage()));
	}
}

idx_t MSSQLStagedDml::Finalize(ClientContext &context) {
	if (finalized_) {
		return 0;
	}
	finalized_ = true;
	if (!stage_.IsOpen()) {
		// Nothing selected: no connection was taken, nothing to send.
		return 0;
	}
	const char *verb = VerbOf(target_);
	auto &connection = stage_.GetConnection();
	idx_t rows = 0;
	{
		auto pinned_lock = stage_.LockPinned(context);
		stage_.CloseFill(context);
		if (target_.returning) {
			auto created = MSSQLSimpleQuery::ExecuteForCount(connection, CreateOutSql(target_, out_name_),
															 QueryTimeoutMs(target_));
			if (!created.success) {
				stage_.FailAndThrow(
					context, StringUtil::Format("MSSQL %s on '%s.%s': creating the RETURNING table failed: %s", verb,
												target_.schema_name, target_.table_name, created.error_message));
			}
		}
		const auto sql = mssql::WithMaxdop(
			JoinStatementSql(target_, stage_name_, target_.returning ? out_name_ : string()),
			Catalog::GetCatalog(context, Identifier(target_.catalog_name)).Cast<MSSQLCatalog>().Maxdop(context));
		auto result = MSSQLSimpleQuery::ExecuteForCount(connection, sql, QueryTimeoutMs(target_));
		if (!result.success) {
			stage_.FailAndThrow(context, StringUtil::Format("MSSQL %s on '%s.%s' failed: %s", verb, target_.schema_name,
															target_.table_name, result.error_message));
		}
		rows = static_cast<idx_t>(result.rows_affected);
		CheckMatchedEverything(context, rows);
		string drop = "DROP TABLE " + mssql::QuoteIdentifier(stage_name_);
		if (target_.returning) {
			ReadReturned(context);
			drop += "; DROP TABLE " + mssql::QuoteIdentifier(out_name_);
		}
		auto dropped = MSSQLSimpleQuery::ExecuteForCount(connection, drop, QueryTimeoutMs(target_));
		if (!dropped.success) {
			stage_.FailAndThrow(context,
								StringUtil::Format("MSSQL %s on '%s.%s': dropping the stage failed: %s", verb,
												   target_.schema_name, target_.table_name, dropped.error_message));
		}
	}
	const bool pinned = stage_.InOpenTransaction();
	stage_.Commit(context);
	mssql::CountDml(mssql::DmlPath::STAGED);
	if (target_.kind == MSSQLStagedDmlKind::DELETE_ROWS && !pinned && target_.table_entry) {
		target_.table_entry->NoteRowsDeleted(rows);
	}
	return rows;
}

void MSSQLStageSwitch::Sink(ClientContext &context, DataChunk &chunk) {
	if (staged_) {
		staged_->Execute(context, chunk);
		return;
	}
	if (!held_) {
		// The context's allocator, so a large hold spills like any collection.
		held_ = make_uniq<mssql::SpillingRows>(context, chunk.GetTypes());
	}
	held_->Append(chunk);
	if (held_->Count() <= threshold_) {
		return;
	}
	staged_ = make_uniq<MSSQLStagedDml>(context, target_);
	const auto rows = held_->Finish();
	held_.reset();
	for (auto &held_chunk : rows->Chunks()) {
		staged_->Execute(context, held_chunk);
	}
}

idx_t MSSQLStageSwitch::FinalizeStaged(ClientContext &context) {
	return staged_->Finalize(context);
}

void MSSQLStageSwitch::Replay(const std::function<void(DataChunk &)> &send) {
	if (!held_) {
		return;
	}
	const auto rows = held_->Finish();
	held_.reset();
	for (auto &held_chunk : rows->Chunks()) {
		send(held_chunk);
	}
}

}  // namespace duckdb
