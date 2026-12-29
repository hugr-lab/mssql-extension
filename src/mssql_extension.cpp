#include "mssql_extension.hpp"
#include "azure/azure_renew_function.hpp"
#include "azure/azure_test_function.hpp"
#include "backup/backup_apply.hpp"
#include "backup/backup_changes_function.hpp"
#include "backup/backup_files.hpp"
#include "backup/backup_info_function.hpp"
#include "backup/backup_key_secret.hpp"
#include "backup/backup_scan_function.hpp"
#include "backup/backup_snapshots_function.hpp"
#include "backup/backup_tables_function.hpp"
#include "backup/backup_transactions_function.hpp"
#include "catalog/backup/mssql_backup_catalog.hpp"
#include "catalog/mssql_preload_catalog.hpp"
#include "catalog/mssql_refresh_function.hpp"
#include "codec/target_string_type.hpp"
#include "connection/mssql_diagnostic.hpp"
#include "connection/mssql_settings.hpp"
#include "copy/copy_function.hpp"
#include "dml/mssql_dml_function.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/extension_type_info.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/vector_operations/generic_executor.hpp"
#include "duckdb/function/cast/default_casts.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "mssql_function_docs.hpp"
#include "mssql_functions.hpp"
#include "mssql_host_allocator.hpp"
#include "mssql_secret.hpp"
#include "mssql_storage.hpp"
#include "table_scan/mssql_optimizer.hpp"
#include "table_scan/table_scan.hpp"
#include "tds/auth/krb5_test_function.hpp"
#include "tds/auth/winsspi_test_function.hpp"

namespace duckdb {

// Extension version string
static const char *GetMssqlExtensionVersion() {
#ifdef MSSQL_VERSION
	return MSSQL_VERSION;
#else
	return "unknown";
#endif
}

// Placeholder scalar function to verify extension loads correctly
static void MssqlVersionFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto version = GetMssqlExtensionVersion();
	result.SetVectorType(VectorType::CONSTANT_VECTOR);
	ConstantVector::GetData<string_t>(result)[0] = StringVector::AddString(result, version);
}

// Internal function to register extension functionality
//===----------------------------------------------------------------------===//
// Spec 060 — parameterised target types
//
// MSSQL_NVARCHAR(n) and MSSQL_VARCHAR(n [, collation]) state the type a
// CREATE/CTAS/COPY target column should get. DuckDB drops the VARCHAR length
// modifier at CREATE TABLE and Parquet carries no string length, so the bound
// cannot be plumbed from a source — it has to be stated, and a cast is the only
// mechanism available on the CTAS path, which has no options syntax.
//
// Bound to a VARCHAR carrying the length in ExtensionTypeInfo, WITH an alias —
// and the alias is not optional. Without it the type looks like a plain VARCHAR
// to function binding (which is nicer: upper(), ||, = and LIKE keep working),
// but it then crashes the binder outright: `CREATE TABLE t (a MSSQL_NVARCHAR(50));
// INSERT INTO t VALUES ('x')` segfaults on a stack overflow, in plain DuckDB with
// no catalog involved. DuckDB supports extension types only in their aliased
// form. The cost is paid back by the implicit no-op casts registered below.
// Measured both ways; see spec 060 § 2a.
//
// Only these two. CHAR/NCHAR pad, and BINARY/VARBINARY already round-trip
// through varbinary(max) without loss — none of them has a problem to solve.
//===----------------------------------------------------------------------===//

