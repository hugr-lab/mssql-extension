//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// tds_encryption.hpp
//
// Spec 098: how a connection is encrypted, and what the client does with the
// server's answer to PRELOGIN's ENCRYPTION option. Header-only and free of
// sockets and of DuckDB, so the decision is tested as a table
// (test/cpp/test_encryption_decision.cpp).
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <string>
#include "tds/tls/tds_tls_options.hpp"
#include "tds_types.hpp"

namespace duckdb {
namespace tds {

// The connection string's Encrypt.
//   Off        no TLS at all: the login is cleartext, and a server that requires encryption is refused.
//              Not the Microsoft drivers' Optional, which still encrypts the login.
//   Mandatory  TDS 7.4: PRELOGIN in the clear, then TLS inside PRELOGIN packets. The default.
//   Strict     TDS 8.0: TLS before any TDS byte.
enum class EncryptMode : uint8_t { Off, Mandatory, Strict };

// Everything a connection needs to know about its transport's security, set once before Authenticate*
// (TdsConnection::SetSecurity). The mode is the connection's; TlsOptions is what the TLS layer acts on.
struct ConnectionSecurity {
	EncryptMode encrypt = EncryptMode::Mandatory;
	TlsOptions tls;
};

// The ENCRYPTION byte the client's PRELOGIN carries.
inline EncryptionOption EncryptionToSend(EncryptMode mode) {
	return mode == EncryptMode::Off ? EncryptionOption::ENCRYPT_NOT_SUP : EncryptionOption::ENCRYPT_ON;
}

enum class EncryptionAction : uint8_t {
	StartTls,		   // TDS 7.4: start TLS now, inside PRELOGIN packets
	Plain,			   // no TLS on this connection
	AlreadyEncrypted,  // strict: TLS has been on since before PRELOGIN; the answer is not acted on
	Refuse			   // the login cannot go on; `reason` says why
};

struct EncryptionDecision {
	EncryptionAction action;
	const char *reason;	 // for Refuse, else nullptr
};

// What the client does with the server's ENCRYPTION answer. Spec 098 D1's table, row for row.
inline EncryptionDecision DecideEncryption(EncryptMode mode, EncryptionOption answer) {
	switch (mode) {
	case EncryptMode::Strict:
		// SQL Server 2025 answers ENCRYPT_NOT_SUP under strict whatever the client sent (measured, E2);
		// Mandatory's rows would refuse that.
		return {EncryptionAction::AlreadyEncrypted, nullptr};
	case EncryptMode::Mandatory:
		if (answer == EncryptionOption::ENCRYPT_NOT_SUP) {
			return {EncryptionAction::Refuse, "TLS requested but server does not support encryption (ENCRYPT_NOT_SUP)"};
		}
		if (answer == EncryptionOption::ENCRYPT_OFF) {
			return {EncryptionAction::Refuse, "TLS requested but server declined encryption (ENCRYPT_OFF)"};
		}
		return {EncryptionAction::StartTls, nullptr};
	case EncryptMode::Off:
	default:
		if (answer == EncryptionOption::ENCRYPT_REQ) {
			return {EncryptionAction::Refuse, "Server requires encryption (ENCRYPT_REQ) but use_encrypt=false"};
		}
		return {EncryptionAction::Plain, nullptr};
	}
}

// Whether the TDS version a LOGINACK acknowledges is acceptable. Under Encrypt=Strict it must be TDS 8.0.
// SQL Server echoes the LOGIN7's version (measured, E2), so this catches only a server that does not speak
// 8.0 at all; what makes a connection strict is the order of TLS and PRELOGIN, which the client controls.
inline bool AcknowledgedVersionAccepted(EncryptMode mode, uint32_t acknowledged) {
	return mode != EncryptMode::Strict || acknowledged == TDS_VERSION_8_0;
}

// The refusal's text, for a version AcknowledgedVersionAccepted turned down.
inline std::string AcknowledgedVersionError(uint32_t acknowledged) {
	static const char *const digits = "0123456789ABCDEF";
	std::string version = "0x";
	for (int shift = 28; shift >= 0; shift -= 4) {
		version += digits[(acknowledged >> shift) & 0xF];
	}
	return "Encrypt=Strict: the server acknowledged TDS version " + version + ", not TDS 8.0 (0x08000000)";
}

// What one PRELOGIN exchange asks for.
struct PreloginRequest {
	// Azure AD: send FEDAUTHREQUIRED and keep the server's echo for LOGIN7. Also selects the option layout
	// the FEDAUTH path has always sent (go-mssqldb's: INSTOPT, THREADID, MARS, TRACEID).
	bool fedauth_required = false;
	// TLS SNI when it must differ from the host dialled; empty = the host.
	std::string sni_hostname;
};

}  // namespace tds
}  // namespace duckdb
