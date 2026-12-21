// MSSQL Optimizer Extension - ORDER BY Pushdown
// Feature: 039-order-pushdown
//
// Detects ORDER BY / TOP N patterns above MSSQL catalog scans
// and pushes them down to SQL Server via ORDER BY / SELECT TOP N.
//
// DuckDB's built-in optimizers run before this extension optimizer.
// By the time we see the plan, DuckDB may have inserted LOGICAL_PROJECTION
// nodes between ORDER BY / TOP N and the LOGICAL_GET (mssql_catalog_scan).
// We must look through these projections to find the underlying scan.

#include "table_scan/mssql_optimizer.hpp"
#include <algorithm>
#include <map>
#include <set>
#include <unordered_set>
#include "catalog/mssql_catalog.hpp"
#include "codec/literal_format.hpp"
#include "codec/sql_vector/vector_codec.hpp"
#include "connection/mssql_settings.hpp"
#include "copy/copy_function.hpp"
#include "dml/insert/mssql_insert_config.hpp"
#include "dml/merge/mssql_logical_staged_merge.hpp"
#include "dml/merge/mssql_merge_rewrite.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/types/geometry.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/operator/logical_copy_to_file.hpp"
#include "duckdb/planner/operator/logical_create_table.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_expression_get.hpp"
#include "duckdb/planner/operator/logical_extension_operator.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_merge_into.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "mssql_functions.hpp"
#include "mssql_storage.hpp"
#include "pushdown/mssql_order_term.hpp"
#include "pushdown/mssql_vector_distance.hpp"
#include "query/mssql_identifier.hpp"
#include "query/mssql_sql_params.hpp"
#include "table_scan/filter_encoder.hpp"
#include "table_scan/function_mapping.hpp"
#include "table_scan/mssql_spatial_join_hint.hpp"

// Debug logging controlled by MSSQL_DEBUG environment variable
static int GetOptimizerDebugLevel() {
	static const int level = []() {
		const char *env = std::getenv("MSSQL_DEBUG");
		return env ? std::atoi(env) : 0;
	}();
	return level;
}

