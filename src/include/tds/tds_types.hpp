#pragma once

#include <cstdint>
#include <string>

namespace duckdb {
namespace tds {

// TDS Protocol Version (TDS 7.4 for SQL Server 2019+)
constexpr uint32_t TDS_VERSION_7_4 = 0x74000004;
// TDS 8.0 (SQL Server 2022+, Encrypt=Strict): TLS before any TDS byte, ALPN "tds/8.0" (spec 098).
constexpr uint32_t TDS_VERSION_8_0 = 0x08000000;
constexpr const char *TDS_8_ALPN = "tds/8.0";

// TDS Packet Types
enum class PacketType : uint8_t {
	SQL_BATCH = 1,		 // SQL batch request
	RPC = 3,			 // Remote procedure call
	TABULAR_RESULT = 4,	 // Server response
	ATTENTION = 6,		 // Cancel signal
	BULK_LOAD = 7,		 // Bulk data
	FEDAUTH_TOKEN = 8,	 // Federated authentication token (Azure AD)
	TRANSACTION = 14,	 // Transaction management
	LOGIN7 = 16,		 // Login request
	SSPI = 17,			 // Windows authentication
	PRELOGIN = 18		 // Pre-login handshake
};

// TDS Packet Status Flags
enum class PacketStatus : uint8_t {
	NORMAL = 0x00,			  // Normal packet
	END_OF_MESSAGE = 0x01,	  // Last packet of message (EOM)
	IGNORE_EVENT = 0x02,	  // Ignore this event
	RESET_CONNECTION = 0x08,  // Reset connection
	RESET_SKIP_TRAN = 0x10	  // Reset and skip transaction
};

// Connection State Machine (FR-009)
enum class ConnectionState : uint8_t {
	Disconnected = 0,	 // No TCP connection
	Authenticating = 1,	 // PRELOGIN/LOGIN7 in progress
	Idle = 2,			 // Connected, ready for queries
	Executing = 3,		 // Query in progress
	Cancelling = 4		 // ATTENTION sent, awaiting ACK
};

// PRELOGIN Option Types
enum class PreloginOption : uint8_t {
	VERSION = 0,
	ENCRYPTION = 1,
	INSTOPT = 2,
	THREADID = 3,
	MARS = 4,
	TRACEID = 5,
	FEDAUTHREQUIRED = 6,
	NONCEOPT = 7,
	TERMINATOR = 0xFF
};

// Encryption Options
enum class EncryptionOption : uint8_t {
	ENCRYPT_OFF = 0x00,
	ENCRYPT_ON = 0x01,
	ENCRYPT_NOT_SUP = 0x02,
	ENCRYPT_REQ = 0x03
};

//===----------------------------------------------------------------------===//
// LOGIN7 Feature Extension IDs (MS-TDS 2.2.7)
//===----------------------------------------------------------------------===//
// Feature extensions allow additional capabilities to be negotiated during login

// Feature Extension IDs for LOGIN7 packet
enum class FeatureExtId : uint8_t {
	SESSIONRECOVERY = 0x01,		// Session recovery (not supported)
	FEDAUTH = 0x02,				// Federated authentication (Azure AD)
	COLUMNENCRYPTION = 0x04,	// Always Encrypted (not supported)
	GLOBALTRANSACTIONS = 0x05,	// Global transactions (not supported)
	AZURESQLSUPPORT = 0x08,		// Azure SQL support
	DATACLASSIFICATION = 0x09,	// Data classification (not supported)
	UTF8SUPPORT = 0x0A,			// UTF-8 collation support
	AZURESQLDNSCACHING = 0x0B,	// Azure SQL DNS caching
	VECTORSUPPORT = 0x0E,		// vector(n) as VECTORTYPE 0xF5 (MS-TDS 2.2.6.4; spec 093 D4)
	TERMINATOR = 0xFF			// End of feature extensions
};

//===----------------------------------------------------------------------===//
// FEDAUTH Library and Workflow Constants (MS-TDS 2.2.7.1)
//===----------------------------------------------------------------------===//

// FEDAUTH library types determine token acquisition flow
constexpr uint8_t FEDAUTH_LIBRARY_LIVEID = 0x00;		 // Live ID (not supported)
constexpr uint8_t FEDAUTH_LIBRARY_SECURITYTOKEN = 0x01;	 // Pre-acquired token embedded in LOGIN7
constexpr uint8_t FEDAUTH_LIBRARY_ADAL = 0x02;	// ADAL flow: server provides STS URL, client sends token separately

// ADAL workflow types (used with FEDAUTH_LIBRARY_ADAL)
constexpr uint8_t FEDAUTH_ADAL_WORKFLOW_PASSWORD = 0x01;	// Username/password (Service Principal)
constexpr uint8_t FEDAUTH_ADAL_WORKFLOW_INTEGRATED = 0x02;	// Windows integrated
constexpr uint8_t FEDAUTH_ADAL_WORKFLOW_MSI = 0x03;			// Managed Identity
constexpr uint8_t FEDAUTH_ADAL_WORKFLOW_NONE = 0x04;		// No workflow (token already acquired)

// FEDAUTHINFO option IDs (inside FEDAUTHINFO token from server)
constexpr uint8_t FEDAUTHINFO_OPT_STS_URL = 0x01;  // Security Token Service URL
constexpr uint8_t FEDAUTHINFO_OPT_SPN = 0x02;	   // Server Principal Name

// TDS Token Types (response parsing)
enum class TokenType : uint8_t {
	TABNAME = 0xA4,	 // Table name for browsable results ([MS-TDS] 2.2.7.22; was 0x04 — issue #323)
	COLINFO = 0xA5,	 // Column info for browsable results
	DONE = 0xFD,
	DONEPROC = 0xFE,
	DONEINPROC = 0xFF,
	ERROR_TOKEN = 0xAA,
	INFO = 0xAB,
	LOGINACK = 0xAD,
	ENVCHANGE = 0xE3,
	COLMETADATA = 0x81,
	ROW = 0xD1,
	NBCROW = 0xD2,	// Null Bitmap Compressed Row
	RETURNSTATUS = 0x79,
	ORDER = 0xA9,
	RETURNVALUE = 0xAC,
	SSPI = 0xED,		   // SSPI token stream (Integrated Auth continuation, Spec 042; [MS-TDS] 2.2.7.21)
	FEATUREEXTACK = 0xAE,  // Server's answer to LOGIN7 feature extensions ([MS-TDS] 2.2.7.11)
	FEDAUTHINFO = 0xEE	   // FEDAUTH info from server (Azure AD authentication)
};

// DONE Token Status Flags
enum class DoneStatus : uint16_t {
	DONE_FINAL = 0x0000,
	DONE_MORE = 0x0001,
	DONE_ERROR = 0x0002,
	DONE_INXACT = 0x0004,
	DONE_COUNT = 0x0010,
	DONE_ATTN = 0x0020,	 // ATTENTION acknowledgment
	DONE_SRVERROR = 0x0100
};

//===----------------------------------------------------------------------===//
// SQL Server Data Type IDs (TDS wire format)
//===----------------------------------------------------------------------===//

// Fixed-length types (no length prefix in wire format)
constexpr uint8_t TDS_TYPE_NULL = 0x1F;
constexpr uint8_t TDS_TYPE_TINYINT = 0x30;
constexpr uint8_t TDS_TYPE_BIT = 0x32;
constexpr uint8_t TDS_TYPE_SMALLINT = 0x34;
constexpr uint8_t TDS_TYPE_INT = 0x38;
constexpr uint8_t TDS_TYPE_SMALLDATETIME = 0x3A;
constexpr uint8_t TDS_TYPE_REAL = 0x3B;
constexpr uint8_t TDS_TYPE_MONEY = 0x3C;
constexpr uint8_t TDS_TYPE_DATETIME = 0x3D;
constexpr uint8_t TDS_TYPE_FLOAT = 0x3E;
constexpr uint8_t TDS_TYPE_SMALLMONEY = 0x7A;
constexpr uint8_t TDS_TYPE_BIGINT = 0x7F;

// Nullable fixed-length types (length prefix)
constexpr uint8_t TDS_TYPE_INTN = 0x26;
constexpr uint8_t TDS_TYPE_BITN = 0x68;
constexpr uint8_t TDS_TYPE_FLOATN = 0x6D;
constexpr uint8_t TDS_TYPE_MONEYN = 0x6E;
constexpr uint8_t TDS_TYPE_DATETIMEN = 0x6F;

// Decimal/Numeric types
constexpr uint8_t TDS_TYPE_DECIMAL = 0x6A;
constexpr uint8_t TDS_TYPE_NUMERIC = 0x6C;

// GUID type
constexpr uint8_t TDS_TYPE_UNIQUEIDENTIFIER = 0x24;

// String types (collation info in metadata)
constexpr uint8_t TDS_TYPE_BIGCHAR = 0xAF;	   // CHAR
constexpr uint8_t TDS_TYPE_BIGVARCHAR = 0xA7;  // VARCHAR
constexpr uint8_t TDS_TYPE_NCHAR = 0xEF;
constexpr uint8_t TDS_TYPE_NVARCHAR = 0xE7;

// Binary types
constexpr uint8_t TDS_TYPE_BIGBINARY = 0xAD;	 // BINARY
constexpr uint8_t TDS_TYPE_BIGVARBINARY = 0xA5;	 // VARBINARY

// Date/Time types (SQL Server 2008+)
constexpr uint8_t TDS_TYPE_DATE = 0x28;
constexpr uint8_t TDS_TYPE_TIME = 0x29;
constexpr uint8_t TDS_TYPE_DATETIME2 = 0x2A;
constexpr uint8_t TDS_TYPE_DATETIMEOFFSET = 0x2B;

// Unsupported types (will fail with clear error)
constexpr uint8_t TDS_TYPE_XML = 0xF1;
constexpr uint8_t TDS_TYPE_UDT = 0xF0;	// Also GEOGRAPHY, GEOMETRY, HIERARCHYID
constexpr uint8_t TDS_TYPE_SQL_VARIANT = 0x62;
//! The longest sql_variant value: 8,000 bytes of value plus its header (MS-TDS 2.2.5.5.4; the
//! TYPE_INFO maximum measured on 2022, spec 093 G2).
constexpr uint16_t SQL_VARIANT_MAX_BYTES = 8009;
//! VECTORTYPE (MS-TDS 2.2.5.5.7; spec 093 D4, measured V1): TYPE_INFO is a u16 max length and an element
//! type byte (0 float32, 1 float16); a value is a u16 length (0xFFFF NULL) and exactly that many bytes,
//! an 8-byte header (A9 01, the dimensions as a u16, the element type, three zero bytes) and the
//! little-endian elements. Sent only on a session that acknowledged VECTORSUPPORT.
constexpr uint8_t TDS_TYPE_VECTOR = 0xF5;
//! The UserType COLMETADATA gives a vector column in every form it streams, 0xF5 and the JSON text
//! alike, and sys.columns.user_type_id gives it (measured V1, V5).
constexpr uint32_t VECTOR_USER_TYPE = 255;
constexpr uint16_t VECTOR_HEADER_BYTES = 8;
//! vector(n): 1 to 1998 dimensions of float32 (a value then fills varbinary(8000)); a float16 one up to
//! 3996, the same 8000 bytes (issue #644, measured on SQL Server 2025 17.0.4075.5: vector(3996, float16)
//! has max_length 8000, vector(3997, float16) is refused). VectorMaxDimensions gives an element type's.
constexpr uint16_t VECTOR_MAX_DIMENSIONS = 1998;
constexpr uint16_t VECTOR_MAX_LENGTH = 8000;  // the header and the elements
constexpr uint8_t VECTOR_ELEMENT_FLOAT32 = 0;
constexpr uint8_t VECTOR_ELEMENT_FLOAT16 = 1;
//! The VECTORSUPPORT version requested: 2 (float32 and float16). SQL Server 2025 17.0.5035.5 answers 1
//! to a request for 1, 2 or 3, and drops a login asking for 0 (measured V1).
constexpr uint8_t VECTOR_SUPPORT_REQUESTED_VERSION = 2;
inline uint16_t VectorElementBytes(uint8_t element_type) {
	return element_type == VECTOR_ELEMENT_FLOAT16 ? 2 : 4;
}
//! The most dimensions a vector of `element_type` has: 1998 float32, 3996 float16.
inline uint16_t VectorMaxDimensions(uint8_t element_type) {
	return static_cast<uint16_t>((VECTOR_MAX_LENGTH - VECTOR_HEADER_BYTES) / VectorElementBytes(element_type));
}
constexpr uint8_t TDS_TYPE_IMAGE = 0x22;  // Deprecated
constexpr uint8_t TDS_TYPE_TEXT = 0x23;	  // Deprecated
constexpr uint8_t TDS_TYPE_NTEXT = 0x63;  // Deprecated

// Column flags bitmask (from COLMETADATA)
constexpr uint16_t COL_FLAG_NULLABLE = 0x0001;
constexpr uint16_t COL_FLAG_CASE_SENSITIVE = 0x0002;
constexpr uint16_t COL_FLAG_IDENTITY = 0x0010;
constexpr uint16_t COL_FLAG_COMPUTED = 0x0020;

// TDS Packet Header Size
constexpr size_t TDS_HEADER_SIZE = 8;

// Default and maximum packet sizes
constexpr size_t TDS_MIN_PACKET_SIZE = 512;
constexpr size_t TDS_DEFAULT_PACKET_SIZE = 4096;
constexpr size_t TDS_MAX_PACKET_SIZE = 32767;
// The most a control answer may hold: PRELOGIN, LOGIN7, FEDAUTH, BEGIN, Ping. They are tens of bytes to a
// few KB; only a logon trigger's PRINTs make one longer (spec 103 D5).
constexpr size_t TDS_CONTROL_MESSAGE_MAX = size_t(1) << 20;
// The most a simple query (DDL, a describe, a catalog read) keeps of its answer: rows, column descriptions, a token
// that has not ended (spec 103 D15).
constexpr size_t TDS_HELD_ANSWER_MAX = size_t(64) << 20;

// Frame size the extension asks for at login (spec 055). Distinct from
// TDS_DEFAULT_PACKET_SIZE, which stays 4096: that is the pre-negotiation framing
// every connection must use until the server has answered, and the size LOGIN7
// itself is fragmented to (issue #138).
constexpr size_t TDS_PREFERRED_PACKET_SIZE = 16384;

// Spec 055: receive staging budget. Each connection reads whole TDS frames,
// several per recv(), into a buffer of about this size — a byte budget rather
// than a frame count, so raising the frame size BOUNDS per-connection memory
// instead of scaling it (at 4096 that is 16 frames, at 32767 it is 2).
//
// Bounded, not flat: the buffer is the budget plus one whole frame, so it grows
// from ~68 KB at a 4096-byte frame to ~96 KB at 32767. With the default 64-
// connection pool that is ~4.4 MB to ~6 MB of receive buffer in total.
constexpr size_t TDS_RECV_BUFFER_TARGET_BYTES = 64 * 1024;
constexpr uint32_t TDS_RECV_MIN_FRAMES = 2;

// Timeout defaults (in seconds)
constexpr int DEFAULT_CONNECTION_TIMEOUT = 30;
constexpr int DEFAULT_IDLE_TIMEOUT = 300;
constexpr int DEFAULT_ACQUIRE_TIMEOUT = 30;
constexpr int DEFAULT_QUERY_TIMEOUT = 30;
constexpr int DEFAULT_METADATA_TIMEOUT = 300;  // 5 minutes for large catalog queries
constexpr int CANCELLATION_TIMEOUT = 5;

// Default pool settings
constexpr size_t DEFAULT_CONNECTION_LIMIT = 64;
constexpr size_t DEFAULT_MIN_CONNECTIONS = 0;
constexpr bool DEFAULT_CONNECTION_CACHE = true;

//! Reset a pooled connection's SESSION before it is handed to the next user
//! (the TDS RESET_CONNECTION bit, i.e. what sp_reset_connection does).
//!
//! On by default because a pool is shared: without it a `SET` option, an
//! isolation level, a session variable, a cursor, a `#temp` table or an open
//! transaction left by one statement is inherited by the next, unrelated one.
//!
//! Off is a deliberate handover of that state to the user, and the reason it
//! exists is issue #189 — a global `##temp` table lives only as long as the
//! session that created it, so the reset destroys it between statements and
//! there is no selective form of the bit to ask for instead.
constexpr bool DEFAULT_RESET_CONNECTION = true;

// Long-idle threshold for tiered validation (seconds)
constexpr int LONG_IDLE_THRESHOLD = 60;

// Convert ConnectionState to string for debugging
const char *ConnectionStateToString(ConnectionState state);

}  // namespace tds
}  // namespace duckdb