static LogicalType BindMssqlStringType(BindLogicalTypeInput &input, bool unicode) {
	const char *name = unicode ? "MSSQL_NVARCHAR" : "MSSQL_VARCHAR";
	const int32_t limit = unicode ? mssql::codec::MAX_NVARCHAR_LENGTH : mssql::codec::MAX_VARCHAR_LENGTH;
	const idx_t max_modifiers = unicode ? 1 : 2;

	auto &modifiers = input.modifiers;
	if (modifiers.empty() || modifiers.size() > max_modifiers) {
		throw BinderException(unicode ? "MSSQL_NVARCHAR takes one modifier: MSSQL_NVARCHAR(n)"
									  : "MSSQL_VARCHAR takes one or two modifiers: "
										"MSSQL_VARCHAR(n) or MSSQL_VARCHAR(n, 'collation')");
	}

	mssql::codec::TargetStringType spec;
	spec.unicode = unicode;

	// Three spellings of the MAX form reach here, and all three normalize to the
	// one sentinel so that nothing downstream has to know there was a choice
	// (issue #321):
	//
	//   'MAX'   reads like the T-SQL it stands for
	//   0       this extension's own convention -- mssql_default_string_length = 0
	//           IS the MAX form (spec 060 § 9), and is what gets stored
	//   -1      SQL Server's convention, from sys.columns.max_length
	//
	// A bare MAX keyword is NOT among them and cannot be: DuckDB's parser rejects
	// it before the extension is consulted -- "Parser Error: Expected a constant
	// as type modifier" -- so `MSSQL_VARCHAR(MAX, 'c')` would need a change to
	// DuckDB, not to this function.
	//
	// A type respelled from its modifiers arrives with the collation in the length's
	// modifier, "<length>,<collation>" (MakeTargetStringType): DuckDB's remote-pushdown
	// rewriter does that when it folds a cast of a constant.
	Value length_val = modifiers[0].GetValue();
	if (!unicode && modifiers.size() == 1 && !length_val.IsNull() && length_val.type().id() == LogicalTypeId::VARCHAR) {
		string length_text;
		mssql::codec::SplitLengthModifier(length_val.ToString(), length_text, spec.collation);
		if (!spec.collation.empty()) {
			if (!mssql::codec::IsValidCollationName(spec.collation)) {
				throw BinderException("Invalid collation name '%s': expected letters, digits and underscores",
									  spec.collation);
			}
			// What is not a number stays a string, for the check below to take or refuse.
			int32_t parsed;
			length_val = TryCast::Operation<string_t, int32_t>(string_t(length_text), parsed) ? Value::INTEGER(parsed)
																							  : Value(length_text);
		}
	}
	if (!length_val.IsNull() && length_val.type().id() == LogicalTypeId::VARCHAR) {
		if (!mssql::codec::IsMaxKeyword(length_val.ToString())) {
			throw BinderException("%s(n): a string modifier must be '%s'; got '%s'", name, mssql::codec::MAX_MODIFIER,
								  length_val.ToString());
		}
		spec.length = mssql::codec::MAX_LENGTH;
	} else {
		if (length_val.IsNull() || !length_val.type().IsIntegral()) {
			throw BinderException("%s(n): n must be a non-NULL integer, or 'MAX'", name);
		}
		const int32_t n = length_val.DefaultCastAs(LogicalType::INTEGER).GetValue<int32_t>();
		if (n == 0 || n == -1) {
			spec.length = mssql::codec::MAX_LENGTH;
		} else if (n < 1 || n > limit) {
			// n is SQL Server's own unit for the type named: UTF-16 code units for
			// nvarchar, BYTES for varchar. Past the limit SQL Server requires MAX,
			// which this now spells rather than refusing.
			throw BinderException("%s(n): n must be between 1 and %d, or 0 / -1 / 'MAX' for the MAX form", name, limit);
		} else {
			spec.length = n;
		}
	}

	if (modifiers.size() == 2) {
		auto &collation_val = modifiers[1].GetValue();
		if (collation_val.IsNull() || collation_val.type().id() != LogicalTypeId::VARCHAR) {
			throw BinderException("MSSQL_VARCHAR(n, collation): collation must be a non-NULL string");
		}
		spec.collation = collation_val.ToString();
		if (!mssql::codec::IsValidCollationName(spec.collation)) {
			throw BinderException("Invalid collation name '%s': expected letters, digits and underscores",
								  spec.collation);
		}
		// A code-page collation is allowed here on purpose. Issue #225's trap was
		// the ABSENCE of a choice — mssql_ctas_text_type='VARCHAR' produced a
		// column in whatever code page the database happened to use, which the
		// user never picked and could not see. A collation spelled out by name is
		// the opposite of that, it is what SQL Server itself accepts, and
		// mssql_utf8_collation already takes any name globally. Refusing it here
		// would only mean the extension cannot reproduce a schema that exists.
		// The consequence — characters outside the code page become '?' on insert
		// — is the user's to accept, and is documented where the argument is.
	}

	return mssql::codec::MakeTargetStringType(spec);
}

