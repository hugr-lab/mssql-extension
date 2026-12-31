#include "mssql_functions.hpp"
#include <chrono>
#include <climits>
#include <cstdlib>
#include "catalog/mssql_catalog.hpp"
#include "catalog/mssql_column_info.hpp"
#include "catalog/mssql_column_names.hpp"
#include "catalog/mssql_table_entry.hpp"
#include "catalog/mssql_transaction.hpp"
#include "catalog/mssql_transaction_metadata.hpp"
#include "codec/code_page/code_page.hpp"
#include "codec/code_page/code_page_codec.hpp"
#include "codec/sql_server_type_text.hpp"
#include "codec/target_string_type.hpp"
#include "connection/mssql_connection_provider.hpp"
#include "connection/mssql_settings.hpp"
#include "duckdb/catalog/default/default_types.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/function_set.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "mssql_function_docs.hpp"
#include "mssql_spilling_rows.hpp"
#include "mssql_storage.hpp"
#include "query/mssql_ddl_detect.hpp"
#include "query/mssql_describe_cache.hpp"
#include "query/mssql_query_executor.hpp"
#include "query/mssql_simple_query.hpp"
#include "query/mssql_sql_params.hpp"
#include "query/tds_info_log.hpp"
#include "tds/encoding/type_converter.hpp"
#include "tds/tds_connection.hpp"
#include "tds/tds_types.hpp"

// Debug logging controlled by MSSQL_DEBUG environment variable
static int GetFunctionDebugLevel() {
	static const int level = []() {
		const char *env = std::getenv("MSSQL_DEBUG");
		return env ? std::atoi(env) : 0;
	}();
	return level;
}

