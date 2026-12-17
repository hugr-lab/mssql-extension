// Spec 094 P3 (D4): a spatial join's bounding-box hint -- see table_scan/mssql_spatial_join_hint.hpp.

#include "table_scan/mssql_spatial_join_hint.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

#include "catalog/mssql_column_info.hpp"
#include "connection/mssql_settings.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/common/types/geometry.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/filter/table_filter_functions.hpp"
#include "duckdb/planner/operator/logical_any_join.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "mssql_functions.hpp"
#include "table_scan/filter_encoder.hpp"

namespace duckdb {

namespace {

//! A LINESTRING from (x0, y0) to (x1, y1) as WKB: its extent is the box, whatever its degeneracy.
Value ExtentShape(double x0, double y0, double x1, double y1) {
	uint8_t wkb[1 + 4 + 4 + 4 * 8];
	wkb[0] = 1;	 // little endian
	const uint32_t type = 2;
	const uint32_t points = 2;
	std::memcpy(wkb + 1, &type, 4);
	std::memcpy(wkb + 5, &points, 4);
	const double coords[4] = {x0, y0, x1, y1};
	std::memcpy(wkb + 9, coords, sizeof(coords));
	return Value::GEOMETRY(wkb, sizeof(wkb));
}

//! The filter's constant, the shape it compares with: the template's (possibly under CRS casts).
BoundConstantExpression *ConstantOf(Expression &expr) {
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
		return &expr.Cast<BoundConstantExpression>();
	}
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION && BoundCastExpression::IsCast(expr)) {
		return ConstantOf(*BoundCastExpression::ChildMutable(expr.Cast<BoundFunctionExpression>()));
	}
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
		for (auto &child : expr.Cast<BoundFunctionExpression>().GetChildrenMutable()) {
			auto constant = ConstantOf(*child);
			if (constant) {
				return constant;
			}
		}
	}
	return nullptr;
}

}  // namespace

//===--------------------------------------------------------------------===//
// Logical operator
//===--------------------------------------------------------------------===//

MSSQLLogicalSpatialHint::MSSQLLogicalSpatialHint(MSSQLSpatialHintTarget target_p, ColumnBinding build_column_p)
	: LogicalExtensionOperator(), target(std::move(target_p)), build_column(build_column_p) {}

InsertionOrderPreservingMap<string> MSSQLLogicalSpatialHint::ParamsToString() const {
	InsertionOrderPreservingMap<string> result;
	result["Probe Column"] = target.column_name;
	if (target.grow > 0) {
		result["Grown By"] = std::to_string(target.grow);
	}
	return result;
}

vector<ColumnBinding> MSSQLLogicalSpatialHint::GetColumnBindings() {
	return children[0]->GetColumnBindings();
}

void MSSQLLogicalSpatialHint::ResolveTypes() {
	types = children[0]->types;
}

void MSSQLLogicalSpatialHint::Serialize(Serializer &serializer) const {
	throw NotImplementedException("MSSQL: a spatial join hint cannot be serialized");
}

PhysicalOperator &MSSQLLogicalSpatialHint::CreatePlan(ClientContext &context, PhysicalPlanGenerator &planner) {
	estimated_cardinality = children[0]->EstimateCardinality(context);
	const auto bindings = children[0]->GetColumnBindings();
	idx_t position = DConstants::INVALID_INDEX;
	for (idx_t i = 0; i < bindings.size(); i++) {
		if (bindings[i] == build_column) {
			position = i;
			break;
		}
	}
	if (position == DConstants::INVALID_INDEX) {
		throw InternalException("MSSQL spatial join hint: the build side's geometry is not among its columns");
	}
	auto &child = planner.CreatePlan(*children[0]);
	MSSQLSpatialHintTarget copy;
	copy.filters = target.filters;
	copy.column = target.column;
	copy.filter_template = target.filter_template->Copy();
	copy.column_type = target.column_type;
	copy.grow = target.grow;
	copy.column_name = target.column_name;
	auto &op = planner.Make<MSSQLPhysicalSpatialHint>(types, estimated_cardinality, std::move(copy), position);
	op.children.push_back(child);
	return op;
}