#define MSSQL_OPT_DEBUG(lvl, fmt, ...)                                     \
	do {                                                                   \
		if (GetOptimizerDebugLevel() >= lvl) {                             \
			fprintf(stderr, "[MSSQL OPTIMIZER] " fmt "\n", ##__VA_ARGS__); \
		}                                                                  \
	} while (0)

namespace duckdb {

//------------------------------------------------------------------------------
// Helper: Check if pushdown is enabled for a given MSSQL scan
//------------------------------------------------------------------------------
static bool IsOrderPushdownEnabled(ClientContext &context, const MSSQLCatalogScanBindData &bind_data) {
	// Check global setting first
	if (MSSQLSettingBool(context, "mssql_order_pushdown")) {
		MSSQL_OPT_DEBUG(1, "Order pushdown from global setting: true");
		return true;
	}

	// Check ATTACH option second (Spec 047: per-catalog ownership)
	try {
		auto &raw_catalog = Catalog::GetCatalog(context, Identifier(bind_data.context_name));
		if (raw_catalog.GetCatalogType() == "mssql") {
			auto &mssql_catalog = raw_catalog.Cast<MSSQLCatalog>();
			if (mssql_catalog.GetConnectionInfo().order_pushdown > 0) {
				MSSQL_OPT_DEBUG(1, "Order pushdown from ATTACH option: true");
				return true;
			}
		}
	} catch (const std::exception &) {
		// catalog not attached / not MSSQL → fall through to disabled
	}

	MSSQL_OPT_DEBUG(1, "Order pushdown: disabled (default)");
	return false;
}

//------------------------------------------------------------------------------
// Helper: Find MSSQL LogicalGet through optional Projection nodes
// Returns nullptr if not found or not an MSSQL scan
//------------------------------------------------------------------------------
struct MSSQLScanInfo {
	LogicalGet *get = nullptr;
	LogicalProjection *projection = nullptr;
	unique_ptr<LogicalOperator> *get_owner = nullptr;
};

static MSSQLScanInfo FindMSSQLScan(unique_ptr<LogicalOperator> &node) {
	MSSQLScanInfo info;
	if (node->type == LogicalOperatorType::LOGICAL_GET) {
		auto &get = node->Cast<LogicalGet>();
		if (get.function.GetName().GetIdentifierName() == "mssql_catalog_scan") {
			info.get = &get;
			info.get_owner = &node;
		}
		return info;
	}
	if (node->type == LogicalOperatorType::LOGICAL_PROJECTION && node->children.size() == 1) {
		auto &child = node->children[0];
		if (child->type == LogicalOperatorType::LOGICAL_GET) {
			auto &get = child->Cast<LogicalGet>();
			if (get.function.GetName().GetIdentifierName() == "mssql_catalog_scan") {
				info.get = &get;
				info.projection = &node->Cast<LogicalProjection>();
				info.get_owner = &child;
			}
		}
	}
	return info;
}

//------------------------------------------------------------------------------
// Helper: Resolve a column reference expression to a table column index
// Handles both BOUND_REF (positional) and BOUND_COLUMN_REF (table.column binding)
//------------------------------------------------------------------------------
static bool ResolveColumnIndex(const Expression &expr, const LogicalGet &get, idx_t &out_col_ids_index) {
	auto &col_ids = get.GetColumnIds();

	if (expr.GetExpressionClass() == ExpressionClass::BOUND_REF) {
		auto &ref = expr.Cast<BoundReferenceExpression>();
		if (ref.Index() >= col_ids.size()) {
			return false;
		}
		out_col_ids_index = ref.Index();
		return true;
	}

	if (expr.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
		auto &col_ref = expr.Cast<BoundColumnRefExpression>();
		// Match against the Get's table_index and find column in GetColumnIds
		if (col_ref.Binding().table_index != get.table_index) {
			MSSQL_OPT_DEBUG(2, "  BOUND_COLUMN_REF table_index %llu != get.table_index %llu",
							(unsigned long long)col_ref.Binding().table_index.index,
							(unsigned long long)get.table_index.index);
			return false;
		}
		// column_index maps to position in GetColumnIds
		if (col_ref.Binding().column_index >= col_ids.size()) {
			return false;
		}
		out_col_ids_index = col_ref.Binding().column_index;
		return true;
	}

	return false;
}

//------------------------------------------------------------------------------
// Helper: Resolve an ORDER BY expression to a T-SQL ORDER BY fragment
//
// ORDER BY expressions may use BOUND_COLUMN_REF (table.column binding) or
// BOUND_REF (positional reference). When a Projection sits between the
// ordering node and the Get, ORDER BY refs point to projection outputs
// and we must resolve through the Projection's expressions.
//------------------------------------------------------------------------------
static bool ResolveOrderExpression(const Expression &expr, const LogicalGet &get, const LogicalProjection *projection,
								   const MSSQLCatalogScanBindData &bind_data, string &out_fragment,
								   string &out_source_column, idx_t &out_table_col_idx, bool &out_is_column) {
	const Expression *resolve_expr = &expr;
	auto &col_ids = get.GetColumnIds();

	MSSQL_OPT_DEBUG(2, "  ResolveOrderExpression: expr class=%d, has_projection=%s", (int)expr.GetExpressionClass(),
					projection ? "yes" : "no");

	// If there's a projection, try to resolve through it
	if (projection) {
		// BOUND_REF: positional reference to projection output
		if (expr.GetExpressionClass() == ExpressionClass::BOUND_REF) {
			auto &ref = expr.Cast<BoundReferenceExpression>();
			if (ref.Index() < projection->expressions.size()) {
				resolve_expr = projection->expressions[ref.Index()].get();
				MSSQL_OPT_DEBUG(2, "  Resolved BOUND_REF[%llu] through projection -> class=%d",
								(unsigned long long)ref.Index(), (int)resolve_expr->GetExpressionClass());
			} else {
				return false;
			}
		}
		// BOUND_COLUMN_REF: check if it references the projection's output or the Get directly
		else if (expr.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
			auto &col_ref = expr.Cast<BoundColumnRefExpression>();
			// If binding matches projection's table_index, look through projection
			if (col_ref.Binding().table_index == projection->table_index &&
				col_ref.Binding().column_index < projection->expressions.size()) {
				resolve_expr = projection->expressions[col_ref.Binding().column_index].get();
				MSSQL_OPT_DEBUG(2, "  Resolved BOUND_COLUMN_REF[%llu.%llu] through projection -> class=%d",
								(unsigned long long)col_ref.Binding().table_index.index,
								(unsigned long long)col_ref.Binding().column_index,
								(int)resolve_expr->GetExpressionClass());
			}
			// If binding matches Get's table_index, resolve directly against Get (skip projection)
			else if (col_ref.Binding().table_index == get.table_index) {
				MSSQL_OPT_DEBUG(2, "  BOUND_COLUMN_REF[%llu.%llu] references Get directly",
								(unsigned long long)col_ref.Binding().table_index.index,
								(unsigned long long)col_ref.Binding().column_index);
				// resolve_expr stays as &expr, handled below
			}
		}
	}

	// Case 1: Simple column reference (BOUND_REF or BOUND_COLUMN_REF)
	idx_t col_ids_index;
	if (ResolveColumnIndex(*resolve_expr, get, col_ids_index)) {
		auto col_id = col_ids[col_ids_index];
		idx_t table_col_idx = col_id.IsVirtualColumn() ? idx_t(-1) : col_id.GetPrimaryIndex();
		if (table_col_idx >= bind_data.all_column_names.size()) {
			return false;
		}
		out_source_column = bind_data.all_column_names[table_col_idx];
		out_fragment = mssql::QuoteIdentifier(out_source_column);
		out_table_col_idx = table_col_idx;
		out_is_column = true;
		return true;
	}

	// Case 2: Function expression (e.g., YEAR(col))
	if (resolve_expr->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
		auto &func_expr = resolve_expr->Cast<BoundFunctionExpression>();
		auto *mapping = mssql::GetFunctionMapping(func_expr.Function().GetName().GetIdentifierName());
		if (!mapping) {
			MSSQL_OPT_DEBUG(2, "  Unsupported function: %s",
							func_expr.Function().GetName().GetIdentifierName().c_str());
			return false;
		}

		if (mapping->expected_args != 1 || func_expr.GetChildren().size() != 1) {
			MSSQL_OPT_DEBUG(2, "  Function %s: expected 1 arg, got %zu",
							func_expr.Function().GetName().GetIdentifierName().c_str(), func_expr.GetChildren().size());
			return false;
		}

		// A function whose RESULT is a string is refused: the collation gate
		// below reads the argument column, not the result, whose collation the
		// server derives on its own and whose case mapping is the server's, not
		// DuckDB's (review of #387). year() and friends return integers and
		// stay.
		if (func_expr.GetReturnType().id() == LogicalTypeId::VARCHAR) {
			MSSQL_OPT_DEBUG(2, "  Function %s: string result -- the server's function is not DuckDB's",
							func_expr.Function().GetName().GetIdentifierName().c_str());
			return false;
		}

		idx_t inner_col_ids_index;
		if (!ResolveColumnIndex(*func_expr.GetChildren()[0], get, inner_col_ids_index)) {
			MSSQL_OPT_DEBUG(2, "  Function %s: arg is not a resolvable column ref",
							func_expr.Function().GetName().GetIdentifierName().c_str());
			return false;
		}

		auto col_id = col_ids[inner_col_ids_index];
		idx_t table_col_idx = col_id.IsVirtualColumn() ? idx_t(-1) : col_id.GetPrimaryIndex();
		if (table_col_idx >= bind_data.all_column_names.size()) {
			return false;
		}
		// A date part of a datetimeoffset is taken in the value's own offset on
		// the server and in the session TimeZone by DuckDB (measured: HOUR of
		// 12:00 +05:00 is 12 there, 7 here in UTC), so the two orders differ
		// (review of #387).
		if (table_col_idx < bind_data.mssql_columns.size() &&
			StringUtil::Lower(bind_data.mssql_columns[table_col_idx].sql_type_name) == "datetimeoffset") {
			MSSQL_OPT_DEBUG(2, "  Function %s over a datetimeoffset: evaluated in a different time zone",
							func_expr.Function().GetName().GetIdentifierName().c_str());
			return false;
		}
		out_is_column = false;

		string inner_col = bind_data.all_column_names[table_col_idx];
		string escaped_col = mssql::QuoteIdentifier(inner_col);
		string tmpl = mapping->sql_template;
		size_t pos = tmpl.find("{0}");
		if (pos != string::npos) {
			tmpl.replace(pos, 3, escaped_col);
		}
		out_fragment = tmpl;
		out_source_column = inner_col;
		out_table_col_idx = table_col_idx;
		return true;
	}

	return false;
}

//! DmlCapabilities::utf8_collations of the scan's catalog (#515): a string key other than a UTF-8 varchar is ordered
//! by its UTF-8 bytes only where the server has UTF-8 collations.
static bool ScanHasUtf8Collations(const MSSQLCatalogScanBindData &bind_data) {
	if (!bind_data.table_entry) {
		return false;
	}
	// const_cast: GetCatalogType is not const; nothing here changes the catalog (MSSQLCatalogScanCardinality's way).
	auto &catalog = const_cast<TableCatalogEntry &>(*bind_data.table_entry).ParentCatalog();
	return catalog.GetCatalogType() == "mssql" && catalog.Cast<MSSQLCatalog>().GetDmlCapabilities().utf8_collations;
}

//------------------------------------------------------------------------------
// Core: Process ORDER BY nodes and build pushdown clause
//------------------------------------------------------------------------------
static idx_t ProcessOrderByNodes(const vector<BoundOrderByNode> &orders, const LogicalGet &get,
								 const LogicalProjection *projection, MSSQLCatalogScanBindData &bind_data, bool limited,
								 string &out_order_clause) {
	string order_clause;
	idx_t pushed_count = 0;
	vector<string> pushed_fragments;
	// Under a LIMIT, where N rows cross the wire instead of the table, a string key may cost the server a conversion.
	const bool converts = limited && ScanHasUtf8Collations(bind_data);

	for (idx_t i = 0; i < orders.size(); i++) {
		auto &order = orders[i];

		// Try to build T-SQL fragment for this expression
		string fragment;
		string source_column;
		idx_t table_col_idx;
		bool is_column = false;
		if (!ResolveOrderExpression(*order.expression, get, projection, bind_data, fragment, source_column,
									table_col_idx, is_column)) {
			MSSQL_OPT_DEBUG(1, "  ORDER BY[%llu]: cannot push (unsupported expression)", (unsigned long long)i);
			break;	// Stop at first non-pushable column (prefix only)
		}

		// Issue #637: a key already pushed cannot reorder anything -- its first
		// occurrence decides, whatever the direction or NULL order of this one --
		// and the server refuses a repeated ORDER BY item (169) where DuckDB
		// takes it. Left out, it counts as pushed, so the sort can still go.
		if (std::find(pushed_fragments.begin(), pushed_fragments.end(), fragment) != pushed_fragments.end()) {
			pushed_count++;
			MSSQL_OPT_DEBUG(1, "  ORDER BY[%llu]: %s already pushed", (unsigned long long)i, fragment.c_str());
			continue;
		}
		pushed_fragments.push_back(fragment);

		// Issue #362: the server's order must be DuckDB's. A key the server
		// orders otherwise would come back in the server's order with DuckDB's
		// sort removed from the plan. Unknown column metadata is refused the same
		// way. A UTF-8 varchar column is pushed as its bytes -- DuckDB's order --
		// but that key is not sargable, so only under a LIMIT (`limited`), where
		// N rows cross the wire instead of the table.
		if (table_col_idx >= bind_data.mssql_columns.size()) {
			break;
		}
		const auto &column = bind_data.mssql_columns[table_col_idx];
		// #556: a truncated-read key only as the last of the order.
		if (!mssql::OrderKeyFragment(column, fragment, is_column, limited, converts, i + 1 == orders.size(),
									 fragment)) {
			MSSQL_OPT_DEBUG(1, "  ORDER BY[%llu]: %s does not order like DuckDB on the server", (unsigned long long)i,
							source_column.c_str());
			break;	// Stop at first non-pushable column (prefix only)
		}
		const bool is_nullable = column.is_nullable;

		// The NULL test is on the key itself, as the remote-pushdown writer's:
		// over the bare column two keys of one column (`year(d), month(d)`)
		// each sent `CASE WHEN [d] IS NULL ...`, and the server refuses the
		// repeated item (169, #637). For a column key it is the column.
		string term;
		if (!mssql::OrderTerm(fragment, pushed_fragments.back(), order.type, order.null_order, is_nullable, limited,
							  term)) {
			MSSQL_OPT_DEBUG(1, "  ORDER BY[%llu]: NULL placement of %s cannot be pushed here", (unsigned long long)i,
							source_column.c_str());
			break;
		}
		// A key ordered by its bytes: a trailing NUL's tie broken by the length, as the writer breaks it.
		term += mssql::BytesTieBreak(fragment, pushed_fragments.back(), column, order.type == OrderType::DESCENDING);
		if (!order_clause.empty()) {
			order_clause += ", ";
		}
		order_clause += term;
		pushed_count++;

		MSSQL_OPT_DEBUG(1, "  ORDER BY[%llu]: pushed %s", (unsigned long long)i, term.c_str());
	}

	out_order_clause = order_clause;
	return pushed_count;
}

//------------------------------------------------------------------------------
// Helper: Collect Get column_ids positions referenced by an expression tree
//
// Walks the expression tree and adds any BOUND_REF index values to the set.
// These indices correspond to positions in LogicalGet::column_ids.
// Used to determine which Get columns a Projection expression actually needs.
//------------------------------------------------------------------------------
static void CollectGetReferences(const Expression &expr, unordered_set<idx_t> &refs) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::BOUND_REF: {
		auto &ref = expr.Cast<BoundReferenceExpression>();
		refs.insert(ref.Index());
		return;
	}
	case ExpressionClass::BOUND_COLUMN_REF: {
		// BOUND_COLUMN_REF in a Projection expression may reference Get positions
		// but we can't resolve without table_index matching, so conservatively skip
		return;
	}
	case ExpressionClass::BOUND_FUNCTION: {
		auto &func = expr.Cast<BoundFunctionExpression>();
		for (auto &child : func.GetChildren()) {
			CollectGetReferences(*child, refs);
		}
		return;
	}
	default:
		return;
	}
}