#define MSSQL_FN_DEBUG_LOG(level, fmt, ...)                         \
	do {                                                            \
		if (GetFunctionDebugLevel() >= level) {                     \
			fprintf(stderr, "[MSSQL FN] " fmt "\n", ##__VA_ARGS__); \
		}                                                           \
	} while (0)

namespace duckdb {

//===----------------------------------------------------------------------===//
// mssql_scan implementation
//===----------------------------------------------------------------------===//

unique_ptr<FunctionData> MSSQLScanBindData::Copy() const {
	auto result = make_uniq<MSSQLScanBindData>();
	result->context_name = context_name;
	result->query = query;
	result->return_types = return_types;
	result->column_names = column_names;
	result->described_types = described_types;
	result->result_stream_id = result_stream_id;
	// Shared, not copied: the rows are the same rows (issue #316).
	result->materialized = materialized;
	result->execute_sql = execute_sql;
	result->fallback_sql = fallback_sql;
	result->prepared = prepared;
	result->prepared_session = prepared_session;
	result->executed_at_bind = executed_at_bind;
	result->joins_statement = joins_statement;
	result->described_datetime2 = described_datetime2;
	result->wants_column_types = wants_column_types;
	result->describe_cache_key = describe_cache_key;
	result->shape_from_cache = shape_from_cache;
	result->trusted_function = trusted_function;
	return std::move(result);
}

bool MSSQLScanBindData::Equals(const FunctionData &other) const {
	auto &other_data = other.Cast<MSSQLScanBindData>();
	// execute_sql carries the parameter values of mssql_scan_params: two
	// calls with one text and different values must not be merged into one scan.
	return context_name == other_data.context_name && query == other_data.query &&
		   execute_sql == other_data.execute_sql && prepared == other_data.prepared &&
		   return_types == other_data.return_types;
}

MSSQLScanGlobalState::~MSSQLScanGlobalState() {
	// Connection is automatically returned to pool when shared_ptr in result_stream is released
	// This may trigger Cancel() if stream is still active
	result_stream.reset();

	// Only now: the stream above borrowed the session's connection, so the claim
	// must outlive it. Ordering matters -- releasing first would let another
	// global state take a connection that is still Executing.
	if (claimed_session) {
		claimed_session->in_use.store(false);
		claimed_session.reset();
	}

	// Log total scan time (from first call to destruction, including cancel/cleanup)
	if (timing_started) {
		auto end = std::chrono::steady_clock::now();
		auto total_ms = std::chrono::duration_cast<std::chrono::milliseconds>(end - scan_start).count();
		MSSQL_FN_DEBUG_LOG(1, "MSSQLScanGlobalState::~dtor - total scan time: %ldms (including cancel)",
						   (long)total_ms);
	}
}

idx_t MSSQLScanGlobalState::MaxThreads() const {
	// Single-threaded streaming
	return 1;
}

//===----------------------------------------------------------------------===//
// Spec 075: describe at Bind, execute at InitGlobal
//===----------------------------------------------------------------------===//

MSSQLPreparedSession::~MSSQLPreparedSession() {
	if (!connection) {
		return;
	}
	// A connection that is not Idle here was cut off mid-stream: close it rather
	// than pool it. Mirrors ~MSSQLResultStream, and like it touches no
	// ClientContext -- bind data can die on a worker thread.
	auto conn_state = connection->GetState();
	if (conn_state != tds::ConnectionState::Idle && conn_state != tds::ConnectionState::Disconnected) {
		connection->Close();
	}
	if (auto pool = pool_handle.lock()) {
		try {
			connection->SetNeedsReset(reset_on_release);
			pool->Release(std::move(connection));
		} catch (...) {
			connection.reset();
		}
	}
	connection.reset();
}

// What Bind learned about a statement's first result set.
struct MSSQLDescribedShape {
	vector<LogicalType> types;
	vector<string> names;
	//! Per column: a datetime2, the one temporal type whose decode follows the
	//! vector's TIMESTAMP unit (datetime / smalldatetime always decode to µs).
	vector<bool> datetime2;
	bool ok = false;
	//! The describe answered cleanly that the statement returns no result set (issue #525):
	//! refused before it would run at bind.
	bool no_result_set = false;
	string reason;	// why not, for the debug log and the prepared error
};

static int FindResultColumn(const std::vector<std::string> &names, const char *wanted) {
	for (size_t i = 0; i < names.size(); i++) {
		if (StringUtil::Lower(names[i]) == wanted) {
			return static_cast<int>(i);
		}
	}
	return -1;
}

static int QueryTimeoutMs(ClientContext &context) {
	int query_timeout_s = LoadQueryTimeout(context);
	if (query_timeout_s <= 0 || query_timeout_s > INT_MAX / 1000) {
		return 0;
	}
	return query_timeout_s * 1000;
}

static string TypeListToString(const vector<LogicalType> &types) {
	string out;
	for (const auto &t : types) {
		if (!out.empty()) {
			out += ", ";
		}
		out += t.ToString();
	}
	return out;
}

// "a INTEGER, b VARCHAR": the cache-mismatch message names the columns, since
// a rename or a swap changes no type.
static string NamedTypeListToString(const vector<string> &names, const vector<LogicalType> &types) {
	string result;
	for (idx_t i = 0; i < types.size(); i++) {
		if (i > 0) {
			result += ", ";
		}
		result += (i < names.size() ? names[i] + " " : string()) + types[i].ToString();
	}
	return result;
}

// The TDS type the server sends for a column sp_describe_first_result_set
// names -- `nvarchar(50)`, `decimal(10,2)`, `timestamp` -- with the length,
// precision and scale beside it. The described shape is then whatever
// TypeConverter::GetDuckDBType makes of that COLMETADATA, i.e. the STREAM's
// type by construction: the catalog's own mapping (spec 045) differs from it
// for datetime2 scales, for `rowversion`, and for the types the stream refuses
// (sql_variant, the UDTs), and mssql_scan has always reported the stream's.
// Unknown names return false and the statement is run at bind, as before.
static bool DescribedTypeToTdsMetadata(const string &base, int16_t max_length, uint8_t precision, uint8_t scale,
									   tds::ColumnMetadata &column) {
	column.precision = precision;
	column.scale = scale;
	// -1 is the describe's MAX; the converter does not read the length of a
	// variable type, only of the fixed-width N variants set below.
	column.max_length = max_length < 0 ? 0xFFFF : static_cast<uint16_t>(max_length);
	if (base == "tinyint") {
		column.type_id = tds::TDS_TYPE_INTN;
		column.max_length = 1;
	} else if (base == "smallint") {
		column.type_id = tds::TDS_TYPE_INTN;
		column.max_length = 2;
	} else if (base == "int") {
		column.type_id = tds::TDS_TYPE_INTN;
		column.max_length = 4;
	} else if (base == "bigint") {
		column.type_id = tds::TDS_TYPE_INTN;
		column.max_length = 8;
	} else if (base == "bit") {
		column.type_id = tds::TDS_TYPE_BITN;
	} else if (base == "real") {
		column.type_id = tds::TDS_TYPE_FLOATN;
		column.max_length = 4;
	} else if (base == "float") {
		column.type_id = tds::TDS_TYPE_FLOATN;
		column.max_length = 8;
	} else if (base == "decimal" || base == "numeric") {
		column.type_id = tds::TDS_TYPE_DECIMAL;
	} else if (base == "money") {
		column.type_id = tds::TDS_TYPE_MONEYN;
		column.max_length = 8;
	} else if (base == "smallmoney") {
		column.type_id = tds::TDS_TYPE_MONEYN;
		column.max_length = 4;
	} else if (base == "char") {
		column.type_id = tds::TDS_TYPE_BIGCHAR;
	} else if (base == "varchar") {
		column.type_id = tds::TDS_TYPE_BIGVARCHAR;
	} else if (base == "nchar") {
		column.type_id = tds::TDS_TYPE_NCHAR;
	} else if (base == "nvarchar" || base == "sysname") {
		column.type_id = tds::TDS_TYPE_NVARCHAR;
	} else if (base == "text") {
		column.type_id = tds::TDS_TYPE_TEXT;
	} else if (base == "ntext") {
		column.type_id = tds::TDS_TYPE_NTEXT;
	} else if (base == "binary" || base == "timestamp" || base == "rowversion") {
		column.type_id = tds::TDS_TYPE_BIGBINARY;
	} else if (base == "varbinary") {
		column.type_id = tds::TDS_TYPE_BIGVARBINARY;
	} else if (base == "image") {
		column.type_id = tds::TDS_TYPE_IMAGE;
	} else if (base == "uniqueidentifier") {
		column.type_id = tds::TDS_TYPE_UNIQUEIDENTIFIER;
	} else if (base == "date") {
		column.type_id = tds::TDS_TYPE_DATE;
	} else if (base == "time") {
		column.type_id = tds::TDS_TYPE_TIME;
	} else if (base == "datetime2") {
		column.type_id = tds::TDS_TYPE_DATETIME2;
	} else if (base == "datetimeoffset") {
		column.type_id = tds::TDS_TYPE_DATETIMEOFFSET;
	} else if (base == "datetime") {
		column.type_id = tds::TDS_TYPE_DATETIMEN;
		column.max_length = 8;
	} else if (base == "smalldatetime") {
		column.type_id = tds::TDS_TYPE_DATETIMEN;
		column.max_length = 4;
	} else if (base == "xml") {
		column.type_id = tds::TDS_TYPE_XML;
	} else if (base == "sql_variant") {
		column.type_id = tds::TDS_TYPE_SQL_VARIANT;
	} else if (base == "vector") {
		// Spec 093 D4 (V3): a session granted VECTORSUPPORT describes a float32 vector as `vector(n)`, max
		// length 8 + 4n, and streams it as VECTORTYPE. A float16 one, and any vector without the feature,
		// describe as varchar(max) and never reach here.
		// The element type in scale, as sys.columns gives it (V5); a float16 one is not described so today.
		const uint8_t element_type = scale == 1 ? tds::VECTOR_ELEMENT_FLOAT16 : tds::VECTOR_ELEMENT_FLOAT32;
		const int16_t element_bytes = static_cast<int16_t>(tds::VectorElementBytes(element_type));
		if (max_length < static_cast<int16_t>(tds::VECTOR_HEADER_BYTES) + element_bytes ||
			(max_length - tds::VECTOR_HEADER_BYTES) % element_bytes != 0) {
			return false;
		}
		column.type_id = tds::TDS_TYPE_VECTOR;
		column.vector_element_type = element_type;
		column.scale = 0;
		column.user_type = tds::VECTOR_USER_TYPE;
	} else if (base == "hierarchyid" || base == "geography" || base == "geometry") {
		column.type_id = tds::TDS_TYPE_UDT;
		column.udt_schema = "sys";	// as COLMETADATA's UDT_INFO names the system CLR types (spec 093 G2)
		column.udt_type_name = base;
	} else {
		return false;
	}
	return true;
}

// The type a described / prepared string column is reported as under
// mssql_catalog_native_types: MSSQL_VARCHAR(n) / MSSQL_NVARCHAR(n) through the
// catalog's own MSSQLColumnInfo::NativeDuckDBType -- so a raw scan and a catalog
// read of the same column report the same type -- and `stream_type` otherwise.
// `max_length` in bytes as the server reports it (-1 = MAX). `collation` is the
// describe's collation_name.
//
// A char / varchar column is annotated when its values arrive as UTF-8: a UTF-8
// collation, or a code page this catalog transcodes (client_transcode, any page
// with a table: a raw scan has no cast to keep, spec 092 D7). Otherwise a raw scan
// hands the bytes over as they are (issue #224), so
// MSSQL_VARCHAR(n, 'SQL_Latin1_General_CP1_CI_AS') would name a code page the values
// are not in, and a CTAS from it would re-encode bytes that were never UTF-8. Nor
// without a collation at all: a bare MSSQL_VARCHAR(n) takes mssql_utf8_collation at
// the target, a different comparison semantics than the source's.
static LogicalType NativeStringType(const LogicalType &stream_type, bool native_types, bool client_transcode,
									const string &base, int16_t max_length, const string &collation) {
	if (!native_types || stream_type.id() != LogicalTypeId::VARCHAR) {
		return stream_type;
	}
	if (base == "char" || base == "varchar") {
		if (!MSSQLColumnInfo::IsUTF8Collation(collation)) {
			const auto *row = client_transcode
								  ? mssql::codec::code_page::FindCollationByName(collation.c_str(), collation.size())
								  : nullptr;
			if (!row || !mssql::codec::code_page::FindCodePage(row->code_page)) {
				return stream_type;
			}
		}
	} else if (base != "nchar" && base != "nvarchar") {
		return stream_type;
	}
	MSSQLColumnInfo info(string(), 0, base, max_length, 0, 0, true, collation, string(),
						 MSSQLDatetime2Read::Nanoseconds,
						 tds::GeometryAs::Geometry);  // a string column: no datetime2 / spatial read form
	return info.NativeDuckDBType();
}

// The string type name of a COLMETADATA column, empty for any other type, and
// its length as sys.columns would report it (bytes, -1 = MAX).
static string StringBaseOf(const tds::ColumnMetadata &col) {
	switch (col.type_id) {
	case tds::TDS_TYPE_BIGCHAR:
		return "char";
	case tds::TDS_TYPE_BIGVARCHAR:
		return "varchar";
	case tds::TDS_TYPE_NCHAR:
		return "nchar";
	case tds::TDS_TYPE_NVARCHAR:
		return "nvarchar";
	default:
		return string();
	}
}

static int16_t StringMaxLengthOf(const tds::ColumnMetadata &col) {
	return col.max_length == 0xFFFF ? int16_t(-1) : static_cast<int16_t>(col.max_length);
}

// Whether COLMETADATA alone cannot say what a string column was DECLARED as. A
// char / varchar under a UTF-8 collation needs the collation's NAME for its
// annotation. An nchar / nvarchar under one is ambiguous only on a connection
// that was not granted UTF8SUPPORT, where a UTF-8 varchar travels as nvarchar;
// where it was granted, a UTF-8 varchar arrives as varchar, so an nvarchar is
// an nvarchar -- which is every string column of a database whose default
// collation is UTF-8, Fabric's included (review of #387: testing the collation
// bit before the base left those unannotated and paid a describe for them).
// `utf8_acked` is the answer of the connection the COLMETADATA came on, not
// the catalog's cached one: it is what that connection negotiated.
static bool IsDeclaredTypeAmbiguous(const tds::ColumnMetadata &col, bool utf8_acked, bool client_transcode) {
	const string base = StringBaseOf(col);
	if (base.empty()) {
		return false;
	}
	if (!col.IsUtf8Collation()) {
		// A code-page varchar the catalog transcodes: its annotation needs the
		// collation's name, which COLMETADATA does not carry (spec 092 D7).
		return client_transcode && mssql::codec::code_page::WireCodePage(col) != nullptr;
	}
	return base == "char" || base == "varchar" || !utf8_acked;
}

// The type a string column can be reported as from its COLMETADATA alone --
// sp_prepare's answer, or a statement run at bind: MSSQL_NVARCHAR(n) for an
// nchar / nvarchar (the annotation needs no collation there), plain VARCHAR
// for a code-page varchar and for anything IsDeclaredTypeAmbiguous.
static LogicalType WireStringType(const tds::ColumnMetadata &col, bool native_types, bool utf8_acked,
								  bool client_transcode, tds::GeometryAs geometry_as) {
	if (col.IsSpatialUdt()) {
		// Spec 093 T5: geometry / geography as the catalog reads them (geometry_as), which COLMETADATA
		// read off a simple query does not carry.
		tds::ColumnMetadata spatial = col;
		spatial.geometry_as = geometry_as;
		return tds::encoding::TypeConverter::GetDuckDBType(spatial);
	}
	const LogicalType stream_type = tds::encoding::TypeConverter::GetDuckDBType(col);
	const string base = StringBaseOf(col);
	if (base.empty() || IsDeclaredTypeAmbiguous(col, utf8_acked, client_transcode)) {
		return stream_type;
	}
	return NativeStringType(stream_type, native_types, client_transcode, base, StringMaxLengthOf(col), string());
}

// The stream decodes a string column as plain VARCHAR; the bind may have
// reported it as MSSQL_VARCHAR(n) / MSSQL_NVARCHAR(n), the same physical type
// with a name on it (spec 060). Those agree when the stream's column is the one
// the name states -- same kind, same length: a varchar(10) that came back
// varchar(20), or a varchar that came back an nvarchar, is a changed shape, and
// a plan built on the bound type would hand a CTAS a column that does not fit
// what arrives. One exception (review of #387): a UTF-8 varchar travels as
// nvarchar when the server did not grant UTF8SUPPORT -- the bind names the
// DECLARED type, the stream carries the wire one -- as nvarchar(n), or
// nvarchar(max) past the 4000 characters nvarchar holds inline. Accepted only
// when the column's collation is UTF-8 AND the stream's own connection was not
// granted UTF8SUPPORT -- the only connection on which a varchar is transcoded,
// so on a granted one an nvarchar in place of a bound varchar is a real change
// and refused. The connection's answer, not the catalog's cached one (review of
// #387). The collation itself is not compared: COLMETADATA carries it as an
// id, not a name.
// Every datetime type reads as TIMESTAMP, so the shape check above cannot tell
// a datetime from a datetime2 -- and only a datetime2 decodes into a
// TIMESTAMP_MS / _NS vector's unit (ColumnTypeFits). A shape bound as one and
// served as the other would be 1000x off, silently (review of E2: a cached
// shape outliving `mssql_exec` DDL).
static bool StreamMatchesDatetime2(const vector<bool> &described_datetime2, const MSSQLResultStream &stream) {
	auto &metadata = stream.GetColumnMetadata();
	for (idx_t i = 0; i < described_datetime2.size() && i < metadata.size(); i++) {
		if (described_datetime2[i] != (metadata[i].type_id == tds::TDS_TYPE_DATETIME2)) {
			return false;
		}
	}
	return true;
}

static bool StreamMatchesBoundShape(const vector<LogicalType> &bound, const MSSQLResultStream &stream) {
	auto &types = stream.GetColumnTypes();
	auto &metadata = stream.GetColumnMetadata();
	auto connection = stream.GetConnection();
	const bool utf8_acked = connection && connection->UTF8SupportAcked();
	if (bound.size() != types.size() || metadata.size() != types.size()) {
		return false;
	}
	for (idx_t i = 0; i < bound.size(); i++) {
		if (bound[i] == types[i]) {
			continue;
		}
		if (bound[i].id() != LogicalTypeId::VARCHAR || types[i].id() != LogicalTypeId::VARCHAR) {
			return false;
		}
		mssql::codec::TargetStringType spec;
		if (!mssql::codec::TryGetTargetStringType(bound[i], spec)) {
			continue;
		}
		const string base = StringBaseOf(metadata[i]);
		if (base.empty()) {
			return false;
		}
		const bool unicode = base == "nchar" || base == "nvarchar";
		const int16_t max_length = StringMaxLengthOf(metadata[i]);
		const bool stream_max = max_length < 0;
		const int32_t length = stream_max ? mssql::codec::MAX_LENGTH : (unicode ? max_length / 2 : max_length);
		if (spec.unicode == unicode) {
			// The describe answers for every branch of a statement, with the widest
			// length (IF arms, a procedure's: varchar(10) and varchar(20) describe as
			// varchar(20)), so a stream no longer than the bound fits. A longer one,
			// or MAX under a bound, is a shape the bound did not promise.
			if (!mssql::codec::IsMaxLength(spec.length) && (stream_max || length > spec.length)) {
				return false;
			}
			continue;
		}
		const bool transcoded = !spec.unicode && unicode && !utf8_acked && metadata[i].IsUtf8Collation();
		if (!transcoded) {
			return false;
		}
		const bool fits =
			stream_max ? (mssql::codec::IsMaxLength(spec.length) || spec.length > mssql::codec::MAX_NVARCHAR_LENGTH)
					   : spec.length == length;
		if (!fits) {
			return false;
		}
	}
	return true;
}

// sp_describe_first_result_set: one row per column of the FIRST result set,
// which is also the one MSSQLResultStream serves (a second COLMETADATA is an
// error there). Each row is turned into the COLMETADATA the server would send
// for it and mapped by the stream's own converter, so a type the stream
// refuses (sql_variant, a UDT) is refused here, at bind, with the same message
// it always had.
//
// `native_types` (mssql_catalog_native_types): a bounded char / varchar /
// nchar / nvarchar column is reported as MSSQL_VARCHAR(n) / MSSQL_NVARCHAR(n)
// with the column's collation, through the SAME MSSQLColumnInfo::
// NativeDuckDBType the catalog uses, so `CREATE TABLE … AS SELECT * FROM
// mssql_scan(…)` keeps the source's lengths and collations the way a catalog
// read does (spec 079 D3). The values are ordinary strings either way.
// (MSSQLSimpleQuery hands a NULL over as an empty string, which is what an
// absent collation or error number reads as below.) A statement run at bind
// carries the collation as an id, not a name, so its shape stays plain VARCHAR;
// sp_prepare asks this function for its varchars' collations.
static MSSQLDescribedShape DescribeFirstResultSet(tds::TdsConnection &connection, const string &statement,
												  const string &declarations, int timeout_ms, bool native_types,
												  bool client_transcode, tds::GeometryAs geometry_as) {
	MSSQLDescribedShape shape;
	string batch = "EXEC sp_describe_first_result_set " + mssql::NVarcharLiteral(statement) + ", " +
				   (declarations.empty() ? string("NULL") : mssql::NVarcharLiteral(declarations)) + ", 0";
	auto result = MSSQLSimpleQuery::Execute(connection, batch, timeout_ms);
	if (!result.success) {
		shape.reason = result.DescribeError();
		return shape;
	}
	const int name_idx = FindResultColumn(result.column_names, "name");
	const int type_idx = FindResultColumn(result.column_names, "system_type_name");
	const int len_idx = FindResultColumn(result.column_names, "max_length");
	const int prec_idx = FindResultColumn(result.column_names, "precision");
	const int scale_idx = FindResultColumn(result.column_names, "scale");
	const int hidden_idx = FindResultColumn(result.column_names, "is_hidden");
	const int err_idx = FindResultColumn(result.column_names, "error_number");
	const int collation_idx = FindResultColumn(result.column_names, "collation_name");
	const int sys_type_idx = FindResultColumn(result.column_names, "system_type_id");
	const int user_schema_idx = FindResultColumn(result.column_names, "user_type_schema");
	const int user_name_idx = FindResultColumn(result.column_names, "user_type_name");
	if (name_idx < 0 || type_idx < 0 || len_idx < 0 || prec_idx < 0 || scale_idx < 0) {
		shape.reason = "sp_describe_first_result_set answered with an unexpected shape";
		return shape;
	}
	if (result.rows.empty()) {
		shape.reason = "the statement returns no result set";
		shape.no_result_set = true;
		return shape;
	}
	for (const auto &row : result.rows) {
		if (err_idx >= 0) {
			const string &err = row[err_idx];
			if (!err.empty() && err != "0") {
				shape.reason = "sp_describe_first_result_set could not determine the shape (error " + err + ")";
				return shape;
			}
		}
		if (hidden_idx >= 0 && row[hidden_idx] == "1") {
			continue;
		}
		const string &type_name = row[type_idx];
		// A user CLR type (spec 093 T4): system_type_id 240, named by user_type_schema / user_type_name
		// (system_type_name is NULL for it). Its bytes are opaque, read as a BLOB as the stream's UDT_INFO
		// would give it; the three system CLR types keep their names below.
		if (sys_type_idx >= 0 && row[sys_type_idx] == "240" && user_schema_idx >= 0 && user_name_idx >= 0 &&
			!row[user_name_idx].empty()) {
			tds::ColumnMetadata clr_column;
			clr_column.name = row[name_idx];
			clr_column.type_id = tds::TDS_TYPE_UDT;
			clr_column.udt_schema = row[user_schema_idx];
			clr_column.udt_type_name = row[user_name_idx];
			if (clr_column.IsUserClrUdt()) {
				shape.types.push_back(tds::encoding::TypeConverter::GetDuckDBType(clr_column));
				shape.names.push_back(clr_column.name);
				shape.datetime2.push_back(false);
				continue;
			}
		}
		if (type_name.empty()) {
			shape.reason = "sp_describe_first_result_set reported a column without a type";
			return shape;
		}
		// Only the base name: the describe reports length, precision and scale
		// in columns of their own. A malformed name leaves `base` as written up
		// to the parenthesis, which the mapping below then refuses by name.
		mssql::codec::SqlServerTypeText type_text;
		(void)mssql::codec::ParseSqlServerTypeText(type_name, type_text);
		const string &base = type_text.base;
		auto max_length = static_cast<int16_t>(std::atoi(row[len_idx].c_str()));
		const string &name = row[name_idx];
		const int described_precision = std::atoi(row[prec_idx].c_str());
		const int described_scale = std::atoi(row[scale_idx].c_str());
		MSSQLColumnInfo::RequireDecimalShape(base, described_precision, described_scale, name);
		auto precision = static_cast<uint8_t>(described_precision);
		auto scale = static_cast<uint8_t>(described_scale);
		tds::ColumnMetadata column;
		column.name = name;
		if (!DescribedTypeToTdsMetadata(base, max_length, precision, scale, column)) {
			shape.reason = "the describe names a type this extension does not map: " + type_name;
			return shape;
		}
		column.geometry_as = geometry_as;  // spec 093 T5: a geometry / geography as the catalog reads it
		string collation;
		if (collation_idx >= 0) {
			collation = row[collation_idx];
		}
		shape.types.push_back(NativeStringType(tds::encoding::TypeConverter::GetDuckDBType(column), native_types,
											   client_transcode, base, max_length, collation));
		shape.names.push_back(column.name);
		shape.datetime2.push_back(base == "datetime2");
	}
	if (shape.types.empty()) {
		shape.reason = "the statement returns no visible column";
		return shape;
	}
	shape.ok = true;
	return shape;
}

// sp_prepare: the server compiles once and answers with the statement's
// COLMETADATA (a zero-row result set) before the handle. The types are read
// off that token exactly as the stream reads them at execution.
static MSSQLDescribedShape PrepareStatement(tds::TdsConnection &connection, const string &statement,
											const string &declarations, int timeout_ms, int32_t &handle,
											bool native_types, bool client_transcode, tds::GeometryAs geometry_as) {
	MSSQLDescribedShape shape;
	string batch = "DECLARE @h int;\nEXEC sp_prepare @h OUTPUT, " +
				   (declarations.empty() ? string("NULL") : mssql::NVarcharLiteral(declarations)) + ", " +
				   mssql::NVarcharLiteral(statement) + ";\nSELECT @h";
	auto result = MSSQLSimpleQuery::Execute(connection, batch, timeout_ms);
	if (!result.success) {
		shape.reason = result.DescribeError();
		return shape;
	}
	if (result.rows.empty() || result.rows.back().empty() || result.rows.back()[0].empty()) {
		shape.reason = "sp_prepare returned no handle";
		return shape;
	}
	handle = std::atoi(result.rows.back()[0].c_str());
	if (result.result_sets.size() < 2) {
		shape.reason = "the statement returns no result set";
		return shape;
	}
	// The columns whose annotation needs the describe: those whose declared type
	// COLMETADATA cannot tell (IsDeclaredTypeAmbiguous) -- a UTF-8 varchar, whatever
	// it travelled as, and a code-page one the catalog transcodes. An nvarchar on a
	// connection granted UTF8SUPPORT is an nvarchar, and costs no round trip.
	const bool utf8_acked = connection.UTF8SupportAcked();
	vector<bool> needs_describe;
	bool any_needs_describe = false;
	for (const auto &col : result.result_sets.front()) {
		const bool ambiguous = IsDeclaredTypeAmbiguous(col, utf8_acked, client_transcode);
		needs_describe.push_back(ambiguous);
		any_needs_describe = any_needs_describe || ambiguous;
		shape.types.push_back(WireStringType(col, native_types, utf8_acked, client_transcode, geometry_as));
		shape.names.push_back(col.name);
		shape.datetime2.push_back(col.type_id == tds::TDS_TYPE_DATETIME2);
	}
	shape.ok = true;
	// COLMETADATA carries a collation as an id, not the name the annotation
	// needs, so the describe is asked for those columns -- one round trip
	// more at bind, only when there is one, for a statement compiled once. It
	// names exactly the types the default (described) path would, so `prepared
	// := true` does not change what a CTAS from the scan creates. Taken column by
	// column in step with COLMETADATA, and only while the NAMES agree: the
	// describe skips hidden columns, so past the first disagreement positions
	// no longer correspond and nothing more is taken (review of #387). A
	// column not confirmed by the describe keeps the plain VARCHAR WireStringType
	// gave it -- never a guessed annotation. A describe the server refuses
	// (`ok` false) changes nothing; an exception -- a cancel, a timeout, a lost
	// connection -- is the bind's, as it would be for any query it runs.
	if (native_types && any_needs_describe) {
		auto described = DescribeFirstResultSet(connection, statement, declarations, timeout_ms, true, client_transcode,
												geometry_as);
		if (described.ok) {
			for (idx_t i = 0; i < shape.types.size() && i < described.types.size(); i++) {
				if (described.names[i] != shape.names[i]) {
					break;
				}
				if (needs_describe[i] && described.types[i].id() == LogicalTypeId::VARCHAR) {
					shape.types[i] = described.types[i];
				}
			}
		}
	}
	return shape;
}

static void ValidateScanContext(ClientContext &context, const string &context_name) {
	// Spec 047: per-catalog ownership via DuckDB catalog lookup
	try {
		auto &catalog = Catalog::GetCatalog(context, Identifier(context_name));
		if (catalog.GetCatalogType() != "mssql") {
			throw InvalidInputException(
				"MSSQL Error: Unknown context '%s'. Attach a database first with: ATTACH '' AS %s (TYPE mssql, SECRET "
				"...)",
				context_name, context_name);
		}
	} catch (const std::exception &) {
		throw InvalidInputException(
			"MSSQL Error: Unknown context '%s'. Attach a database first with: ATTACH '' AS %s (TYPE mssql, SECRET ...)",
			context_name, context_name);
	}
}

static bool ReadPreparedOption(const TableFunctionBindInput &input) {
	auto it = input.named_parameters.find("prepared");
	if (it == input.named_parameters.end() || it->second.IsNull()) {
		return false;
	}
	return BooleanValue::Get(it->second);
}

// Spec 079: whether a column the server describes as `described` can be read
// into `wanted` -- the same wire value decoded into another DuckDB type, as
// the catalog scan decodes it. A datetime2 into the TIMESTAMP variant of its
// scale (the unit is the vector's, so datetime2(7) keeps its 100 ns ticks --
// datetime2 only: datetime and smalldatetime decode to µs whatever the vector), a
// varbinary into GEOMETRY (STAsBinary's WKB), a GEOMETRY into a GEOMETRY of
// another CRS label (a geography read as plain GEOMETRY: the same WKB, spec 093
// T5), a string into another string type (the MSSQL_VARCHAR / MSSQL_NVARCHAR
// labels, same physical VARCHAR).
static bool ColumnTypeFits(const LogicalType &described, const LogicalType &wanted, bool datetime2) {
	if (described == wanted) {
		return true;
	}
	auto is_timestamp = [](LogicalTypeId id) {
		return id == LogicalTypeId::TIMESTAMP || id == LogicalTypeId::TIMESTAMP_SEC ||
			   id == LogicalTypeId::TIMESTAMP_MS || id == LogicalTypeId::TIMESTAMP_NS;
	};
	if (is_timestamp(described.id()) && is_timestamp(wanted.id())) {
		// Only a datetime2 decodes into the vector's unit; a datetime's
		// microseconds written into a TIMESTAMP_NS vector would read 1000x small.
		return datetime2 || wanted.id() == LogicalTypeId::TIMESTAMP;
	}
	if ((described.id() == LogicalTypeId::BLOB || described.id() == LogicalTypeId::GEOMETRY) &&
		wanted.id() == LogicalTypeId::GEOMETRY) {
		return true;
	}
	return described.id() == LogicalTypeId::VARCHAR && wanted.id() == LogicalTypeId::VARCHAR;
}

// Spec 081: a stream read into the shape its caller declared. Not the
// describe-based StreamMatchesBoundShape (there is no describe): the same
// predicate column_types is held to, against the stream's own types and its
// datetime2 columns.
static bool StreamFitsTrustedShape(const vector<LogicalType> &declared, const MSSQLResultStream &stream) {
	auto &types = stream.GetColumnTypes();
	auto &metadata = stream.GetColumnMetadata();
	if (declared.size() != types.size() || metadata.size() != types.size()) {
		return false;
	}
	for (idx_t i = 0; i < declared.size(); i++) {
		if (!ColumnTypeFits(types[i], declared[i], metadata[i].type_id == tds::TDS_TYPE_DATETIME2)) {
			return false;
		}
	}
	return true;
}

// Issue #554: what to do when a result's column types are not the ones declared for it -- a catalog's, which the
// remote-pushdown rewriter passes, or a user's own. The two causes: a table changed outside the catalog, which it
// can forget; or a view whose metadata on the server is stale -- a column of a table under it changed type and the
// view (not schema-bound) still declares the old one in sys.columns, where the catalog reads it -- which only the
// server can refresh.
static constexpr const char *STALE_SHAPE_HINT =
	"If a table it reads was changed outside this catalog, call mssql_invalidate_cache(). If it reads a view, the "
	"view's metadata on the server may be stale (a column of a table under it changed type): run EXEC "
	"sp_refreshview '<schema>.<view>' on the server, then mssql_invalidate_cache()";

// Issue #554: where a stream does not fit its declared shape, named -- the columns StreamFitsTrustedShape refuses,
// each with the type declared, the server's type and the type it reads as, at most three of them. The two whole
// type lists said it too, as two lists of 71 entries to compare by eye.
static string TrustedShapeMismatch(const vector<LogicalType> &declared, const MSSQLResultStream &stream) {
	auto &types = stream.GetColumnTypes();
	auto &metadata = stream.GetColumnMetadata();
	auto &names = stream.GetColumnNames();
	if (declared.size() != types.size() || metadata.size() != types.size() || names.size() != types.size()) {
		return StringUtil::Format("it returned %llu column(s), and %llu are declared",
								  static_cast<unsigned long long>(types.size()),
								  static_cast<unsigned long long>(declared.size()));
	}
	string out;
	idx_t mismatched = 0;
	constexpr idx_t SHOWN = 3;
	for (idx_t i = 0; i < declared.size(); i++) {
		if (ColumnTypeFits(types[i], declared[i], metadata[i].type_id == tds::TDS_TYPE_DATETIME2)) {
			continue;
		}
		if (mismatched < SHOWN) {
			out += StringUtil::Format("%scolumn %llu \"%s\" is declared %s, and the server sent %s (read as %s)",
									  mismatched ? "; " : "", static_cast<unsigned long long>(i + 1), names[i],
									  declared[i].ToString(), metadata[i].GetSqlTypeName(), types[i].ToString());
		}
		mismatched++;
	}
	if (mismatched > SHOWN) {
		out += StringUtil::Format("; and %llu more", static_cast<unsigned long long>(mismatched - SHOWN));
	}
	return out;
}

// Spec 081: whether some column of a stream can be read into `declared` --
// the types the TDS decoder produces (TypeConverter), plus what ColumnTypeFits
// reads them into: the TIMESTAMP variants and GEOMETRY. Anything else (a
// TINYINT, a LIST, a STRUCT) fails every stream, so it is refused at bind,
// before a statement is sent.
static bool StreamCanProduce(const LogicalType &declared) {
	switch (declared.id()) {
	case LogicalTypeId::BOOLEAN:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
	case LogicalTypeId::DECIMAL:
	case LogicalTypeId::VARCHAR:
	case LogicalTypeId::BLOB:
	case LogicalTypeId::GEOMETRY:
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::UUID:
	case LogicalTypeId::VARIANT:  // a sql_variant (spec 093 T1)
		return true;
	case LogicalTypeId::ARRAY:	// a vector(n) streamed as VECTORTYPE (spec 093 T3)
		return ArrayType::GetChildType(declared).id() == LogicalTypeId::FLOAT;
	default:
		return false;
	}
}

// Whether `text` parses the same in every context, so its LogicalType can be
// shared by all of them (review of spec 081): a DuckDB built-in that resolved
// to its own type id (not a user type shadowing the name through the search
// path), or one of this extension's MSSQL_VARCHAR / MSSQL_NVARCHAR labels BY
// NAME (a user type defined as a label resolves to the label too). Modifiers
// must be literals -- digits, or for a label a quoted collation / 'MAX' --
// since a modifier can be an expression (`getvariable`) or read the context
// (GEOMETRY's CRS).
static bool IsCacheableTypeText(const string &text, const LogicalType &type) {
	const auto open = text.find('(');
	auto name = text.substr(0, open);
	StringUtil::Trim(name);
	const bool label = StringUtil::CIEquals(name, "MSSQL_VARCHAR") || StringUtil::CIEquals(name, "MSSQL_NVARCHAR");
	if (label) {
		mssql::codec::TargetStringType spec;
		if (!mssql::codec::TryGetTargetStringType(type, spec)) {
			return false;
		}
	} else {
		const auto builtin = DefaultTypeGenerator::GetDefaultType(Identifier(name));
		if (builtin == LogicalTypeId::INVALID || builtin != type.id()) {
			return false;
		}
	}
	if (open == string::npos) {
		return true;
	}
	if (text.back() != ')') {
		return false;
	}
	bool quoted = false;
	for (idx_t i = open + 1; i + 1 < text.size(); i++) {
		const char c = text[i];
		if (quoted) {
			if (c == '\'') {
				quoted = false;
			}
			continue;
		}
		if (c == '\'' && label) {
			quoted = true;
		} else if (!(c >= '0' && c <= '9') && c != ',' && c != ' ') {
			return false;
		}
	}
	return !quoted;
}

// A type name of `columns :=` / `column_types :=`. JSON is the core's own type (spec 093 D7: a 2025
// `json` column), which the name reaches only through the json extension's catalog entry: a pushed
// statement carries it as text, and without that extension loaded it failed to bind where the
// unpushed read did not.
static LogicalType TypeFromName(const string &text, ClientContext &context) {
	if (StringUtil::CIEquals(text, "JSON")) {
		return LogicalType::JSON();
	}
	return TransformStringToLogicalType(text, context);
}

// Spec 081: the declared types of `columns :=`, parsed once per catalog. The
// parse goes through DuckDB's parser (~20 us a type), and pushed statements and
// DuckLake's metadata reads repeat the same few. Only what parses the same in
// every context is kept (IsCacheableTypeText): a user type (CREATE TYPE)
// belongs to a database and can be redefined, so it is parsed every time.
static LogicalType ParseDeclaredType(const string &text, ClientContext &context, MSSQLCatalog &catalog) {
	LogicalType cached;
	if (catalog.TryGetDeclaredType(text, cached)) {
		return cached;
	}
	auto type = TypeFromName(text, context);
	if (IsCacheableTypeText(text, type)) {
		catalog.StoreDeclaredType(text, type);
	}
	return type;
}

// Spec 081: `columns := {'name': 'TYPE', ...}` -- the result's names in STRUCT
// order and the type each is read as (the forms column_types takes), as
// read_csv takes its columns.
static void BindTrustedShape(ClientContext &context, const TableFunctionBindInput &input, const string &function,
							 MSSQLScanBindData &bind_data, vector<LogicalType> &return_types,
							 vector<Identifier> &names) {
	auto it = input.named_parameters.find("columns");
	if (it == input.named_parameters.end() || it->second.IsNull() || it->second.type().id() != LogicalTypeId::STRUCT) {
		throw InvalidInputException(
			"%s: columns := {'name': 'TYPE', ...} is required -- the shape the statement returns", function);
	}
	auto &value = it->second;
	auto &catalog = Catalog::GetCatalog(context, Identifier(bind_data.context_name)).Cast<MSSQLCatalog>();
	auto &children = StructValue::GetChildren(value);
	if (children.empty()) {
		throw InvalidInputException("%s: columns names no column", function);
	}
	return_types.clear();
	names.clear();
	bind_data.column_names.clear();
	for (idx_t i = 0; i < children.size(); i++) {
		auto &name = StructType::GetChildName(value.type(), i);
		if (children[i].IsNull() || children[i].type().id() != LogicalTypeId::VARCHAR) {
			throw InvalidInputException("%s: the type of column %s must be given as a string", function,
										name.GetIdentifierName());
		}
		auto type = ParseDeclaredType(StringValue::Get(children[i]), context, catalog);
		if (!StreamCanProduce(type)) {
			throw InvalidInputException("%s: column %s is declared %s, which no SQL Server column is read as", function,
										name.GetIdentifierName(), type.ToString());
		}
		return_types.push_back(std::move(type));
		names.push_back(name);
		bind_data.column_names.push_back(name.GetIdentifierName());
	}
	bind_data.return_types = return_types;
	bind_data.trusted_function = function;
}

static bool HasColumnTypes(const TableFunctionBindInput &input) {
	auto it = input.named_parameters.find("column_types");
	return it != input.named_parameters.end() && !it->second.IsNull();
}

// Spec 079: `column_types := [...]` -- the type each result column is read as,
// '' for the described one. What the remote-pushdown rewriter passes, so a
// pushed `SELECT *` has the catalog's column types rather than the describe's
// (a datetime2(7) is TIMESTAMP_NS, a non-UTF-8 varchar read through its
// NVARCHAR cast still MSSQL_VARCHAR(n), geometry GEOMETRY). The describe
// stays the check at init.
static void ApplyColumnTypes(ClientContext &context, const TableFunctionBindInput &input, MSSQLScanBindData &bind_data,
							 vector<LogicalType> &return_types, const char *function) {
	auto it = input.named_parameters.find("column_types");
	if (it == input.named_parameters.end() || it->second.IsNull()) {
		return;
	}
	auto &wanted = ListValue::GetChildren(it->second);
	D_ASSERT(!bind_data.executed_at_bind);	// refused before execution in BindDescribedScan
	if (wanted.size() != return_types.size()) {
		throw InvalidInputException("mssql_scan: column_types names %llu type(s), the statement returns %llu column(s)",
									(unsigned long long)wanted.size(), (unsigned long long)return_types.size());
	}
	auto described = return_types;
	for (idx_t i = 0; i < wanted.size(); i++) {
		if (wanted[i].IsNull() || wanted[i].ToString().empty()) {
			continue;
		}
		auto type = TypeFromName(wanted[i].ToString(), context);
		const bool datetime2 = i < bind_data.described_datetime2.size() && bind_data.described_datetime2[i];
		if (!ColumnTypeFits(described[i], type, datetime2)) {
			// Issue #554: the column named, and the causes. The remote-pushdown rewriter passes the catalog's
			// types here (a pushed statement it cannot type whole: a cast-back sum beside them), so a view whose
			// server-side metadata is stale fails here at bind, as the trusted shape fails at execution.
			const string name = i < bind_data.column_names.size() ? bind_data.column_names[i] : string();
			throw InvalidInputException(
				"%s: column %llu \"%s\" is described by the server as %s and cannot be read as "
				"%s (column_types). %s",
				function, (unsigned long long)(i + 1), name, described[i].ToString(), type.ToString(),
				STALE_SHAPE_HINT);
		}
		return_types[i] = type;
	}
	bind_data.described_types = std::move(described);
	bind_data.return_types = return_types;
}

// The part of Bind shared by mssql_scan and mssql_scan_params: settle the
// shape without running the query, or -- when the server cannot describe it --
// run it at Bind as this function always had (spec 075 F1). `bind_data` arrives
// with context_name, query, execute_sql and prepared set; `params` is empty for
// mssql_scan.
//! Issue #525: a statement that returns no result set (PRINT, SET, a procedure that only prints)
//! bound with no columns, and DuckDB answered with an InternalException ("Table function must
//! return at least one column"). Refused by name, pointing at the function for such statements.
static void RequireResultSet(const vector<LogicalType> &types, const char *function) {
	if (types.empty()) {
		throw BinderException(
			"%s: the statement returns no result set, so there is nothing to scan. A statement "
			"run for its effect goes through mssql_exec, which returns its row count",
			function);
	}
}

static void BindDescribedScan(ClientContext &context, const char *function, MSSQLScanBindData &bind_data,
							  const mssql::SqlParamSet &params, vector<LogicalType> &return_types,
							  vector<Identifier> &names) {
	auto bind_start = std::chrono::steady_clock::now();
	auto &catalog = Catalog::GetCatalog(context, Identifier(bind_data.context_name));
	auto &mssql_catalog = catalog.Cast<MSSQLCatalog>();
	const bool in_transaction = !context.transaction.IsAutoCommit();
	const int timeout_ms = QueryTimeoutMs(context);
	const string declarations = params.Declarations();
	const bool native_types = MSSQLReportsNativeTypes(mssql_catalog);
	const bool client_transcode = mssql_catalog.ClientTranscode();
	const tds::GeometryAs geometry_as = mssql_catalog.GeometryAs();

	// Spec 079 PR E2, issue #410: a statement of a shape already described
	// binds without the round trip -- or a connection. Inside an explicit transaction
	// only while it has changed no schema (#383's rule for the shared metadata:
	// its own DDL is not the shared shapes' to see, nor its describes theirs to
	// keep); never for a prepared scan (whose handle is the point).
	uint64_t cache_epoch = 0;
	// Nor under mssql_catalog_cache_ttl = -1, which trusts nothing an earlier statement read.
	bool shapes_shared = !bind_data.prepared && LoadCatalogCacheTTL(context) >= 0;
	if (shapes_shared && in_transaction) {
		auto metadata = MSSQLTransaction::Get(context, mssql_catalog).TryMetadata();
		shapes_shared = !metadata || !metadata->HasChanged();
	}
	if (shapes_shared) {
		bind_data.describe_cache_key = mssql::DescribeCache::Key(bind_data.query, declarations, native_types);
		cache_epoch = mssql_catalog.GetMetadataCache().GetInvalidationEpoch();
		mssql::CachedShape cached;
		if (mssql_catalog.GetDescribeCache().Lookup(bind_data.describe_cache_key, cache_epoch,
													LoadCatalogCacheTTL(context), cached)) {
			return_types.assign(cached.types.begin(), cached.types.end());
			names.clear();
			for (const auto &name : mssql::DuckDBColumnNames(cached.names)) {
				names.push_back(Identifier(name));
			}
			bind_data.return_types = return_types;
			bind_data.column_names.assign(cached.names.begin(), cached.names.end());
			bind_data.described_datetime2.assign(cached.datetime2.begin(), cached.datetime2.end());
			bind_data.shape_from_cache = true;
			MSSQL_FN_DEBUG_LOG(1, "MSSQLScanBind: shape of %llu column(s) from the describe cache",
							   (unsigned long long)return_types.size());
			return;
		}
	}

	MSSQLDescribedShape shape;
	std::shared_ptr<tds::TdsConnection> connection;
	try {
		connection = ConnectionProvider::GetConnection(context, mssql_catalog);
	} catch (const std::exception &e) {
		// `prepared := true` holds one pooled connection per bound scan from here
		// until the bind data dies -- the sp_prepare handle lives in that session
		// and nowhere else. A statement that binds more prepared scans than
		// mssql_connection_limit allows therefore blocks for mssql_acquire_timeout
		// and fails HERE, during binding, where the pool exhaustion says nothing
		// about the option that caused it.
		//
		// Only exhaustion gets that advice. GetConnection throws for unrelated
		// reasons too -- since #302 a creation failure carries the server's own
		// words ("could not create a connection: Login failed for user 'sa'."),
		// and the transaction path can fail starting the server transaction. A
		// wrong password reported as "Raise mssql_connection_limit" points at
		// the wrong knob, so the reason decides, and anything else is rethrown
		// unchanged rather than flattened into an IOException.
		// RawMessage, not what(): on the 2.0 line a DuckDB exception's what() is
		// its JSON envelope, and CreateNewConnection already had to stop pasting
		// `{"exception_type":"Connection",...}` into the user's error.
		const string reason = ErrorData(e).RawMessage();
		// The pool's own exhaustion shape, not the words: DescribeTimeoutLocked
		// always renders `' timed out (`. Matching bare "timed out" also caught a
		// DIAL timeout -- the socket says "Connection timed out" and the factory
		// wraps it as "could not create a connection: TCP connect ... Connection
		// timed out" -- so an unreachable host was told to raise the connection
		// limit, which is the one misattribution this branch exists to remove.
		const bool exhausted = reason.find("' timed out (") != string::npos;
		if (bind_data.prepared && exhausted) {
			throw IOException(
				"mssql_scan: could not acquire a connection for '%s' while binding a `prepared := true` scan: %s. "
				"Each prepared scan holds one pooled connection for the life of the statement, so a plan with "
				"several of them can exhaust mssql_connection_limit before it runs. Raise mssql_connection_limit, "
				"or drop `prepared := true` on some of the scans.",
				bind_data.context_name, reason);
		}
		throw;
	}
	if (!connection) {
		throw IOException("mssql_scan: Failed to acquire connection from pool for '%s'", bind_data.context_name);
	}
	bool held = false;
	const bool wanted_prepared = bind_data.prepared;
	try {
		if (wanted_prepared) {
			int32_t handle = 0;
			shape = PrepareStatement(*connection, bind_data.query, declarations, timeout_ms, handle, native_types,
									 client_transcode, geometry_as);
			if (shape.ok) {
				auto session = make_shared_ptr<MSSQLPreparedSession>();
				session->handle = handle;
				if (!in_transaction) {
					// The handle lives in this session: keep the connection until the
					// bind data dies. In a transaction it is the pinned one, which the
					// transaction keeps for us.
					session->connection = connection;
					session->pool_handle = mssql_catalog.GetConnectionPoolHandle();
					session->reset_on_release = ConnectionProvider::ShouldResetOnRelease(context);
					held = true;
				}
				bind_data.prepared_session = std::move(session);
				// execute_sql still holds the ad-hoc batch here (the caller set it
				// before BindDescribedScan). Keep it: the handle below is usable
				// only from the one session that owns it, and a second global
				// state over this same (shared) bind data needs a way to run.
				bind_data.fallback_sql = bind_data.execute_sql;
				bind_data.execute_sql = params.ExecuteByHandleRequest(handle);
				// Said where the pair is set: InitGlobal falls back to fallback_sql
				// whenever it cannot claim the session, and execute_sql is by then
				// a handle only that session can use. Setting one without the other
				// would send that handle down a pooled connection.
				D_ASSERT(!bind_data.fallback_sql.sql.empty());
				MSSQL_FN_DEBUG_LOG(1, "MSSQLScanBind: prepared handle %d", (int)handle);
			} else {
				// The server took the statement but did not settle its shape (a
				// batch of more than one statement), or refused it: degrade to the
				// default path -- describe, and failing that run it at Bind as a
				// plain batch, where a real error surfaces as such. A handle it did
				// hand out dies with the session reset.
				MSSQL_FN_DEBUG_LOG(1, "MSSQLScanBind: sp_prepare gave no shape (%s), describing instead",
								   shape.reason.c_str());
				bind_data.prepared = false;
				shape = DescribeFirstResultSet(*connection, bind_data.query, declarations, timeout_ms, native_types,
											   client_transcode, geometry_as);
			}
		} else {
			shape = DescribeFirstResultSet(*connection, bind_data.query, declarations, timeout_ms, native_types,
										   client_transcode, geometry_as);
		}
	} catch (...) {
		ConnectionProvider::ReleaseConnection(context, mssql_catalog, std::move(connection));
		throw;
	}
	if (!held) {
		ConnectionProvider::ReleaseConnection(context, mssql_catalog, std::move(connection));
	}

	if (shape.ok) {
		return_types = shape.types;
		names.clear();
		for (const auto &name : mssql::DuckDBColumnNames(shape.names)) {
			names.push_back(Identifier(name));
		}
		bind_data.return_types = shape.types;
		bind_data.column_names = shape.names;
		bind_data.described_datetime2 = shape.datetime2;
		if (!bind_data.describe_cache_key.empty()) {
			mssql::CachedShape cached;
			cached.types.assign(shape.types.begin(), shape.types.end());
			cached.names.assign(shape.names.begin(), shape.names.end());
			cached.datetime2.assign(shape.datetime2.begin(), shape.datetime2.end());
			// Stored only once described: a text the server cannot describe (a
			// procedure, a #temp batch) takes no place in the cache.
			mssql_catalog.GetDescribeCache().Store(bind_data.describe_cache_key, cache_epoch, std::move(cached));
		}
		auto bind_ms =
			std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - bind_start)
				.count();
		MSSQL_FN_DEBUG_LOG(1, "MSSQLScanBind: described %llu column(s) in %ldms, query deferred to InitGlobal",
						   (unsigned long long)shape.types.size(), (long)bind_ms);
		return;
	}

	// F1 fallback: the server would not describe it, so learn the shape the way
	// this function always had -- by running it.
	MSSQL_FN_DEBUG_LOG(1, "MSSQLScanBind: describe fell back to execution: %s", shape.reason.c_str());
	if (shape.no_result_set) {
		// The server said so: refused before the statement runs, so an INSERT handed to
		// mssql_scan is not executed and then refused (issue #525).
		RequireResultSet({}, function);
	}
	if (bind_data.wants_column_types) {
		// Refused before the batch runs: its effects would otherwise already have
		// happened, and a stream registered below would be left behind.
		throw InvalidInputException("mssql_scan: column_types needs a statement the server can describe (%s)",
									shape.reason);
	}
	bind_data.executed_at_bind = true;
	auto exec_start = std::chrono::steady_clock::now();
	MSSQLQueryExecutor executor(bind_data.context_name);
	auto result_stream = executor.Execute(context, bind_data.execute_sql);
	auto exec_ms =
		std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - exec_start).count();
	MSSQL_FN_DEBUG_LOG(1, "MSSQLScanBind: query executed in %ldms", (long)exec_ms);

	// Typed from COLMETADATA as the prepared path is: nchar / nvarchar with
	// their length, a UTF-8 or code-page varchar plain VARCHAR (review of #387:
	// this path reported every string column plain).
	auto stream_connection = result_stream->GetConnection();
	const bool utf8_acked = stream_connection && stream_connection->UTF8SupportAcked();
	return_types.clear();
	for (const auto &col : result_stream->GetColumnMetadata()) {
		return_types.push_back(WireStringType(col, native_types, utf8_acked, client_transcode, geometry_as));
	}
	// Before the stream is kept: thrown here, it closes and gives its connection back.
	RequireResultSet(return_types, function);
	// The names DuckDB gives the result (issue #572: `Id` and `ID` read as Id and ID_1);
	// bind_data.column_names keep the server's, for the shape checks.
	names.clear();
	for (const auto &name : mssql::DuckDBColumnNames(result_stream->GetColumnNames())) {
		names.push_back(Identifier(name));
	}
	bind_data.return_types = return_types;
	bind_data.column_names = result_stream->GetColumnNames();

	// The same rule as a pinned connection on a pool of ONE connection in
	// autocommit (review of #382): the stream holds the pool's only connection,
	// and a sink or another scan of this catalog would wait for it until
	// mssql_acquire_timeout.
	if (in_transaction || mssql_catalog.GetConnectionLimit() <= 1) {
		// Issue #316: this connection is the transaction's ONE pinned connection.
		// Holding it open until execution makes the NEXT mssql_scan fail in its own
		// Bind, before any InitGlobal runs. Drain here and close it. See the
		// `materialized` comment on MSSQLScanBindData for why the trigger is the
		// transaction and not a count of scans.
		MSSQL_FN_DEBUG_LOG(1, "MSSQLScanBind: in a transaction — draining to release the pinned connection");
		mssql::SpillingRows collection(context, bind_data.return_types);
		DataChunk chunk;
		chunk.Initialize(BufferAllocator::Get(context), bind_data.return_types);  // spec 102 D7: counted
		idx_t total = 0;
		for (;;) {
			chunk.Reset();
			const idx_t rows = result_stream->FillChunk(chunk);
			if (rows == 0) {
				break;
			}
			if (result_stream->HasPendingWarnings()) {
				result_stream->SurfaceWarnings(context);  // the messages: what is held of them is bounded
			}
			collection.Append(chunk);
			total += rows;
		}
		result_stream->SurfaceWarnings(context);
		// Closing is what returns the connection to Idle; draining alone does not.
		result_stream.reset();
		bind_data.materialized = shared_ptr<ColumnDataCollection>(collection.Finish());
		MSSQL_FN_DEBUG_LOG(1, "MSSQLScanBind: materialized %llu row(s), pinned connection released",
						   (unsigned long long)total);
	} else {
		// Autocommit: this scan holds a pooled connection of its own, so streaming
		// costs nobody anything. Register the stream so execution reuses it instead
		// of running the query twice. Spec 047 / US3: registry lives on MSSQLCatalog.
		bind_data.result_stream_id = mssql_catalog.RegisterStream(std::move(result_stream));
		MSSQL_FN_DEBUG_LOG(1, "MSSQLScanBind: registered result_stream_id=%s", bind_data.result_stream_id.c_str());
	}
	auto bind_ms =
		std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - bind_start).count();
	MSSQL_FN_DEBUG_LOG(1, "MSSQLScanBind: END (total %ldms)", (long)bind_ms);
}