//===--------------------------------------------------------------------===//
// Physical operator
//===--------------------------------------------------------------------===//

namespace {

class SpatialHintGlobalSinkState : public GlobalSinkState {
public:
	SpatialHintGlobalSinkState(ClientContext &context, const vector<LogicalType> &types)
		: rows(context, types), extent(GeometryExtent::Empty()) {}

	std::mutex mutex;
	ColumnDataCollection rows;
	GeometryExtent extent;
	//! A value whose extent could not be read: no hint (nothing is known to bound the matches).
	bool unknown = false;
};

class SpatialHintLocalSinkState : public LocalSinkState {
public:
	SpatialHintLocalSinkState(ClientContext &context, const vector<LogicalType> &types)
		: rows(context, types), extent(GeometryExtent::Empty()) {}

	ColumnDataCollection rows;
	GeometryExtent extent;
	bool unknown = false;
};

class SpatialHintGlobalSourceState : public GlobalSourceState {
public:
	ColumnDataScanState scan;
	bool initialized = false;
};

}  // namespace

MSSQLPhysicalSpatialHint::MSSQLPhysicalSpatialHint(PhysicalPlan &plan, vector<LogicalType> types,
												   idx_t estimated_cardinality, MSSQLSpatialHintTarget target,
												   idx_t build_column)
	: PhysicalOperator(plan, PhysicalOperatorType::EXTENSION, std::move(types), estimated_cardinality),
	  target_(std::move(target)),
	  build_column_(build_column) {}

InsertionOrderPreservingMap<string> MSSQLPhysicalSpatialHint::ParamsToString() const {
	InsertionOrderPreservingMap<string> result;
	result["Probe Column"] = target_.column_name;
	if (target_.grow > 0) {
		result["Grown By"] = std::to_string(target_.grow);
	}
	return result;
}

unique_ptr<GlobalSinkState> MSSQLPhysicalSpatialHint::GetGlobalSinkState(ClientContext &context) const {
	// A new execution of the plan (a prepared statement run again): the last execution's box is not this one's.
	target_.filters->ClearFilters(*this);
	return make_uniq<SpatialHintGlobalSinkState>(context, types);
}

unique_ptr<LocalSinkState> MSSQLPhysicalSpatialHint::GetLocalSinkState(ExecutionContext &context) const {
	return make_uniq<SpatialHintLocalSinkState>(context.client, types);
}

SinkResultType MSSQLPhysicalSpatialHint::Sink(ExecutionContext &context, DataChunk &chunk,
											  OperatorSinkInput &input) const {
	auto &local = input.local_state.Cast<SpatialHintLocalSinkState>();
	if (!local.unknown) {
		// NULL and EMPTY shapes add nothing: no predicate here holds for them.
		auto values = chunk.data[build_column_].Values<string_t>();
		try {
			for (auto entry : values) {
				if (entry.IsValid()) {
					Geometry::GetExtent(entry.GetValue(), local.extent);
				}
			}
		} catch (std::exception &) {
			local.unknown = true;
		}
	}
	local.rows.Append(chunk);
	return SinkResultType::NEED_MORE_INPUT;
}

SinkCombineResultType MSSQLPhysicalSpatialHint::Combine(ExecutionContext &context,
														OperatorSinkCombineInput &input) const {
	auto &global = input.global_state.Cast<SpatialHintGlobalSinkState>();
	auto &local = input.local_state.Cast<SpatialHintLocalSinkState>();
	std::lock_guard<std::mutex> guard(global.mutex);
	global.rows.Combine(local.rows);
	global.extent.Merge(local.extent);
	global.unknown = global.unknown || local.unknown;
	return SinkCombineResultType::FINISHED;
}

