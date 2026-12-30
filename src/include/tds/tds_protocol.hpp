#pragma once

#include <string>
#include <vector>
#include "tds_encryption.hpp"
#include "tds_packet.hpp"
#include "tds_types.hpp"

namespace duckdb {
namespace tds {

// PRELOGIN response data
struct PreloginResponse {
	uint8_t version_major;
	uint8_t version_minor;
	uint16_t version_build;
	EncryptionOption encryption;
	bool fedauth_echo;	// True if server's FEDAUTHREQUIRED was non-zero (must echo in LOGIN7)
	bool success;
	std::string error_message;
};

// LOGIN7 response data
struct LoginResponse {
	bool success;
	uint16_t spid;	// Server Process ID
	std::string server_name;
	std::string database;
	uint32_t tds_version;
	std::string error_message;
	uint32_t error_number;
	// SQL Server ERROR-token State byte (MS-TDS §2.2.7.10). For login failures
	// (error 18456) the State disambiguates the true cause — bad password vs.
	// inaccessible default/initial database vs. disabled login — which the raw
	// "Login failed for user 'x'" text deliberately hides. 0 = no ERROR token /
	// not captured. See issue #164.
	uint32_t error_state = 0;
	uint32_t negotiated_packet_size;  // Server-negotiated packet size from ENVCHANGE

	// Routing info from ENVCHANGE type 20 (Azure SQL/Fabric gateway redirection)
	bool has_routing = false;	// True if server requested routing
	std::string routed_server;	// New server hostname to connect to
	uint16_t routed_port = 0;	// New port to connect to

	// FEDAUTHINFO token data (for ADAL workflow)
	bool has_fedauth_info = false;	// True if FEDAUTHINFO token was received
	std::string sts_url;			// Security Token Service URL from server
	std::string server_spn;			// Server Principal Name from server

	// SSPI token data (Spec 042 -- Integrated Auth continuation)
	bool has_sspi_token = false;	  // True if a 0xED SSPI token appeared in this response
	std::vector<uint8_t> sspi_token;  // Raw blob from the server for IAuthenticator::NextBytes()

	// FEATUREEXTACK (0xAE) -- the server's answer to the LOGIN7 feature extensions.
	// A feature is accepted iff it appears here; a server that does not support one
	// simply omits it. Only features this client actually requested may be honoured:
	// the caller knows what it sent, so it decides, and these are raw observations.
	bool has_feature_ext_ack = false;
	bool fedauth_acked = false;		  // FeatureId 0x02
	bool utf8_support_acked = false;  // FeatureId 0x0A -- UTF-8 collations arrive as UTF-8
	//! FeatureId 0x0E VECTORSUPPORT: the version the server granted, 0 when it did not answer (spec 093
	//! D4; SQL Server 2025 answers 1, measured V1).
	uint8_t vector_support_version = 0;
};

//! The LOGIN7 feature extensions a login asks for besides FEDAUTH. Built from a bool, which is what every
//! builder's `request_utf8_support` used to be, so a caller that names only that keeps compiling.
struct Login7Features {
	Login7Features(bool utf8_support_p = true, uint8_t vector_version_p = 0)  // NOLINT: implicit by design
		: utf8_support(utf8_support_p), vector_version(vector_version_p) {}
	//! UTF8SUPPORT (0x0A, issue #225).
	bool utf8_support;
	//! VECTORSUPPORT (0x0E, spec 093 D4): the version to request, 0 for none.
	uint8_t vector_version;
	//! LOGIN7's TDSVersion (spec 098): TDS_VERSION_8_0 on a strict connection. Not a feature extension; it
	//! rides here because every LOGIN7 builder already takes this struct.
	uint32_t tds_version = TDS_VERSION_7_4;
	bool Any() const {
		return utf8_support || vector_version > 0;
	}
};

// TDS Protocol message builders and parsers
// Implements PRELOGIN, LOGIN7, and basic response handling
class TdsProtocol {
public:
	// Build the PRELOGIN packet (spec 098 D2a: one builder).
	//   encryption - the ENCRYPTION byte to send (EncryptionToSend(mode))
	//   request    - fedauth_required selects the layout the Azure AD path has always sent (go-mssqldb's
	//                options, FEDAUTHREQUIRED included); otherwise VERSION and ENCRYPTION alone. The two
	//                layouts are kept byte for byte: what each path sends has not changed.
	static TdsPacket BuildPrelogin(EncryptionOption encryption, const PreloginRequest &request = PreloginRequest());