//! The query's own column aliases (`… AS s(a, b)`), which DuckDB lays over the first result names: a
//! later name equal to one moves, every other stays (`mssql::AvoidAliases`), so `SELECT 1 AS x, 2 AS x`
//! aliased `s(x_1)` reads as x_1, x, and three `x` aliased `s(a)` as a, x_1, x_2 (review of #574).
static void ReserveAliases(const TableFunctionBindInput &input, const vector<string> &server_names,
						   vector<Identifier> &names) {
	const auto &aliases = input.ref.column_name_alias;
	if (aliases.empty()) {
		return;
	}
	if (server_names.size() != names.size()) {
		return;
	}
	std::vector<std::string> current, alias_names;
	for (const auto &n : names) {
		current.push_back(n.GetIdentifierName());
	}
	for (const auto &a : aliases) {
		alias_names.push_back(a.GetIdentifierName());
	}
	const auto moved =
		mssql::AvoidAliases(current, std::vector<std::string>(server_names.begin(), server_names.end()), alias_names);
	for (idx_t i = aliases.size(); i < names.size(); i++) {
		names[i] = Identifier(moved[i]);
	}
}

unique_ptr<FunctionData> MSSQLScanBind(ClientContext &context, TableFunctionBindInput &input,
									   vector<LogicalType> &return_types, vector<Identifier> &names) {
	MSSQL_FN_DEBUG_LOG(1, "MSSQLScanBind: START");
	if (input.inputs.size() != 2) {
		throw InvalidInputException("MSSQL Error: mssql_scan requires 2 arguments: context_name and query");
	}
	auto bind_data = make_uniq<MSSQLScanBindData>();
	bind_data->context_name = input.inputs[0].GetValue<string>();
	bind_data->query = input.inputs[1].GetValue<string>();
	bind_data->execute_sql = bind_data->query;
	bind_data->prepared = ReadPreparedOption(input);
	ValidateScanContext(context, bind_data->context_name);
	mssql::SqlParamSet no_params;
	bind_data->wants_column_types = HasColumnTypes(input);
	BindDescribedScan(context, "mssql_scan", *bind_data, no_params, return_types, names);
	ReserveAliases(input, bind_data->column_names, names);
	RequireResultSet(return_types, "mssql_scan");
	ApplyColumnTypes(context, input, *bind_data, return_types, "mssql_scan");
	return std::move(bind_data);
}

