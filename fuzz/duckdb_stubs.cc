// What the codecs name and no harness reaches, for the harnesses that link libduckdb (fuzz/build.sh,
// ensure_duckdb_objs): each is defined in a file that brings the catalog or the settings with it. They abort rather
// than answer: a stub with a plausible value could hide a wrong turn.
#include "connection/mssql_settings.hpp"
#include "copy/target_resolver.hpp"
#include "query/mssql_result_stream.hpp"

#include <cstdlib>

namespace duckdb {

bool MSSQLSettingBool(ClientContext &, const char *) {
	std::abort();
}

namespace mssql {

bool BCPColumnMetadata::IsVariableLengthUSHORT() const {
	std::abort();
}

BCPColumnMetadata BCPColumnMetadata::FromServerColumn(const string &, const string &, int16_t, uint8_t, uint8_t, bool,
													  const string &) {
	std::abort();
}

// The exception: RETURNING logs its columns' notes, and the WARNINGs are the result stream's, which brings the
// connection layer. What they say is not under test.
uint8_t LogSpatialNotes(ClientContext &, const tds::ColumnMetadata &, const codec::spatial::SpatialColumnNotes &,
						uint8_t warned) {
	return warned;
}
bool LogVariantNotes(ClientContext &, const tds::ColumnMetadata &, const codec::variant::VariantColumnNotes &) {
	return false;
}

}  // namespace mssql
}  // namespace duckdb