	// Parse PRELOGIN response
	static PreloginResponse ParsePreloginResponse(const std::vector<uint8_t> &data);

	// Build LOGIN7 packet for SQL Server authentication
	// Parameters:
	//   host - client hostname (for logging on server side)
	//   username - SQL Server login name
	//   password - SQL Server password (will be encoded)
	//   database - initial database to connect to
	//   app_name - application name (optional, for server logging)
	//   packet_size - requested packet size (default 4096)
	//   request_utf8_support - advertise the UTF8SUPPORT feature extension ([MS-TDS] 2.2.6.5).
	//     A server that supports it then sends UTF-8-collation columns as UTF-8 (0xA7) instead
	//     of transcoding them to UTF-16 (0xE7), which halves the wire bytes for ASCII-heavy
	//     data and lets the client copy them straight into the vector. A server that does not
	//     support it omits the acknowledgement and keeps sending UTF-16, so asking is safe.
	// `server_name` fills the LOGIN7 ServerName field ([MS-TDS] 2.2.6.4) when it
	// differs from `host`, which happens after a login-time routing hop: the
	// routed target is "hostname\instance" for ServerName but the bare hostname
	// for DNS/TCP (spec 068). Empty keeps the historical behaviour of mirroring
	// `host` into both HostName and ServerName, so every existing caller is
	// unaffected.
	static TdsPacket BuildLogin7(const std::string &host, const std::string &username, const std::string &password,
								 const std::string &database, const std::string &app_name = "DuckDB MSSQL Extension",
								 uint32_t packet_size = TDS_DEFAULT_PACKET_SIZE,
								 Login7Features request_utf8_support = Login7Features(),
								 const std::string &server_name = "");

	// Parse LOGIN7 response (LOGINACK token and potential errors)
	static LoginResponse ParseLoginResponse(const std::vector<uint8_t> &data);

	// Build LOGIN7 packet with FEDAUTH feature extension for Azure AD authentication (DEPRECATED)
	// This uses SecurityToken flow which embeds token directly in LOGIN7.
	// For Microsoft Fabric, use BuildLogin7WithADAL instead.
	// Parameters:
	//   client_hostname - client workstation name (for server logging, e.g., "MyWorkstation")
	//   server_name - TDS server name (may include instance name, e.g., "host" or "host\instance")
	//   database - initial database to connect to
	//   fedauth_token - UTF-16LE encoded access token from Azure AD
	//   fedauth_echo - if true, set echo bit in FEDAUTH options (server's FEDAUTHREQUIRED was non-zero)
	//   app_name - application name (optional, for server logging)
	//   packet_size - requested packet size (default 4096)
	// Note: username/password not used with FEDAUTH - token replaces them
	static TdsPacket BuildLogin7WithFedAuth(const std::string &client_hostname, const std::string &server_name,
											const std::string &database, const std::vector<uint8_t> &fedauth_token,
											bool fedauth_echo = false,
											const std::string &app_name = "DuckDB MSSQL Extension",
											uint32_t packet_size = TDS_DEFAULT_PACKET_SIZE,
											Login7Features request_utf8_support = Login7Features());