// mssql_scan_params(context, statement, {name: value, ...} [, declarations])
unique_ptr<FunctionData> MSSQLScanParamsBind(ClientContext &context, TableFunctionBindInput &input,
											 vector<LogicalType> &return_types, vector<Identifier> &names) {
	MSSQL_FN_DEBUG_LOG(1, "MSSQLScanParamsBind: START");
	if (input.inputs.size() < 3 || input.inputs.size() > 4) {
		throw InvalidInputException(
			"mssql_scan_params requires context_name, a statement and a STRUCT of parameters, "
			"with an optional declaration list");
	}
	auto bind_data = make_uniq<MSSQLScanBindData>();
	bind_data->context_name = input.inputs[0].GetValue<string>();
	bind_data->query = input.inputs[1].GetValue<string>();
	string declarations_override;
	if (input.inputs.size() == 4 && !input.inputs[3].IsNull()) {
		declarations_override = input.inputs[3].GetValue<string>();
	}
	bind_data->prepared = ReadPreparedOption(input);
	ValidateScanContext(context, bind_data->context_name);
	auto params = mssql::BuildSqlParams(input.inputs[2], declarations_override);
	bind_data->execute_sql = params.ExecuteSqlRequest(bind_data->query);
	bind_data->wants_column_types = HasColumnTypes(input);
	BindDescribedScan(context, "mssql_scan_params", *bind_data, params, return_types, names);
	ReserveAliases(input, bind_data->column_names, names);
	RequireResultSet(return_types, "mssql_scan_params");
	ApplyColumnTypes(context, input, *bind_data, return_types, "mssql_scan_params");
	return std::move(bind_data);
}

