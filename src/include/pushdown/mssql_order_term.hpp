//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// pushdown/mssql_order_term.hpp
//
// One ORDER BY key as SQL Server must see it to return DuckDB's order -- the
// one rule both `MSSQLOptimizer` (bound plans) and the spec 079 writer (parsed
// trees) apply (spec 079 D5: one NULL-order emulation, one order predicate).
//===----------------------------------------------------------------------===//

#pragma once

#include <string>

#include "duckdb/common/enums/order_type.hpp"

namespace duckdb {

struct MSSQLColumnInfo;

namespace mssql {

//! Issue #556: the column's read drops a digit the server still orders by --
//! `time(7)` / `datetimeoffset(7)`, read with the 100 ns digit truncated, and
//! so NOT one-to-one. The same question `IsRoundTripExactForKey` answers for a
//! rowid key, asked here because an order has the same problem.
bool OrderKeyReadTruncates(const MSSQLColumnInfo &column);

//! The key expression to sort `column` by, given `fragment` (the column or a
//! mapped function of it). The column's own order when the server's is
//! DuckDB's (`OrdersLikeDuckDB`, #362); its bytes -- `CAST(… AS varbinary(n))`
//! -- for a bare UTF-8 varchar under a LIMIT (`limited`), where the key not
//! being sargable costs N rows rather than the table. With `converts`, any
//! other bounded char / varchar / nchar / nvarchar too, by its UTF-8 bytes
//! (`MSSQLColumnInfo::Utf8BytesSql`, #515): the server has UTF-8 collations and
//! the caller takes a conversion per row. False otherwise.
//!
//! `is_last_key`: this key is the LAST of its order. A truncated-read column
//! (`OrderKeyReadTruncates`) is pushed only there (#556), and the parameter has
//! no default so a new caller cannot skip the question -- the answer needs the
//! key LIST, which this function never sees.
bool OrderKeyFragment(const MSSQLColumnInfo &column, const std::string &fragment, bool is_column, bool limited,
					  bool converts, bool is_last_key, std::string &out_fragment);

//! The term after a key ordered by its bytes (`fragment`, OrderKeyFragment, other than `column_sql`): the server pads
//! the shorter of two values with zero bytes, so 'ab' and 'ab' + CHAR(0) tie there, where DuckDB puts the prefix first.
//! `, DATALENGTH(…)` in the key's direction breaks that tie as DuckDB does -- in any encoding, the two differing only
//! in trailing NULs -- of the value as read: a char(n) / nchar(n) trimmed (its stored length is n). Empty for a key
//! ordered as itself.
std::string BytesTieBreak(const std::string &fragment, const std::string &column_sql, const MSSQLColumnInfo &column,
						  bool descending);

//! The ORDER BY term for one key, with DuckDB's NULL placement.
//!
//! SQL Server has no NULLS FIRST / LAST: NULL sorts lowest, so ASC puts NULLs
//! first and DESC last, while DuckDB's default is NULLS LAST both ways. A
//! nullable key whose requested placement differs from the server's stops the
//! pushdown -- unless `emulate`, when a leading key sorts NULL where DuckDB
//! wants it: `CASE WHEN [col] IS NULL THEN 1 ELSE 0 END, <key> ASC` for NULLS
//! LAST ascending (spec 079 D2). Emulation is only for TOP N / LIMIT (review
//! of #387): the CASE key is not sargable, so the server sorts every row --
//! worth it when only N rows cross the wire, a plain loss for a full ORDER BY,
//! which DuckDB sorts as the rows stream in. The NULL test is on the COLUMN,
//! not the fragment: a mapped function is null exactly when its argument is,
//! and the function is then not evaluated twice per row. `column_ref` is that
//! column as the statement must spell it (quoted, qualified where an alias
//! could shadow it).
//!
//! False (term untouched) when the key cannot be pushed as asked: a placement
//! that needs emulation it may not use, or a null order that is neither FIRST
//! nor LAST -- the caller resolves the default first, and anything else
//! refuses rather than guess (it used to be read as LAST).
bool OrderTerm(const std::string &fragment, const std::string &column_ref, OrderType order_type,
			   OrderByNullType null_order, bool is_nullable, bool emulate, std::string &out_term);

}  // namespace mssql
}  // namespace duckdb
