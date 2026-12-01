// Spec 093 T6: spatial_validate -- the spatial extension's ST_IsValid on a column of a chunk.

#include "codec/clr/spatial_validate.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"

namespace duckdb {
namespace mssql {
namespace codec {
namespace spatial {

shared_ptr<SpatialValidator> SpatialValidator::Bind(ClientContext &context) {
	vector<unique_ptr<Expression>> arguments;
	arguments.push_back(make_uniq<BoundReferenceExpression>(LogicalType::GEOMETRY(), storage_t(0)));
	ErrorData error;
	unique_ptr<Expression> expression;
	try {
		FunctionBinder binder(context);
		expression = binder.BindScalarFunction(Identifier::DefaultSchema(), Identifier("st_isvalid"),
											   std::move(arguments), error);
	} catch (const std::exception &e) {
		// Not in the catalog (DuckDB's own error names the extension that has it): spatial is not loaded.
		ErrorData caught(e);
		if (caught.Type() != ExceptionType::CATALOG) {
			throw;
		}
		expression = nullptr;
	}
	if (!expression || expression->GetReturnType().id() != LogicalTypeId::BOOLEAN) {
		throw InvalidInputException(
			"MSSQL: spatial_validate checks each geometry / geography value written with the spatial extension's "
			"ST_IsValid, which is not loaded: INSTALL spatial; LOAD spatial -- or SET mssql_spatial_validate = false "
			"(the ATTACH / COPY option spatial_validate likewise)");
	}
	return shared_ptr<SpatialValidator>(new SpatialValidator(context, std::move(expression)));
}

void SpatialValidator::Validate(Vector &geometry, idx_t count, Vector &verdicts) const {
	DataChunk input;
	input.InitializeEmpty({LogicalType::GEOMETRY()});
	// A CRS is the type's extension info, the bytes the same: the function's argument is a plain GEOMETRY.
	input.data[0].Reinterpret(geometry);
	input.SetChildCardinality(count);
	ExpressionExecutor executor(context_, *expression_);
	executor.ExecuteExpression(input, verdicts);
}

bool SpatialValidator::IsValid(const Value &geometry) const {
	if (geometry.IsNull()) {
		return true;
	}
	Vector one(geometry.type(), 1);
	one.SetValue(0, geometry);
	Vector verdict(LogicalType::BOOLEAN, 1);
	Validate(one, 1, verdict);
	const auto answer = verdict.GetValue(0);
	return answer.IsNull() || answer.GetValue<bool>();
}

shared_ptr<SpatialValidator> ValidatorFor(ClientContext &context, int8_t catalog_option, int8_t copy_option) {
	bool validate;
	if (copy_option >= 0) {
		validate = copy_option == 1;
	} else if (catalog_option >= 0) {
		validate = catalog_option == 1;
	} else {
		Value setting;
		validate = context.TryGetCurrentSetting("mssql_spatial_validate", setting) && !setting.IsNull() &&
				   setting.GetValue<bool>();
	}
	return validate ? SpatialValidator::Bind(context) : nullptr;
}

}  // namespace spatial
}  // namespace codec
}  // namespace mssql
}  // namespace duckdb