//------------------------------------------------------------------------------
// Helper: Prune trailing ORDER-BY-only columns after full ORDER BY pushdown
//
// When ORDER BY is fully pushed to SQL Server, columns that existed only for
// sorting are no longer needed. The projection_map from LogicalOrder tells us
// which child output positions the parent actually references.
//
// Safety: only prunes trailing positions (beyond max_needed). Non-trailing
// unused positions would shift indices and break parent bindings.
//------------------------------------------------------------------------------
// The fewest column_ids the Get may keep: one past the highest position a
// TableFilter addresses. The filters are keyed by position in column_ids --
// pushed ones and the client-side net's alike -- so cutting below it made
// FilterEncoder::Encode throw "filter column N outside projection" (review of
// #387: a filter-only column at a trailing position).
static idx_t FilterFloor(const LogicalGet &get) {
	idx_t floor = 0;
	for (const auto &entry : get.table_filters) {
		floor = MaxValue<idx_t>(floor, entry.GetIndex() + 1);
	}
	return floor;
}

static void TryPruneOrderByOnlyColumns(const vector<idx_t> &projection_map, MSSQLScanInfo &scan_info) {
	// Empty projection_map means everything is referenced (identity pass-through)
	if (projection_map.empty()) {
		MSSQL_OPT_DEBUG(2, "Projection pruning: skipped (empty projection_map = all referenced)");
		return;
	}
	// With projection_ids the Get's output is not its column_ids, and the
	// positions below would count the wrong thing.
	if (!scan_info.get->projection_ids.empty()) {
		MSSQL_OPT_DEBUG(2, "Projection pruning: skipped (Get has projection_ids)");
		return;
	}
	const idx_t filter_floor = FilterFloor(*scan_info.get);

	// Build set of needed positions and find the maximum
	unordered_set<idx_t> needed_positions(projection_map.begin(), projection_map.end());
	idx_t max_needed = 0;
	for (auto pos : projection_map) {
		if (pos > max_needed) {
			max_needed = pos;
		}
	}

	// Check that ALL unused positions are trailing (beyond max_needed)
	// If any unused position is non-trailing, abort — truncation would shift indices
	auto &col_ids = scan_info.get->GetColumnIds();
	idx_t child_output_count = scan_info.projection ? scan_info.projection->expressions.size() : col_ids.size();

	for (idx_t i = 0; i < child_output_count; i++) {
		if (needed_positions.find(i) == needed_positions.end() && i <= max_needed) {
			MSSQL_OPT_DEBUG(1, "Projection pruning: ABORTED (non-trailing unused position %llu, max_needed=%llu)",
							(unsigned long long)i, (unsigned long long)max_needed);
			return;
		}
	}

	// All unused positions are trailing — safe to truncate
	idx_t new_size = max_needed + 1;
	idx_t pruned_count = child_output_count - new_size;
	if (pruned_count == 0) {
		MSSQL_OPT_DEBUG(2, "Projection pruning: no trailing columns to prune");
		return;
	}

	if (scan_info.projection) {
		// Case B: ORDER -> Projection -> Get
		// Truncate Projection expressions
		idx_t old_proj_size = scan_info.projection->expressions.size();
		scan_info.projection->expressions.resize(new_size);
		MSSQL_OPT_DEBUG(1, "Projection pruning: truncated Projection expressions %llu -> %llu",
						(unsigned long long)old_proj_size, (unsigned long long)new_size);

		// Now check if any Get column_ids positions are no longer referenced
		// by the remaining Projection expressions
		unordered_set<idx_t> get_refs;
		for (idx_t i = 0; i < scan_info.projection->expressions.size(); i++) {
			CollectGetReferences(*scan_info.projection->expressions[i], get_refs);
		}

		// Find max referenced Get position
		idx_t max_get_ref = 0;
		for (auto ref : get_refs) {
			if (ref > max_get_ref) {
				max_get_ref = ref;
			}
		}

		// Check if unreferenced Get positions are trailing
		auto &mut_col_ids = scan_info.get->GetMutableColumnIds();
		bool can_truncate_get = true;
		for (idx_t i = 0; i < mut_col_ids.size(); i++) {
			if (get_refs.find(i) == get_refs.end() && i <= max_get_ref) {
				can_truncate_get = false;
				break;
			}
		}

		const idx_t keep = MaxValue<idx_t>(max_get_ref + 1, filter_floor);
		if (can_truncate_get && keep < mut_col_ids.size()) {
			idx_t old_get_size = mut_col_ids.size();
			mut_col_ids.resize(keep);
			MSSQL_OPT_DEBUG(1, "Projection pruning: truncated Get column_ids %llu -> %llu",
							(unsigned long long)old_get_size, (unsigned long long)keep);
		}
	} else {
		// Case A: ORDER -> Get (no Projection)
		// Directly truncate Get column_ids
		// A filter column past the needed ones stays: the ORDER node's parent
		// reads positions below new_size only, so a trailing extra is harmless.
		auto &mut_col_ids = scan_info.get->GetMutableColumnIds();
		idx_t old_size = mut_col_ids.size();
		const idx_t keep = MaxValue<idx_t>(new_size, filter_floor);
		if (keep >= old_size) {
			return;
		}
		mut_col_ids.resize(keep);
		MSSQL_OPT_DEBUG(1, "Projection pruning: truncated Get column_ids %llu -> %llu", (unsigned long long)old_size,
						(unsigned long long)keep);
	}
}