	// Build LOGIN7 packet for Integrated Authentication (Kerberos / SSPI) -- Spec 042
	//
	// Sets OptionFlags2.fIntSecurity (bit 7, 0x80), leaves username/password empty,
	// and writes the initial SPNEGO blob into the LOGIN7.SSPI field at offset 36/38
	// (cbSSPILong at offset 86 when sspi_initial_blob.size() > 65535).
	//
	// Parameters:
	//   client_hostname     - client workstation name (for server logging)
	//   server_name         - TDS server name (may include instance, e.g. "host" or "host\instance")
	//   database            - initial database to connect to
	//   sspi_initial_blob   - first SPNEGO output blob from IAuthenticator::InitialBytes()
	//   app_name            - application name (optional)
	//   packet_size         - requested packet size (default 4096)
	//
	// Note: username/password are NOT used; identity is conveyed inside the SSPI blob.
	static TdsPacket BuildLogin7WithSSPI(const std::string &client_hostname, const std::string &server_name,
										 const std::string &database, const std::vector<uint8_t> &sspi_initial_blob,
										 const std::string &app_name = "DuckDB MSSQL Extension",
										 uint32_t packet_size = TDS_DEFAULT_PACKET_SIZE,
										 Login7Features request_utf8_support = Login7Features());

	// Build SSPI Message continuation packet -- Spec 042
	//
	// Packet type 0x11 ("SSPI Message", [MS-TDS] 2.2.6.16). Used during the
	// SPNEGO continuation loop after the initial LOGIN7: server sends 0xED SSPI
	// token, client computes next blob via IAuthenticator::NextBytes() and
	// returns it in this packet. Payload is the raw GSSAPI/SSPI output blob,
	// not UTF-16 encoded.
	static TdsPacket BuildSSPIMessage(const std::vector<uint8_t> &sspi_blob);

	// Build LOGIN7 packet with ADAL FEDAUTH workflow for Azure AD authentication
	// This uses ADAL flow: LOGIN7 contains small FEDAUTH extension, server responds with
	// FEDAUTHINFO token containing STS URL, then client sends token in separate FEDAUTH_TOKEN packet.
	// This is the flow required by Microsoft Fabric.
	// Parameters:
	//   client_hostname - client workstation name (for server logging, e.g., "MyWorkstation")
	//   server_name - TDS server name (may include instance name, e.g., "host" or "host\instance")
	//   database - initial database to connect to
	//   fedauth_echo - if true, set echo bit in FEDAUTH options (server's FEDAUTHREQUIRED was non-zero)
	//   app_name - application name (optional, for server logging)
	//   packet_size - requested packet size (default 4096)
	// Note: Token is NOT included - will be sent in separate FEDAUTH_TOKEN packet after receiving FEDAUTHINFO
	static TdsPacket BuildLogin7WithADAL(const std::string &client_hostname, const std::string &server_name,
										 const std::string &database, bool fedauth_echo = false,
										 const std::string &app_name = "DuckDB MSSQL Extension",
										 uint32_t packet_size = TDS_DEFAULT_PACKET_SIZE,
										 Login7Features request_utf8_support = Login7Features());

	// Build FEDAUTH_TOKEN packet to send access token after receiving FEDAUTHINFO
	// Used in ADAL workflow: server sends FEDAUTHINFO with STS URL, client fetches token,
	// then sends it via this packet.
	// Parameters:
	//   token_utf16le - UTF-16LE encoded access token from Azure AD
	//   nonce - optional 32-byte nonce (can be empty)
	static TdsPacket BuildFedAuthToken(const std::vector<uint8_t> &token_utf16le,
									   const std::vector<uint8_t> &nonce = {});

	// Build FEDAUTH_TOKEN packet(s) with automatic fragmentation for large tokens
	// When token size + headers exceeds max_packet_size, splits into multiple TDS packets.
	// Returns vector of packets with proper continuation flags (EOM only on last packet).
	// Parameters:
	//   token_utf16le - UTF-16LE encoded access token from Azure AD
	//   max_packet_size - maximum TDS packet size (default 4096)
	//   nonce - optional 32-byte nonce (can be empty)
	static std::vector<TdsPacket> BuildFedAuthTokenMultiPacket(const std::vector<uint8_t> &token_utf16le,
															   size_t max_packet_size = TDS_DEFAULT_PACKET_SIZE,
															   const std::vector<uint8_t> &nonce = {});

