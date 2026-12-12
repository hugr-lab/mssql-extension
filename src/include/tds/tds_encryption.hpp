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

// TDS 7.4 with TLS asked for: the server must agree to it.
inline EncryptionDecision DecideMandatory(EncryptionOption answer) {
	if (answer == EncryptionOption::ENCRYPT_NOT_SUP) {
		return {EncryptionAction::Refuse, "TLS requested but server does not support encryption (ENCRYPT_NOT_SUP)"};
	}
	if (answer == EncryptionOption::ENCRYPT_OFF) {
		return {EncryptionAction::Refuse, "TLS requested but server declined encryption (ENCRYPT_OFF)"};
	}
	return {EncryptionAction::StartTls, nullptr};
}

// No TLS asked for: a server that requires it is refused.
inline EncryptionDecision DecideOff(EncryptionOption answer) {
	if (answer == EncryptionOption::ENCRYPT_REQ) {
		return {EncryptionAction::Refuse, "Server requires encryption (ENCRYPT_REQ) but use_encrypt=false"};
	}
	return {EncryptionAction::Plain, nullptr};
}

// What the client does with the server's ENCRYPTION answer. Spec 098 D1's table, row for row.
inline EncryptionDecision DecideEncryption(EncryptMode mode, EncryptionOption answer) {
	if (mode == EncryptMode::Strict) {
		// SQL Server 2025 answers ENCRYPT_NOT_SUP under strict whatever the client sent (measured, E2);
		// Mandatory's rows would refuse that.
		return {EncryptionAction::AlreadyEncrypted, nullptr};
	}
	return mode == EncryptMode::Mandatory ? DecideMandatory(answer) : DecideOff(answer);
}

// Whether the TDS version a LOGINACK acknowledges is the one expected: under Encrypt=Strict, TDS 8.0.
// It is REPORTED when it is not, and the login stands (spec 098, open question 9, the owner's answer). What
// makes a connection strict is the order of TLS and PRELOGIN, which the client controls and the handshake
// has already settled; the acknowledged version adds no security (SQL Server 2025 echoes the LOGIN7's,
// measured in E2), and it is measured on 2025 alone: refusing would break strict for nothing on a server
// that acknowledges 7.4 to a TDS 8.0 login (Azure's gateway, Managed Instance, 2022 on Windows: E4).
inline bool AcknowledgedVersionExpected(EncryptMode mode, uint32_t acknowledged) {
	return mode != EncryptMode::Strict || acknowledged == TDS_VERSION_8_0;
}

// The warning's text, for a version AcknowledgedVersionExpected did not expect.
inline std::string AcknowledgedVersionWarning(uint32_t acknowledged) {
	static const char *const digits = "0123456789ABCDEF";
	std::string version = "0x";
	for (int shift = 28; shift >= 0; shift -= 4) {
		version += digits[(acknowledged >> shift) & 0xF];
	}
	return "Encrypt=Strict: the server acknowledged TDS version " + version +
		   ", not TDS 8.0 (0x08000000). The session was established TLS-first and is used as it is";
}

//===----------------------------------------------------------------------===//
// TlsKeyExchange (spec 098 D6): a policy for the TLS key exchange
//
//   any (or unset)   what the server and OpenSSL's defaults agree on
//   pq               a post-quantum key exchange or no connection: TLS 1.3 at least, only the hybrid and
//                    pure ML-KEM groups offered, and the negotiated group checked. Needs Encrypt=Strict:
//                    SQL Server answers a TDS 7.x client with TLS 1.2 whatever it allows (measured, E1),
//                    and TLS 1.2 has no post-quantum group.
//   a group list     OpenSSL's syntax (x25519:secp384r1), offered as given. An escape hatch for a network
//                    device that drops a large ClientHello, NOT a security policy: no minimum version is
//                    raised and nothing is checked.
//===----------------------------------------------------------------------===//

// The groups `pq` allows: the hybrids first (the one OpenSSL and Schannel both prefer leading), then pure
// ML-KEM. OpenSSL's names; all exist from OpenSSL 3.5.
constexpr const char *PQ_KEY_EXCHANGE_GROUPS = "X25519MLKEM768:SecP256r1MLKEM768:SecP384r1MLKEM1024:MLKEM768:MLKEM1024";

