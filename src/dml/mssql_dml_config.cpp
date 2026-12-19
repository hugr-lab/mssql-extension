#include "dml/mssql_dml_config.hpp"
#include "connection/mssql_settings.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/main/client_context.hpp"

namespace duckdb {

//===----------------------------------------------------------------------===//
// MSSQLDMLConfig::Validate
//===----------------------------------------------------------------------===//

void MSSQLDMLConfig::Validate() const {
	if (batch_size == 0) {
		throw InvalidInputException("mssql_dml_batch_size must be >= 1");
	}
	if (max_parameters == 0) {
		throw InvalidInputException("mssql_dml_max_parameters must be >= 1");
	}
	// Warn if batch_size might exceed parameter limit with reasonable column count
	// A typical UPDATE with 5 columns + 1 PK = 6 params per row
	// At batch_size 500 that's 3000 params which exceeds 2000
	// But we compute effective batch size at runtime, so this is just validation
}

//===----------------------------------------------------------------------===//
// LoadDMLConfig - Load configuration from DuckDB settings
//===----------------------------------------------------------------------===//

MSSQLDMLConfig LoadDMLConfig(ClientContext &context) {
	MSSQLDMLConfig config;
	config.batch_size = static_cast<idx_t>(MSSQLSettingInt(context, "mssql_dml_batch_size"));
	config.max_parameters = static_cast<idx_t>(MSSQLSettingInt(context, "mssql_dml_max_parameters"));
	config.stage_threshold = static_cast<idx_t>(MSSQLSettingInt(context, "mssql_dml_stage_threshold"));

	// Validate loaded config
	config.Validate();

	return config;
}

}  // namespace duckdb