	// Build empty SQL_BATCH packet for ping
	// This sends an empty batch which triggers a DONE response
	static TdsPacket BuildPing();

	// Build SQL_BATCH packet with SQL query
	// SQL text is UTF-16LE encoded
	// Parameters:
	//   sql - SQL statement to execute
	//   transaction_descriptor - 8-byte transaction descriptor (nullptr = no active transaction)
	static TdsPacket BuildSqlBatch(const std::string &sql, const uint8_t *transaction_descriptor = nullptr);

	// Build multiple SQL_BATCH packets for large queries
	// Returns vector of packets with proper continuation flags
	// Parameters:
	//   sql - SQL statement to execute
	//   max_packet_size - maximum TDS packet size
	//   transaction_descriptor - 8-byte transaction descriptor (nullptr = no active transaction)
	// Spec 083: an RPC request -- ALL_HEADERS (transaction descriptor) followed
	// by `body` (RPCReqBatch) -- fragmented to the negotiated packet size.
	static std::vector<TdsPacket> BuildRpcMultiPacket(const std::vector<uint8_t> &body, size_t max_packet_size,
													  const uint8_t *transaction_descriptor);
	static std::vector<TdsPacket> BuildSqlBatchMultiPacket(const std::string &sql,
														   size_t max_packet_size = TDS_DEFAULT_PACKET_SIZE,
														   const uint8_t *transaction_descriptor = nullptr);

	// Build ATTENTION packet for cancellation
	static TdsPacket BuildAttention();

	// Build multiple BULK_LOAD packets for large data
	// Returns vector of packets with proper continuation flags (EOM on last packet only)
	// Parameters:
	//   payload - raw BCP data (COLMETADATA + ROW tokens + DONE token)
	//   max_packet_size - maximum TDS packet size (from server negotiation)
	static std::vector<TdsPacket> BuildBulkLoadMultiPacket(const std::vector<uint8_t> &payload,
														   size_t max_packet_size = TDS_DEFAULT_PACKET_SIZE);

	// Fragment an already-built message into TDS packets no larger than
	// max_packet_size, preserving the original packet type and setting EOM only
	// on the last packet. SQL Server rejects (TCP-resets) a single TDS packet
	// whose declared length exceeds the negotiated packet size; the LOGIN7
	// packet is sent before packet-size negotiation, so callers must use the
	// pre-negotiation default (4096). A Kerberos LOGIN7 carrying a real Active
	// Directory PAC routinely exceeds 4096 bytes and MUST be split. issue #138.
	// If the payload already fits, returns the original packet unchanged.
	static std::vector<TdsPacket> SplitIntoPackets(const TdsPacket &message,
												   size_t max_packet_size = TDS_DEFAULT_PACKET_SIZE);

	// A DONE / DONEPROC / DONEINPROC token: Token(1) + Status(2) + CurCmd(2) + DoneRowCount(8)
	static constexpr size_t DONE_TOKEN_SIZE = 13;

	// Whether a message whose last bytes are `tail` ends in the DONE that acknowledges an ATTENTION. Asks for the last
	// DONE_TOKEN_SIZE bytes only: a DONE is every answer's last token.
	static bool EndsInAttentionAck(const uint8_t *tail, size_t size);

	// Parse general response to check for success/error
	// Returns true if response indicates success (DONE without error)
	static bool IsSuccessResponse(const std::vector<uint8_t> &data);

	// Extract error message from response if present
	static std::string ExtractErrorMessage(const std::vector<uint8_t> &data);

private:
	// Password encoding for LOGIN7
	// XOR each byte with 0xA5, then rotate left 4 bits
	static std::vector<uint8_t> EncodePassword(const std::string &password);

	// Helper to read UTF-16LE string from buffer
	static std::string ReadUTF16LE(const uint8_t *data, size_t char_count);

	// Helper to find token in response
	static const uint8_t *FindToken(const uint8_t *data, size_t length, TokenType token);

	// ParseLoginResponse's token readers (tds_protocol.cpp)
	struct LoginTokens;
};

}  // namespace tds
}  // namespace duckdb