static LogicalType BindMssqlNVarchar(BindLogicalTypeInput &input) {
	return BindMssqlStringType(input, true);
}

static LogicalType BindMssqlVarchar(BindLogicalTypeInput &input) {
	return BindMssqlStringType(input, false);
}

static void LoadInternal(ExtensionLoader &loader) {
	// 1. Register secrets
	RegisterMSSQLSecretType(loader);

	// 2. Register storage extension (ATTACH TYPE mssql)
	RegisterMSSQLStorageExtension(loader);
	RegisterMSSQLBackupStorageExtension(loader);

	// 3. Register table functions
	RegisterMSSQLFunctions(loader);

	// The catalog scan, by name (a plan copy looks it up)
	mssql::RegisterCatalogScanFunction(loader);

	// The vehicle of a pushed UPDATE / DELETE (spec 080 D1)
	RegisterMSSQLDmlFunction(loader);

	// 4. Register mssql_exec scalar function
	RegisterMSSQLExecFunction(loader);

	// 5. Register connection pool settings
	RegisterMSSQLSettings(loader);

	// 6. Register diagnostic functions (mssql_pool_stats)
	RegisterMSSQLDiagnosticFunctions(loader);

	// 7. Register mssql_refresh_cache function
	RegisterMSSQLRefreshCacheFunction(loader);

	// 8. Register mssql_preload_catalog function
	RegisterMSSQLPreloadCatalogFunction(loader);

	// 9. Register COPY functions (bcp format)
	RegisterMSSQLCopyFunctions(loader);

	// Spec 085: the backup reader's functions (mssql_backup_info).
	// Spec 097 D8: the reader's side-by-side reads (a system table's extents) on DuckDB's ASYNC pool.
	mssql::backup::SetSideBySideRunner(&mssql::backup::RunOnAsyncPool);
	mssql::backup::SetWarmUpGate(&mssql::backup::StatementWarmUpsPay);	// spec 097 task 5: warm-ups where they pay
	mssql::backup::SetWarmUpErrorSink(&mssql::backup::LogWarmUpError);	// a warm-up's lost round seen (review of #725)
	mssql::backup::SetPassSweeper(&mssql::backup::SweepWherePays);		// spec 097 task 6: a pass swept where it pays
	mssql::backup::RegisterBackupKeySecret(loader);						// spec 087: key material only through a secret
	mssql::backup::RegisterBackupInfoFunction(loader);
	mssql::backup::RegisterBackupSnapshotsFunction(loader);
	mssql::backup::RegisterBackupApplyFunctions(loader);  // spec 089 PR 2: the applier
	mssql::backup::RegisterBackupTransactionsFunctions(loader);
	mssql::backup::RegisterBackupChangesFunctions(loader);
	mssql::backup::RegisterBackupChangedTablesFunction(loader);
	mssql::backup::RegisterBackupTablesFunctions(loader);
	mssql::backup::RegisterBackupScanFunction(loader);

	// Spec 060: parameterised target types (see the note above).
	//
	// The alias is required (it is what keeps the binder from recursing), but on
	// its own it makes the type opaque to every VARCHAR function. Both directions
	// are registered as implicit no-op casts at cost 0: the values ARE varchars,
	// so overload resolution reaches upper(), ||, LIKE and the rest without the
	// user writing a cast back. With the catalog reporting these types, that path
	// carries every query against every attached table, not just cast columns.
	//
	// ReinterpretCast, NOT NopCast: NopCast is `result.Reference(source)`, and
	// Vector::Reference requires the two types to be FULLY equal — it compares
	// the alias and the extension info, not just the LogicalTypeId. VARCHAR and
	// MSSQL_NVARCHAR(64) share an id, so the release build silently reinterprets
	// while the debug build trips `D_ASSERT(other.GetType() == GetType())`. That
	// is what the concurrency stress caught: constant folding in the expression
	// rewriter folds the literal in `INSERT ... VALUES ('x')` through this cast,
	// so every writer aborted on iteration 0 in the assert-enabled build.
	// Reinterpret is the operation actually wanted here — same physical layout,
	// different logical type — and it permits exactly that.
	{
		auto nvarchar_type = LogicalType(LogicalTypeId::VARCHAR).WithAlias("MSSQL_NVARCHAR");
		loader.RegisterType("MSSQL_NVARCHAR", nvarchar_type, BindMssqlNVarchar);
		loader.RegisterCastFunction(nvarchar_type, LogicalType::VARCHAR, BoundCastInfo(DefaultCasts::ReinterpretCast),
									0);
		loader.RegisterCastFunction(LogicalType::VARCHAR, nvarchar_type, BoundCastInfo(DefaultCasts::ReinterpretCast),
									0);

		auto varchar_type = LogicalType(LogicalTypeId::VARCHAR).WithAlias("MSSQL_VARCHAR");
		loader.RegisterType("MSSQL_VARCHAR", varchar_type, BindMssqlVarchar);
		loader.RegisterCastFunction(varchar_type, LogicalType::VARCHAR, BoundCastInfo(DefaultCasts::ReinterpretCast),
									0);
		loader.RegisterCastFunction(LogicalType::VARCHAR, varchar_type, BoundCastInfo(DefaultCasts::ReinterpretCast),
									0);
	}

	// 10. Register utility functions (mssql_version)
	mssql::RegisterDocumentedFunction(
		loader, {ScalarFunction("mssql_version", {}, LogicalType::VARCHAR, MssqlVersionFunction)},
		{{}, "Returns the version of the mssql extension.", {"mssql_version()"}, {"utility"}});

	// 11. Register Azure authentication test function
	mssql::azure::RegisterAzureTestFunction(loader);
	mssql::azure::RegisterAzureRenewFunction(loader);

	// 12. Register Kerberos authentication test function (spec 042).
	//     Always registered; on builds without MSSQL_ENABLE_KRB5 it returns a
	//     clear "compiled without Kerberos support" message instead of being absent.
	mssql::krb5::RegisterKrb5TestFunction(loader);
	mssql::winsspi::RegisterWinSspiTestFunction(loader);

	// 13. Register optimizer extension for ORDER BY pushdown (Spec 039)
	auto &db = loader.GetDatabaseInstance();
	auto &config = DBConfig::GetConfig(db);
	OptimizerExtension mssql_optimizer;
	mssql_optimizer.optimize_function = MSSQLOptimizer::OptimizeRoot;
	mssql_optimizer.pre_optimize_function = MSSQLOptimizer::PreOptimizeRoot;
	OptimizerExtension::Register(config, std::move(mssql_optimizer));
}

// Extension class methods
void MssqlExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}

std::string MssqlExtension::Name() {
	return "mssql";
}

std::string MssqlExtension::Version() const {
	return GetMssqlExtensionVersion();
}

}  // namespace duckdb

extern "C" {

// Use the new DUCKDB_CPP_EXTENSION_ENTRY macro for loadable extension entry point
DUCKDB_CPP_EXTENSION_ENTRY(mssql, loader) {
	// Spec 102 D1: before anything of the extension allocates. Here and not in LoadInternal: linked into DuckDB
	// (MssqlExtension::Load) the extension has the process's allocator already, and must not change it.
	duckdb::mssql::UseHostAllocator(duckdb::DBConfig::GetConfig(loader.GetDatabaseInstance()));
	duckdb::LoadInternal(loader);
}
}
