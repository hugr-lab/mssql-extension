#include "dml/mssql_physical_staged_dml.hpp"
#include "connection/mssql_connection_provider.hpp"

namespace duckdb {

MSSQLPhysicalStagedDml::MSSQLPhysicalStagedDml(PhysicalPlan &plan, vector<LogicalType> types,
											   idx_t estimated_cardinality, MSSQLStagedDmlTarget target)
	: PhysicalOperator(plan, TYPE, std::move(types), estimated_cardinality), target_(std::move(target)) {}

SinkResultType MSSQLPhysicalStagedDml::Sink(ExecutionContext &context, DataChunk &chunk,
											OperatorSinkInput &input) const {
	auto &gstate = input.global_state.Cast<MSSQLStagedDmlGlobalSinkState>();
	std::lock_guard<std::mutex> lock(gstate.mutex);
	if (target_.hold_until_finalize) {
		if (!gstate.held) {
			gstate.held = make_uniq<mssql::SpillingRows>(context.client, chunk.GetTypes());
		}
		gstate.held->Append(chunk);
		return SinkResultType::NEED_MORE_INPUT;
	}
	gstate.staged.Execute(context.client, chunk);
	return SinkResultType::NEED_MORE_INPUT;
}

SinkCombineResultType MSSQLPhysicalStagedDml::Combine(ExecutionContext &context,
													  OperatorSinkCombineInput &input) const {
	return SinkCombineResultType::FINISHED;
}

SinkFinalizeType MSSQLPhysicalStagedDml::Finalize(Pipeline &pipeline, Event &event, ClientContext &context,
												  OperatorSinkFinalizeInput &input) const {
	auto &gstate = input.global_state.Cast<MSSQLStagedDmlGlobalSinkState>();
	std::lock_guard<std::mutex> lock(gstate.mutex);
	if (gstate.held) {
		const auto rows = gstate.held->Finish();
		gstate.held.reset();
		for (auto &held_chunk : rows->Chunks()) {
			gstate.staged.Execute(context, held_chunk);
		}
	}
	gstate.rows = gstate.staged.Finalize(context);
	gstate.returned = gstate.staged.TakeReturned();
	return SinkFinalizeType::READY;
}

unique_ptr<GlobalSinkState> MSSQLPhysicalStagedDml::GetGlobalSinkState(ClientContext &context) const {
	// Issue #451: the statement runs on the catalog as a transaction of one.
	ConnectionProvider::JoinStatementTransaction(context, target_.catalog_name);
	return make_uniq<MSSQLStagedDmlGlobalSinkState>(context, target_);
}

SourceResultType MSSQLPhysicalStagedDml::GetDataInternal(ExecutionContext &context, DataChunk &chunk,
														 OperatorSourceInput &input) const {
	auto &gstate = sink_state->Cast<MSSQLStagedDmlGlobalSinkState>();
	std::lock_guard<std::mutex> lock(gstate.mutex);
	if (target_.returning) {
		// The RETURNING rows; none when nothing was selected.
		if (!gstate.returned) {
			return SourceResultType::FINISHED;
		}
		if (!gstate.scan_started) {
			gstate.returned->InitializeScan(gstate.scan_state);
			gstate.scan_started = true;
		}
		gstate.returned->Scan(gstate.scan_state, chunk);
		return chunk.size() == 0 ? SourceResultType::FINISHED : SourceResultType::HAVE_MORE_OUTPUT;
	}
	if (gstate.returned_count) {
		return SourceResultType::FINISHED;
	}
	chunk.SetChildCardinality(1);
	chunk.data[0].SetValue(0, Value::BIGINT(NumericCast<int64_t>(gstate.rows)));
	gstate.returned_count = true;
	return SourceResultType::FINISHED;
}

}  // namespace duckdb