// Spec 081: mssql_scan_unsafe(context, query, columns := {...}) -- the shape is
// the caller's; the bind asks the server nothing (no connection, no describe),
// so it binds inside a transaction and on a pool of one like any other
// statement, and the init checks the stream against it.
unique_ptr<FunctionData> MSSQLScanUnsafeBind(ClientContext &context, TableFunctionBindInput &input,
											 vector<LogicalType> &return_types, vector<Identifier> &names) {
	if (input.inputs.size() != 2) {
		throw InvalidInputException("mssql_scan_unsafe requires a context name and a query, and columns := {...}");
	}
	auto bind_data = make_uniq<MSSQLScanBindData>();
	bind_data->context_name = input.inputs[0].GetValue<string>();
	bind_data->query = input.inputs[1].GetValue<string>();
	bind_data->execute_sql = bind_data->query;
	ValidateScanContext(context, bind_data->context_name);
	BindTrustedShape(context, input, "mssql_scan_unsafe", *bind_data, return_types, names);
	return std::move(bind_data);
}

// mssql_scan_params_unsafe(context, statement, {name: value, ...} [, declarations], columns := {...})
unique_ptr<FunctionData> MSSQLScanParamsUnsafeBind(ClientContext &context, TableFunctionBindInput &input,
												   vector<LogicalType> &return_types, vector<Identifier> &names) {
	if (input.inputs.size() < 3 || input.inputs.size() > 4) {
		throw InvalidInputException(
			"mssql_scan_params_unsafe requires a context name, a statement and a STRUCT of parameters, with an "
			"optional declaration list, and columns := {...}");
	}
	auto bind_data = make_uniq<MSSQLScanBindData>();
	bind_data->context_name = input.inputs[0].GetValue<string>();
	bind_data->query = input.inputs[1].GetValue<string>();
	string declarations_override;
	if (input.inputs.size() == 4 && !input.inputs[3].IsNull()) {
		declarations_override = input.inputs[3].GetValue<string>();
	}
	ValidateScanContext(context, bind_data->context_name);
	auto params = mssql::BuildSqlParams(input.inputs[2], declarations_override);
	bind_data->execute_sql = params.ExecuteSqlRequest(bind_data->query);
	BindTrustedShape(context, input, "mssql_scan_params_unsafe", *bind_data, return_types, names);
	return std::move(bind_data);
}

