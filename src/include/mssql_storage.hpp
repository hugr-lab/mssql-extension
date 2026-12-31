//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// mssql_storage.hpp
//
// Storage extension for ATTACH/DETACH and context management
//===----------------------------------------------------------------------===//

#pragma once

#include <memory>

#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/transaction_manager.hpp"
#include "tds/tds_encryption.hpp"

#include <atomic>
#include <mutex>

namespace duckdb {

//===----------------------------------------------------------------------===//
// AuthMethod - Authentication method selector (Spec 042)
//
// Default SQL. The existing use_azure_auth / access_token booleans/strings
// remain and are kept in sync with this enum during parsing for backwards
// compatibility - call sites that have not migrated to the enum continue
// to work unchanged.
//===----------------------------------------------------------------------===//
enum class AuthMethod : uint8_t {
	SQL = 0,		   // SQL Server username/password (existing default)
	AZURE_AD = 1,	   // FEDAUTH via Azure secret (existing)
	MANUAL_TOKEN = 2,  // Pre-provided JWT access token (Spec 032)
	KRB5 = 3,		   // Integrated Auth via system GSSAPI (POSIX, Spec 042)
	WINSSPI = 4		   // Integrated Auth via secur32.dll (Windows, Spec 042)
};

//===----------------------------------------------------------------------===//
// MSSQLConnectionInfo - Connection parameters extracted from secret or connection string
//===----------------------------------------------------------------------===//
struct MSSQLConnectionInfo {
	string host;
	uint16_t port = 1433;

	// Named-instance resolution (spec 045). When the Server host part carries a
	// `\instance` suffix (ADO.NET `host\instance`, URI `host%5Cinstance`), the
	// suffix is parsed out here and `host` keeps only the bare hostname. The
	// port stays at its default until ResolveNamedInstance() queries the SQL
	// Server Browser (UDP 1434) and fills in the instance's dynamic TCP port.
	// Empty instance_name = default instance (no resolution).
	string instance_name;
	// True when the connection string gave an explicit `,port`. Suppresses
	// Browser resolution — an explicit port always wins over the instance's
	// advertised one, matching every other SQL Server client.
	bool port_specified = false;

	string database;
	string user;
	string password;
	// Encrypt (spec 098 D1): Off (`false` / `no`: no TLS at all), Mandatory (the default: TDS 7.4 with TLS)
	// or Strict (TDS 8.0, TLS before any TDS byte).
	tds::EncryptMode encrypt = tds::EncryptMode::Mandatory;
	bool UsesTls() const {
		return encrypt != tds::EncryptMode::Off;
	}
	// Spec 074: the other two TLS options, as the Microsoft drivers define them.
	// TrustServerCertificate (default false): skip verifying the server's
	// certificate chain and name. HostNameInCertificate (default empty = the
	// host dialled): the name the certificate must carry. Both ignored when
	// Encrypt is off -- there is no certificate then.
	bool trust_server_certificate = false;
	string host_name_in_certificate;
	// TlsKeyExchange (spec 098 D6): '' / 'any', 'pq', or a group list. Validated when parsed
	// (tds::ValidateKeyExchangePolicy); tds::ApplyKeyExchangePolicy turns it into the TLS layer's options.
	string tls_key_exchange;
	// ServerCertificate (spec 098 D3): the file that holds the one certificate the server may present. The
	// file is read ONCE, when this info is built (MSSQLLoadServerCertificate), into server_certificate_der:
	// the pool's later logins compare against those bytes and do not read the path again.
	string server_certificate;
	string server_certificate_der;

	// What every TdsConnection this info opens hands to the TLS layer.
	tds::TlsOptions GetTlsOptions() const {
		tds::TlsOptions options;
		options.verify_certificate = !trust_server_certificate;
		options.expected_host = host_name_in_certificate;
		tds::ApplyKeyExchangePolicy(tls_key_exchange, options);
		options.pinned_certificate_der = server_certificate_der;
		options.pinned_certificate_source = server_certificate;
		options.windows_roots_only = windows_roots_only;
		return options;
	}
	// How every TdsConnection this info opens secures its transport (spec 098 D2a): the mode and the
	// TLS layer's options, handed over together by TdsConnection::SetSecurity.
	tds::ConnectionSecurity GetSecurity() const {
		tds::ConnectionSecurity security;
		security.encrypt = encrypt;
		security.tls = GetTlsOptions();
		return security;
	}
	bool connected = false;
	bool catalog_enabled = true;  // Enable DuckDB catalog integration (false = raw query mode only)