//------------------------------------------------------------------------------
// Pattern: LogicalOrder -> [Projection ->] LogicalGet (simple ORDER BY)
//------------------------------------------------------------------------------
static void TryPushOrderBy(ClientContext &context, unique_ptr<LogicalOperator> &plan) {
	if (plan->type != LogicalOperatorType::LOGICAL_ORDER_BY) {
		return;
	}
	if (plan->children.size() != 1) {
		return;
	}

	auto scan_info = FindMSSQLScan(plan->children[0]);
	if (!scan_info.get) {
		return;
	}

	auto &order = plan->Cast<LogicalOrder>();
	auto &bind_data = scan_info.get->bind_data->Cast<MSSQLCatalogScanBindData>();

	if (!IsOrderPushdownEnabled(context, bind_data)) {
		return;
	}

	MSSQL_OPT_DEBUG(1, "Detected LogicalOrder -> %sLogicalGet(mssql_catalog_scan) for %s.%s",
					scan_info.projection ? "Projection -> " : "", bind_data.schema_name.c_str(),
					bind_data.table_name.c_str());

	// Process ORDER BY columns
	string order_clause;
	idx_t pushed =
		ProcessOrderByNodes(order.orders, *scan_info.get, scan_info.projection, bind_data, false, order_clause);

	if (pushed == 0) {
		MSSQL_OPT_DEBUG(1, "No columns pushed down");
		return;
	}

	// Full pushdown: push the clause and remove LogicalOrder from the plan, keep
	// Projection if present. A partial one pushes nothing (review of #387):
	// DuckDB's sort stays and orders every key anyway, so a server sort on the
	// prefix would be work for nothing.
	if (pushed == order.orders.size()) {
		bind_data.order_by_clause = order_clause;
		MSSQL_OPT_DEBUG(1, "ORDER BY clause: %s", order_clause.c_str());
		// Capture projection_map BEFORE destroying LogicalOrder
		vector<idx_t> projection_map(order.projection_map.begin(), order.projection_map.end());

		MSSQL_OPT_DEBUG(1, "Full ORDER BY pushdown - removing LogicalOrder from plan");
		plan = std::move(plan->children[0]);

		// Re-locate scan_info after plan mutation (plan now points to child)
		auto pruned_scan_info = FindMSSQLScan(plan);
		if (pruned_scan_info.get) {
			TryPruneOrderByOnlyColumns(projection_map, pruned_scan_info);
		}
	} else {
		MSSQL_OPT_DEBUG(1, "Partial ORDER BY (%llu/%llu columns) - nothing pushed, keeping LogicalOrder",
						(unsigned long long)pushed, (unsigned long long)order.orders.size());
	}
}

//------------------------------------------------------------------------------
// Helper: will any of the scan's filters run CLIENT-side?
//------------------------------------------------------------------------------
//
// A filter the encoder refuses is applied by the scan over the rows the server
// returned (table_scan.cpp's client-filter net; 2.0 does not re-apply a
// TableFilter behind a filter_pushdown scan). A TOP N folded into the query
// would then be taken BEFORE that filter: the server sends N rows ignoring it,
// the scan drops some, and nothing refills -- on a composite key `WHERE
// rowid.a >= 2 ORDER BY k LIMIT 2` returned 0 rows of 2 (review of #387). So
// TOP N / LIMIT is not pushed when any filter would stay on the client. A plain
// ORDER BY node still is (TryPushOrderBy): a filter keeps the order of what it
// passes. An ORDER BY under a TopN that stays is not: the TopN sorts anyway.
// Asked with the scan's own encoder,
// literal form: whether a filter is handled does not depend on parameters.
// Anything that fails the dry run is treated as client-side.
static bool ScanHasClientSideFilters(ClientContext &context, const LogicalGet &get,
									 const MSSQLCatalogScanBindData &bind_data) {
	if (!get.table_filters.HasFilters()) {
		return false;
	}
	try {
		std::vector<column_t> column_ids;
		for (auto &col : get.GetColumnIds()) {
			column_ids.push_back(col.GetPrimaryIndex());
		}
		auto encoded = mssql::FilterEncoder::Encode(&get.table_filters, column_ids, bind_data.all_column_names,
													bind_data.all_types, &bind_data.mssql_columns, nullptr,
													LoadErrorOnDivisionByZero(context), &context);
		// An optional filter -- the dynamic filter TopN itself pushes into the
		// scan, a join's min/max -- only ever removes rows that cannot be in
		// the result, so running it after TOP N loses nothing.
		idx_t mandatory = 0;
		for (auto &entry : encoded.unhandled) {
			if (!ExpressionFilter::IsRootOptionalFilter(*entry.second)) {
				mandatory++;
			}
		}
		if (mandatory > 0) {
			MSSQL_OPT_DEBUG(1, "TOP N not pushed: %llu filter(s) run client-side", (unsigned long long)mandatory);
			return true;
		}
		return false;
	} catch (...) {
		return true;
	}
}

//------------------------------------------------------------------------------
// Pattern: LogicalLimit -> LogicalOrder -> [Projection ->] LogicalGet
//------------------------------------------------------------------------------
static void TryPushLimitOrderBy(ClientContext &context, unique_ptr<LogicalOperator> &plan) {
	if (plan->type != LogicalOperatorType::LOGICAL_LIMIT) {
		return;
	}
	if (plan->children.size() != 1) {
		return;
	}
	auto &limit_child = plan->children[0];
	if (limit_child->type != LogicalOperatorType::LOGICAL_ORDER_BY) {
		return;
	}
	if (limit_child->children.size() != 1) {
		return;
	}

	auto scan_info = FindMSSQLScan(limit_child->children[0]);
	if (!scan_info.get) {
		return;
	}

	auto &limit = plan->Cast<LogicalLimit>();
	auto &order = limit_child->Cast<LogicalOrder>();
	auto &bind_data = scan_info.get->bind_data->Cast<MSSQLCatalogScanBindData>();

	if (!IsOrderPushdownEnabled(context, bind_data)) {
		return;
	}

	// Only push constant LIMIT (no offset, no percentage)
	if (limit.limit_val.Type() != LimitNodeType::CONSTANT_VALUE) {
		MSSQL_OPT_DEBUG(1, "LIMIT is not a constant value - skipping TOP N pushdown");
		return;
	}
	if (limit.offset_val.Type() != LimitNodeType::UNSET) {
		MSSQL_OPT_DEBUG(1, "OFFSET present - skipping TOP N pushdown");
		return;
	}

	MSSQL_OPT_DEBUG(1, "Detected LogicalLimit -> LogicalOrder -> %sLogicalGet(mssql_catalog_scan) for %s.%s",
					scan_info.projection ? "Projection -> " : "", bind_data.schema_name.c_str(),
					bind_data.table_name.c_str());

	// A client-side filter would be applied after the server's TOP N. Leave the
	// pair: the ORDER BY below it is TryPushOrderBy's, which the optimizer
	// reaches next, and a plain ORDER BY is safe under a filter.
	if (ScanHasClientSideFilters(context, *scan_info.get, bind_data)) {
		return;
	}

	// Not `limited`: DuckDB's TopN optimizer merges LIMIT + ORDER BY into a
	// LogicalTopN unless N is over 5000 and a sizeable share of the table
	// (topn_optimizer.cpp, CanOptimize), so this shape means a LARGE N -- where
	// a non-sargable key (the NULL-placement CASE, a varchar's bytes) would sort
	// most of the table on the server and ship it anyway (review of #387).
	string order_clause;
	idx_t pushed =
		ProcessOrderByNodes(order.orders, *scan_info.get, scan_info.projection, bind_data, false, order_clause);

	if (pushed == 0) {
		MSSQL_OPT_DEBUG(1, "No columns pushed down");
		return;
	}

	// Full pushdown: push ORDER BY and TOP N and remove both LIMIT and ORDER
	// from the plan. A partial one pushes nothing: DuckDB sorts anyway, and the
	// server's partial order would only cost it a sort.
	if (pushed == order.orders.size()) {
		bind_data.order_by_clause = order_clause;
		idx_t limit_val = limit.limit_val.GetConstantValue();
		bind_data.top_n = static_cast<int64_t>(limit_val);
		MSSQL_OPT_DEBUG(1, "Full TOP %llu pushdown with ORDER BY: %s", (unsigned long long)limit_val,
						order_clause.c_str());
		// Replace LIMIT -> ORDER -> [Projection ->] GET with [Projection ->] GET
		plan = std::move(limit_child->children[0]);
	} else {
		MSSQL_OPT_DEBUG(1, "Partial ORDER BY (%llu/%llu) - nothing pushed, keeping LIMIT and ORDER",
						(unsigned long long)pushed, (unsigned long long)order.orders.size());
	}
}

