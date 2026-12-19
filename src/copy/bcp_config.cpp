#include "copy/bcp_config.hpp"
#include "connection/mssql_settings.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"

#include <algorithm>

namespace duckdb {
namespace mssql {

BCPCopyConfig LoadBCPCopyConfig(ClientContext &context) {
	BCPCopyConfig config;
	config.flush_rows = static_cast<idx_t>(MSSQLSettingInt(context, "mssql_copy_flush_rows"));
	// Tri-state: whether the user chose is in the value ('auto' is the default), not in the setting's presence --
	// a registered setting always has one.
	config.tablock_choice = MSSQLParseTablockChoice(MSSQLSettingString(context, "mssql_copy_tablock"));
	config.utf8_collation = MSSQLSettingString(context, "mssql_utf8_collation");
	// Spec 060 D7: one setting decides what an unannotated VARCHAR becomes, on
	// both table-creating paths. The name is CTAS's for historical reasons.
	config.text_type_varchar = StringUtil::Upper(MSSQLSettingString(context, "mssql_ctas_text_type")) == "VARCHAR";
	const int64_t raw_length = MSSQLSettingInt(context, "mssql_default_string_length");
	config.default_string_length = raw_length <= 0 ? 0 : static_cast<int32_t>(std::min<int64_t>(raw_length, INT32_MAX));

	config.table_options = MSSQLTableOptions::FromSettings(context);

	return config;
}

}  // namespace mssql
}  // namespace duckdb