	// Spec 047 US-AN (FR-014, closes issue #82): custom LOGIN7 program_name.
	// Empty = use the extension's default ("DuckDB MSSQL Extension"). Parsed
	// from `Application Name` / `ApplicationName` / `App Name` in ADO.NET
	// connection strings, from `applicationname` query parameter in URI
	// strings, and from `application_name` / `applicationname` in secrets.
	// SQL Server clamps program_name to 128 chars — `ResolveAppName()`
	// clamps client-side so the value the user sees in `APP_NAME()` matches
	// exactly what we sent.
	string application_name;

	//===----------------------------------------------------------------------===//
	// Authentication method (Spec 042)
	//
	// New code paths SHOULD switch on auth_method. Existing booleans below
	// (use_azure_auth, access_token) are maintained in parallel and kept in
	// sync by the connection-string / secret parsers - do not remove them
	// until call sites are migrated.
	//===----------------------------------------------------------------------===//
	AuthMethod auth_method = AuthMethod::SQL;

	//===----------------------------------------------------------------------===//
	// Azure AD Authentication (Phase 2 FEDAUTH)
	//===----------------------------------------------------------------------===//
	bool use_azure_auth = false;  // Use Azure AD authentication instead of SQL auth
	string azure_secret_name;	  // Name of the Azure secret for token acquisition
	// Tenant to authenticate against, overriding whatever the azure secret carries.
	// Empty means "use the secret's tenant_id", and for the interactive /
	// device-code chain an empty tenant falls back to AZURE_DEFAULT_TENANT
	// ("common") inside azure_device_code.cpp -- which is wrong for any
	// single-tenant org. `azure_tenant_id` has been a registered mssql-secret
	// parameter since spec 032 (mssql_secret.cpp, "Optional, tenant for
	// interactive auth") but was read by nothing until 2026-08-14: every
	// interactive ATTACH went to /common/ with no way to say otherwise.
	string azure_tenant_id;

	//===----------------------------------------------------------------------===//
	// Manual Token Authentication (Spec 032: FEDAUTH Token Provider Enhancements)
	//===----------------------------------------------------------------------===//
	string access_token;  // Pre-provided Azure AD JWT access token (takes precedence over azure_secret)

	//===----------------------------------------------------------------------===//
	// Integrated Authentication / Kerberos (Spec 042)
	//
	// All optional. Key names mirror microsoft/go-mssqldb integratedauth verbatim
	// (hyphenated in connection strings; underscored in secret fields per existing
	// convention).
	//===----------------------------------------------------------------------===//
	string krb5_configfile;			// Path to a krb5.conf override (else system default)
	string krb5_keytabfile;			// Path to a keytab; selects keytab credential mode
	string krb5_credcachefile;		// Path to a ccache override (else KRB5CCNAME / default)
	string krb5_realm;				// AD realm (uppercased convention); needed for raw / keytab
	string service_principal_name;	// SPN override, e.g. MSSQLSvc/host.example.com:1433

	// Test-only (issue #138): LOGIN7 / SSPI fragmentation boundary in bytes,
	// populated at ATTACH from the mssql_login7_max_packet setting. 0 = the
	// 4096 default; smaller values force the multi-packet path for the e2e
	// test without an AD-sized Kerberos PAC. Clamped in AuthenticateIntegrated.
	size_t login7_max_packet = 0;

	// Spec 055: TDS frame size to request in LOGIN7, populated at ATTACH from
	// mssql_tds_packet_size. 0 = the 4096 default. Carried here so both the
	// ATTACH-time validation connection and the pool factory (which only sees
	// connection_info) request the same size. Clamped to [512, 32767] at use.
	size_t tds_packet_size = 0;

	// Issue #225: advertise UTF8SUPPORT in LOGIN7, from mssql_utf8_support.
	// Carried here for the same reason as tds_packet_size — the pool factory only
	// sees connection_info, and every connection in a pool must ask for the same
	// wire form or two connections would decode the same column differently.
	bool utf8_support = true;

	// Spec 093 D4: ask for VECTORSUPPORT in LOGIN7, from mssql_vector_support at ATTACH; for the same
	// reason as utf8_support -- one catalog's logins ask alike.
	bool vector_support = true;

	// Spec 103: mssql_windows_roots_only at ATTACH (TlsOptions).
	bool windows_roots_only = true;

	//===----------------------------------------------------------------------===//
	// Catalog Visibility Filters (Spec 033: regex-based object filtering)
	//===----------------------------------------------------------------------===//
	string schema_filter;  // Regex pattern for schema visibility (empty = all visible)
	string table_filter;   // Regex pattern for table/view visibility (empty = all visible)
	//! The schema unqualified names resolve against (issue #322); empty = `dbo`.
	//! The exact name as the server spells it: the catalog's schema lookup is
	//! case-sensitive.
	string default_schema;

