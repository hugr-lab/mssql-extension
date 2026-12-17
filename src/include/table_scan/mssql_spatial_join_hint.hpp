//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// table_scan/mssql_spatial_join_hint.hpp
//
// Spec 094 P3 (D4): a spatial join's bounding-box hint. The spatial extension's own spatial join pushes the build
// side's extent into the probe scan (X7); without that extension a join on core's `&&` / ST_Intersects_Extent is a
// blockwise nested loop, which pushes nothing (research Q2). For it, MSSQLOptimizer's post-optimize pass
// (InsertSpatialJoinHints) puts this operator on the join's build side, X, when the probe is a catalog table: a
// pass-through sink that folds X's extent and, at Finalize, pushes into the probe scan's DynamicTableFilterSet an
// optional `st_intersects_extent(column, <the union extent>)` -- which the scan renders as P2a's envelope test, a
// superset the join re-checks. Cleared at the start of each execution (a prepared plan run again).
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/planner/operator/logical_extension_operator.hpp"
#include "duckdb/planner/table_filter_set.hpp"

namespace duckdb {

//! What the hint pushes and where.
struct MSSQLSpatialHintTarget {
	//! The probe scan's dynamic filters (LogicalGet::dynamic_filters, shared with its physical scan).
	shared_ptr<DynamicTableFilterSet> filters;
	//! The probe column's position among the scan's column ids.
	ProjectionIndex column;
	//! `st_intersects_extent(BoundReference(0), <constant>)` bound by the optimizer; its constant is replaced by the
	//! extent at Finalize.
	unique_ptr<Expression> filter_template;
	LogicalType column_type;
	//! ST_DWithin's distance (0 for the predicates whose matches imply the envelopes meet).
	double grow = 0;
	//! The probe column's name, for EXPLAIN.
	string column_name;
};

class MSSQLLogicalSpatialHint : public LogicalExtensionOperator {
public:
	MSSQLLogicalSpatialHint(MSSQLSpatialHintTarget target, ColumnBinding build_column);

	MSSQLSpatialHintTarget target;
	//! X's geometry, in its child's bindings.
	ColumnBinding build_column;

	string GetName() const override {
		return "MSSQL_SPATIAL_JOIN_HINT";
	}
	string GetExtensionName() const override {
		return "mssql_spatial_join_hint";
	}
	InsertionOrderPreservingMap<string> ParamsToString() const override;
	vector<ColumnBinding> GetColumnBindings() override;
	//! The plan is never serialised: the hint is the optimizer's, made where the plan runs.
	void Serialize(Serializer &serializer) const override;
	PhysicalOperator &CreatePlan(ClientContext &context, PhysicalPlanGenerator &planner) override;

protected:
	void ResolveTypes() override;
};

class MSSQLPhysicalSpatialHint : public PhysicalOperator {
public:
	static constexpr const PhysicalOperatorType TYPE = PhysicalOperatorType::EXTENSION;

	MSSQLPhysicalSpatialHint(PhysicalPlan &plan, vector<LogicalType> types, idx_t estimated_cardinality,
							 MSSQLSpatialHintTarget target, idx_t build_column);

	string GetName() const override {
		return "MSSQL_SPATIAL_JOIN_HINT";
	}
	InsertionOrderPreservingMap<string> ParamsToString() const override;

	bool IsSink() const override {
		return true;
	}
	//! Each thread folds its own extent and rows; Combine merges them under the global state's mutex.
	bool ParallelSink() const override {
		return true;
	}
	bool IsSource() const override {
		return true;
	}
	OrderPreservationType SourceOrder() const override {
		return OrderPreservationType::NO_ORDER;
	}

	unique_ptr<GlobalSinkState> GetGlobalSinkState(ClientContext &context) const override;
	unique_ptr<LocalSinkState> GetLocalSinkState(ExecutionContext &context) const override;
	SinkResultType Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const override;
	SinkCombineResultType Combine(ExecutionContext &context, OperatorSinkCombineInput &input) const override;
	SinkFinalizeType Finalize(Pipeline &pipeline, Event &event, ClientContext &context,
							  OperatorSinkFinalizeInput &input) const override;

	unique_ptr<GlobalSourceState> GetGlobalSourceState(ClientContext &context) const override;
	SourceResultType GetDataInternal(ExecutionContext &context, DataChunk &chunk,
									 OperatorSourceInput &input) const override;

private:
	MSSQLSpatialHintTarget target_;
	idx_t build_column_;
};

namespace mssql {

//! Spec 094 P3: puts MSSQLLogicalSpatialHint on the build side of every join it can hint (D4's rules). Run from
//! MSSQLOptimizer::OptimizeRoot, after DuckDB's join-order optimizer has fixed each join's sides.
void InsertSpatialJoinHints(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan);

}  // namespace mssql
}  // namespace duckdb