//------------------------------------------------------------------------------
// Pattern: LogicalTopN -> [Projection ->] LogicalGet (merged ORDER BY + LIMIT)
//------------------------------------------------------------------------------
//------------------------------------------------------------------------------
// Spec 094 P1 (D2, DQ-2): ORDER BY a vector distance ... LIMIT k
//
// The server picks the k rows by VECTOR_DISTANCE -- TOP (k) in its own order -- and DuckDB's TopN, kept above the
// scan, orders those k by its own floats (DQ-2, owner: TopN kept for all three metrics; the two differ in their
// last bits, DQ-1). A row the guard keeps from the server's arithmetic (X1c: 8115, a cosine of 1.0 / 0.0; a zero
// vector, whose cosine is DuckDB's NaN) is ordered after every value in either direction, and NULL where the query puts
// it (owner, 2026-12-10: the server's order, no UNION ALL -- such a row does not reach TOP (k)).
//------------------------------------------------------------------------------

//! The expression an ORDER BY node stands for: through the projection under the TopN when it names one of its
//! outputs.
static const Expression *ThroughProjection(const Expression &expr, const LogicalProjection *projection) {
	if (!projection) {
		return &expr;
	}
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_REF) {
		const auto index = expr.Cast<BoundReferenceExpression>().Index();
		return index < projection->expressions.size() ? projection->expressions[index].get() : nullptr;
	}
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
		const auto &binding = expr.Cast<BoundColumnRefExpression>().Binding();
		if (binding.table_index == projection->table_index) {
			return binding.column_index < projection->expressions.size()
					   ? projection->expressions[binding.column_index].get()
					   : nullptr;
		}
	}
	return &expr;
}

//! One argument of the distance key: a float32 vector(n) column of the scan, or a constant FLOAT[n] (a parameter of
//! the scan's statement, numbered in the complex clause's set, or its literal).
struct OrderDistanceOperand {
	string sql;
	bool is_column = false;
	bool nullable = false;
	mssql::VectorConstantFacts facts;
};

static string OrderParameter(MSSQLCatalogScanBindData &bind_data, bool parameterize, const string &declaration,
							 const string &literal, const Value &value) {
	if (parameterize && bind_data.complex_filter_params.params.size() < mssql::SqlParamSet::MAX_PARAMS) {
		return "@" + bind_data.complex_filter_params.Add(declaration, literal, value);
	}
	return "CAST(" + literal + " AS " + declaration + ")";
}

static bool OrderDistanceOperandOf(const Expression &arg, idx_t dimensions, const LogicalGet &get,
								   MSSQLCatalogScanBindData &bind_data, bool parameterize, OrderDistanceOperand &out) {
	if (arg.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
		const auto &value = arg.Cast<BoundConstantExpression>().GetValue();
		if (!mssql::VectorConstantFactsOf(value, out.facts)) {
			return false;
		}
		out.sql = OrderParameter(bind_data, parameterize, "vector(" + std::to_string(dimensions) + ")",
								 mssql::codec::sql_vector::FormatLiteral(value, ""), value);
		return true;
	}
	idx_t col_ids_index;
	if (!ResolveColumnIndex(arg, get, col_ids_index)) {
		return false;
	}
	const auto &col_id = get.GetColumnIds()[col_ids_index];
	if (col_id.IsVirtualColumn()) {
		return false;
	}
	const auto table_col_idx = col_id.GetPrimaryIndex();
	if (table_col_idx >= bind_data.mssql_columns.size() || table_col_idx >= bind_data.all_column_names.size()) {
		return false;
	}
	const auto &column = bind_data.mssql_columns[table_col_idx];
	// A float32 vector(n) only (X1d).
	if (StringUtil::Lower(column.sql_type_name) != "vector" || column.scale != 0) {
		return false;
	}
	out.sql = mssql::QuoteIdentifier(bind_data.all_column_names[table_col_idx]);
	out.is_column = true;
	out.nullable = column.is_nullable;
	return true;
}

//! The ORDER BY terms of a distance key, or false when it is not one the server can be given.
static bool DistanceOrderTerms(ClientContext &context, const BoundOrderByNode &order, const LogicalGet &get,
							   const LogicalProjection *projection, MSSQLCatalogScanBindData &bind_data,
							   string &out_terms) {
	const auto *expr = ThroughProjection(*order.expression, projection);
	mssql::VectorDistanceCall call;
	if (!expr || !mssql::MatchVectorDistanceCall(*expr, call) || !mssql::VectorDistancePushdown(context, bind_data)) {
		return false;
	}
	const bool parameterize = LoadScanParameterizeFilters(context);
	const auto mark = bind_data.complex_filter_params.params.size();
	const auto refuse = [&](const char *why) {
		bind_data.complex_filter_params.params.resize(mark);
		MSSQL_OPT_DEBUG(1, "  ORDER BY distance: %s", why);
		return false;
	};
	OrderDistanceOperand left;
	OrderDistanceOperand right;
	if (!OrderDistanceOperandOf(*call.left, call.dimensions, get, bind_data, parameterize, left) ||
		!OrderDistanceOperandOf(*call.right, call.dimensions, get, bind_data, parameterize, right)) {
		return refuse("an argument is neither a float32 vector column nor a constant FLOAT[n]");
	}
	if (!left.is_column && !right.is_column) {
		return refuse("two constants");
	}
	const auto *q = !left.is_column ? &left.facts : !right.is_column ? &right.facts : nullptr;
	mssql::VectorGuard guard;
	if (!mssql::VectorGuardFor(call.metric, call.dimensions, q, guard)) {
		return refuse("the constant lies outside the range the server computes as DuckDB");
	}
	const bool nullable = left.nullable || right.nullable;
	OrderByNullType null_order = order.null_order;
	if (null_order != OrderByNullType::NULLS_FIRST && null_order != OrderByNullType::NULLS_LAST) {
		if (nullable) {
			return refuse("a nullable key with no explicit NULL order");
		}
		null_order = OrderByNullType::NULLS_LAST;  // no NULL to place
	}
	const auto as_double = [&](double value) {
		return OrderParameter(bind_data, parameterize, "float",
							  mssql::codec::FormatSqlLiteral(Value::DOUBLE(value), LogicalType::DOUBLE,
															 mssql::codec::LiteralContext::Filter),
							  Value::DOUBLE(value));
	};
	const auto lo = guard.lo > 0 ? as_double(guard.lo) : string();
	const auto hi = as_double(guard.hi);
	const auto sql = mssql::BuildVectorDistanceSql(call.metric, call.negated, left.sql, left.is_column, right.sql,
												   right.is_column, lo, hi);
	out_terms = mssql::VectorDistanceOrderTerms(sql, order.type == OrderType::DESCENDING,
												null_order == OrderByNullType::NULLS_FIRST);
	return true;
}