	//! Issue #331: the isolation level of the server transaction a DuckDB
	//! transaction opens, sent as SET TRANSACTION ISOLATION LEVEL before BEGIN
	//! on the pinned connection. Canonical after ATTACH: "" (send nothing -- the
	//! server's default, as before), "read_uncommitted", "read_committed",
	//! "repeatable_read", "serializable", "snapshot", or "auto" (snapshot when the
	//! database allows it, else nothing).
	string transaction_isolation;
	//! Spec 093 D8: mssql_datetime2_7_as for this connection ('timestamp_ns' /
	//! 'timestamp'), from a secret, a connection string or a URI; empty = unset
	//! (the setting decides). The ATTACH option wins over it.
	string datetime2_7_as;

	//===----------------------------------------------------------------------===//
	// ORDER BY Pushdown (Spec 039)
	//===----------------------------------------------------------------------===//
	int8_t order_pushdown = -1;	 // -1 = not specified (use global setting), 0 = disabled, 1 = enabled

	//===----------------------------------------------------------------------===//
	// Endpoint Type Flags (T040-T041: cached at ATTACH time for performance)
	//===----------------------------------------------------------------------===//
	// True if targeting Microsoft Fabric. Read ONLY by
	// MSSQLCatalog::RequiresSingleByteText(): Fabric has no `nvarchar`, so CTAS,
	// COPY and the collation choice pick single-byte text there. It does not gate
	// the bulk-load path — `bcp`, whose INSERT BULK protocol this extension
	// speaks, is supported on Fabric as a preview feature.
	bool is_fabric_endpoint = false;

	// Issue #225: did the server grant the LOGIN7 UTF8SUPPORT feature? Observed by
	// the ATTACH-time validation login, which happens on every non-lazy attach, so
	// it costs nothing extra. Tri-state because "false" and "never asked" are
	// different answers: -1 = not observed (lazy_validation skipped the login),
	// 0 = declined, 1 = granted. MSSQLCatalog::UTF8SupportAcked() resolves -1 by
	// borrowing a pooled connection the first time anything needs the answer.
	int8_t utf8_support_acked = -1;

	// Check if this connection targets an Azure endpoint
	// Azure endpoints require Azure AD auth support and TLS hostname verification
	bool IsAzureEndpoint() const;

	// Check if this connection targets a Microsoft Fabric endpoint
	// Fabric has limited feature support (e.g., DBCC commands not available)
	bool IsFabricEndpoint() const;

	// Check if this connection targets an Azure Synapse endpoint
	bool IsSynapseEndpoint() const;

	// Create from secret
	static shared_ptr<MSSQLConnectionInfo> FromSecret(ClientContext &context, const string &secret_name);

	// Create from connection string (ADO.NET format or URI format)
	// ADO.NET: "Server=host,port;Database=db;User Id=user;Password=pass;Encrypt=yes/no"
	// URI: "mssql://user:password@host:port/database?encrypt=true"
	// Parameters:
	//   azure_auth - if true, user/password are optional (Azure AD authentication via azure_secret)
	static shared_ptr<MSSQLConnectionInfo> FromConnectionString(const string &connection_string,
																bool azure_auth = false);

	// Resolve a named instance to its dynamic TCP port via the SQL Server
	// Browser (spec 045). No-op unless instance_name is set and no explicit
	// port was given. Reads mssql_named_instance_resolution (gate) and
	// mssql_browser_timeout_seconds (UDP timeout) from context, sends one
	// MC-SQLR query, and takes the port of the answer; the host stays the one
	// the user named (spec 103 D10), with `.` and `(local)` made `localhost`.
	// Throws InvalidInputException if resolution is disabled, or IOException
	// on an unreachable Browser / unknown instance. Called at ATTACH time,
	// where a ClientContext (and thus the settings) is available.
	// `browser_port` is the Browser's own, 1434 but for a test's.
	void ResolveNamedInstance(ClientContext &context, uint16_t browser_port = 1434);

	// Validate connection string format
	// Returns: empty string if valid, error message if invalid
	// Parameters:
	//   azure_auth - if true, user/password are optional (Azure AD authentication via azure_secret)
	static string ValidateConnectionString(const string &connection_string, bool azure_auth = false);

	// Check if string is a URI format (mssql://...)
	static bool IsUriFormat(const string &str);

	// Check if string is a connection string (contains key=value pairs)
	static bool IsConnectionString(const string &str);

	//===----------------------------------------------------------------------===//
	// Credential lifetime
	//
	// User-declared destructor OPENSSL_cleanse's `password` and `access_token`
	// (and any other bearer-token storage added later) so secrets are not
	// left behind in heap-recycled memory after this struct is freed. The
	// implementation lives in mssql_connection_info.cpp to keep OpenSSL out of this
	// header. shared_ptr<MSSQLConnectionInfo> is the canonical owner shape,
	// so the wipe runs exactly when the last reference drops.
	//
	// The other four special members are explicitly defaulted because
	// user-declaring the destructor would otherwise disable implicit move
	// generation (and silently fall back to copy).
	//===----------------------------------------------------------------------===//
	MSSQLConnectionInfo() = default;
	~MSSQLConnectionInfo();