unique_ptr<GlobalTableFunctionState> MSSQLScanInitGlobal(ClientContext &context, TableFunctionInitInput &input) {
	auto init_start = std::chrono::steady_clock::now();
	MSSQL_FN_DEBUG_LOG(1, "MSSQLScanInitGlobal: START");

	auto &bind_data = input.bind_data->Cast<MSSQLScanBindData>();
	auto result = make_uniq<MSSQLScanGlobalState>();
	result->context_name = bind_data.context_name;

	if (!bind_data.executed_at_bind) {
		// Spec 075 W2: the query runs here, on the shape Bind described.
		auto &catalog = Catalog::GetCatalog(context, Identifier(bind_data.context_name));
		auto &mssql_catalog = catalog.Cast<MSSQLCatalog>();
		// Issue #451: join before deciding anything -- see TableScanInitGlobal.
		if (bind_data.joins_statement) {
			ConnectionProvider::JoinStatementTransaction(context, mssql_catalog);
		}
		// Inside a transaction the stream is on the ONE pinned connection: take the
		// connection's materialize lock (MaterializeMutexFor) BEFORE sending the
		// batch, so a catalog scan materialising on another thread has drained
		// (or has not started) -- the same order table_scan.cpp keeps. Held
		// through the drain below.
		std::unique_lock<std::mutex> materialize_lock;
		// Pinned: an explicit transaction, or an autocommit statement that writes
		// to this catalog and joined (issue #451).
		const bool in_transaction = ConnectionProvider::IsInTransaction(context, mssql_catalog);
		// On a pool of one the scans and the sink take turns at the pool exactly
		// as they take turns on a pinned connection, so this scan materialises
		// there too. The optimizer sets requires_materialization on that same
		// flag in autocommit (HasSingleConnectionPool), but it can only set it
		// on a CATALOG scan's bind data -- a raw scan is counted in the tally
		// and never flagged, so it must test the pool itself. What matters is
		// the DRAIN below, not the lock: the lock is uncontended at scan init
		// anyway, because DuckDB's Pipeline::Reset runs ResetSink before
		// ResetSource, so a sink taking the same mutex has already let it go.
		// The connection is what the sink waits for -- on a pool of one in
		// autocommit a COPY's or CTAS's bulk load and an INSERT's statements take
		// their connection at the first chunk, and a stream still open holds it
		// until mssql_acquire_timeout (reviews of #382 and of 7f13a0a; #388).
		const bool one_connection = mssql_catalog.GetConnectionLimit() <= 1;
		const bool materialize = in_transaction || one_connection;
		if (materialize) {
			materialize_lock = std::unique_lock<std::mutex>(mssql_catalog.MaterializeMutexFor(context));
		}
		MSSQLQueryExecutor executor(bind_data.context_name);
		unique_ptr<MSSQLResultStream> stream;
		// A HELD session (autocommit) owns one connection carrying one sp_prepare
		// handle, and FunctionData::Copy shares the bind data -- so this may not
		// be the only global state over it. The first one here claims the
		// connection; a second would send sp_execute down a connection the first
		// is still streaming on and fail with "connection not in Idle state".
		//
		// Only a LOST claim falls back. An empty `connection` is the in-transaction
		// case, where the handle was prepared on the pinned connection and
		// execute_sql must still be the sp_execute form -- falling back there
		// would quietly disable `prepared := true` inside every transaction.
		bool claimed = false;
		bool lost_claim = false;
		if (bind_data.prepared_session && bind_data.prepared_session->connection) {
			// A free claim is not enough: ~MSSQLResultStream closes a connection
			// that a cancelled stream left out of Idle, and that connection is
			// the prepared session's. Claiming it would send EXEC sp_execute
			// down a Disconnected connection -- exactly what the fallback
			// exists to avoid -- so an unusable session reads as a lost claim.
			const bool usable = bind_data.prepared_session->connection->GetState() == tds::ConnectionState::Idle;
			bool expected = false;
			claimed = usable && bind_data.prepared_session->in_use.compare_exchange_strong(expected, true);
			lost_claim = !claimed;
			if (claimed) {
				// Held by the global state so its destructor gives the claim back.
				result->claimed_session = bind_data.prepared_session;
			}
		}
		// The pair the chain below rests on: a lost claim must have an ad-hoc
		// batch to fall back to, or the final `else` sends execute_sql -- the
		// `EXEC sp_execute <handle>` form -- down a POOLED connection that never
		// received the sp_prepare, and the server answers "handle not found"
		// instead of anything a reader can act on. Asserted here, where the pair
		// is consumed; BindDescribedScan asserts the same at the point it sets it
		// (roborev 1721: an assertion at the write site only says the write
		// happened, not that a future caller kept the pair together).
		D_ASSERT(!lost_claim || !bind_data.fallback_sql.sql.empty());
		if (claimed) {
			// The handle lives in the held session; the stream borrows it and gives
			// it back to the session, not to the pool.
			stream = executor.ExecuteOn(context, bind_data.prepared_session->connection, bind_data.execute_sql, false,
										false);
		} else if (lost_claim && !bind_data.fallback_sql.sql.empty()) {
			// Run the ad-hoc batch on a pooled connection of our own. Same rows, no
			// handle, one plan compilation more -- which beats failing a query the
			// default path would have served.
			MSSQL_FN_DEBUG_LOG(1, "MSSQLScanInitGlobal: prepared session already claimed, running ad-hoc");
			stream = executor.Execute(context, bind_data.fallback_sql);
		} else {
			stream = executor.Execute(context, bind_data.execute_sql);
		}
		stream->SurfaceWarnings(context);
		const auto &described = bind_data.described_types.empty() ? bind_data.return_types : bind_data.described_types;
		// A shape from the cache is checked by its column names too: a column
		// renamed or two swapped behind the catalog keep their types, and a
		// user's `SELECT *` or a view would serve the rows under the old names
		// (review of #410). A shape described for this very bind is not: it
		// is the server's answer of a moment ago.
		const bool names_differ = bind_data.shape_from_cache && stream->GetColumnNames() != bind_data.column_names;
		if (!bind_data.trusted_function.empty()) {
			// Spec 081: the caller's shape, never described -- the stream must
			// have as many columns, each read as declared by the rule
			// column_types follows against a describe (ColumnTypeFits).
			if (!StreamFitsTrustedShape(bind_data.return_types, *stream)) {
				// Named by its text: a mismatch can surface from inside a batch of
				// statements (a DuckLake commit), where two shapes alone do not say
				// which one it was.
				auto statement = bind_data.query;
				if (statement.size() > 200) {
					// Cut at a character boundary: the message must stay UTF-8.
					idx_t cut = 200;
					while (cut > 0 && (static_cast<unsigned char>(statement[cut]) & 0xC0) == 0x80) {
						cut--;
					}
					statement = statement.substr(0, cut) + "...";
				}
				// The remote-pushdown rewriter declares the shape from the catalog's
				// metadata: a table changed outside the catalog (mssql_exec DDL, another
				// client) shows here. The cached describes may read it too.
				Catalog::GetCatalog(context, Identifier(bind_data.context_name))
					.Cast<MSSQLCatalog>()
					.GetDescribeCache()
					.Clear();
				// Issue #554: the column named, with both of its types, and the two causes (STALE_SHAPE_HINT).
				throw InvalidInputException(
					"%s: the statement's result does not fit the columns declared for it: "
					"%s. Statement: %s. %s",
					bind_data.trusted_function, TrustedShapeMismatch(bind_data.return_types, *stream), statement,
					STALE_SHAPE_HINT);
			}
		} else if (names_differ || !StreamMatchesBoundShape(described, *stream) ||
				   !StreamMatchesDatetime2(bind_data.described_datetime2, *stream)) {
			if (!bind_data.describe_cache_key.empty()) {
				// A table changed behind the catalog's back (`mssql_exec` DDL): every
				// cached shape may read it, so all of them are asked again -- one
				// failed statement per change, not one per shape (review of E2).
				Catalog::GetCatalog(context, Identifier(bind_data.context_name))
					.Cast<MSSQLCatalog>()
					.GetDescribeCache()
					.Clear();
			}
			// The described shape is what the plan was built on; serving rows of
			// another shape would be a silent wrong answer.
			if (bind_data.shape_from_cache) {
				// Its shape was described before, at another statement's bind: the
				// table changed since, behind the catalog (review of #406).
				throw InvalidInputException(
					"mssql_scan: the statement's result shape changed since it was cached: bound (%s), got (%s). A "
					"table it reads was changed outside this catalog (another client, a migration, mssql_exec). Run "
					"the statement again -- its shape is described anew -- or call mssql_invalidate_cache() after "
					"such DDL",
					NamedTypeListToString(bind_data.column_names, described),
					NamedTypeListToString(stream->GetColumnNames(), stream->GetColumnTypes()));
			}
			throw InvalidInputException(
				"mssql_scan: the statement's result shape changed between bind and execution: bound (%s), got (%s)",
				TypeListToString(described), TypeListToString(stream->GetColumnTypes()));
		}
		if (materialize) {
			// The stream is on the ONE connection this statement has to share --
			// the transaction's pinned one, or the pool's only one -- so drain it
			// now, so the next scan or sink of this catalog finds it Idle
			// (issue #239 / #316, issue #380).
			mssql::SpillingRows collection(context, bind_data.return_types);
			DataChunk chunk;
			chunk.Initialize(BufferAllocator::Get(context), bind_data.return_types);  // spec 102 D7: counted
			idx_t total = 0;
			for (;;) {
				chunk.Reset();
				const idx_t rows = stream->FillChunk(chunk);
				if (rows == 0) {
					break;
				}
				if (stream->HasPendingWarnings()) {
					stream->SurfaceWarnings(context);  // the messages: what is held of them is bounded
				}
				collection.Append(chunk);
				total += rows;
			}
			// Drained here, not by Execute: its warnings are logged here too (spec 093 D8 review).
			stream->SurfaceWarnings(context);
			stream.reset();
			result->materialized = collection.Finish();
			result->materialized->InitializeScan(result->materialized_scan);
			MSSQL_FN_DEBUG_LOG(1, "MSSQLScanInitGlobal: materialized %llu row(s), connection released",
							   (unsigned long long)total);
		} else {
			result->result_stream = std::move(stream);
		}
		auto init_ms =
			std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - init_start)
				.count();
		MSSQL_FN_DEBUG_LOG(1, "MSSQLScanInitGlobal: executed at init in %ldms", (long)init_ms);
		return std::move(result);
	}

	// Issue #316: Bind already drained this one and released the connection.
	if (bind_data.materialized) {
		result->materialized_shared = bind_data.materialized;
		result->materialized_shared->InitializeScan(result->materialized_scan);
		MSSQL_FN_DEBUG_LOG(1, "MSSQLScanInitGlobal: serving %llu materialized row(s)",
						   (unsigned long long)result->materialized_shared->Count());
		return std::move(result);
	}

	// Try to retrieve pre-initialized result stream from registry
	// This was created in Bind and avoids executing the query twice
	// Spec 047 / US3: registry lives on MSSQLCatalog (previously process-wide singleton).
	if (!bind_data.result_stream_id.empty()) {
		MSSQL_FN_DEBUG_LOG(1, "MSSQLScanInitGlobal: retrieving result_stream_id=%s",
						   bind_data.result_stream_id.c_str());
		auto &catalog = Catalog::GetCatalog(context, Identifier(bind_data.context_name));
		auto &mssql_catalog = catalog.Cast<MSSQLCatalog>();
		result->result_stream = mssql_catalog.RetrieveStream(bind_data.result_stream_id);
		if (result->result_stream) {
			// COLMETADATA is known, so warn before any rows move -- the drain-end
			// call is missed entirely by a query that stops early (issue #224).
			result->result_stream->SurfaceWarnings(context);
			auto init_end = std::chrono::steady_clock::now();
			auto init_ms = std::chrono::duration_cast<std::chrono::milliseconds>(init_end - init_start).count();
			MSSQL_FN_DEBUG_LOG(1, "MSSQLScanInitGlobal: retrieved from registry in %ldms", (long)init_ms);
			return std::move(result);
		}
		MSSQL_FN_DEBUG_LOG(1, "MSSQLScanInitGlobal: result stream not found in registry, re-executing query");
	}

	// Fallback: re-execute the query (this shouldn't happen normally)
	auto exec_start = std::chrono::steady_clock::now();
	MSSQL_FN_DEBUG_LOG(1, "MSSQLScanInitGlobal: executing query for data...");
	MSSQLQueryExecutor executor(bind_data.context_name);
	result->result_stream = executor.Execute(context, bind_data.execute_sql);
	if (result->result_stream) {
		result->result_stream->SurfaceWarnings(context);
	}
	auto exec_end = std::chrono::steady_clock::now();
	auto exec_ms = std::chrono::duration_cast<std::chrono::milliseconds>(exec_end - exec_start).count();
	MSSQL_FN_DEBUG_LOG(1, "MSSQLScanInitGlobal: query executed in %ldms", (long)exec_ms);

	auto init_end = std::chrono::steady_clock::now();
	auto init_ms = std::chrono::duration_cast<std::chrono::milliseconds>(init_end - init_start).count();
	MSSQL_FN_DEBUG_LOG(1, "MSSQLScanInitGlobal: END (total %ldms)", (long)init_ms);

	return std::move(result);
}