SinkFinalizeType MSSQLPhysicalSpatialHint::Finalize(Pipeline &pipeline, Event &event, ClientContext &context,
													OperatorSinkFinalizeInput &input) const {
	auto &global = input.global_state.Cast<SpatialHintGlobalSinkState>();
	if (global.unknown || !global.extent.HasXY() || !LoadSpatialPushdown(context)) {
		// No rows, only NULL / EMPTY shapes, an extent not known: nothing bounds the matches, nothing is pushed.
		return SinkFinalizeType::READY;
	}
	double x0 = global.extent.x_min;
	double y0 = global.extent.y_min;
	double x1 = global.extent.x_max;
	double y1 = global.extent.y_max;
	if (target_.grow > 0) {
		// As P2a grows a constant's extent for ST_DWithin: by d, and by 2^-40 of the coordinates' magnitude.
		const double scale = std::max({std::fabs(x0), std::fabs(x1), std::fabs(y0), std::fabs(y1), target_.grow, 1.0});
		const double grow = target_.grow + scale * std::ldexp(1.0, -40);
		x0 -= grow;
		y0 -= grow;
		x1 += grow;
		y1 += grow;
	}
	if (!std::isfinite(x0) || !std::isfinite(y0) || !std::isfinite(x1) || !std::isfinite(y1)) {
		return SinkFinalizeType::READY;
	}
	auto expression = target_.filter_template->Copy();
	auto constant = ConstantOf(*expression);
	if (!constant) {
		return SinkFinalizeType::READY;
	}
	constant->SetValue(ExtentShape(x0, y0, x1, y1));
	auto filter =
		make_uniq<ExpressionFilter>(CreateOptionalFilterExpression(std::move(expression), target_.column_type));
	target_.filters->PushFilter(*this, target_.column, std::move(filter));
	return SinkFinalizeType::READY;
}

unique_ptr<GlobalSourceState> MSSQLPhysicalSpatialHint::GetGlobalSourceState(ClientContext &context) const {
	return make_uniq<SpatialHintGlobalSourceState>();
}

SourceResultType MSSQLPhysicalSpatialHint::GetDataInternal(ExecutionContext &context, DataChunk &chunk,
														   OperatorSourceInput &input) const {
	auto &global = sink_state->Cast<SpatialHintGlobalSinkState>();
	auto &source = input.global_state.Cast<SpatialHintGlobalSourceState>();
	if (!source.initialized) {
		global.rows.InitializeScan(source.scan);
		source.initialized = true;
	}
	global.rows.Scan(source.scan, chunk);
	return chunk.size() == 0 ? SourceResultType::FINISHED : SourceResultType::HAVE_MORE_OUTPUT;
}

//===--------------------------------------------------------------------===//
// The optimizer pass
//===--------------------------------------------------------------------===//

