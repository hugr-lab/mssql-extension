#include "catalog/mssql_catalog.hpp"
#include "query/mssql_query_hints.hpp"

#include "catalog/mssql_catalog_debug.hpp"
#include "catalog/mssql_table_entry.hpp"
#include "connection/mssql_settings.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/parser/expression/case_expression.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/query_node/insert_query_node.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/result_modifier.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "pushdown/mssql_pushdown_resolution.hpp"
#include "pushdown/mssql_query_tree.hpp"
#include "pushdown/mssql_sql_writer.hpp"

namespace duckdb {

using mssql::CollectPushdownTables;
using mssql::ExtendScope;
using mssql::HoldsDmlCte;
using mssql::IsSetOperationChild;
using mssql::KeepsChildSelectLists;
using mssql::MayRepeatOutputNames;
using mssql::NamesScopeTable;
using mssql::NoteOriginalTableName;
using mssql::RestoreTableNames;
using mssql::SelectStarFrom;
using mssql::VisitNode;
using mssql::WrittenName;
using mssql::WrittenUnqualified;
using mssql::WrittenUnqualifiedProbe;

// The schema a pushed statement's base table is in. No schema means the
// default schema, where the rewriter's own lookup of `main` was answered
// (LookupSchema) -- never "any schema": after the strip `db.t` and `db.s2.t`
// would otherwise both match the newest note named `t`. Before the rewriter
// strips the catalog (the dry run), `db.t` parses as schema.name with no
// catalog, so a "schema" equal to this catalog's name is the catalog; after the
// strip (RemoteExecute), and whenever a catalog is written too (`db.db.t`), a
// schema is a real one.
string MSSQLCatalog::PushdownSchemaOf(const BaseTableRef &ref, bool stripped) const {
	const auto &name = ref.GetQualifiedName();
	auto schema = name.Schema().GetIdentifierName();
	if (schema.empty()) {
		return default_schema_;
	}
	if (!stripped && name.Catalog().empty() && StringUtil::CIEquals(schema, GetName().GetIdentifierName())) {
		return default_schema_;
	}
	return schema;
}

// An unqualified `t` binds through the session's search path (`USE db.sales`),
// but the rewriter looks it up in schema `main`, which LookupSchema answers
// with the default schema -- so pushing it could read `dbo.t` where the binder
// reads `sales.t` (measured before this check). Pushed only when every search
// path entry of this catalog is its default schema.
bool MSSQLCatalog::SearchPathIsDefaultSchema(ClientContext &context) const {
	for (auto &entry : ClientData::Get(context).catalog_search_path->Get()) {
		if (!StringUtil::CIEquals(entry.GetCatalog().GetIdentifierName(), GetName().GetIdentifierName())) {
			continue;
		}
		const auto &schema = entry.GetSchema().GetIdentifierName();
		if (!schema.empty() && schema != default_schema_ && schema != DEFAULT_SCHEMA) {
			return false;
		}
	}
	return true;
}

// A name the query wrote without a schema: `t`, and `db.t` too -- DuckDB's
// binder reads both through the catalog's search-path entry (`USE db.sales`
// makes `db.t` sales.t; measured in the E1 review, where `db.t` read dbo.t).
bool MSSQLCatalog::WrittenWithoutSchema(const BaseTableRef &ref) const {
	auto &name = WrittenName(ref);
	return name.Schema().empty() || (name.Catalog().empty() && StringUtil::CIEquals(name.Schema().GetIdentifierName(),
																					GetName().GetIdentifierName()));
}

// The table a pushed base-table reference names. With a context (RemoteExecute)
// it is looked up through this catalog like any binder lookup, so the kept run
// never depends on what the thread noted; without one (the SupportsPushdown
// hooks get none) it is the entry the rewriter's own lookup just noted.
MSSQLCatalog::PushdownTable MSSQLCatalog::ResolvePushdownTable(const BaseTableRef &ref,
															   optional_ptr<ClientContext> context) {
	PushdownTable result;
	const auto schema = PushdownSchemaOf(ref, context != nullptr);
	const auto &name = ref.Table().GetIdentifierName();
	if (context) {
		// As below: a name without a schema is this catalog's default schema
		// only when the search path says so. Asked by the name the query wrote
		// -- the rewriter has stripped the catalog by now.
		if (WrittenWithoutSchema(ref) && !SearchPathIsDefaultSchema(*context)) {
			return result;
		}
		auto entry = GetEntry(*context, CatalogType::TABLE_ENTRY, Identifier(schema), Identifier(name),
							  OnEntryNotFound::RETURN_NULL);
		if (!entry && schema == DEFAULT_SCHEMA) {
			entry = GetEntry(*context, CatalogType::TABLE_ENTRY, Identifier(default_schema_), Identifier(name),
							 OnEntryNotFound::RETURN_NULL);
		}
		if (entry) {
			result.entry = &entry->Cast<MSSQLTableEntry>();
			result.context = context.get();
		}
		return result;
	}
	auto resolved = mssql::FindResolvedTable(*this, schema, name);
	if (!resolved && schema == DEFAULT_SCHEMA) {
		// `db.main.t`: the rewriter's lookup of `main` was answered with the
		// default schema (LookupSchema), so that is what was noted.
		resolved = mssql::FindResolvedTable(*this, default_schema_, name);
	}
	if (resolved && WrittenWithoutSchema(ref) && !SearchPathIsDefaultSchema(*resolved.context)) {
		return result;
	}
	if (resolved) {
		result.entry = resolved.entry.get();
		result.context = resolved.context.get();
		result.keep_entry = resolved.entry;
		result.keep_context = resolved.context;
	}
	return result;
}

bool MSSQLCatalog::Supports(RemoteCapability capability) const {
	switch (capability) {
	case RemoteCapability::IS_REMOTE:
	case RemoteCapability::EXECUTE_QUERY_NODE:
		return true;
	default:
		return false;
	}
}

bool MSSQLCatalog::RemotePushdownOn(ClientContext &context) const {
	Value session;
	if (MSSQLSessionSetting(context, "mssql_remote_pushdown", session)) {
		return BooleanValue::Get(session);
	}
	if (startup_.remote_pushdown >= 0) {
		return startup_.remote_pushdown == 1;
	}
	return BooleanValue::Get(MSSQLGlobalSetting(context, "mssql_remote_pushdown"));
}

int64_t MSSQLCatalog::Maxdop(ClientContext &context) {
	int64_t maxdop;
	Value session;
	if (MSSQLSessionSetting(context, "mssql_maxdop", session)) {
		maxdop = BigIntValue::Get(session);
	} else if (startup_.maxdop >= 0) {
		maxdop = startup_.maxdop;
	} else {
		maxdop = BigIntValue::Get(MSSQLGlobalSetting(context, "mssql_maxdop"));
	}
	if (maxdop <= 0) {
		return 0;
	}
	// Only where the hint is documented (mssql::MaxdopSupportOf): never on Fabric's Warehouse / Synapse, whatever the
	// session set -- a SET for a SQL Server catalog must not reach a Fabric one attached beside it (review of #801).
	// The host test (or mssql_test_dml_platform) places those first; any other server by its EngineEdition, read at
	// ATTACH or on the first connection after it (MSSQLServerProperties). Not read, it takes no hint.
	const auto edition = mssql::EngineEditionOf(server_properties_->engine_edition.load());
	// Why it is not sent, each reason WARNed once per catalog: a server unread now may read as Fabric later.
	enum MaxdopWarning : uint8_t { NOT_TAKEN = 1, NOT_READ = 2 };
	MaxdopWarning reason = NOT_TAKEN;
	string why;
	const auto platform = GetDmlCapabilities().platform;
	if (platform == mssql::DmlPlatform::Fabric) {
		// EngineEdition 11 under an alias takes Fabric's forms (DmlCapabilities::Resolve) and may be Synapse
		// serverless: named as it reports.
		why =
			"this is " + string(PlatformFromEngineEdition() ? mssql::EngineEditionName(edition)
															: "a Microsoft Fabric Warehouse or SQL analytics endpoint");
	} else if (platform == mssql::DmlPlatform::Synapse) {
		why = "this is Azure Synapse";
	} else if (mssql::MaxdopSupportOf(edition) == mssql::MaxdopSupport::TAKEN) {
		return maxdop;
	} else if (edition != mssql::EngineEdition::UNKNOWN) {
		why = "this is " + string(mssql::EngineEditionName(edition));
	} else {
		// Not "not read yet" against "its read failed": the factory clears read_on_connect before its read ends, and
		// a planned UPDATE / DELETE / MERGE reads it too (EnsureServerProperties), so neither would be sure (review).
		reason = NOT_READ;
		why =
			"the server's EngineEdition is not known: the ATTACH did not read it. The first connection the pool "
			"opens after the ATTACH reads it, and so does an UPDATE / DELETE / MERGE planned on the catalog";
	}
	// Claimed only where the log takes it: a log turned on later still says it.
	if (Logger::Get(context).ShouldLog(DefaultLogType::NAME, LogLevel::LOG_WARNING) &&
		!(maxdop_warnings_logged_.fetch_or(reason, std::memory_order_relaxed) & reason)) {
		DUCKDB_LOG_WARNING(context,
						   "mssql %s: mssql_maxdop = %lld not sent: OPTION (MAXDOP n) is documented for SQL Server, "
						   "Azure SQL Database, Managed Instance and a SQL database in Fabric only, and %s",
						   GetName().GetIdentifierName(), static_cast<long long>(maxdop), why);
	}
	return 0;
}

// Spec 079 D1: the expression overload is asked only about constructs that
// reference no catalog (a constant, a function of constants). They are judged
// where they are used -- the node writer knows the column a constant is
// compared with and declares it from that column -- so here they pass, and
// the node's dry run below is the one answer.
bool MSSQLCatalog::SupportsPushdown(const ParsedExpression &expression) {
	MSSQL_CATALOG_DEBUG_LOG(2, "SupportsPushdown(expression %s)", expression.ToString().c_str());
	return true;
}

// A base table this catalog resolved on this thread (the rewriter's own
// lookup just did it), or a join -- whose tables the rewriter has already
// asked about, and which the node's dry run renders or refuses as a whole --
// or a subquery (PR E1: its node is asked on its own, and RemoteExecute can
// push it as a part of a node that does not go whole).
bool MSSQLCatalog::SupportsPushdown(const TableRef &ref) {
	if (ref.type == TableReferenceType::JOIN || ref.type == TableReferenceType::SUBQUERY) {
		// The node's dry run renders or refuses it as a whole (PR E1).
		MSSQL_CATALOG_DEBUG_LOG(2, "SupportsPushdown(table ref %s): a join / subquery", ref.ToString().c_str());
		return true;
	}
	if (ref.type == TableReferenceType::BASE_TABLE) {
		NoteOriginalTableName(ref.Cast<BaseTableRef>());
		auto resolved = ResolvePushdownTable(ref.Cast<BaseTableRef>(), nullptr);
		auto entry = resolved.entry;
		MSSQL_CATALOG_DEBUG_LOG(
			2, "SupportsPushdown(table ref %s): resolved %s", ref.ToString().c_str(),
			entry ? (entry->schema.name.GetIdentifierName() + "." + entry->name.GetIdentifierName()).c_str()
				  : "(nothing)");
		// An unqualified name no noted table answers: a CTE's (the rewriter asks
		// about a CTE reference when its body is this catalog's), or a table
		// the search path finds in a schema other than the default one. The
		// writer refuses both, and a node handed back binds the name as the
		// query wrote it (RestoreTableNames).
		const auto &qualified = ref.Cast<BaseTableRef>().GetQualifiedName();
		return entry != nullptr || (qualified.Catalog().empty() && qualified.Schema().empty());
	}
	MSSQL_CATALOG_DEBUG_LOG(2, "SupportsPushdown(table ref %s): not a base table", ref.ToString().c_str());
	return false;
}

bool MSSQLCatalog::WritePushdown(const QueryNode &node, mssql::WrittenQuery &out, string &why,
								 optional_ptr<ClientContext> context) {
	if (node.type != QueryNodeType::SELECT_NODE && node.type != QueryNodeType::SET_OPERATION_NODE) {
		why = "not a SELECT";
		return false;
	}
	return WriteResolved(node, out, why, context, false);
}

// Spec 080 D1: everything that decides whether an UPDATE / DELETE goes to the
// server whole is decided here, in the dry run -- RemoteExecute cannot hand a
// DML node back.
bool MSSQLCatalog::WriteDmlPushdown(const QueryNode &node, mssql::WrittenQuery &out, string &why,
									optional_ptr<ClientContext> context) {
	if (node.type != QueryNodeType::UPDATE_QUERY_NODE && node.type != QueryNodeType::DELETE_QUERY_NODE &&
		node.type != QueryNodeType::INSERT_QUERY_NODE && node.type != QueryNodeType::MERGE_QUERY_NODE) {
		why = "not an UPDATE / DELETE / INSERT / MERGE";
		return false;
	}
	if (IsReadOnly()) {
		// Declined, not thrown (CheckWriteAccess throws): the shipped path then
		// refuses the statement with its own message.
		why = "the catalog is read-only";
		return false;
	}
	if (GetDmlCapabilities().IsSynapse()) {
		why = "Synapse: its DML keeps the shipped path (UPDATE / DELETE refused, NOT ENFORCED keys)";
		return false;
	}
	return WriteResolved(node, out, why, context, true);
}

bool MSSQLCatalog::WriteResolved(const QueryNode &node, mssql::WrittenQuery &out, string &why,
								 optional_ptr<ClientContext> context, bool dml) {
	// Every base table the node names -- its FROM's, a derived table's, a
	// subquery expression's (PR E1) -- resolved before the writer runs and
	// held until it is done. What the writer has no form for it refuses.
	vector<const BaseTableRef *> refs;
	// An INSERT's target is a name, not a reference in the tree (PR 3d).
	BaseTableRef insert_target;
	if (node.type == QueryNodeType::INSERT_QUERY_NODE) {
		insert_target.SetQualifiedName(node.Cast<InsertQueryNode>().qualified_name);
		refs.push_back(&insert_target);
	}
	CollectPushdownTables(node, refs);
	if (refs.empty()) {
		why = "no FROM";
		return false;
	}
	vector<PushdownTable> resolved;
	// The types each entry reports, not recomputed: a SET of
	// mssql_catalog_native_types since the entry was built must not make the
	// pushed column differ from the catalog's.
	vector<vector<LogicalType>> types(refs.size());
	for (idx_t i = 0; i < refs.size(); i++) {
		resolved.push_back(ResolvePushdownTable(*refs[i], context));
		if (!resolved.back().entry) {
			why = "table " + refs[i]->Table().GetIdentifierName() + " did not resolve in this catalog";
			// An unqualified name: a CTE of a node around this one, asked about on
			// its own (the rewriter asks about every nested node; PR E1).
			out.refers_outside = WrittenUnqualified(*refs[i]);
			return false;
		}
		for (auto &column : resolved.back().entry->GetColumns().Logical()) {
			types[i].push_back(column.Type());
		}
	}
	// D6, revised 2026-12-17: whether this session's statements go at all -- its own SET, else the ATTACH option,
	// else SET GLOBAL -- decided in the dry run only: the kept run cannot hand a DML back.
	if (!context && !RemotePushdownOn(*resolved[0].context)) {
		why =
			"remote pushdown is off (this session's mssql_remote_pushdown, else the remote_pushdown ATTACH option, "
			"else SET GLOBAL)";
		return false;
	}
	// The session's settings are the context's: RemoteExecute's own, or, for
	// the context-free hooks, the one that resolved the tables.
	auto options = mssql::SQLWriterOptions::FromContext(*resolved[0].context);
	options.context = resolved[0].context;
	options.spatial_validate = SpatialValidateOption();
	options.utf8_on_wire = UTF8SupportObserved() == Utf8Support::Granted;
	options.client_transcode = ClientTranscode();
	options.offset_fetch = !GetDmlCapabilities().IsSynapse();
	options.utf8_collations = GetDmlCapabilities().utf8_collations;
	if (dml) {
		// Read per rewrite (D5; GLOBAL scope), in the dry run only: the kept run
		// cannot hand a DML back, so a SET between the two must not turn an
		// approved statement into an error.
		if (!context && !LoadDmlPushdown(*resolved[0].context)) {
			why = "mssql_dml_pushdown is off";
			return false;
		}
		options.dml_from_join = GetDmlCapabilities().update_from_join;
		options.merge = GetDmlCapabilities().merge;
		// No datetimeoffset year bounds, which the kept run could compute otherwise
		// (SQLWriterOptions::session_zone_dates).
		options.session_zone_dates = false;
	} else {
		// The ORDER BY rule: a SELECT's own ORDER BY that the server would order otherwise is DuckDB's, above the
		// vehicle (WrittenQuery::sorted_in_duckdb; VehicleNodeFor).
		options.sort_in_duckdb = true;
		// Spec 094 P1b: the scan's answer (mssql::VectorDistancePushdown) for a statement pushed whole.
		options.vector_distances = LoadVectorPushdown(*resolved[0].context) && ReadsVectorBytes();
	}
	// Spec 094 P2b: a spatial predicate as the server's method, in a SELECT and a DML pushed whole alike.
	options.spatial_predicates = LoadSpatialPushdown(*resolved[0].context);
	mssql::SQLWriter writer(options, [&](const BaseTableRef &ref, mssql::WriterTable &table) {
		for (idx_t i = 0; i < refs.size(); i++) {
			if (refs[i] != &ref) {
				continue;
			}
			auto &entry = *resolved[i].entry;
			table.schema = entry.schema.name.GetIdentifierName();
			table.name = entry.name.GetIdentifierName();
			table.columns = &entry.GetMSSQLColumns();
			table.types = &types[i];
			// The count the planner gets (GetStorageInfo's fast path): the
			// statistics cache, else the one loaded with the entry -- no round
			// trip either way. Both can be stale; the planner's estimate is too.
			idx_t cached = 0;
			table.approx_rows = GetStatisticsProvider().TryGetCachedRowCount(
									table.schema, table.name, LoadStatisticsCacheTTL(*resolved[i].context), cached,
									/*exempt_catalog_sourced=*/true)
									? cached
									: entry.GetApproxRowCount();
			table.size_known = entry.GetObjectType() != MSSQLObjectType::VIEW;
			table.is_view = entry.GetObjectType() == MSSQLObjectType::VIEW;
			auto key = entry.LoadedPrimaryKeyInfo();
			if (key && key->exists) {
				for (auto &column : key->columns) {
					table.unique_key.push_back(column.name);
				}
			}
			return true;
		}
		return false;
	});
	writer.SetWrittenUnqualified(WrittenUnqualified);
	bool written;
	if (node.type == QueryNodeType::INSERT_QUERY_NODE) {
		written = writer.WriteInsert(node, insert_target, out, why);
	} else {
		written = dml ? writer.WriteDml(node, out, why) : writer.Write(node, out, why);
	}
	if (written && context) {
		// mssql_maxdop on the statement as sent (the kept run), each pushed part its own statement.
		out.statement = mssql::WithMaxdop(out.statement, Maxdop(*context));
	}
	return written;
}

// The dry run (D1): renderability only. Whether the node gains anything over
// the catalog scan is RemoteExecute's question, not this one: the rewriter
// asks this hook about every NESTED node too (a subquery, a CTE body, a set
// operation's child) and a refusal there poisons the whole statement, so a
// plain `SELECT … WHERE` inside a subquery must answer yes (PR E1).
bool MSSQLCatalog::SupportsPushdown(const QueryNode &node) {
	mssql::WrittenQuery written;
	string why;
	// D6: off for this session -- before any branch below answers yes without resolving a table of its own (a node
	// naming only a CTE of an enclosing scope, review of #801). The context is the one that resolved this catalog's
	// tables for the statement; WriteResolved checks again with the tables' own.
	auto resolving = mssql::LastResolvingContext(*this);
	if (resolving && !RemotePushdownOn(*resolving)) {
		MSSQL_CATALOG_DEBUG_LOG(1, "SupportsPushdown(node %s): no: remote pushdown is off", node.ToString().c_str());
		return false;
	}
	if (node.type == QueryNodeType::UPDATE_QUERY_NODE || node.type == QueryNodeType::DELETE_QUERY_NODE ||
		node.type == QueryNodeType::INSERT_QUERY_NODE || node.type == QueryNodeType::MERGE_QUERY_NODE) {
		// Spec 080 D1: whole, or the shipped path -- never in parts (a refused
		// INSERT keeps the rewriter's own fallback: its SELECT pushed alone).
		if ((node.type == QueryNodeType::INSERT_QUERY_NODE || node.type == QueryNodeType::MERGE_QUERY_NODE) &&
			HoldsDmlCte(node)) {
			return false;
		}
		const bool pushed = WriteDmlPushdown(node, written, why);
		MSSQL_CATALOG_DEBUG_LOG(1, "SupportsPushdown(DML node %s): %s", node.ToString().c_str(),
								pushed ? written.statement.c_str() : ("no: " + why).c_str());
		return pushed;
	}
	if (mssql::HoldsDmlCte(node)) {
		// `WITH c AS (UPDATE …) SELECT …`: the writer cannot render the body,
		// and the node handed back would put the DML in a subquery (D1).
		MSSQL_CATALOG_DEBUG_LOG(1, "SupportsPushdown(query node %s): no: it holds a DML CTE body",
								node.ToString().c_str());
		return false;
	}
	if (WritePushdown(node, written, why)) {
		MSSQL_CATALOG_DEBUG_LOG(1, "SupportsPushdown(query node %s): %s", node.ToString().c_str(),
								written.statement.c_str());
		return true;
	}
	if (written.refers_outside &&
		(node.type == QueryNodeType::SELECT_NODE || node.type == QueryNodeType::SET_OPERATION_NODE) &&
		!MayRepeatOutputNames(node)) {
		// A correlated subquery, asked about on its own: a no would keep the
		// statement around it from being pushed whole. RemoteExecute renders it
		// with that statement, or hands it back.
		MSSQL_CATALOG_DEBUG_LOG(1, "SupportsPushdown(query node %s): refers outside (%s)", node.ToString().c_str(),
								why.c_str());
		return true;
	}
	// Not as a whole -- but RemoteExecute can still push its nested parts, of
	// a query (never of an INSERT / UPDATE / DELETE / MERGE, which it would
	// turn into a SELECT).
	if ((node.type == QueryNodeType::SELECT_NODE || node.type == QueryNodeType::SET_OPERATION_NODE) &&
		!MayRepeatOutputNames(node) && HasPushablePart(node, {})) {
		MSSQL_CATALOG_DEBUG_LOG(1, "SupportsPushdown(query node %s): parts (%s)", node.ToString().c_str(), why.c_str());
		return true;
	}
	MSSQL_CATALOG_DEBUG_LOG(1, "SupportsPushdown(query node %s): no: %s", node.ToString().c_str(), why.c_str());
	return false;
}

// The node a pushed part is replaced by: `SELECT * FROM <vehicle>`, or (the
// ORDER BY rule) with the ORDER BY the writer left to DuckDB, by result column
// positions, and the node's LIMIT / OFFSET after it.
static unique_ptr<QueryNode> VehicleNodeFor(unique_ptr<TableRef> vehicle, const QueryNode &node,
											const mssql::WrittenQuery &written) {
	auto select = SelectStarFrom(std::move(vehicle));
	if (written.sorted_in_duckdb.empty()) {
		return select;
	}
	auto order = make_uniq<OrderModifier>();
	for (auto &key : written.sorted_in_duckdb) {
		order->orders.emplace_back(key.type, key.null_order,
								   make_uniq<ConstantExpression>(Literal::Integer(int64_t(key.position))));
	}
	select->modifiers.push_back(std::move(order));
	for (auto &modifier : node.modifiers) {
		if (modifier->type == ResultModifierType::LIMIT_MODIFIER) {
			select->modifiers.push_back(modifier->Copy());
		}
	}
	return select;
}

// A node that renders AND gains over the scan, written; else false. Never one
// that names a CTE of an enclosing scope.
bool MSSQLCatalog::WritePushablePart(const QueryNode &node, mssql::WrittenQuery &written,
									 optional_ptr<ClientContext> context, const vector<string> &scope, bool nested) {
	string why;
	// A set operation goes nested only (the owner's call, PR E1): at a
	// statement's top its children go as parts and DuckDB combines them.
	if (!(node.type == QueryNodeType::SELECT_NODE || (nested && node.type == QueryNodeType::SET_OPERATION_NODE)) ||
		!mssql::SQLWriter::PushesMoreThanScan(node, &WrittenUnqualifiedProbe()) ||
		NamesScopeTable(const_cast<QueryNode &>(node), scope) || !WritePushdown(node, written, why, context)) {
		return false;
	}
	if (!written.sorted_in_duckdb.empty() &&
		!mssql::SQLWriter::PushesMoreThanScan(node, &WrittenUnqualifiedProbe(), false)) {
		// The ORDER BY rule: DuckDB sorts either way, and what the server would run is a scan.
		return false;
	}
	if (nested && written.value_divergence) {
		// A part's results feed DuckDB's own computation above it (a filter,
		// a join): a division's NULL-for-inf or a float aggregate's last bits
		// would change rows there, not just values (review of PR E1).
		return false;
	}
	// A join of uncertain gain (PR E1). Trusted without a check inside a
	// transaction or on a pool of one connection (the owner's call: nothing
	// there to spend on asking), and when every table it joins is small by the
	// cached count; else the scan path keeps it. The dry run (no context)
	// answers optimistically -- RemoteExecute decides.
	if (context && written.gain_uncertain && GetConnectionLimit() > 1 && context->transaction.IsAutoCommit()) {
		const auto threshold = LoadPushdownJoinRowsThreshold(*context);
		if (threshold > 0 && (written.input_size_unknown || written.largest_input_rows >= idx_t(threshold))) {
			MSSQL_CATALOG_DEBUG_LOG(1, "RemoteExecute: a join of uncertain gain over %llu rows stays with the scan",
									(unsigned long long)written.largest_input_rows);
			return false;
		}
	}
	// A floor the user set (PR E2): small reads stay with the scans. Not in a
	// transaction or on a pool of one (trusted, as above), nor over a view.
	if (context && GetConnectionLimit() > 1 && context->transaction.IsAutoCommit()) {
		const auto min_rows = LoadPushdownMinRows(*context);
		if (min_rows > 0 && !written.total_size_unknown && written.total_input_rows < idx_t(min_rows)) {
			MSSQL_CATALOG_DEBUG_LOG(1, "RemoteExecute: %llu rows in all stay with the scans (mssql_pushdown_min_rows)",
									(unsigned long long)written.total_input_rows);
			return false;
		}
	}
	return true;
}

// Whether a node nested in `node` would be pushed (the dry run). `keep`: the
// node is a set operation whose children must keep their select lists (an
// enclosing set operation binds its key against them, through this one).
bool MSSQLCatalog::HasPushablePart(const QueryNode &node, const vector<string> &scope, bool keep) {
	auto inner = ExtendScope(node, scope);
	keep = keep || KeepsChildSelectLists(node);
	bool found = false;
	VisitNode(
		const_cast<QueryNode &>(node),
		[&](unique_ptr<QueryNode> &slot) {
			const bool kept = keep && IsSetOperationChild(node, slot);
			mssql::WrittenQuery written;
			found = found || (!kept && WritePushablePart(*slot, written, nullptr, inner, true)) ||
					HasPushablePart(*slot, inner, kept);
		},
		[](BaseTableRef &) {});
	return found;
}

// The PR E1 decomposition: every nested node that renders and gains is
// replaced by `SELECT * FROM <its vehicle>`; one that does not is searched in
// turn. What is left runs in DuckDB -- the outer node's EXCLUDE, a window, a
// local join -- over as many vehicles as the statement has parts.
void MSSQLCatalog::PushNestedParts(ClientContext &context, QueryNode &node, const vector<string> &scope, bool keep) {
	auto inner = ExtendScope(node, scope);
	keep = keep || KeepsChildSelectLists(node);
	VisitNode(
		node,
		[&](unique_ptr<QueryNode> &slot) {
			const bool kept = keep && IsSetOperationChild(node, slot);
			mssql::WrittenQuery written;
			if (!kept && WritePushablePart(*slot, written, context, inner, true)) {
				slot = VehicleNodeFor(VehicleFor(written), *slot, written);
				return;
			}
			PushNestedParts(context, *slot, inner, kept);
		},
		[](BaseTableRef &) {});
}

unique_ptr<TableRef> MSSQLCatalog::RemoteExecute(ClientContext &context, unique_ptr<QueryNode> node) {
	mssql::WrittenQuery written;
	if (node->type == QueryNodeType::UPDATE_QUERY_NODE || node->type == QueryNodeType::DELETE_QUERY_NODE ||
		node->type == QueryNodeType::INSERT_QUERY_NODE || node->type == QueryNodeType::MERGE_QUERY_NODE) {
		string why;
		if (!WriteDmlPushdown(*node, written, why, context)) {
			// The dry run said yes and a DML node cannot be handed back.
			throw BinderException(
				"mssql: the remote-pushdown rewriter took this %s for the server, and it cannot be "
				"written now (%s); SET mssql_dml_pushdown = false to run it on the shipped path, and "
				"please report it",
				node->type == QueryNodeType::UPDATE_QUERY_NODE	 ? "UPDATE"
				: node->type == QueryNodeType::DELETE_QUERY_NODE ? "DELETE"
				: node->type == QueryNodeType::MERGE_QUERY_NODE	 ? "MERGE"
																 : "INSERT",
				why);
		}
		return DmlVehicleFor(written);
	}
	// D6: off for this session -- the dry run should not have said yes, but nothing it left unchecked goes (review
	// of #801): the node is handed back as itself, no part pushed. A DML cannot be (above: the dry run decided it).
	const bool on = RemotePushdownOn(context);
	if (on && WritePushablePart(*node, written, context, {}, false)) {
		if (written.sorted_in_duckdb.empty()) {
			return VehicleFor(written);
		}
		MSSQL_CATALOG_DEBUG_LOG(1, "RemoteExecute: pushed, sorted by DuckDB above it: %s", written.statement.c_str());
		auto statement = make_uniq<SelectStatement>();
		statement->node = VehicleNodeFor(VehicleFor(written), *node, written);
		return make_uniq<SubqueryRef>(std::move(statement));
	}
	// The node as a whole does not go: it renders but gains nothing over the
	// catalog scan, or it holds something the writer has no form for. It is
	// handed back as itself, a subquery the binder plans -- through the scan
	// path, which (unlike a pushed node) still takes the filters from ABOVE it
	// (measured: an outer `id = 2` reaches the scan's WHERE through a UNION) --
	// with every nested part that renders and gains pushed on its own.
	if (on) {
		PushNestedParts(context, *node, {});
	}
	RestoreTableNames(*node);
	MSSQL_CATALOG_DEBUG_LOG(1, "RemoteExecute: handed back, parts pushed: %s", node->ToString().c_str());
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(node);
	return make_uniq<SubqueryRef>(std::move(statement));
}

// D3: the pushed node becomes a call of `mssql_scan_params` (or `mssql_scan`
// when it carries no parameter) -- the describe at bind, the run at init, the
// transaction's pinned connection, and EXPLAIN shows the statement. Nothing
// touches the server here. Spec 081: when the writer knows the type of every
// result column, the call is the `_unsafe` form with that shape as `columns`,
// and the bind asks the server nothing either; the stream is held at init to
// the same rule the describe is held to through `column_types`.
unique_ptr<TableRef> MSSQLCatalog::VehicleFor(mssql::WrittenQuery &written) {
	bool shape_known = !written.column_types.empty();
	for (auto &type : written.column_types) {
		shape_known = shape_known && type.id() != LogicalTypeId::INVALID;
	}
	vector<unique_ptr<ParsedExpression>> arguments;
	arguments.push_back(ConstantExpression::String(GetName().GetIdentifierName()));
	arguments.push_back(ConstantExpression::String(written.statement));
	string function = "mssql_scan";
	if (!written.params.empty()) {
		function = "mssql_scan_params";
		child_list_t<Value> values;
		for (auto &param : written.params) {
			values.emplace_back(Identifier(param.name), param.value);
		}
		arguments.push_back(ConstantExpression::FromValue(Value::STRUCT(std::move(values))));
		arguments.push_back(ConstantExpression::String(written.Declarations()));
	}
	// A table function's binder reads a named parameter from the argument's
	// alias (`name => value`), not from FunctionArgument's name.
	if (shape_known) {
		function += "_unsafe";
		child_list_t<Value> columns;
		for (idx_t i = 0; i < written.column_types.size(); i++) {
			columns.emplace_back(Identifier(written.column_names[i]),
								 Value(mssql::ColumnTypeName(written.column_types[i])));
		}
		auto shape = ConstantExpression::FromValue(Value::STRUCT(std::move(columns)));
		shape->SetAlias(Identifier("columns"));
		arguments.push_back(std::move(shape));
	} else {
		vector<Value> types;
		for (auto &type : written.column_types) {
			types.emplace_back(mssql::ColumnTypeName(type));
		}
		auto column_types = ConstantExpression::FromValue(Value::LIST(LogicalType::VARCHAR, std::move(types)));
		column_types->SetAlias(Identifier("column_types"));
		arguments.push_back(std::move(column_types));
	}
	auto ref = make_uniq<TableFunctionRef>();
	ref->function = make_uniq<FunctionExpression>(
		QualifiedName(Identifier(SYSTEM_CATALOG), Identifier(DEFAULT_SCHEMA), Identifier(function)),
		std::move(arguments));
	mssql::CountRemotePushdown();
	MSSQL_CATALOG_DEBUG_LOG(1, "RemoteExecute: %s", written.statement.c_str());
	bool casts = false;
	for (auto &type : written.cast_types) {
		casts = casts || type.id() != LogicalTypeId::INVALID;
	}
	if (!casts && written.restored.empty()) {
		return std::move(ref);
	}
	// A result column no wire type decodes into -- SUM over integers, HUGEINT
	// in DuckDB, decimal(38,0) on the server -- is cast after the read, in a
	// projection over the call: `SELECT c1, CAST(c2 AS HUGEINT) AS c2 FROM …`.
	// Spec 094 P1b: a vector distance's rows outside the guard take DuckDB's value, computed there over the hidden
	// copies of their vectors (`CASE WHEN h IS NOT NULL THEN <the query's call over h> ELSE d END`), which the
	// projection then leaves out.
	const idx_t visible =
		written.visible_columns == DConstants::INVALID_INDEX ? written.column_names.size() : written.visible_columns;
	auto select = make_uniq<SelectNode>();
	for (idx_t i = 0; i < visible; i++) {
		const Identifier name(written.column_names[i]);
		unique_ptr<ParsedExpression> column = make_uniq<ColumnRefExpression>(name);
		if (written.cast_types[i].id() != LogicalTypeId::INVALID) {
			column = make_uniq<CastExpression>(written.cast_types[i], std::move(column));
		}
		for (auto &restored : written.restored) {
			if (restored.position != i) {
				continue;
			}
			unique_ptr<ParsedExpression> held;
			for (auto &hidden : restored.hidden) {
				unique_ptr<ParsedExpression> test = make_uniq<OperatorExpression>(
					ExpressionType::OPERATOR_IS_NOT_NULL, make_uniq<ColumnRefExpression>(Identifier(hidden)));
				if (held) {
					test = make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_AND, std::move(held),
															std::move(test));
				}
				held = std::move(test);
			}
			auto restore = make_uniq<CaseExpression>();
			CaseCheck check;
			check.when_expr = std::move(held);
			check.then_expr = restored.value->Copy();
			restore->CaseChecksMutable().push_back(std::move(check));
			restore->ElseMutable() = std::move(column);
			column = std::move(restore);
		}
		column->SetAlias(name);
		select->select_list.push_back(std::move(column));
	}
	select->from_table = std::move(ref);
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(select);
	return make_uniq<SubqueryRef>(std::move(statement));
}

