#include "dml/insert/mssql_returning_parser.hpp"
#include "codec/code_page/code_page_codec.hpp"
#include "codec/staging/column_ops.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "query/mssql_result_stream.hpp"
#include "tds/encoding/type_converter.hpp"

namespace duckdb {

MSSQLReturningParser::MSSQLReturningParser(const MSSQLInsertTarget &target, const vector<idx_t> &returning_column_ids,
										   bool client_transcode, tds::GeometryAs geometry_as)
	: target_(target),
	  returning_column_ids_(returning_column_ids),
	  client_transcode_(client_transcode),
	  geometry_as_(geometry_as) {
	// Build result types from returning column indices
	for (auto col_idx : returning_column_ids_) {
		if (col_idx < target_.columns.size()) {
			result_types_.push_back(target_.columns[col_idx].duckdb_type);
		}
	}
}

void MSSQLReturningParser::Attach(mssql::DmlBatchOptions &options) {
	options.on_metadata = [this](const std::vector<tds::ColumnMetadata> &columns) {
		// A new result set: whatever came before it is not the RETURNING list.
		columns_ = columns;
		if (client_transcode_) {
			mssql::codec::code_page::ResolveWireCodePages(columns_);
		}
		for (auto &col : columns_) {
			col.geometry_as = geometry_as_;	 // spec 093 T5: a geometry / geography as the catalog reads it
		}
		rows_.clear();
	};
	options.on_row = [this](const tds::RowData &row, const std::vector<tds::ColumnMetadata> &) {
		rows_.push_back(row);
	};
}

unique_ptr<DataChunk> MSSQLReturningParser::TakeResult(ClientContext &context, MSSQLReturningWarned &warned) {
	if (rows_.empty()) {
		return nullptr;
	}
	// A RETURNING column is read bare under the same rule as a scan's (BuildReturningExpression).
	for (const auto &col : columns_) {
		const auto undecodable =
			client_transcode_ ? mssql::codec::code_page::UndecodableBareRead(col, std::string()) : std::string();
		if (!undecodable.empty()) {
			throw InvalidInputException(undecodable);
		}
	}
	if (columns_.size() != result_types_.size()) {
		throw IOException(
			"INSERT ... RETURNING on '%s.%s': the statement's last result set has %llu columns, "
			"the RETURNING list %llu",
			target_.schema_name, target_.table_name, (unsigned long long)columns_.size(),
			(unsigned long long)result_types_.size());
	}
	// Spec 103 D1: the types are the catalog's, the bytes the server's. A table changed outside the catalog (a column
	// altered from int to bigint) sends another width than the chunk's vectors hold.
	for (idx_t i = 0; i < columns_.size(); i++) {
		mssql::codec::staging::RequireWritableTarget(
			columns_[i], result_types_[i],
			"INSERT ... RETURNING on '" + target_.schema_name + "." + target_.table_name + "'");
	}
	// One INSERT statement carries at most 1000 rows (the 1000-constant cap,
	// spec 062 W1b), so its RETURNING rows fit one chunk.
	if (rows_.size() > STANDARD_VECTOR_SIZE) {
		throw IOException("INSERT ... RETURNING: one statement returned more than %llu rows",
						  (unsigned long long)STANDARD_VECTOR_SIZE);
	}
	auto chunk = make_uniq<DataChunk>();
	// Spec 102 D7: counted. Of the rows' own size: the statement keeps every batch's chunk until its end, and a batch
	// of five columns is 200 rows, not a vector's 2048.
	chunk->Initialize(BufferAllocator::Get(context), result_types_, rows_.size());
	// Spec 093 T1 / T5: what the decoders read as NULL or as bytes, counted per column for the WARNINGs.
	std::vector<mssql::codec::variant::VariantColumnNotes> variant_notes(columns_.size());
	std::vector<mssql::codec::spatial::SpatialColumnNotes> spatial_notes(columns_.size());
	for (idx_t r = 0; r < rows_.size(); r++) {
		const auto &row = rows_[r];
		for (idx_t i = 0; i < columns_.size(); i++) {
			bool is_null = (i < row.null_mask.size()) ? row.null_mask[i] : false;
			const auto &value = (i < row.values.size()) ? row.values[i] : std::vector<uint8_t>{};
			tds::encoding::TypeConverter::ConvertValue(value, is_null, columns_[i], chunk->data[i], r,
													   &variant_notes[i], &spatial_notes[i]);
		}
	}
	chunk->SetChildCardinality(rows_.size());
	warned.spatial.resize(columns_.size(), 0);
	warned.variant.resize(columns_.size(), false);
	for (idx_t i = 0; i < columns_.size(); i++) {
		if (columns_[i].IsSpatialUdt()) {
			warned.spatial[i] = mssql::LogSpatialNotes(context, columns_[i], spatial_notes[i], warned.spatial[i]);
		}
		if (!warned.variant[i] && mssql::LogVariantNotes(context, columns_[i], variant_notes[i])) {
			warned.variant[i] = true;
		}
	}
	rows_.clear();
	return chunk;
}

}  // namespace duckdb