namespace mssql {

namespace {

//! The join types whose probe rows a filter may remove (DuckDB's own join filters', JoinTypeIsSupported): not
//! LEFT, OUTER, ANTI, MARK or SINGLE, where a probe row the hint removed is one the join returns.
bool HintableJoin(JoinType type) {
	switch (type) {
	case JoinType::INNER:
	case JoinType::SEMI:
	case JoinType::RIGHT:
	case JoinType::RIGHT_SEMI:
		return true;
	default:
		return false;
	}
}

//! A column reference under DuckDB's casts between GEOMETRY types (they change the CRS only).
const BoundColumnRefExpression *ColumnUnderCrsCasts(const Expression &expr) {
	const Expression *current = &expr;
	while (current->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION && BoundCastExpression::IsCast(*current)) {
		const auto &child = BoundCastExpression::Child(current->Cast<BoundFunctionExpression>());
		if (current->GetReturnType().id() != LogicalTypeId::GEOMETRY ||
			child.GetReturnType().id() != LogicalTypeId::GEOMETRY) {
			return nullptr;
		}
		current = &child;
	}
	if (current->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
		return nullptr;
	}
	return &current->Cast<BoundColumnRefExpression>();
}

//! The spatial predicate of the join's condition: the condition itself or a conjunct of an AND.
const BoundFunctionExpression *SpatialPredicateOf(const Expression &condition, bool &within_distance) {
	if (condition.GetExpressionType() == ExpressionType::CONJUNCTION_AND) {
		for (auto &child : condition.Cast<BoundConjunctionExpression>().GetChildren()) {
			auto found = SpatialPredicateOf(*child, within_distance);
			if (found) {
				return found;
			}
		}
		return nullptr;
	}
	if (condition.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return nullptr;
	}
	auto &function = condition.Cast<BoundFunctionExpression>();
	const auto name = StringUtil::Lower(function.Function().GetName().GetIdentifierName());
	if (!FilterEncoder::IsSpatialSupersetPredicate(name, within_distance)) {
		return nullptr;
	}
	const auto &children = function.GetChildren();
	if (children.size() != (within_distance ? 3u : 2u) ||
		children[0]->GetReturnType().id() != LogicalTypeId::GEOMETRY ||
		children[1]->GetReturnType().id() != LogicalTypeId::GEOMETRY) {
		return nullptr;
	}
	return &function;
}

bool HasBinding(LogicalOperator &op, const ColumnBinding &binding) {
	for (auto &candidate : op.GetColumnBindings()) {
		if (candidate == binding) {
			return true;
		}
	}
	return false;
}

//! The catalog scan `binding` reads through projections and filters only (they commute with a filter): its Get and
//! the column's position among its column ids.
LogicalGet *ProbeScanOf(LogicalOperator &op, ColumnBinding binding, ProjectionIndex &column) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_GET: {
		auto &get = op.Cast<LogicalGet>();
		if (get.function.GetName().GetIdentifierName() != "mssql_catalog_scan" ||
			binding.table_index != get.table_index || !get.bind_data) {
			return nullptr;
		}
		if (get.bind_data->Cast<MSSQLCatalogScanBindData>().top_n > 0) {
			// A LIMIT / TopN MSSQLOptimizer took into the scan: a filter would change which N rows it picks (the
			// scan sends none under a TOP either).
			return nullptr;
		}
		column = binding.column_index;
		return &get;
	}
	case LogicalOperatorType::LOGICAL_PROJECTION: {
		auto &projection = op.Cast<LogicalProjection>();
		if (binding.table_index != projection.table_index ||
			binding.column_index.GetIndex() >= projection.expressions.size()) {
			return nullptr;
		}
		auto ref = ColumnUnderCrsCasts(*projection.expressions[binding.column_index.GetIndex()]);
		if (!ref) {
			return nullptr;
		}
		return ProbeScanOf(*op.children[0], ref->Binding(), column);
	}
	case LogicalOperatorType::LOGICAL_FILTER:
		return ProbeScanOf(*op.children[0], binding, column);
	default:
		return nullptr;
	}
}