//! A TopN led by a distance key: TOP (k) on the server, the TopN kept (DQ-2). The keys after it go as any other
//! ORDER BY key does; one that cannot sends nothing.
static void TryPushDistanceTopN(ClientContext &context, LogicalTopN &top_n, const MSSQLScanInfo &scan_info,
								MSSQLCatalogScanBindData &bind_data) {
	const auto mark = bind_data.complex_filter_params.params.size();
	string distance_terms;
	if (!DistanceOrderTerms(context, top_n.orders[0], *scan_info.get, scan_info.projection, bind_data,
							distance_terms)) {
		return;
	}
	string rest_clause;
	if (top_n.orders.size() > 1) {
		vector<BoundOrderByNode> rest;
		for (idx_t i = 1; i < top_n.orders.size(); i++) {
			rest.emplace_back(top_n.orders[i].type, top_n.orders[i].null_order, top_n.orders[i].expression->Copy());
		}
		if (ProcessOrderByNodes(rest, *scan_info.get, scan_info.projection, bind_data, true, rest_clause) !=
			rest.size()) {
			bind_data.complex_filter_params.params.resize(mark);
			MSSQL_OPT_DEBUG(1, "  ORDER BY distance: a later key cannot be pushed -- nothing pushed");
			return;
		}
	}
	bind_data.order_by_clause = distance_terms + (rest_clause.empty() ? "" : ", " + rest_clause);
	bind_data.top_n = static_cast<int64_t>(top_n.limit);
	MSSQL_OPT_DEBUG(1, "Distance TOP %llu (DuckDB's TopN kept): ORDER BY %s", (unsigned long long)top_n.limit,
					bind_data.order_by_clause.c_str());
}

static void TryPushTopN(ClientContext &context, unique_ptr<LogicalOperator> &plan) {
	if (plan->type != LogicalOperatorType::LOGICAL_TOP_N) {
		return;
	}
	if (plan->children.size() != 1) {
		return;
	}

	auto scan_info = FindMSSQLScan(plan->children[0]);
	if (!scan_info.get) {
		return;
	}

	auto &top_n = plan->Cast<LogicalTopN>();
	auto &bind_data = scan_info.get->bind_data->Cast<MSSQLCatalogScanBindData>();

	if (!IsOrderPushdownEnabled(context, bind_data)) {
		return;
	}

	// Only push when no offset
	if (top_n.offset > 0) {
		MSSQL_OPT_DEBUG(1, "OFFSET present in TopN - skipping pushdown");
		return;
	}

	MSSQL_OPT_DEBUG(1, "Detected LogicalTopN -> %sLogicalGet(mssql_catalog_scan) for %s.%s",
					scan_info.projection ? "Projection -> " : "", bind_data.schema_name.c_str(),
					bind_data.table_name.c_str());

	// A client-side filter would be applied after the server's TOP N, so the
	// TopN stays in the plan -- and with it DuckDB's sort, which the server's
	// order would not spare: an ORDER BY pushed under a kept TopN only costs the
	// server a sort.
	if (ScanHasClientSideFilters(context, *scan_info.get, bind_data)) {
		return;
	}

	// Spec 094 P1: a kNN -- TOP (k) by the server's distance, DuckDB's TopN kept.
	if (!top_n.orders.empty()) {
		const auto *first = ThroughProjection(*top_n.orders[0].expression, scan_info.projection);
		mssql::VectorDistanceCall call;
		if (first && mssql::MatchVectorDistanceCall(*first, call)) {
			TryPushDistanceTopN(context, top_n, scan_info, bind_data);
			return;
		}
	}

	string order_clause;
	idx_t pushed =
		ProcessOrderByNodes(top_n.orders, *scan_info.get, scan_info.projection, bind_data, true, order_clause);

	if (pushed == 0) {
		MSSQL_OPT_DEBUG(1, "No columns pushed down");
		return;
	}

	// Full pushdown: ORDER BY and TOP N, and the TopN replaced with its child
	// (Projection -> GET or just GET). A partial one pushes nothing: the TopN
	// stays and sorts anyway, and a partial key -- possibly a non-sargable one
	// -- would only have the server sort the whole table for it (review of
	// #387).
	if (pushed == top_n.orders.size()) {
		bind_data.order_by_clause = order_clause;
		bind_data.top_n = static_cast<int64_t>(top_n.limit);
		MSSQL_OPT_DEBUG(1, "Full TOP %llu pushdown with ORDER BY: %s", (unsigned long long)top_n.limit,
						order_clause.c_str());
		plan = std::move(plan->children[0]);
	} else {
		MSSQL_OPT_DEBUG(1, "Partial ORDER BY (%llu/%llu) - nothing pushed, keeping LogicalTopN",
						(unsigned long long)pushed, (unsigned long long)top_n.orders.size());
	}
}

//------------------------------------------------------------------------------
// Main optimizer entry point
//------------------------------------------------------------------------------
//===----------------------------------------------------------------------===//
// Issue #239: two scans of one catalog cannot share a pinned connection
//===----------------------------------------------------------------------===//
//
// An explicit transaction pins ONE TDS connection per catalog, and every read on
// that catalog is routed to it. A scan holds that connection from InitGlobal
// until its last row is drained, and DuckDB does not promise to drain one source
// before initializing the next — a decorrelated subquery (LEFT_DELIM_JOIN +
// DELIM_SCAN) initializes both, and the second batch finds the connection in
// Executing:
//
//     Cannot execute: connection not in Idle state (current: Executing)
//
// With threads > 1 the two run concurrently and it is a torn stream instead.
//
// So: in an explicit transaction, a plan with MORE THAN ONE scan of the same
// catalog materializes all of them. Autocommit gives each scan its own pooled
// connection -- except for a catalog the statement writes to and joins (issue
// #451), which is pinned as in a transaction, and a pool of one (#380).
//
// ALL of them, not "all but the first": which source DuckDB initializes first is
// a scheduling detail rather than a plan property, and the DELIM case initializes
// both before draining either. duckdb-postgres, which has the same one-connection
// constraint, does the same.
//
// Memory is bounded by the buffer manager — ColumnDataCollection spills — and the
// shape that needs this is metadata-sized by nature: it is a transaction doing
// several reads of its own catalog, not a bulk scan.
// The scans of one catalog a plan holds: the catalog scans, which the flag
// below can materialise, and the raw mssql_scan / mssql_scan_params ones, which
// since spec 075 run at InitGlobal too and materialise there unconditionally
// inside a transaction. A raw scan counts towards "more than one" because the
// catalog scan beside it must drain before it, or after it -- never alongside.
struct MSSQLCatalogScanTally {
	vector<MSSQLCatalogScanBindData *> catalog_scans;
	idx_t raw_scans = 0;
	//! The raw scans' bind data, for the join mark (issue #451) -- a raw scan
	//! is never flagged for materialisation here (it decides at init).
	vector<MSSQLScanBindData *> raw_scan_data;
};

// The raw scans: the two that describe at bind and, since spec 081, the two that
// take the caller's shape. All four execute at InitGlobal on the same connection.
static bool IsRawScanName(const string &name) {
	return name == "mssql_scan" || name == "mssql_scan_params" || name == "mssql_scan_unsafe" ||
		   name == "mssql_scan_params_unsafe";
}

static void CollectCatalogScans(LogicalOperator &op, case_insensitive_map_t<MSSQLCatalogScanTally> &by_catalog) {
	if (op.type == LogicalOperatorType::LOGICAL_GET) {
		auto &get = op.Cast<LogicalGet>();
		// static_cast, not dynamic_cast: this repo keeps RTTI off the planning path
		// (job 1124 removed one from MSSQLCatalogScanCardinality for the same
		// reason; mssql_storage.cpp and azure_secret_reader.cpp say why). The
		// function-name test above is the discriminator — a LogicalGet naming
		// mssql_catalog_scan can only carry our bind data, because we are the only
		// thing that binds it.
		if (get.function.GetName().GetIdentifierName() == "mssql_catalog_scan" && get.bind_data) {
			auto &bind_data = get.bind_data->Cast<MSSQLCatalogScanBindData>();
			by_catalog[bind_data.context_name].catalog_scans.push_back(&bind_data);
		} else if (IsRawScanName(get.function.GetName().GetIdentifierName()) && get.bind_data) {
			auto &bind_data = get.bind_data->Cast<MSSQLScanBindData>();
			by_catalog[bind_data.context_name].raw_scans++;
			by_catalog[bind_data.context_name].raw_scan_data.push_back(&bind_data);
		}
	}
	for (auto &child : op.children) {
		CollectCatalogScans(*child, by_catalog);
	}
}