// `raw` less its blanks, its spelling kept: OpenSSL's group names have one of their own (SecP384r1MLKEM1024).
inline std::string KeyExchangeWithoutBlanks(const std::string &raw) {
	std::string value;
	for (char c : raw) {
		if (c != ' ' && c != '\t') {
			value += c;
		}
	}
	return value;
}

// The value as a word to compare: no blanks, ASCII lower case.
inline std::string KeyExchangeWord(const std::string &raw) {
	std::string word = KeyExchangeWithoutBlanks(raw);
	for (char &c : word) {
		c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
	}
	return word;
}

// Unset and `any` are the same: no policy.
inline bool IsNoKeyExchangePolicy(const std::string &word) {
	return word.empty() || word == "any";
}

// Whether `word` (lower case already) is made of what a group list is made of: names and colons.
inline bool IsKeyExchangeGroupList(const std::string &word) {
	static const std::string allowed = "abcdefghijklmnopqrstuvwxyz0123456789:_-";
	return word.find_first_not_of(allowed) == std::string::npos;
}

// Whether a group list holds one of OpenSSL's directives rather than group names: `DEFAULT` (OpenSSL 3.5's
// "the default groups") or an entry beginning with `-` (its "remove this group"). OpenSSL takes both in a
// group list, so the parse-time probe let them through, and the handshake check, which compares the
// negotiated group with the list's names, then refused every connection: no group is called "DEFAULT"
// (CodeRabbit's review of #727). A `-` inside a name stays allowed (P-256). `word` is lowercased.
inline bool HasGroupListDirective(const std::string &word) {
	size_t start = 0;
	while (start <= word.size()) {
		const size_t colon = word.find(':', start);
		const size_t end = colon == std::string::npos ? word.size() : colon;
		const std::string entry = word.substr(start, end - start);
		if (entry == "default" || (!entry.empty() && entry[0] == '-')) {
			return true;
		}
		start = end + 1;
	}
	return false;
}

// "" when the value can be used with this Encrypt mode, else the refusal's text. Refused before anything
// is dialled, so no credential is sent on a connection that could not have met the policy.
inline std::string ValidateKeyExchangePolicy(const std::string &raw, EncryptMode mode) {
	const std::string word = KeyExchangeWord(raw);
	if (IsNoKeyExchangePolicy(word)) {
		return "";
	}
	if (mode == EncryptMode::Off) {
		return "TlsKeyExchange needs TLS: with Encrypt=false there is no key exchange at all.";
	}
	if (word == "pq" && mode != EncryptMode::Strict) {
		return "TlsKeyExchange=pq needs Encrypt=Strict. A post-quantum key exchange exists under TLS 1.3 "
			   "only, and SQL Server answers Encrypt=true (TDS 7.4) with TLS 1.2 whatever it allows.";
	}
	// `pq` is made of letters, so it passes here as a list would.
	if (!IsKeyExchangeGroupList(word)) {
		return "TlsKeyExchange must be 'any', 'pq' or a colon-separated list of key exchange group names "
			   "(for example x25519:secp384r1).";
	}
	if (HasGroupListDirective(word)) {
		return "TlsKeyExchange takes group names, not OpenSSL's directives: 'DEFAULT' and '-name' are not "
			   "accepted. For OpenSSL's default groups, use TlsKeyExchange=any.";
	}
	return "";
}

// The policy as the TLS layer's plain data. The value has passed ValidateKeyExchangePolicy.
inline void ApplyKeyExchangePolicy(const std::string &raw, TlsOptions &tls) {
	const std::string word = KeyExchangeWord(raw);
	if (IsNoKeyExchangePolicy(word)) {
		return;
	}
	if (word == "pq") {
		tls.require_tls13 = true;
		tls.groups = PQ_KEY_EXCHANGE_GROUPS;
		tls.required_groups = PQ_KEY_EXCHANGE_GROUPS;
		return;
	}
	// A group list: offered, and the negotiated group must be one of it. Without the check a list that the
	// server shares nothing of did not fail under TLS 1.2: with no usable EC group offered the handshake
	// fell to DHE or RSA key transport (no forward secrecy with the latter), weaker than the default it was
	// meant to narrow (review of #732: `Encrypt=true;TlsKeyExchange=X25519MLKEM768`). It raises no minimum
	// version: that is `pq`'s.
	tls.groups = KeyExchangeWithoutBlanks(raw);
	tls.required_groups = tls.groups;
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
