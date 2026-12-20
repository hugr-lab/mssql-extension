// Spec 094 P2b (owner, 2026-12-17): a spatial predicate in a statement pushed whole, as the server's native method.
//
// The scan path sends a spatial filter as a bounding-box superset DuckDB re-checks (P2a, D3); a statement pushed whole
// has no re-check, so its predicate is the server's own: ST_Intersects as STIntersects, and the others alike. X4
// measured where the two answers differ (boundary cases: a point on a line, a line along an edge, coordinates of
// 1e-300) -- the server's answer is kept, recorded as DQ-1's last bits are. What the server would answer otherwise
// than DuckDB on any shape is made DuckDB's:
// - SRID-blind, as DuckDB is: the second operand rebuilt in the first's SRID where they differ (a method over two
//   SRIDs is NULL);
// - a geography in its planar form, longitude / latitude, as DuckDB reads it (GEOMETRY('OGC:CRS84')); its own
//   methods are geodesic. A FullGlobe (NULL in DuckDB) is NULL;
// - an invalid shape through MakeValid(): the server's methods refuse it (6522 / 24144);
// - ST_Crosses not sent: the server defines it otherwise for an area and a line, and which shapes a column holds is
//   not known here.
// Only as a condition (WHERE, ON, HAVING, a CASE's WHEN); a spatial value or a function over a shape is P4's.

#include "pushdown/mssql_node_writer.hpp"

#include "catalog/mssql_column_info.hpp"
#include "codec/literal_format.hpp"
#include "dml/insert/mssql_value_serializer.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/geometry.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "query/mssql_sql_params.hpp"

#include <cmath>

