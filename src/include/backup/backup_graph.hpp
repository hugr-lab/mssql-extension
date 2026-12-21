//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_graph.hpp
//
// A graph table's $ columns (SQL Server 2017 on). A node (sysschobjs.status2 0x100) and an edge (0x200) begin with
// columns of the engine's, the same on every version (measured, 2017 and 2025):
//
//   node   1 graph_id_<hex> bigint, 2 $node_id_<hex>
//   edge   1 graph_id_<hex> bigint, 2 $edge_id_<hex>, 3 from_obj_id_<hex> int, 4 from_id_<hex> bigint,
//          5 $from_id_<hex>, 6 to_obj_id_<hex> int, 7 to_id_<hex> bigint, 8 $to_id_<hex>
//
// The $ ones are stored nowhere: the server computes them from the others, which no query of its may name (13908),
// as JSON -- {"type":"node","schema":"dbo","table":"person","id":0} -- of the table's schema and name as they are
// now; an end whose table was dropped is NULL, one whose row was deleted is not. DuckDB-free.
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <map>
#include <string>

namespace duckdb {
namespace mssql {
namespace backup {

//! What a column of a graph table is.
enum class GraphRole : uint8_t {
	None,	   // a column of the table's own, or of a table that is no graph table
	Internal,  // stored, and left out of the server's SELECT *: the ids and the ends' object ids
	OwnId,	   // $node_id, $edge_id
	FromId,	   // $from_id
	ToId	   // $to_id
};
inline bool IsGraphId(GraphRole role) {
	return role == GraphRole::OwnId || role == GraphRole::FromId || role == GraphRole::ToId;
}

static constexpr int32_t OBJECT_GRAPH_NODE = 0x100;	 // sysschobjs.status2
static constexpr int32_t OBJECT_GRAPH_EDGE = 0x200;

//! The role of column `column_id` of a table of `status2`; `hidden`: syscolpars.status 0x2000, which the internal ones
//! have and no $ column has. A column whose flag is not its place's is a column like any other (None).
GraphRole GraphRoleOf(int32_t status2, int32_t column_id, bool hidden);

//! The columns a $ column is computed from: its id's, and the end's table's object id (0: the column's own table).
struct GraphSources {
	int32_t id_column = 0;
	int32_t object_column = 0;
};
GraphSources GraphSourcesOf(GraphRole role);

//! The JSON of a graph id up to its number, by table: {"type":"node","schema":"dbo","table":"person","id":
class GraphNames {
public:
	void Add(int32_t object_id, bool edge, const std::string &schema, const std::string &table);
	//! Null for a table the database does not have (any more).
	const std::string *Find(int32_t object_id) const {
		auto it = prefixes_.find(object_id);
		return it == prefixes_.end() ? nullptr : &it->second;
	}
	//! The longest graph id's bytes.
	size_t MaxBytes() const {
		return longest_ + 21;  // an int64 and the brace
	}

private:
	std::map<int32_t, std::string> prefixes_;
	size_t longest_ = 0;
};

//! `prefix` (GraphNames'), `id` and the closing brace.
std::string GraphIdText(const std::string &prefix, int64_t id);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
