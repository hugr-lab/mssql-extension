//===----------------------------------------------------------------------===//
// codec/clr/spatial_validate.hpp
//
// Spec 093 T6 (D6 § Write, DQ-51): spatial_validate. The write kernel sets a value's V (valid) bit by simple checks,
// as GDAL's driver does without GEOS; under spatial_validate the spatial extension's ST_IsValid (GEOS) decides it as
// well -- found in DuckDB's catalog when the statement is planned (refused by name while spatial is not loaded: the
// extension does not link GEOS itself) and run once per chunk on a column, as any scalar function.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/types/vector.hpp"
#include "duckdb/planner/expression.hpp"

namespace duckdb {
class ClientContext;
namespace mssql {
namespace codec {
namespace spatial {

class SpatialValidator {
public:
	//! ST_IsValid(GEOMETRY) bound in `context`; throws, naming the setting and LOAD spatial, when it is not there.
	static shared_ptr<SpatialValidator> Bind(ClientContext &context);

	//! GEOS's verdict for the `count` values of `geometry` (a GEOMETRY, any CRS) into `verdicts` (BOOLEAN; a NULL
	//! value's verdict is NULL).
	void Validate(Vector &geometry, idx_t count, Vector &verdicts) const;
	//! One value's verdict; true for a NULL.
	bool IsValid(const Value &geometry) const;

private:
	SpatialValidator(ClientContext &context, unique_ptr<Expression> expression)
		: context_(context), expression_(std::move(expression)) {}

	ClientContext &context_;
	unique_ptr<Expression> expression_;
};

//! Whether a statement writing into `catalog_name`'s spatial columns validates them: the COPY option when it is
//! given (`copy_option` 0 / 1, -1 none), else the catalog's spatial_validate ATTACH option, else the setting
//! mssql_spatial_validate. Its validator when it does (bound now, so a missing spatial extension fails the
//! statement before anything is sent), else null.
shared_ptr<SpatialValidator> ValidatorFor(ClientContext &context, int8_t catalog_option, int8_t copy_option = -1);

}  // namespace spatial
}  // namespace codec
}  // namespace mssql
}  // namespace duckdb