namespace duckdb {
namespace mssql {
namespace node_writer {

namespace {

//! The predicates sent, by DuckDB's lowercase name, with the server's method; `converse` is the predicate with its
//! arguments swapped (within / contains, covers / coveredby), so the column is always the method's own operand.
struct SpatialMethod {
	const char *name;
	const char *converse;
};

const SpatialMethod SPATIAL_METHODS[] = {
	{"st_intersects", "st_intersects"},
	{"st_within", "st_contains"},
	{"st_contains", "st_within"},
	{"st_covers", "st_coveredby"},
	{"st_coveredby", "st_covers"},
	{"st_touches", "st_touches"},
	{"st_overlaps", "st_overlaps"},
	{"st_equals", "st_equals"},
	{"st_disjoint", "st_disjoint"},
	{"st_dwithin", "st_dwithin"},
	{"st_intersects_extent", "st_intersects_extent"},
	{"&&", "st_intersects_extent"},
};

const SpatialMethod *SpatialMethodOf(const std::string &lower_name) {
	for (const auto &method : SPATIAL_METHODS) {
		if (lower_name == method.name) {
			return &method;
		}
	}
	return nullptr;
}

//! The method's T-SQL over the shapes `a` (the column's) and `b`, an int 1 / 0, NULL where DuckDB's predicate is NULL
//! (a NULL shape). `distance`: ST_DWithin's, a parameter or a literal.
std::string MethodSql(const std::string &name, const std::string &a, const std::string &b,
					  const std::string &distance) {
	const auto method = [&](const char *server) { return "CAST(" + a + "." + server + "(" + b + ") AS int)"; };
	if (name == "st_intersects") {
		return method("STIntersects");
	}
	if (name == "st_within") {
		return method("STWithin");
	}
	if (name == "st_contains") {
		return method("STContains");
	}
	if (name == "st_touches") {
		return method("STTouches");
	}
	if (name == "st_overlaps") {
		return method("STOverlaps");
	}
	if (name == "st_equals") {
		return method("STEquals");
	}
	if (name == "st_disjoint") {
		return method("STDisjoint");
	}
	if (name == "st_intersects_extent") {
		return "CAST(" + a + ".STEnvelope().STIntersects(" + b + ".STEnvelope()) AS int)";
	}
	const std::string nulls = "WHEN " + a + " IS NULL OR " + b + " IS NULL THEN NULL ";
	if (name == "st_dwithin") {
		return "CASE " + nulls + "WHEN " + a + ".STDistance(" + b + ") <= " + distance + " THEN 1 ELSE 0 END";
	}
	// covers / coveredby by their DE-9IM patterns, an empty operand never covered (as GEOS answers).
	const auto relate = [&](const char *pattern) { return a + ".STRelate(" + b + ", '" + pattern + "') = 1"; };
	if (name == "st_covers") {
		return "CASE " + nulls + "WHEN " + b + ".STIsEmpty() = 0 AND (" + relate("T*****FF*") + " OR " +
			   relate("*T****FF*") + " OR " + relate("***T**FF*") + " OR " + relate("****T*FF*") +
			   ") THEN 1 ELSE 0 END";
	}
	// st_coveredby
	return "CASE " + nulls + "WHEN " + a + ".STIsEmpty() = 0 AND (" + relate("T*F**F***") + " OR " +
		   relate("*TF**F***") + " OR " + relate("**FT*F***") + " OR " + relate("**F*TF***") + ") THEN 1 ELSE 0 END";
}

}  // namespace

bool IsSpatialPredicateName(const std::string &lower_name) {
	return SpatialMethodOf(lower_name) != nullptr || lower_name == "st_crosses";
}

bool IsSpatialFunctionName(const std::string &lower_name) {
	return lower_name == "st_x" || lower_name == "st_y" || lower_name == "st_isempty" ||
		   lower_name == "st_geometrytype" || lower_name == "st_numpoints" || lower_name == "st_npoints" ||
		   lower_name == "st_area" || lower_name == "st_length";
}

namespace {

//! A shape DuckDB reads as NULL under geometry_as 'geometry' -- a curve (WKB 8 / 9 / 10) or a FullGlobe (126) --, by
//! its WKB: STGeometryType() refuses an invalid instance (24144), STAsBinary() does not.
std::string ReadAsNull(const std::string &column) {
	return "SUBSTRING(" + column + ".STAsBinary(), 2, 4) IN (0x08000000, 0x09000000, 0x0A000000, 0x7E000000)";
}

//! The spatial extension's GEOMETRY_TYPE labels, as ST_GeometryType gives them.
const char *const GEOMETRY_TYPE_LABELS[] = {"POINT",		   "LINESTRING",   "POLYGON",			"MULTIPOINT",
											"MULTILINESTRING", "MULTIPOLYGON", "GEOMETRYCOLLECTION"};

//! A builtin call of one argument, with no DISTINCT, FILTER or ORDER BY (a FunctionExpression always carries an
//! OrderModifier: its list is what says ORDER BY) and no export_state.
bool PlainSpatialCall(const FunctionExpression &fn) {
	return IsBuiltinCall(fn) && fn.GetArguments().size() == 1 && !fn.Distinct() && !fn.Filter() &&
		   !(fn.OrderBy() && !fn.OrderBy()->orders.empty()) && !fn.ExportState();
}

bool IsGeometryTypeLabel(const std::string &name) {
	for (auto label : GEOMETRY_TYPE_LABELS) {
		if (name == label) {
			return true;
		}
	}
	return false;
}

}  // namespace

bool NodeWriter::WriteSpatialFunction(const FunctionExpression &fn, Operand &out) {
	const std::string name = StringUtil::Lower(fn.FunctionName().GetIdentifierName());
	if (name == "st_numpoints" || name == "st_npoints" || name == "st_area" || name == "st_length") {
		// X5: STNumPoints() / STArea() refuse an invalid shape DuckDB answers for (6522); STLength() is a polygon's
		// perimeter where DuckDB's ST_Length is 0.
		return Veto(fn.FunctionName().GetIdentifierName() + ": the server's method answers otherwise (X5)");
	}
	if (name == "st_geometrytype") {
		return Veto(
			"ST_GeometryType: only compared with a type name in a condition (its value is the spatial "
			"extension's GEOMETRY_TYPE)");
	}
	if (!options_.spatial_predicates) {
		return Veto("a spatial function: mssql_spatial_pushdown is off");
	}
	if (!PlainSpatialCall(fn)) {
		return Veto("a spatial function " + fn.ToString());
	}
	const auto &args = fn.GetArguments();
	if (args[0].GetExpression().GetExpressionClass() != ExpressionClass::COLUMN_REF) {
		return Veto("a spatial function of anything but a geometry / geography column: " + fn.ToString());
	}
	SpatialShape shape;
	if (!WriteSpatialShape(args[0].GetExpression(), shape)) {
		return false;
	}
	std::string value;
	if (name == "st_isempty") {
		// Equal on every shape X5 ran, an invalid one included (STIsEmpty() takes it); a geography's own method.
		value = shape.sql + ".STIsEmpty()";
		out.type = LogicalType::BOOLEAN;
		out.kind = ComparableKind::Boolean;
	} else {
		if (predicate_depth_ > 0) {
			// DuckDB raises on a non-point, the server gives NULL: recorded for a selected VALUE (owner, 2026-12-17),
			// but in a condition it changes which rows come back rather than failing.
			return Veto(fn.FunctionName().GetIdentifierName() + " in a condition (NULL where DuckDB raises)");
		}
		// A geography point's longitude / latitude, as DuckDB reads it (GEOMETRY('OGC:CRS84')). A property takes no
		// parentheses, so `[t].STX` is table t's column STX to T-SQL when the column is named like its table: one
		// table goes unaliased with its columns bare (ColumnSql), and then the column is qualified by its table's name.
		const bool x = name == "st_x";
		std::string target = shape.sql;
		idx_t relation;
		if (SpatialOperandRelation(args[0].GetExpression(), relation) && relations_[relation].sql.empty()) {
			target = QuoteIdentifier(relations_[relation].table.name) + "." + shape.sql;
		}
		value = target + (shape.geography ? (x ? ".Long" : ".Lat") : (x ? ".STX" : ".STY"));
		out.type = LogicalType::DOUBLE;
		out.kind = ComparableKind::Float;
		// The NULL a non-point gets where DuckDB raises: as a division's NULL is, recorded for a value, not under
		// COALESCE nor in a part DuckDB computes over (OutputDiverges).
		out.division = true;
	}
	out.sql = "CASE WHEN " + ReadAsNull(shape.sql) + " THEN NULL ELSE " + value + " END";
	return true;
}

bool NodeWriter::WriteGeometryTypeTest(const FunctionExpression &fn, const std::vector<const ParsedExpression *> &names,
									   bool negated, std::string &sql) {
	if (!options_.spatial_predicates) {
		return Veto("ST_GeometryType: mssql_spatial_pushdown is off");
	}
	if (!PlainSpatialCall(fn)) {
		return Veto("ST_GeometryType " + fn.ToString());
	}
	const auto &args = fn.GetArguments();
	if (args[0].GetExpression().GetExpressionClass() != ExpressionClass::COLUMN_REF) {
		return Veto("ST_GeometryType of anything but a geometry / geography column: " + fn.ToString());
	}
	std::vector<std::string> literals;
	for (auto name : names) {
		// Exactly a label: DuckDB compares exactly (`= 'point'` is no row there), and answers anything else itself.
		if (name->GetExpressionClass() != ExpressionClass::CONSTANT) {
			return Veto("ST_GeometryType compared with " + name->ToString());
		}
		const Value value = name->Cast<ConstantExpression>().GetLiteral().ToValue();
		if (value.IsNull() || value.type().id() != LogicalTypeId::VARCHAR ||
			!IsGeometryTypeLabel(StringValue::Get(value))) {
			return Veto("ST_GeometryType compared with " + name->ToString() + ": not one of its type names");
		}
		literals.push_back("N'" + StringValue::Get(value) + "'");
	}
	SpatialShape shape;
	if (!WriteSpatialShape(args[0].GetExpression(), shape)) {
		return false;
	}
	// The type from the stored value's WKB, which every shape has (STGeometryType() refuses an invalid one); a POINT
	// EMPTY's WKB is a MULTIPOINT's, so an empty type-4 value is a POINT when its stored first shape is one: an empty
	// value's shapes start at byte 19 (SRID 4, version, flags, no points, no figures, the shape count), the first's
	// type is byte 27 -- not the last byte, a MULTIPOINT(EMPTY)'s empty member's (test_ssclrt). A curve / FullGlobe:
	// NULL.
	const std::string &c = shape.sql;
	const std::string bytes = "CAST(" + c + " AS varbinary(max))";
	const std::string type =
		"CASE SUBSTRING(" + c +
		".STAsBinary(), 2, 4) WHEN 0x01000000 THEN N'POINT' WHEN 0x02000000 THEN "
		"N'LINESTRING' WHEN 0x03000000 THEN N'POLYGON' WHEN 0x04000000 THEN CASE WHEN " +
		c + ".STIsEmpty() = 1 AND SUBSTRING(" + bytes +
		", 27, 1) = 0x01 THEN N'POINT' ELSE N'MULTIPOINT' END WHEN 0x05000000 THEN N'MULTILINESTRING' WHEN 0x06000000 "
		"THEN N'MULTIPOLYGON' WHEN 0x07000000 THEN N'GEOMETRYCOLLECTION' END";
	if (literals.size() == 1) {
		sql = "(" + type + (negated ? " <> " : " = ") + literals[0] + ")";
		return true;
	}
	std::string list;
	for (auto &literal : literals) {
		list += (list.empty() ? "" : ", ") + literal;
	}
	sql = "(" + type + (negated ? " NOT IN (" : " IN (") + list + "))";
	return true;
}

bool NodeWriter::WriteSpatialShape(const ParsedExpression &expr, SpatialShape &out) {
	std::string wkb, crs, why;
	if (ReadSpatialConstant(expr, wkb, crs, why)) {
		// A constant: a geometry parameter in SRID 0, the bytes the write kernel makes (spec 093 T6); its SRID is
		// the column's per row (below), so its CRS does not matter -- DuckDB's predicates ignore it.
		const Value value = Value::GEOMETRY(reinterpret_cast<const_data_ptr_t>(wkb.data()), wkb.size());
		std::string literal;
		try {
			literal = MSSQLValueSerializer::SpatialLiteral(value, "geometry", 0, false, "constant");
		} catch (std::exception &e) {
			// A shape the write kernel refuses (a non-finite coordinate, say): DuckDB answers the statement.
			return Veto("a constant shape the server cannot take: " + ErrorData(e).RawMessage());
		}
		if (!options_.parameterize || params_->params.size() >= SqlParamSet::MAX_PARAMS) {
			out.sql = literal;
		} else {
			out.sql = "@" + params_->Add("geometry", literal, value);
			param_values_->push_back(value);
		}
		out.is_column = false;
		return true;
	}
	Operand operand;
	if (!WriteValue(expr, operand)) {
		return false;
	}
	if (!operand.column || !operand.column->IsSpatial() ||
		operand.column->duckdb_type.id() != LogicalTypeId::GEOMETRY) {
		return Veto("a spatial predicate over " + expr.ToString() +
					": neither a geometry / geography column read as "
					"GEOMETRY nor a constant shape");
	}
	out.sql = operand.sql;
	out.is_column = true;
	out.geography = StringUtil::Lower(operand.column->sql_type_name) == "geography";
	return true;
}

bool NodeWriter::WriteSpatialPredicate(const FunctionExpression &fn, std::string &sql) {
	const std::string name = StringUtil::Lower(fn.FunctionName().GetIdentifierName());
	if (name == "st_crosses") {
		return Veto("ST_Crosses: the server defines it otherwise for an area and a line (X4)");
	}
	const auto *method = SpatialMethodOf(name);
	if (!method || !IsBuiltinCall(fn)) {
		return Veto("predicate " + fn.ToString());
	}
	if (!options_.spatial_predicates) {
		return Veto("a spatial predicate: mssql_spatial_pushdown is off");
	}
	// Its subquery, as a parsed one: T-SQL refuses a subquery in an aggregate's argument (130), and a MERGE refuses
	// one where a parsed subquery is refused (review of P2b).
	if (in_aggregate_) {
		return Veto("a spatial predicate in an aggregate");
	}
	if (writing_merge_) {
		return Veto("a spatial predicate in a MERGE");
	}
	const auto &args = fn.GetArguments();
	const idx_t arity = name == "st_dwithin" ? 3 : 2;
	if (args.size() != arity) {
		return Veto("a spatial predicate with " + std::to_string(args.size()) + " arguments");
	}
	SpatialShape first;
	SpatialShape second;
	if (!WriteSpatialShape(args[0].GetExpression(), first) || !WriteSpatialShape(args[1].GetExpression(), second)) {
		return false;
	}
	if (!first.is_column && !second.is_column) {
		return Veto("a spatial predicate of two constants");
	}
	if (first.is_column && second.is_column) {
		// Two columns of one table or view only (owner, 2026-12-17, review of P2b: a join's spatial predicate is not
		// sent). Between two relations the server tests the method on every pair of rows the join forms, with no
		// index (D3): 20,000 x 20,000 rows are 400M calls, hours by X4, where DuckDB's spatial join takes a fraction of
		// a second; an equality beside it bounds the pairs only when it covers a key. Two columns of a derived table
		// can be a join's inside it.
		idx_t first_relation;
		idx_t second_relation;
		if (!SpatialOperandRelation(args[0].GetExpression(), first_relation) ||
			!SpatialOperandRelation(args[1].GetExpression(), second_relation) || first_relation != second_relation ||
			relations_[first_relation].derived) {
			return Veto(
				"a spatial predicate between columns of two relations (a join's), of a derived table, or of an "
				"enclosing query: the server would test it on every pair of rows; DuckDB's spatial join "
				"answers it");
		}
	}
	// The column is the method's own operand, `a`, whose SRID the other is rebuilt in.
	std::string predicate = name == "&&" ? "st_intersects_extent" : name;
	const SpatialShape *a = &first;
	const SpatialShape *b = &second;
	if (!first.is_column) {
		predicate = method->converse;
		std::swap(a, b);
	}
	std::string distance;
	if (name == "st_dwithin") {
		// A finite numeric constant; a negative one is no row on either side (a distance is never negative).
		const auto &d = args[2].GetExpression();
		if (d.GetExpressionClass() != ExpressionClass::CONSTANT) {
			return Veto("ST_DWithin with a distance that is not a constant");
		}
		const Value literal = d.Cast<ConstantExpression>().GetLiteral().ToValue();
		const auto as_double =
			literal.IsNull() ? nullptr : literal.DefaultTryCastAs(LogicalType::DOUBLE, nullptr, true);
		if (!as_double || !std::isfinite(as_double->GetValue<double>())) {
			return Veto("ST_DWithin with a distance that is not a finite number");
		}
		distance = Parameter(nullptr, Value::DOUBLE(as_double->GetValue<double>()));
	}
	// Each shape computed once, in derived tables of one row -- a method is called on a column, never on an
	// expression, which T-SQL does not take. Both operands are read in the first, which has no FROM, so a column
	// named like an alias of the chain resolves to the table's (review of P2b); each column with its WKB, by which a
	// shape DuckDB reads as NULL is NULL here too: a curve (8, 9, 10) and a FullGlobe (126) -- STGeometryType()
	// refuses an invalid instance (24144), STAsBinary() does not. A geography in its planar form, as DuckDB reads it.
	// Then each made valid -- MakeValid() of a valid shape is harmless where the server evaluates both arms of a
	// CASE; STIsValid() refuses no shape -- and the second rebuilt in the first's SRID where they differ.
	const std::string n = std::to_string(++spatial_predicates_);
	const auto alias = [&](int part) { return "[__mssql_sp" + n + "_" + std::to_string(part) + "]"; };
	const auto read = [&](const SpatialShape &shape, const char *name) {
		std::string columns = shape.sql + " AS [" + name + "]";
		if (shape.is_column) {
			columns += ", " + shape.sql + ".STAsBinary() AS [" + name + "w]";
		}
		return columns;
	};
	const auto shape_of = [&](const SpatialShape &shape, const char *name) {
		const std::string value = alias(1) + ".[" + name + "]";
		if (!shape.is_column) {
			return value;
		}
		const std::string wkb = alias(1) + ".[" + name + "w]";
		const std::string planar = shape.geography ? "geometry::STGeomFromWKB(" + wkb + ", 0)" : value;
		return "CASE WHEN SUBSTRING(" + wkb + ", 2, 4) IN (0x08000000, 0x09000000, 0x0A000000, 0x7E000000) THEN NULL " +
			   "ELSE " + planar + " END";
	};
	const auto valid = [](const std::string &shape) {
		return "CASE WHEN " + shape + ".STIsValid() = 0 THEN " + shape + ".MakeValid() ELSE " + shape + " END";
	};
	const std::string a_raw = alias(2) + ".[a]";
	const std::string a_shape = alias(3) + ".[s]";
	const std::string b_raw = alias(2) + ".[b]";
	const std::string b_srid = alias(4) + ".[r]";
	const std::string b_shape = alias(5) + ".[s]";
	const std::string b_in_a = "CASE WHEN " + b_raw + ".STSrid = " + a_shape + ".STSrid THEN " + b_raw +
							   " ELSE geometry::STGeomFromWKB(" + b_raw + ".STAsBinary(), ISNULL(" + a_shape +
							   ".STSrid, 0)) END";
	sql = "((SELECT " + MethodSql(predicate, a_shape, b_shape, distance) + " FROM (SELECT " + read(*a, "a") + ", " +
		  read(*b, "b") + ") AS " + alias(1) + " CROSS APPLY (SELECT " + shape_of(*a, "a") + " AS [a], " +
		  shape_of(*b, "b") + " AS [b]) AS " + alias(2) + " CROSS APPLY (SELECT " + valid(a_raw) + " AS [s]) AS " +
		  alias(3) + " CROSS APPLY (SELECT " + b_in_a + " AS [r]) AS " + alias(4) + " CROSS APPLY (SELECT " +
		  valid(b_srid) + " AS [s]) AS " + alias(5) + ") = 1)";
	return true;
}

bool NodeWriter::SpatialOperandRelation(const ParsedExpression &expr, idx_t &relation) const {
	if (expr.GetExpressionClass() != ExpressionClass::COLUMN_REF) {
		return false;
	}
	idx_t column;
	if (FindColumn(expr.Cast<ColumnRefExpression>(), column) != 1) {
		return false;  // a column of an enclosing query (correlation): another relation
	}
	relation = relation_of_[column];
	return true;
}

}  // namespace node_writer
}  // namespace mssql
}  // namespace duckdb
