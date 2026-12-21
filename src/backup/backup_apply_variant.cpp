//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_apply_variant.cpp
//
// Spec 089 D6 (review of #851): a json document as a VARIANT DuckLake takes. DuckDB tags every non-negative JSON
// integer a UINT64, which DuckLake writes as an INT64 and refuses from 2^63 on, at any depth of the document: those
// integers are tagged DECIMAL(20,0), exact, and the rest is left as it is. [DuckDB]
//===----------------------------------------------------------------------===//

#include "backup/backup_apply.hpp"
#include "backup/backup_apply_tables.hpp"
#include "mssql_function_docs.hpp"

#include "duckdb/common/types/variant.hpp"
#include "duckdb/common/types/variant/variant_builder.hpp"
#include "duckdb/common/types/variant_iterator.hpp"
#include "duckdb/function/scalar_function.hpp"

#include <limits>

namespace duckdb {
namespace mssql {
namespace backup {

const char *const LAKE_VARIANT = "mssql_backup_lake_variant";

namespace {

bool PastInt64(const_data_ptr_t value) {
	return Load<uint64_t>(value) > static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
}

//! Whether a value of the chunk holds such an integer: most hold none, and are passed on as they are.
bool AnyPastInt64(const Vector &input, idx_t count) {
	RecursiveUnifiedVectorFormat format;
	Vector::RecursiveToUnifiedFormat(input, format);
	const UnifiedVariantVectorData variant(format);
	for (idx_t row = 0; row < count; row++) {
		if (!variant.RowIsValid(row)) {
			continue;
		}
		const auto data = const_data_ptr_cast(variant.GetData(row).GetData());
		const idx_t values = variant.GetValuesListEntry(row).length;
		for (idx_t i = 0; i < values; i++) {
			if (variant.GetTypeId(row, i) == VariantLogicalType::UINT64 &&
				PastInt64(data + variant.GetByteOffset(row, i))) {
				return true;
			}
		}
	}
	return false;
}

struct RetaggedSource {
	const VariantIterator &state;

	//! BuildVariant's source: the row emitted as it is, then each such integer of it pointed at a DECIMAL(20,0) put
	//! after the row's data (its eight bytes stay there, read by nothing). True for a NULL row.
	bool Emit(idx_t row, VariantBuilder &builder) const {
		const auto root = state.Root(row);
		if (root.IsNull()) {
			return true;
		}
		EmitIterator(root, builder);
		for (idx_t i = builder.row_values; i < builder.type_ids.size(); i++) {
			if (builder.type_ids[i] != static_cast<uint8_t>(VariantLogicalType::UINT64)) {
				continue;
			}
			const auto value = const_data_ptr_cast(builder.blob.data()) + builder.byte_offsets[i];
			if (!PastInt64(value)) {
				continue;
			}
			const hugeint_t exact(0, Load<uint64_t>(value));
			builder.type_ids[i] = static_cast<uint8_t>(VariantLogicalType::DECIMAL);
			builder.byte_offsets[i] = static_cast<uint32_t>(builder.blob.size());
			VariantBuilderAppendVarint(builder.blob, 20);
			VariantBuilderAppendVarint(builder.blob, 0);
			VariantBuilderAppendFixed<hugeint_t>(builder.blob, exact);
		}
		return false;
	}
};

void LakeVariantFunction(DataChunk &args, ExpressionState &, Vector &result) {
	const auto count = args.size();
	auto &input = args.data[0];
	if (!AnyPastInt64(input, count)) {
		result.Reference(input);
		return;
	}
	const VariantIterator state(input);
	RetaggedSource source{state};
	BuildVariant(source, count, result);
}

}  // namespace

void RegisterBackupLakeVariantFunction(ExtensionLoader &loader) {
	ScalarFunction function(LAKE_VARIANT, {LogicalType::VARIANT()}, LogicalType::VARIANT(), LakeVariantFunction);
	function.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	function.SetFallible();
	mssql::RegisterDocumentedFunction(
		loader, {function},
		{{"document"},
		 "A VARIANT as DuckLake can write it: every unsigned integer of 2^63 or more in it, at any depth, as an exact "
		 "DECIMAL(20,0) -- DuckLake stores a UINT64 as an INT64 and refuses such a value --, everything else as it is. "
		 "mssql_backup_apply writes json columns through it.",
		 {"mssql_backup_lake_variant('{\"id\": 18446744073709551615}'::JSON::VARIANT)"},
		 {"backup"}});
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