unique_ptr<LocalTableFunctionState> MSSQLScanInitLocal(ExecutionContext &context, TableFunctionInitInput &input,
													   GlobalTableFunctionState *global_state) {
	return make_uniq<MSSQLScanLocalState>();
}

void MSSQLScanFunction(ClientContext &context, TableFunctionInput &data, DataChunk &output) {
	auto &global_state = data.global_state->Cast<MSSQLScanGlobalState>();

	// Issue #316: materialized at Bind, so there is no stream to read. Must come
	// before the `!result_stream` test below, which would report "done" at once.
	if (global_state.materialized_shared) {
		output.Reset();
		global_state.materialized_shared->Scan(global_state.materialized_scan, output);
		if (output.size() == 0) {
			global_state.done = true;
		}
		return;
	}
	// Spec 075 W2: materialized at InitGlobal (in a transaction).
	if (global_state.materialized) {
		output.Reset();
		global_state.materialized->Scan(global_state.materialized_scan, output);
		if (output.size() == 0) {
			global_state.done = true;
		}
		return;
	}

	// Start timing on first call
	if (!global_state.timing_started) {
		global_state.scan_start = std::chrono::steady_clock::now();
		global_state.timing_started = true;
		MSSQL_FN_DEBUG_LOG(1, "MSSQLScanFunction: FIRST CALL - scan started");
	}

	// Check if we're done
	if (global_state.done || !global_state.result_stream) {
		auto scan_end = std::chrono::steady_clock::now();
		auto total_ms =
			std::chrono::duration_cast<std::chrono::milliseconds>(scan_end - global_state.scan_start).count();
		MSSQL_FN_DEBUG_LOG(1, "MSSQLScanFunction: SCAN COMPLETE - total=%ldms", (long)total_ms);
		output.SetChildCardinality(0);
		return;
	}

	// Check for query cancellation (Ctrl+C)
	if (context.IsInterrupted()) {
		global_state.result_stream->Cancel();
		global_state.done = true;
		output.SetChildCardinality(0);
		return;
	}

	// Fill chunk from result stream
	try {
		idx_t rows = global_state.result_stream->FillChunk(output);
		if (rows == 0) {
			global_state.done = true;
			// Surface any warnings
			global_state.result_stream->SurfaceWarnings(context);
		} else if (global_state.result_stream->HasPendingWarnings()) {
			global_state.result_stream->SurfaceWarnings(context);  // as met: a LIMIT may end the scan here
		}
	} catch (const Exception &e) {
		global_state.done = true;
		// The server's own notices about the batch that just failed -- and the ones
		// immediately preceding the failure are the useful ones. Without this they
		// are lost with the stream, which contradicts the rule the mssql_exec path
		// already follows (PR #320 review).
		//
		// Swallowing a throw from here is deliberate: whatever the logger does, it
		// must not replace the exception the caller is waiting for.
		try {
			global_state.result_stream->SurfaceWarnings(context);
		} catch (...) {	 // NOLINT: never mask the original error
		}
		throw;
	}
}

//===----------------------------------------------------------------------===//
// MSSQLCatalogScanBindData Implementation
//===----------------------------------------------------------------------===//

unique_ptr<FunctionData> MSSQLCatalogScanBindData::Copy() const {
	auto result = make_uniq<MSSQLCatalogScanBindData>();
	result->context_name = context_name;
	result->schema_name = schema_name;
	result->table_name = table_name;
	result->all_types = all_types;
	result->all_column_names = all_column_names;
	result->mssql_columns = mssql_columns;
	result->return_types = return_types;
	result->column_names = column_names;
	result->result_stream_id = result_stream_id;
	result->complex_filter_where_clause = complex_filter_where_clause;
	result->complex_filter_params = complex_filter_params;
	result->superset_where_clause = superset_where_clause;
	for (const auto &expr : superset_expressions) {
		result->superset_expressions.push_back(expr->Copy());
	}
	// ORDER BY pushdown fields (Spec 039)
	result->order_by_clause = order_by_clause;
	result->top_n = top_n;
	result->requires_materialization = requires_materialization;
	result->joins_statement = joins_statement;
	// RowId support fields
	result->rowid_requested = rowid_requested;
	result->pk_column_names = pk_column_names;
	result->pk_column_types = pk_column_types;
	result->pk_result_indices = pk_result_indices;
	result->pk_is_composite = pk_is_composite;
	result->rowid_type = rowid_type;
	result->keyless_key = keyless_key;
	// Spec 052 (Option D): copy the table_entry pointer. Lifetime of the
	// underlying entry is guaranteed by MSSQLBindAnchors (per ClientContext,
	// released at QueryEnd); the bind-data copy inherits the same anchor
	// from the originating LookupEntry call.
	result->table_entry = table_entry;
	return std::move(result);
}

bool MSSQLCatalogScanBindData::Equals(const FunctionData &other) const {
	auto &other_data = other.Cast<MSSQLCatalogScanBindData>();
	return context_name == other_data.context_name && schema_name == other_data.schema_name &&
		   table_name == other_data.table_name;
}

//===----------------------------------------------------------------------===//
// mssql_exec Scalar Function Implementation
//===----------------------------------------------------------------------===//

// Bind data for mssql_exec - stores context name (attached database name)
struct MSSQLExecBindData : public FunctionData {
	string context_name;

	MSSQLExecBindData(string context_name_p) : context_name(std::move(context_name_p)) {}

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<MSSQLExecBindData>(context_name);
	}

	bool Equals(const FunctionData &other) const override {
		auto &other_data = other.Cast<MSSQLExecBindData>();
		return context_name == other_data.context_name;
	}
};

// The context-name half of Bind, shared by mssql_exec and mssql_exec_params.
static string BindExecContextName(ClientContext &context, const Expression &argument, const char *function_name) {
	// First argument is the context name (attached database name, must be constant)
	if (argument.HasParameter()) {
		throw InvalidInputException("%s: context_name must be a constant, not a parameter", function_name);
	}
	string context_name;
	if (argument.IsFoldable()) {
		auto context_val = ExpressionExecutor::EvaluateScalar(context, argument);
		context_name = context_val.ToString();
		// Validate the context exists (Spec 047: per-catalog ownership)
		try {
			auto &catalog = Catalog::GetCatalog(context, Identifier(context_name));
			if (catalog.GetCatalogType() != "mssql") {
				throw BinderException(
					"%s: Unknown context '%s'. Attach a database first with: ATTACH '' AS %s (TYPE mssql, SECRET ...)",
					function_name, context_name, context_name);
			}
		} catch (const std::exception &) {
			throw BinderException(
				"%s: Unknown context '%s'. Attach a database first with: ATTACH '' AS %s (TYPE mssql, SECRET ...)",
				function_name, context_name, context_name);
		}
	}
	return context_name;
}

// Bind function for mssql_exec
static duckdb::unique_ptr<duckdb::FunctionData> MSSQLExecBind(duckdb::BindScalarFunctionInput &input) {
	auto &context = input.GetClientContext();
	auto &arguments = input.GetArguments();
	return make_uniq<MSSQLExecBindData>(BindExecContextName(context, *arguments[0], "mssql_exec"));
}

// mssql_exec_params(context, statement, {name: value, ...} [, declarations])
static duckdb::unique_ptr<duckdb::FunctionData> MSSQLExecParamsBind(duckdb::BindScalarFunctionInput &input) {
	auto &context = input.GetClientContext();
	auto &arguments = input.GetArguments();
	if (arguments[2]->GetReturnType().id() != LogicalTypeId::STRUCT) {
		throw BinderException(
			"mssql_exec_params: the parameters must be a STRUCT of name -> value, e.g. {'a': 1, "
			"'b': 'x'}; got %s",
			arguments[2]->GetReturnType().ToString());
	}
	return make_uniq<MSSQLExecBindData>(BindExecContextName(context, *arguments[0], "mssql_exec_params"));
}

// The DDL test for mssql_exec's cache invalidation: mssql::SqlMayChangeSchema
// (query/mssql_ddl_detect.hpp) -- whole-word keywords outside literals,
// delimited identifiers and comments (review of #382).
static bool ExecSqlMayChangeSchema(const string &sql) {
	return mssql::SqlMayChangeSchema(sql);
}

// Run one batch on the named catalog and return the DONE row count: the body
// of mssql_exec, shared with mssql_exec_params. `statement` is the caller's
// text for the DDL heuristic -- for mssql_exec_params the batch wraps it in
// sp_executesql, whose name would otherwise trip the EXEC keyword every time.
static int64_t RunExecBatch(ClientContext &client_context, const string &context_name, const tds::Request &sql,
							const string &statement, const char *function_name) {
	// Get the MSSQL catalog (Spec 047: per-catalog ownership)
	MSSQLCatalog *catalog_ptr = nullptr;
	try {
		auto &raw_catalog = Catalog::GetCatalog(client_context, Identifier(context_name));
		if (raw_catalog.GetCatalogType() != "mssql") {
			throw InvalidInputException("%s: Context '%s' is attached as a non-MSSQL catalog (type: %s)", function_name,
										context_name, raw_catalog.GetCatalogType());
		}
		catalog_ptr = &raw_catalog.Cast<MSSQLCatalog>();
	} catch (const InvalidInputException &) {
		throw;
	} catch (const std::exception &) {
		throw InvalidInputException(
			"%s: Unknown context '%s'. Attach a database first with: ATTACH '' AS %s (TYPE mssql, SECRET "
			"...)",
			function_name, context_name, context_name);
	}
	auto &catalog = *catalog_ptr;
	if (catalog.IsReadOnly()) {
		throw InvalidInputException("Cannot execute %s: catalog '%s' is attached in read-only mode", function_name,
									context_name);
	}

	// Get connection via ConnectionProvider (handles transaction pinning)
	auto connection = ConnectionProvider::GetConnection(client_context, catalog);

	if (!connection) {
		throw IOException("%s: Failed to acquire connection from pool for '%s'", function_name, context_name);
	}

	// Execute the SQL.
	// Honor the mssql_query_timeout setting (in seconds) the same way mssql_scan
	// does — previously mssql_exec used MSSQLSimpleQuery's hardcoded 30s default and
	// dropped long-running server-side queries regardless of the setting (#90/#145).
	// 0 (or negative / absurdly large) means no timeout.
	int query_timeout_s = LoadQueryTimeout(client_context);
	int timeout_ms;
	if (query_timeout_s <= 0 || query_timeout_s > INT_MAX / 1000) {
		timeout_ms = 0;	 // no timeout (wait indefinitely)
	} else {
		timeout_ms = query_timeout_s * 1000;
	}
	try {
		// Only the count is returned, so the rows of a SELECT are passed over (spec 103 D15). PRINT output and
		// RAISERROR below severity 11 -- a procedure's progress notices, most of all -- are logged as they come, those
		// of a batch that fails in the end too: that is exactly when they are worth reading.
		mssql::StatementMemory memory(BufferManager::GetBufferManager(client_context).GetBufferAllocator(),
									  context_name);
		MSSQLSimpleQuery::CountOptions options;
		options.timeout_ms = timeout_ms;
		options.on_info = [&](const tds::TdsInfo &info) { LogTdsInfo(client_context, info); };
		options.on_wait = [&]() {
			if (client_context.IsInterrupted()) {
				throw InterruptException();
			}
		};
		options.memory = &memory;
		auto query_result = MSSQLSimpleQuery::ExecuteForCount(*connection, sql, options);

		// Release connection via ConnectionProvider (no-op if in transaction)
		ConnectionProvider::ReleaseConnection(client_context, catalog, std::move(connection));

		if (!query_result.success) {
			throw InvalidInputException("MSSQL execution error: %s", query_result.DescribeError());
		}

		// Issue #151: raw DDL run through mssql_exec() bypasses the catalog metadata
		// cache. If the statement may have changed schema, invalidate the cache so a
		// subsequent CREATE TABLE IF NOT EXISTS / read sees the real server-side state
		// instead of a stale cached entry (which caused "Invalid object name" after a
		// raw DROP followed by CREATE ... IF NOT EXISTS). InvalidateMetadataCache() is
		// the lazy path: it marks the metadata cache stale AND invalidates each schema's
		// table set (evicting bound table entries), with reload deferred to next access.
		// Gated by mssql_exec_invalidate_cache, which defaults to FALSE (like the Postgres
		// extension's postgres_execute): by default the caller invalidates manually via
		// mssql_invalidate_cache(); set the flag true to auto-invalidate here.
		if (ExecSqlMayChangeSchema(statement)) {
			if (LoadExecInvalidateCache(client_context)) {
				catalog.InvalidateMetadataCache();
				catalog.NoteTransactionChange(client_context);
			} else {
				// Review of #382: the shared cache is the caller's to invalidate
				// (the setting's contract), but inside a transaction the
				// transaction's own lookups must not keep trusting it -- the
				// pinned connection now sees DDL the shared cache does not, and
				// what it loads would be published into the shared cache.
				catalog.NoteTransactionChangeLocally(client_context);
			}
		}

		// Return affected row count from DONE token
		// For DML operations (INSERT/UPDATE/DELETE), this is the number of affected rows
		// For DDL and SELECT statements, this may be 0
		return query_result.rows_affected;

	} catch (...) {
		// Release connection on error
		ConnectionProvider::ReleaseConnection(client_context, catalog, std::move(connection));
		throw;
	}
}