void TryHint(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &op) {
	auto &join = op->Cast<LogicalAnyJoin>();
	if (!HintableJoin(join.join_type) || !join.condition) {
		return;
	}
	if (join.children[0]->HasVolatileExpressions()) {
		// A volatile value (nextval, random) between the join and the scan is computed per row that reaches it:
		// fewer rows, other values -- DuckDB's own join-filter pushdown refuses so too (review of P3).
		return;
	}
	bool within_distance = false;
	auto predicate = SpatialPredicateOf(*join.condition, within_distance);
	if (!predicate) {
		return;
	}
	const auto &children = predicate->GetChildren();
	auto first = ColumnUnderCrsCasts(*children[0]);
	auto second = ColumnUnderCrsCasts(*children[1]);
	if (!first || !second) {
		return;
	}
	double grow = 0;
	if (within_distance) {
		if (children[2]->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
			return;
		}
		const auto &value = children[2]->Cast<BoundConstantExpression>().GetValue();
		if (value.IsNull()) {
			return;
		}
		const auto as_double = value.DefaultTryCastAs(LogicalType::DOUBLE, nullptr, true);
		if (!as_double) {
			return;
		}
		grow = as_double->GetValue<double>();
		if (!std::isfinite(grow) || grow < 0) {
			return;
		}
	}
	// The probe (children[0]) must hold the catalog column, the build (children[1]) the other.
	auto &probe = *join.children[0];
	auto &build = *join.children[1];
	const BoundColumnRefExpression *probe_ref = nullptr;
	const BoundColumnRefExpression *build_ref = nullptr;
	if (HasBinding(probe, first->Binding()) && HasBinding(build, second->Binding())) {
		probe_ref = first;
		build_ref = second;
	} else if (HasBinding(probe, second->Binding()) && HasBinding(build, first->Binding())) {
		probe_ref = second;
		build_ref = first;
	} else {
		return;
	}
	ProjectionIndex column;
	auto get = ProbeScanOf(probe, probe_ref->Binding(), column);
	if (!get || !get->bind_data) {
		return;
	}
	auto &bind_data = get->bind_data->Cast<MSSQLCatalogScanBindData>();
	const auto &column_ids = get->GetColumnIds();
	if (column.GetIndex() >= column_ids.size()) {
		return;
	}
	const auto table_column = column_ids[column.GetIndex()].GetPrimaryIndex();
	if (table_column >= bind_data.mssql_columns.size() || table_column >= bind_data.all_types.size()) {
		return;
	}
	const auto &info = bind_data.mssql_columns[table_column];
	const auto type_name = StringUtil::Lower(info.sql_type_name);
	const auto &column_type = bind_data.all_types[table_column];
	if ((type_name != "geometry" && type_name != "geography") || column_type.id() != LogicalTypeId::GEOMETRY) {
		return;
	}
	// The filter, bound now: st_intersects_extent(the column, a shape whose extent is X's -- set at Finalize).
	auto reference = make_uniq<BoundReferenceExpression>(column_type, storage_t(0));
	auto placeholder = make_uniq<BoundConstantExpression>(ExtentShape(0, 0, 0, 0));
	unique_ptr<Expression> filter_template;
	try {
		filter_template = input.optimizer.BindScalarFunction(Identifier("st_intersects_extent"), std::move(reference),
															 std::move(placeholder));
	} catch (std::exception &) {
		return;
	}
	if (!filter_template) {
		return;
	}
	if (!get->dynamic_filters) {
		get->dynamic_filters = make_shared_ptr<DynamicTableFilterSet>();
	}
	MSSQLSpatialHintTarget target;
	target.filters = get->dynamic_filters;
	target.column = column;
	target.filter_template = std::move(filter_template);
	target.column_type = column_type;
	target.grow = grow;
	target.column_name = info.name;
	auto hint = make_uniq<MSSQLLogicalSpatialHint>(std::move(target), build_ref->Binding());
	hint->children.push_back(std::move(join.children[1]));
	hint->ResolveOperatorTypes();
	join.children[1] = std::move(hint);
}

void Walk(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &op) {
	for (auto &child : op->children) {
		Walk(input, child);
	}
	if (op->type == LogicalOperatorType::LOGICAL_ANY_JOIN) {
		TryHint(input, op);
	}
}

}  // namespace

void InsertSpatialJoinHints(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
	if (!LoadSpatialPushdown(input.context)) {
		return;
	}
	// With the spatial extension loaded its own spatial join takes these joins -- every predicate, INNER and RIGHT
	// -- and pushes the build side's extent into the probe scan itself, which the scan renders as this hint would be
	// (X7). The hint is for core's `&&` / ST_Intersects_Extent without it, planned as a blockwise nested loop.
	if (input.context.db->ExtensionIsLoaded("spatial")) {
		return;
	}
	Walk(input, plan);
}

}  // namespace mssql
}  // namespace duckdb