// Spec 080 D1: `mssql_dml(context, statement [, params, declarations], kind :=,
// target_schema :=, target_table :=)`. Nothing touches the server here; the
// vehicle binds with no connection and runs the statement once at init.
unique_ptr<TableRef> MSSQLCatalog::DmlVehicleFor(mssql::WrittenQuery &written) {
	vector<unique_ptr<ParsedExpression>> arguments;
	arguments.push_back(ConstantExpression::String(GetName().GetIdentifierName()));
	arguments.push_back(ConstantExpression::String(written.statement));
	if (!written.params.empty()) {
		child_list_t<Value> values;
		for (auto &param : written.params) {
			values.emplace_back(Identifier(param.name), param.value);
		}
		arguments.push_back(ConstantExpression::FromValue(Value::STRUCT(std::move(values))));
		arguments.push_back(ConstantExpression::String(written.Declarations()));
	}
	// Named parameters are read from the argument's alias (`name => value`).
	for (auto &named :
		 {std::make_pair("kind", written.dml_kind), std::make_pair("target_schema", written.target_schema),
		  std::make_pair("target_table", written.target_table)}) {
		auto argument = ConstantExpression::String(named.second);
		argument->SetAlias(Identifier(named.first));
		arguments.push_back(std::move(argument));
	}
	if (written.identity_insert) {
		auto argument = ConstantExpression::FromValue(Value::BOOLEAN(true));
		argument->SetAlias(Identifier("identity_insert"));
		arguments.push_back(std::move(argument));
	}
	auto ref = make_uniq<TableFunctionRef>();
	ref->function = make_uniq<FunctionExpression>(
		QualifiedName(Identifier(SYSTEM_CATALOG), Identifier(DEFAULT_SCHEMA), Identifier("mssql_dml")),
		std::move(arguments));
	mssql::CountRemotePushdown();
	MSSQL_CATALOG_DEBUG_LOG(1, "RemoteExecute: %s", written.statement.c_str());
	return std::move(ref);
}

// No statement-level pushdown in spec 079: DDL and DML are spec 080's.
bool MSSQLCatalog::SupportsPushdown(const SQLStatement &) {
	return false;
}

}  // namespace duckdb