// Execute function for mssql_exec
static void MSSQLExecExecute(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &bind_data = state.expr.Cast<BoundFunctionExpression>().BindInfo()->Cast<MSSQLExecBindData>();
	// One run per row, as mssql_exec_params runs. UnaryExecutor ran a constant input once and
	// broadcast the count, so `SELECT mssql_exec('db', 'INSERT …') FROM range(3)` inserted one
	// row (measured); and the context name came from row 0 whatever the row.
	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto out = FlatVector::GetDataMutable<int64_t>(result);
	auto &validity = FlatVector::ValidityMutable(result);
	for (idx_t i = 0; i < args.size(); i++) {
		Value context_val = args.data[0].GetValue(i);
		Value sql_val = args.data[1].GetValue(i);
		if (sql_val.IsNull() || (bind_data.context_name.empty() && context_val.IsNull())) {
			validity.SetInvalid(i);
			continue;
		}
		const string context_name = bind_data.context_name.empty() ? context_val.ToString() : bind_data.context_name;
		const string sql = sql_val.ToString();
		MSSQL_FN_DEBUG_LOG(1, "mssql_exec: context=%s, sql=%s", context_name.c_str(), sql.c_str());
		out[i] = RunExecBatch(state.GetContext(), context_name, sql, sql, "mssql_exec");
	}
}

ScalarFunction MSSQLExecScalarFunction::GetFunction() {
	ScalarFunction func(NAME, {LogicalType::VARCHAR, LogicalType::VARCHAR}, LogicalType::BIGINT, MSSQLExecExecute,
						MSSQLExecBind);
	func.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	// Side-effecting (runs T-SQL on the server): VOLATILE stops the optimizer
	// from constant-folding the call at plan time or caching it per row. It does
	// not keep an UNUSED call: DuckDB drops a projection nothing reads, volatile or
	// not (remove_unused_columns.cpp checks volatility for windows only), so under
	// `SELECT count(*) FROM (SELECT mssql_exec(…) …)` the statement never runs.
	// Documented on the function; no DuckDB patch (owner's rule).
	func.SetVolatile();
	func.SetFallible();
	return func;
}

// Execute function for mssql_exec_params: one server round trip per row, the
// values rendered into a DECLARE block ahead of sp_executesql (see
// query/mssql_sql_params.hpp for why not `@p = <literal>`).
static void MSSQLExecParamsExecute(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &bind_data = state.expr.Cast<BoundFunctionExpression>().BindInfo()->Cast<MSSQLExecBindData>();
	auto &client_context = state.GetContext();
	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto out = FlatVector::GetDataMutable<int64_t>(result);
	auto &validity = FlatVector::ValidityMutable(result);
	const bool has_declarations = args.ColumnCount() > 3;
	for (idx_t i = 0; i < args.size(); i++) {
		Value context_val = args.data[0].GetValue(i);
		Value sql_val = args.data[1].GetValue(i);
		Value params_val = args.data[2].GetValue(i);
		Value decl_val = has_declarations ? args.data[3].GetValue(i) : Value();
		if (context_val.IsNull() || sql_val.IsNull()) {
			validity.SetInvalid(i);
			continue;
		}
		string context_name = bind_data.context_name.empty() ? context_val.ToString() : bind_data.context_name;
		string statement = sql_val.ToString();
		auto params = mssql::BuildSqlParams(params_val, decl_val.IsNull() ? string() : decl_val.ToString());
		// Spec 083: an RPC call of sp_executesql, the values bound as typed
		// parameters -- no outer batch for the server to compile per row.
		const tds::Request batch = params.ExecuteSqlRequest(statement);
		MSSQL_FN_DEBUG_LOG(1, "mssql_exec_params: context=%s, batch=%s", context_name.c_str(), batch.sql.c_str());
		out[i] = RunExecBatch(client_context, context_name, batch, statement, "mssql_exec_params");
	}
}

void RegisterMSSQLExecFunction(ExtensionLoader &loader) {
	mssql::RegisterDocumentedFunction(
		loader, {MSSQLExecScalarFunction::GetFunction()},
		{{"context", "sql"},
		 "Runs a T-SQL statement or batch on an attached SQL Server database and returns the number of rows it "
		 "affected. It runs once per row of the query that calls it, and only when its result is used: DuckDB "
		 "drops a column nothing reads, so `SELECT count(*) FROM (SELECT mssql_exec(…) …)` runs nothing.",
		 {"mssql_exec('db', 'CREATE TABLE dbo.notes (id int PRIMARY KEY, body nvarchar(200))')"},
		 {"query"}});

	// mssql_exec_params(context, statement, STRUCT [, declarations]) -> BIGINT
	vector<ScalarFunction> params_overloads;
	for (int with_declarations = 0; with_declarations < 2; with_declarations++) {
		vector<LogicalType> arguments{LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::ANY};
		if (with_declarations) {
			arguments.push_back(LogicalType::VARCHAR);
		}
		ScalarFunction f("mssql_exec_params", arguments, LogicalType::BIGINT, MSSQLExecParamsExecute,
						 MSSQLExecParamsBind);
		f.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
		f.SetVolatile();
		f.SetFallible();
		params_overloads.push_back(f);
	}
	mssql::RegisterDocumentedFunction(
		loader, std::move(params_overloads),
		{{"context", "statement", "params", "declarations"},
		 "Runs a parameterised T-SQL statement once per row and returns the rows affected: each field of the params "
		 "STRUCT becomes an @-parameter of an sp_executesql call, declared from its DuckDB type or by the optional "
		 "declarations list, so the server compiles the statement once.",
		 {"mssql_exec_params('db', 'INSERT INTO dbo.notes (id, body) VALUES (@id, @body)', {'id': 1, 'body': "
		  "'hello'})"},
		 {"query"}});
}

//===----------------------------------------------------------------------===//
// Registration
//===----------------------------------------------------------------------===//

// EXPLAIN shows the statement a scan sends -- for spec 079 the review lever:
// what the rewriter pushed is readable in the plan.
static InsertionOrderPreservingMap<string> MSSQLScanToString(TableFunctionToStringInput &input) {
	InsertionOrderPreservingMap<string> result;
	if (input.bind_data) {
		auto &bind_data = input.bind_data->Cast<MSSQLScanBindData>();
		result["Database"] = bind_data.context_name;
		result["Query"] = bind_data.query;
		if (!bind_data.trusted_function.empty()) {
			result["Shape"] = "given (columns :=)";
		}
	}
	return result;
}

void RegisterMSSQLFunctions(ExtensionLoader &loader) {
	// mssql_scan(context_name VARCHAR, query VARCHAR)
	// -> dynamic return schema based on query result columns
	TableFunction mssql_scan("mssql_scan", {LogicalType::VARCHAR, LogicalType::VARCHAR}, MSSQLScanFunction,
							 MSSQLScanBind, MSSQLScanInitGlobal, MSSQLScanInitLocal);
	// Spec 075: `prepared := true` compiles once via sp_prepare instead of
	// describing at bind and compiling again at execution.
	mssql_scan.GetSignature().AddKeywordOnly("prepared", LogicalType::BOOLEAN, Value::BOOLEAN(false));
	mssql_scan.to_string = MSSQLScanToString;
	mssql_scan.GetSignature().AddKeywordOnly("column_types", LogicalType::LIST(LogicalType::VARCHAR),
											 Value(LogicalType::LIST(LogicalType::VARCHAR)));
	mssql::RegisterDocumentedFunction(
		loader, TableFunctionSet(mssql_scan),
		{{},
		 "Runs a T-SQL query on an attached SQL Server database and returns its result set. The shape is described "
		 "at bind time without running the query; prepared := true compiles it once with sp_prepare instead.",
		 {"SELECT * FROM mssql_scan('db', 'SELECT TOP 10 name, create_date FROM sys.tables')"},
		 {"query"}});

	// mssql_scan_params(context, statement, STRUCT [, declarations], prepared := false)
	TableFunctionSet scan_params("mssql_scan_params");
	for (int with_declarations = 0; with_declarations < 2; with_declarations++) {
		vector<LogicalType> arguments{LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::ANY};
		if (with_declarations) {
			arguments.push_back(LogicalType::VARCHAR);
		}
		TableFunction f("mssql_scan_params", arguments, MSSQLScanFunction, MSSQLScanParamsBind, MSSQLScanInitGlobal,
						MSSQLScanInitLocal);
		f.GetSignature().AddKeywordOnly("prepared", LogicalType::BOOLEAN, Value::BOOLEAN(false));
		f.to_string = MSSQLScanToString;
		f.GetSignature().AddKeywordOnly("column_types", LogicalType::LIST(LogicalType::VARCHAR),
										Value(LogicalType::LIST(LogicalType::VARCHAR)));
		scan_params.AddFunction(f);
	}
	mssql::RegisterDocumentedFunction(
		loader, std::move(scan_params),
		{{},
		 "mssql_scan with parameters: each field of the STRUCT becomes an @-parameter of an sp_executesql call, "
		 "declared from its DuckDB type or by the optional declarations list, so one server plan serves every call.",
		 {"SELECT * FROM mssql_scan_params('db', 'SELECT name FROM sys.objects WHERE object_id > @id', {'id': 100})",
		  "SELECT * FROM mssql_scan_params('db', 'SELECT name FROM sys.objects WHERE create_date > @since', "
		  "{'since': TIMESTAMP '2024-01-01'}, '@since datetime')"},
		 {"query"}});

	// Spec 081: the same two with the result's shape given, not described.
	TableFunction scan_unsafe("mssql_scan_unsafe", {LogicalType::VARCHAR, LogicalType::VARCHAR}, MSSQLScanFunction,
							  MSSQLScanUnsafeBind, MSSQLScanInitGlobal, MSSQLScanInitLocal);
	scan_unsafe.GetSignature().AddKeywordOnly("columns", LogicalType::ANY);
	scan_unsafe.to_string = MSSQLScanToString;
	mssql::RegisterDocumentedFunction(
		loader, TableFunctionSet(scan_unsafe),
		{{},
		 "mssql_scan with the result's shape given instead of described: columns := {'name': 'TYPE', ...} is "
		 "returned at bind without asking the server (no connection, no describe), and the rows are checked "
		 "against it when the query runs. The caller vouches for the shape; a stream that does not fit it fails. "
		 "Types are read as by the catalog: tinyint UTINYINT, datetime2(7) TIMESTAMP_NS, geometry / geography "
		 "GEOMETRY (decoded on the client, or the catalog's geometry_as), a GEOMETRY from varbinary as WKB "
		 "(STAsBinary()).",
		 {"SELECT * FROM mssql_scan_unsafe('db', 'SELECT object_id, name FROM sys.objects', "
		  "columns := {'object_id': 'INTEGER', 'name': 'VARCHAR'})"},
		 {"query"}});

	TableFunctionSet scan_params_unsafe("mssql_scan_params_unsafe");
	for (int with_declarations = 0; with_declarations < 2; with_declarations++) {
		vector<LogicalType> arguments{LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::ANY};
		if (with_declarations) {
			arguments.push_back(LogicalType::VARCHAR);
		}
		TableFunction f("mssql_scan_params_unsafe", arguments, MSSQLScanFunction, MSSQLScanParamsUnsafeBind,
						MSSQLScanInitGlobal, MSSQLScanInitLocal);
		f.GetSignature().AddKeywordOnly("columns", LogicalType::ANY);
		f.to_string = MSSQLScanToString;
		scan_params_unsafe.AddFunction(f);
	}
	mssql::RegisterDocumentedFunction(
		loader, std::move(scan_params_unsafe),
		{{},
		 "mssql_scan_params with the result's shape given instead of described (columns := {'name': 'TYPE', "
		 "...}): nothing is asked of the server at bind, and the rows are checked against the shape when the "
		 "statement runs.",
		 {"SELECT * FROM mssql_scan_params_unsafe('db', 'SELECT name FROM sys.objects WHERE object_id > @id', "
		  "{'id': 100}, columns := {'name': 'VARCHAR'})"},
		 {"query"}});
}

}  // namespace duckdb
