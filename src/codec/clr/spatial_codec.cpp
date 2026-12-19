// Spec 093 T5 (D6): a geometry / geography column decoded on the client into ISO WKB.

#include "codec/clr/spatial_codec.hpp"

#include "codec/clr/spatial_validate.hpp"
#include "codec/clr/ssclrt_wkb.hpp"
#include "codec/clr/ssclrt_write.hpp"
#include "codec/staging/column_staging.hpp"
#include "copy/target_resolver.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/geometry_crs.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "tds/encoding/bcp_row_encoder.hpp"
#include "tds/tds_column_metadata.hpp"

namespace duckdb {
namespace mssql {
namespace codec {
namespace spatial {

namespace {

//! One value into `out`'s slot `row`: its WKB written straight into the vector's string heap (Read sizes
//! it first), or NULL, counted in `notes`, for a value a GEOMETRY cannot hold or that cannot be read at all.
void DecodeInto(ssclrt::WkbDecoder &decoder, const uint8_t *data, size_t size, bool geography, bool into_geometry,
				Vector &out, string_t *result, idx_t row, SpatialColumnNotes *notes) {
	const auto status = decoder.Read(data, size, geography, !into_geometry);
	if (status != ssclrt::SpatialStatus::Ok) {
		FlatVector::SetNull(out, row, true);
		if (notes) {
			if (status == ssclrt::SpatialStatus::NotGeometry) {
				notes->not_geometry++;
			} else if (notes->malformed++ == 0) {
				notes->first_malformed = status;
			}
		}
		return;
	}
	string_t wkb = StringVector::EmptyString(out, decoder.Size());
	decoder.Write(wkb.GetDataWriteable());
	wkb.Finalize();
	result[row] = wkb;
}

}  // namespace

void DecodeChunkFromStaging(const staging::ColumnStaging &st, idx_t count, const tds::ColumnMetadata &meta, Vector &out,
							SpatialColumnNotes *notes) {
	const bool into_geometry = out.GetType().id() == LogicalTypeId::GEOMETRY;
	const bool geography = meta.IsGeographyUdt();
	// One decoder for the column-chunk: its arrays keep their capacity from one value to the next.
	ssclrt::WkbDecoder decoder;
	string_t *result = FlatVector::GetDataMutable<string_t>(out);
	const uint8_t *payload = st.buffer.data();
	for (idx_t row = 0; row < count; row++) {
		if (st.IsValid(row)) {
			DecodeInto(decoder, payload + st.offsets[row], st.lengths[row], geography, into_geometry, out, result, row,
					   notes);
		}
	}
}

void DecodeFromTds(const std::vector<uint8_t> &bytes, const tds::ColumnMetadata &meta, Vector &out, idx_t row,
				   SpatialColumnNotes *notes) {
	ssclrt::WkbDecoder decoder;
	DecodeInto(decoder, bytes.data(), bytes.size(), meta.IsGeographyUdt(),
			   out.GetType().id() == LogicalTypeId::GEOMETRY, out, FlatVector::GetDataMutable<string_t>(out), row,
			   notes);
}

namespace {

constexpr uint32_t PLP_FRAME = 8 + 4 + 4;  // the total length, the one chunk's length, the terminator

[[noreturn]] void RefuseValue(const std::string &column, bool geography, ssclrt::EncodeStatus status) {
	throw InvalidInputException("MSSQL: column \"%s\": a value cannot be written to %s: %s", column,
								geography ? "geography" : "geometry", ssclrt::DescribeEncodeStatus(status));
}

void RequireSpatialSource(const LogicalType &source, bool geography, const std::string &column) {
	const auto id = source.id();
	if (id != LogicalTypeId::GEOMETRY && id != LogicalTypeId::BLOB) {
		throw InvalidInputException("MSSQL: column \"%s\" is a %s, which takes a GEOMETRY (or a BLOB of WKB), not %s",
									column, geography ? "geography" : "geometry", source.ToString());
	}
}

inline void PutLe32(uint8_t *out, uint32_t v) {
	out[0] = static_cast<uint8_t>(v);
	out[1] = static_cast<uint8_t>(v >> 8);
	out[2] = static_cast<uint8_t>(v >> 16);
	out[3] = static_cast<uint8_t>(v >> 24);
}

//! The PLP frame around `size` bytes at `out + 12`: the unknown total length EncodeBinaryPLP sends, one chunk.
inline void PutPlpFrame(uint8_t *out, uint32_t size) {
	PutLe32(out, 0xFFFFFFFEu);
	PutLe32(out + 4, 0xFFFFFFFFu);
	PutLe32(out + 8, size);
	PutLe32(out + 12 + size, 0);
}

}  // namespace

uint32_t ColumnSridOf(const LogicalType &type, uint32_t fallback, const std::string &column) {
	uint32_t srid = fallback;
	std::string crs;
	if (SridOfType(type, srid, crs) == SridAnswer::Unknown) {
		throw InvalidInputException(
			"MSSQL: column \"%s\": the CRS %s names no SRID SQL Server stores; cast the "
			"value to GEOMETRY('EPSG:<srid>')",
			column, crs);
	}
	return srid;
}

SridAnswer SridOfCrs(const std::string &definition, uint32_t &srid) {
	const std::string text = StringUtil::Upper(StringUtil::Replace(definition, " ", ""));
	if (text.empty()) {
		return SridAnswer::NoCrs;
	}
	auto digits = [](const std::string &s, uint32_t &out) {
		if (s.empty() || s.size() > 9 || s.find_first_not_of("0123456789") != std::string::npos) {
			return false;
		}
		out = static_cast<uint32_t>(std::stoul(s));
		return true;
	};
	if (text == "OGC:CRS84") {
		srid = 4326;
		return SridAnswer::Known;
	}
	if (text == "OGC:CRS83") {
		srid = 4269;
		return SridAnswer::Known;
	}
	if (text == "OGC:CRS27") {
		srid = 4267;
		return SridAnswer::Known;
	}
	if (StringUtil::StartsWith(text, "EPSG:") && digits(text.substr(5), srid)) {
		return SridAnswer::Known;
	}
	if (digits(text, srid)) {
		return SridAnswer::Known;  // an SRID-typed CRS
	}
	return SridAnswer::Unknown;
}

SridAnswer SridOfType(const LogicalType &type, uint32_t &srid, std::string &why) {
	if (type.id() != LogicalTypeId::GEOMETRY || !GeoType::HasCRS(type)) {
		return SridAnswer::NoCrs;
	}
	const auto &crs = GeoType::GetCRS(type);
	auto answer = SridOfCrs(crs.GetIdentifier(), srid);
	if (answer == SridAnswer::Unknown && crs.GetIdentifier() != crs.GetDefinition()) {
		answer = SridOfCrs(crs.GetDefinition(), srid);
	}
	if (answer == SridAnswer::Unknown) {
		why = crs.GetIdentifier();
	}
	return answer;
}

void PlanColumn(const UnifiedVectorFormat &fmt, idx_t count, const LogicalType &source, uint32_t srid, bool geography,
				bool native, const std::string &column, SpatialColumnPlan &plan, duckdb::vector<uint32_t> &wire) {
	RequireSpatialSource(source, geography, column);
	plan.geography = geography;
	plan.native = native;
	plan.srid = srid;
	plan.encoder.Clear(geography);
	plan.verdicts.clear();
	plan.records.resize(count);
	wire.resize(count);
	const auto *values = UnifiedVectorFormat::GetData<string_t>(fmt);
	for (idx_t row = 0; row < count; row++) {
		const idx_t at = fmt.sel->get_index(row);
		if (!fmt.validity.RowIsValid(at)) {
			wire[row] = 8;	// the PLP NULL
			continue;
		}
		const auto &value = values[at];
		if (native) {
			wire[row] = PLP_FRAME + static_cast<uint32_t>(value.GetSize());
			continue;
		}
		const auto status =
			plan.encoder.Add(reinterpret_cast<const uint8_t *>(value.GetData()), value.GetSize(), plan.records[row]);
		if (status != ssclrt::EncodeStatus::Ok) {
			RefuseValue(column, geography, status);
		}
		wire[row] = PLP_FRAME + plan.records[row].size;
	}
}

void ValidateColumn(const SpatialValidator &validator, Vector &source, idx_t count, SpatialColumnPlan &plan) {
	if (source.GetType().id() != LogicalTypeId::GEOMETRY) {
		return;	 // a BLOB: WKB under geometry_as 'wkb', the server's own bytes under 'native'
	}
	validator.Validate(source, count, plan.verdict_vector);
	UnifiedVectorFormat verdicts;
	plan.verdict_vector.ToUnifiedFormat(count, verdicts);
	const auto *answers = UnifiedVectorFormat::GetData<bool>(verdicts);
	plan.verdicts.resize(count);
	for (idx_t row = 0; row < count; row++) {
		const idx_t at = verdicts.sel->get_index(row);
		plan.verdicts[row] = !verdicts.validity.RowIsValid(at) || answers[at];
	}
}

void ScatterBlock(uint8_t *dst, size_t *cursor, idx_t r0, idx_t rend, const UnifiedVectorFormat &fmt,
				  const SpatialColumnPlan &plan, const duckdb::vector<uint32_t> &wire, const std::string &column) {
	const auto *values = UnifiedVectorFormat::GetData<string_t>(fmt);
	for (idx_t r = r0; r < rend; r++) {
		uint8_t *out = dst + cursor[r];
		const idx_t at = fmt.sel->get_index(r);
		if (!fmt.validity.RowIsValid(at)) {
			std::memset(out, 0xFF, 8);
			cursor[r] += wire[r];
			continue;
		}
		const uint32_t size = wire[r] - PLP_FRAME;
		PutPlpFrame(out, size);
		if (plan.native) {
			std::memcpy(out + 12, values[at].GetData(), size);
		} else {
			const auto &record = plan.records[r];
			const bool verdict = plan.verdicts.empty() || plan.verdicts[r];
			const auto status = plan.encoder.Write(record, out + 12, plan.srid, verdict);
			if (status != ssclrt::EncodeStatus::Ok) {
				RefuseValue(column, plan.geography, status);
			}
		}
		cursor[r] += wire[r];
	}
}

void EncodeToBcp(Vector &in, const UnifiedVectorFormat &fmt, idx_t row, const mssql::BCPColumnMetadata &col,
				 duckdb::vector<uint8_t> &buf) {
	const bool geography = col.spatial == mssql::BCPColumnMetadata::SpatialKind::Geography;
	RequireSpatialSource(in.GetType(), geography, col.ReportedName());
	const idx_t at = fmt.sel->get_index(row);
	if (!fmt.validity.RowIsValid(at)) {
		tds::encoding::BCPRowEncoder::EncodeNullPLP(buf);
		return;
	}
	const auto &value = UnifiedVectorFormat::GetData<string_t>(fmt)[at];
	const size_t start = buf.size();
	if (col.spatial_native) {
		buf.resize(start + PLP_FRAME + value.GetSize());
		PutPlpFrame(buf.data() + start, static_cast<uint32_t>(value.GetSize()));
		std::memcpy(buf.data() + start + 12, value.GetData(), value.GetSize());
		return;
	}
	static thread_local ssclrt::SsclrtEncoder encoder;
	auto status = encoder.Read(reinterpret_cast<const uint8_t *>(value.GetData()), value.GetSize(), geography);
	if (status == ssclrt::EncodeStatus::Ok) {
		const auto size = static_cast<uint32_t>(encoder.Size());
		buf.resize(start + PLP_FRAME + size);
		PutPlpFrame(buf.data() + start, size);
		const bool verdict =
			!col.validator || in.GetType().id() != LogicalTypeId::GEOMETRY || col.validator->IsValid(in.GetValue(row));
		status = encoder.Write(buf.data() + start + 12, col.srid, verdict);
	}
	if (status != ssclrt::EncodeStatus::Ok) {
		buf.resize(start);
		RefuseValue(col.ReportedName(), geography, status);
	}
}

}  // namespace spatial
}  // namespace codec
}  // namespace mssql
}  // namespace duckdb