	MSSQLConnectionInfo(const MSSQLConnectionInfo &) = default;
	MSSQLConnectionInfo &operator=(const MSSQLConnectionInfo &) = default;
	MSSQLConnectionInfo(MSSQLConnectionInfo &&) = default;
	MSSQLConnectionInfo &operator=(MSSQLConnectionInfo &&) = default;
};

//===----------------------------------------------------------------------===//
// ResolveAppName (Spec 047 US-AN / FR-014 / T065)
//
// Single resolution point for the LOGIN7 program_name. Returns the
// caller-supplied `application_name` clamped to 128 UTF-16 code units
// (SQL Server's own program_name limit — clamp client-side so the value
// shown by `APP_NAME()` matches exactly what we sent on the wire), or
// the extension default when the user did not configure one.
//
// The clamp counts UTF-16 code units (NOT UTF-8 bytes) to mirror the
// wire encoding in `tds_protocol.cpp::BuildLogin7`. A naive UTF-8 byte
// clamp would chop multi-byte sequences mid-character, producing
// invalid UTF-8 that the LOGIN7 encoder would either substitute with
// the replacement character or reject.
//
// Called from the AuthStrategyFactory fan-out + every TdsConnection
// Authenticate* call site so every auth path (SQL / Azure FEDAUTH /
// manual token / integrated) goes through the same logic. A future
// change to the default string only touches the impl.
//===----------------------------------------------------------------------===//
// Turn a connection/login failure into something a user can act on.
//
// `server_error` / `server_state` are the SERVER's ERROR-token fields (0 when
// the failure never reached a login). When a number is present it classifies
// the failure; otherwise a few string heuristics cover socket/TLS/DNS errors.
// MSSQL-prefixed per CLAUDE.md's namespace rule: an exported free function in
// the shared `duckdb` namespace needs the prefix, and this name is generic
// enough to collide.
//
// Declared here rather than kept static so the classification can be unit
// tested -- issue #262 was a misclassification that no test could have caught.
string MSSQLTranslateConnectionError(const string &error, const string &host, uint16_t port, const string &user,
									 const string &database, uint32_t server_error = 0, uint8_t server_state = 0);

string ResolveAppName(const MSSQLConnectionInfo &info);

// Spec 098 D1: Encrypt's value into its mode ("" on success, else the refusal's text -- `optional`), and
// the refusal of Encrypt=Strict beside TrustServerCertificate=true (D3). Shared by the connection string,
// the URI and CREATE SECRET.
string MSSQLParseEncryptMode(const string &raw, tds::EncryptMode &out);
string MSSQLStrictWithTrustError();

// Spec 098 D6: TlsKeyExchange against the Encrypt mode it is given beside AND against this build's OpenSSL
// (a group name it does not know; `pq` where it has no ML-KEM). "" when it can be used. One function for the
// connection string, the URI and CREATE SECRET, so each is refused before anything is dialled.
string MSSQLValidateTlsKeyExchange(const string &value, tds::EncryptMode mode);

// Spec 098 D3, ServerCertificate. The first says whether the option can stand beside the others ("" when it
// can); the second reads the file into info.server_certificate_der and throws, naming the file, when it
// cannot be read or holds no certificate. Shared by the connection string, the URI and the secret.
string MSSQLValidateServerCertificate(const string &path, tds::EncryptMode mode, bool trust_server_certificate);
void MSSQLLoadServerCertificate(MSSQLConnectionInfo &info);

//===----------------------------------------------------------------------===//
// MSSQLStorageExtensionInfo - Shared state for storage extension
//===----------------------------------------------------------------------===//
struct MSSQLStorageExtensionInfo : public StorageExtensionInfo {
	// Reserved for future connection pooling, etc.
};

//===----------------------------------------------------------------------===//
// Registration and callbacks
//===----------------------------------------------------------------------===//

// Register storage extension for ATTACH TYPE mssql
void RegisterMSSQLStorageExtension(ExtensionLoader &loader);

// Attach callback
unique_ptr<Catalog> MSSQLAttach(optional_ptr<StorageExtensionInfo> storage_info, ClientContext &context,
								AttachedDatabase &db, const string &name, AttachInfo &info, AttachOptions &options);

// Transaction manager factory
unique_ptr<TransactionManager> MSSQLCreateTransactionManager(optional_ptr<StorageExtensionInfo> storage_info,
															 AttachedDatabase &db, Catalog &catalog);

}  // namespace duckdb