// Spec 075 W3: the catalogs the plan WRITES to. A COPY (BulkLoadBCP) and an
// INSERT run on the same pinned connection as a scan of their own catalog, and
// a scan still open when the sink sends its first batch collides with it -- the
// bulk load with `connection not in Idle state`, the INSERT past its first
// batch the same way. So one scan is one too many when the plan also sinks into
// that catalog.
// Case-insensitive, because the two sides are spelled by different people. A
// scan is keyed by the attached catalog's own name; a COPY's is
// MSSQLCopyBindData::catalog_name, taken verbatim from the URI's first path
// segment -- and DuckDB resolves catalog aliases case-insensitively, so
// 'mssql://SK75/dbo/dst' is a legal way to write a sink into `sk75`. Matching
// those with a case-sensitive set silently finds no sink and skips the
// materialization, which is issue #239 back again with no diagnostic.
//! `joining` (issue #451): the catalogs an AUTOCOMMIT statement joins -- runs on
//! as a transaction of one statement, on one pinned connection
//! (ConnectionProvider::JoinStatementTransaction): every UPDATE / DELETE / MERGE
//! target, an INSERT's when `insert_joins` (mssql_insert_use_bcp = false), a
//! CTAS's when `ctas_joins` (mssql_ctas_use_bcp = false) -- the same settings
//! PlanInsert and the CTAS planner read. A COPY never joins: it keeps its own
//! commits and its writers.
static void CollectSinkCatalogs(LogicalOperator &op, case_insensitive_set_t &catalogs, case_insensitive_set_t &joining,
								bool insert_joins, bool ctas_joins) {
	if (op.type == LogicalOperatorType::LOGICAL_COPY_TO_FILE) {
		auto &copy = op.Cast<LogicalCopyToFile>();
		if (copy.function.name == "bcp" && copy.bind_data) {
			const auto &name = copy.bind_data->Cast<MSSQLCopyBindData>().catalog_name;
			MSSQL_OPT_DEBUG(1, "sink: COPY into catalog '%s'", name.c_str());
			catalogs.insert(name);
		}
	} else if (op.type == LogicalOperatorType::LOGICAL_INSERT) {
		auto &insert = op.Cast<LogicalInsert>();
		auto &catalog = insert.table.ParentCatalog();
		if (catalog.GetCatalogType() == "mssql") {
			MSSQL_OPT_DEBUG(1, "sink: INSERT into catalog '%s'", catalog.GetName().GetIdentifierName().c_str());
			catalogs.insert(catalog.GetName().GetIdentifierName());
			if (insert_joins) {
				joining.insert(catalog.GetName().GetIdentifierName());
			}
		}
	} else if (op.type == LogicalOperatorType::LOGICAL_UPDATE || op.type == LogicalOperatorType::LOGICAL_DELETE) {
		// Spec 080 PR 1: an UPDATE / DELETE sends its batches down the same
		// connection as the scan that feeds it -- the pinned one in a
		// transaction, the pool's only one on a pool of one. The scan is
		// materialised first, so the executors send as rows arrive; they used
		// to defer every batch to Finalize in a transaction, and on a pool of
		// one in autocommit they waited out mssql_acquire_timeout. (A MERGE
		// into the catalog is a staged MERGE by now, below.)
		TableCatalogEntry *table = nullptr;
		if (op.type == LogicalOperatorType::LOGICAL_UPDATE) {
			table = &op.Cast<LogicalUpdate>().table;
		} else {
			table = &op.Cast<LogicalDelete>().table;
		}
		auto &catalog = table->ParentCatalog();
		if (catalog.GetCatalogType() == "mssql") {
			MSSQL_OPT_DEBUG(1, "sink: DML into catalog '%s'", catalog.GetName().GetIdentifierName().c_str());
			catalogs.insert(catalog.GetName().GetIdentifierName());
			joining.insert(catalog.GetName().GetIdentifierName());
		}
	} else if (op.type == LogicalOperatorType::LOGICAL_EXTENSION_OPERATOR &&
			   dynamic_cast<MSSQLLogicalStagedMerge *>(&op)) {
		// Spec 080 D4: a staged MERGE writes #src and runs its statement on
		// the statement's pinned connection, so a scan of its catalog feeding
		// the source is materialised and joins, as for UPDATE / DELETE. Told
		// by its class, not GetExtensionName(): another extension's operator
		// need not implement that serialization hook, and the base one throws
		// (review of #478).
		auto &catalog = dynamic_cast<MSSQLLogicalStagedMerge &>(op).table.ParentCatalog();
		MSSQL_OPT_DEBUG(1, "sink: staged MERGE into catalog '%s'", catalog.GetName().GetIdentifierName().c_str());
		catalogs.insert(catalog.GetName().GetIdentifierName());
		joining.insert(catalog.GetName().GetIdentifierName());
	} else if (op.type == LogicalOperatorType::LOGICAL_CREATE_TABLE) {
		// Issue #380: a CTAS into this catalog. On a pool of one its rows go as
		// statements on the one connection -- pinned in a transaction, the pool's
		// only one outside it -- which the source scan must have given back first.
		auto &catalog = op.Cast<LogicalCreateTable>().schema.ParentCatalog();
		if (catalog.GetCatalogType() == "mssql") {
			MSSQL_OPT_DEBUG(1, "sink: CTAS into catalog '%s'", catalog.GetName().GetIdentifierName().c_str());
			catalogs.insert(catalog.GetName().GetIdentifierName());
			if (ctas_joins) {
				joining.insert(catalog.GetName().GetIdentifierName());
			}
		}
	}
	for (auto &child : op.children) {
		CollectSinkCatalogs(*child, catalogs, joining, insert_joins, ctas_joins);
	}
}

//! Issue #380: the catalog's pool holds at most one connection. Then autocommit
//! shares one connection between the scans and the sink as surely as a
//! transaction does -- they merely take turns at the pool -- and a scan still
//! streaming holds the only connection the next one waits for until
//! mssql_acquire_timeout.
static bool HasSingleConnectionPool(ClientContext &context, const string &catalog_name) {
	auto catalog = Catalog::GetCatalogEntry(context, Identifier(catalog_name));
	if (!catalog || catalog->GetCatalogType() != "mssql") {
		return false;
	}
	return catalog->Cast<MSSQLCatalog>().GetConnectionLimit() <= 1;
}

static void MaterializeSharedConnectionScans(ClientContext &context, LogicalOperator &plan) {
	// Autocommit gives every scan its own pooled connection, so there is nothing
	// to share and nothing to serialize -- unless the pool has only one to give
	// (HasSingleConnectionPool). The transaction test is the same one the DML
	// executors use to decide whether they are on a pinned connection.
	const bool autocommit = context.transaction.IsAutoCommit();
	// Case-insensitive, like sink_catalogs below and like DuckDB's own catalog
	// lookup: the two producers of this key spell it differently. A catalog
	// scan is keyed by MSSQLCatalog::GetContextName() (the alias as ATTACHed),
	// a raw mssql_scan by the user's literal first argument. Keyed by case,
	// `FROM mssql_scan('SK75', ...) x, sk75.dbo.t y` tallied as two catalogs of
	// one scan each, and neither reached `scans < 2`. Measured both ways, that
	// split does not currently produce the #239 collision: a raw scan
	// materialises at InitGlobal unconditionally inside a transaction (spec
	// 075), so the two never hold the connection at once. This is a
	// consistency fix -- the key must agree with DuckDB's case-insensitive
	// catalog names, as sink_catalogs below already does -- and the test in
	// test/sql/transaction says the same in its header. The has_sink lookup
	// had the same split. HasSingleConnectionPool looks the key up through
	// DuckDB's case-insensitive catalog lookup, so either spelling finds it.
	case_insensitive_map_t<MSSQLCatalogScanTally> by_catalog;
	CollectCatalogScans(plan, by_catalog);
	if (by_catalog.empty()) {
		return;
	}
	case_insensitive_set_t sink_catalogs;
	case_insensitive_set_t joining_catalogs;
	CollectSinkCatalogs(plan, sink_catalogs, joining_catalogs, !LoadInsertConfig(context).use_bcp,
						!LoadCTASUseBCP(context));
	for (auto &entry : by_catalog) {
		// A catalog the statement writes to is pinned for it even in autocommit
		// (issue #451): its scans share the connection with the sink as they do
		// in a transaction, so the same rule applies -- and each of them joins
		// at its own init, whichever DuckDB initialises first.
		const bool joining = joining_catalogs.count(entry.first) > 0;
		if (joining) {
			for (auto *bind_data : entry.second.catalog_scans) {
				bind_data->joins_statement = true;
			}
			for (auto *bind_data : entry.second.raw_scan_data) {
				bind_data->joins_statement = true;
			}
		}
		if (autocommit && !HasSingleConnectionPool(context, entry.first) && !joining) {
			continue;
		}
		auto &tally = entry.second;
		const idx_t scans = tally.catalog_scans.size() + tally.raw_scans;
		const bool has_sink = sink_catalogs.count(entry.first) > 0;
		MSSQL_OPT_DEBUG(1, "catalog '%s': %llu catalog scan(s), %llu raw scan(s), sink=%d", entry.first.c_str(),
						(unsigned long long)tally.catalog_scans.size(), (unsigned long long)tally.raw_scans,
						has_sink ? 1 : 0);
		if (scans < 2 && !has_sink) {
			continue;
		}
		for (auto *bind_data : tally.catalog_scans) {
			bind_data->requires_materialization = true;
		}
	}
}

void MSSQLOptimizer::Optimize(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
	// Try each pattern on the current node
	TryPushTopN(input.context, plan);
	TryPushLimitOrderBy(input.context, plan);
	TryPushOrderBy(input.context, plan);

	// Recurse into children
	for (auto &child : plan->children) {
		Optimize(input, child);
	}
}

//! Spec 080 D4: replace each MERGE into a catalog table, wherever it sits
//! (under EXPLAIN, PREPARE, ...).
static void RewriteMerges(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &op) {
	if (op->type == LogicalOperatorType::LOGICAL_MERGE_INTO &&
		op->Cast<LogicalMergeInto>().table.ParentCatalog().GetCatalogType() == "mssql") {
		mssql::RewriteMerge(input.context, input.optimizer, op);
		// The source under it may hold another MERGE no more than the binder's
		// tree did: nothing below a MERGE is a MERGE.
		return;
	}
	for (auto &child : op->children) {
		RewriteMerges(input, child);
	}
}

//! The binder's cast that drops a CRS (GEOMETRY(crs) to a bare GEOMETRY), and the type before it.
static bool DropsCrs(const Expression &expr, LogicalType &source) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION || !BoundCastExpression::IsCast(expr)) {
		return false;
	}
	const auto &target = expr.GetReturnType();
	if (target.id() != LogicalTypeId::GEOMETRY || GeoType::HasCRS(target)) {
		return false;
	}
	auto &cast = expr.Cast<BoundFunctionExpression>();
	source = BoundCastExpression::SourceType(cast);
	return source.id() == LogicalTypeId::GEOMETRY && GeoType::HasCRS(source) && !BoundCastExpression::IsTryCast(cast);
}

static void StripCast(unique_ptr<Expression> &expr) {
	auto child = std::move(BoundCastExpression::ChildMutable(expr->Cast<BoundFunctionExpression>()));
	expr = std::move(child);
}

//! How `expr` reads column `column` of `table`: 0 not at all, 1 as the whole expression, 2 inside another.
static int ReadsColumn(Expression &expr, TableIndex table, idx_t column, bool top = true) {
	int reads = 0;
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
		auto &ref = expr.Cast<BoundColumnRefExpression>();
		if (ref.Binding().table_index == table && ref.Binding().column_index.GetIndex() == column) {
			reads = top && ref.Depth() == 0 ? 1 : 2;
		}
	}
	ExpressionIterator::EnumerateChildren(
		expr, [&](Expression &child) { reads = MaxValue(reads, ReadsColumn(child, table, column, false)); });
	return reads;
}

//! A VALUES list's column whose every row the binder cast from one GEOMETRY(crs): the casts left out, the column
//! typed by the CRS. False (nothing changed) otherwise.
static bool KeepValuesCrs(LogicalExpressionGet &get, idx_t column, LogicalType &source) {
	if (get.expressions.empty()) {
		return false;
	}
	for (auto &row : get.expressions) {
		LogicalType row_source;
		if (column >= row.size() || !DropsCrs(*row[column], row_source) ||
			(!source.IsValid() ? false : !(row_source == source))) {
			return false;
		}
		source = row_source;
	}
	for (auto &row : get.expressions) {
		StripCast(row[column]);
	}
	get.expr_types[column] = source;
	return true;
}

//! Spec 093 T6 (D6 § Write): a written geometry takes the SRID of its source's CRS, which the binder's cast to
//! the column's GEOMETRY drops -- and once the optimizer folds that cast into a constant (a VALUES list, a constant
//! SET), the plan no longer shows it. So under an INSERT / UPDATE of a catalog table the projection feeding it (and
//! a VALUES list under that projection) keeps the value before that cast, and every reference to it is retyped: the
//! column's type carries the CRS through folding to the sink (`SourceSrid`), which reads the same string either
//! way. Only a cast that drops a CRS; a geography column's GEOMETRY('OGC:CRS84') keeps its own.
static void KeepSpatialCrsUnderDml(unique_ptr<LogicalOperator> &op) {
	const bool insert = op->type == LogicalOperatorType::LOGICAL_INSERT &&
						op->Cast<LogicalInsert>().table.ParentCatalog().GetCatalogType() == "mssql";
	const bool update = op->type == LogicalOperatorType::LOGICAL_UPDATE &&
						op->Cast<LogicalUpdate>().table.ParentCatalog().GetCatalogType() == "mssql";
	if ((insert || update) && !op->children.empty() &&
		op->children[0]->type == LogicalOperatorType::LOGICAL_PROJECTION) {
		auto &projection = op->children[0]->Cast<LogicalProjection>();
		optional_ptr<LogicalExpressionGet> values;
		if (!projection.children.empty() &&
			projection.children[0]->type == LogicalOperatorType::LOGICAL_EXPRESSION_GET) {
			values = projection.children[0]->Cast<LogicalExpressionGet>();
		}
		bool changed = false;
		for (idx_t j = 0; j < projection.expressions.size(); j++) {
			auto &expr = projection.expressions[j];
			LogicalType source;
			bool kept = false;
			if (DropsCrs(*expr, source)) {
				StripCast(expr);
				kept = true;
			} else if (values && expr->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
				auto &ref = expr->Cast<BoundColumnRefExpression>();
				const idx_t column = ref.Binding().column_index.GetIndex();
				// Only a column the projection reads whole, once: anything over it was bound to the bare type.
				int readers = 0;
				bool whole = ref.Binding().table_index == values->table_index && ref.Depth() == 0;
				for (auto &other : projection.expressions) {
					const int reads = ReadsColumn(*other, values->table_index, column);
					readers += reads != 0;
					whole = whole && reads != 2;
				}
				if (whole && readers == 1 && KeepValuesCrs(*values, column, source)) {
					ref.SetReturnType(source);
					values->ResolveOperatorTypes();
					kept = true;
				}
			}
			changed = changed || kept;
			if (kept && update) {
				// The UPDATE reads the projection's columns by bare references, bound to the bare type.
				for (auto &read : op->expressions) {
					if (ReadsColumn(*read, projection.table_index, j) == 1) {
						read->SetReturnType(source);
					}
				}
			}
		}
		if (changed) {
			projection.ResolveOperatorTypes();
		}
	}
	for (auto &child : op->children) {
		KeepSpatialCrsUnderDml(child);
	}
}

void MSSQLOptimizer::PreOptimizeRoot(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
	RewriteMerges(input, plan);
	KeepSpatialCrsUnderDml(plan);
}

void MSSQLOptimizer::OptimizeRoot(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
	Optimize(input, plan);
	// Spec 094 P3: a spatial join's bounding-box hint, now that each join's sides are fixed.
	mssql::InsertSpatialJoinHints(input, plan);
	// Whole-plan property, so it runs once at the root rather than per node.
	MaterializeSharedConnectionScans(input.context, *plan);
}

}  // namespace duckdb
