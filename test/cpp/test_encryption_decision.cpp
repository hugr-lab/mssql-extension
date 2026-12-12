// test/cpp/test_encryption_decision.cpp
//
// Spec 098 D1 / D2a: what the client does with the server's answer to PRELOGIN's ENCRYPTION option, as a
// table, and the PRELOGIN packets' bytes. No socket, no SQL Server.
//
// The decision's first two blocks are the behaviour the two PRELOGIN functions had before they were merged
// (DoPrelogin, DoPreloginWithFedAuth) -- the ACTIONS of both; the refusals' wording is the SQL path's, which
// the Azure AD path took over (it worded its own until then). The bytes are what the two builders produced before they
// were (captured from the archive built at 3ef5238a), so the merge is shown to have changed nothing on the wire.
//
// Part of STANDALONE_TEST_SOURCES (`make test-cpp`), which CI runs.

#include "tds/tds_encryption.hpp"
#include "tds/tds_protocol.hpp"

#include <cstdio>
#include <iostream>
#include <string>

using namespace duckdb::tds;

namespace {

int failures = 0;

void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	if (!ok) {
		failures++;
	}
}

std::string Hex(const TdsPacket &packet) {
	std::string out;
	char buffer[3];
	for (auto byte : packet.GetPayload()) {
		std::snprintf(buffer, sizeof(buffer), "%02x", byte);
		out += buffer;
	}
	return out;
}

void TestDecision() {
	std::cout << "DecideEncryption" << std::endl;
	struct Row {
		EncryptMode mode;
		EncryptionOption answer;
		EncryptionAction action;
		const char *reason;
	};
	const char *const not_sup = "TLS requested but server does not support encryption (ENCRYPT_NOT_SUP)";
	const char *const declined = "TLS requested but server declined encryption (ENCRYPT_OFF)";
	const char *const required = "Server requires encryption (ENCRYPT_REQ) but use_encrypt=false";
	const Row rows[] = {
		{EncryptMode::Off, EncryptionOption::ENCRYPT_OFF, EncryptionAction::Plain, nullptr},
		{EncryptMode::Off, EncryptionOption::ENCRYPT_NOT_SUP, EncryptionAction::Plain, nullptr},
		{EncryptMode::Off, EncryptionOption::ENCRYPT_ON, EncryptionAction::Plain, nullptr},
		{EncryptMode::Off, EncryptionOption::ENCRYPT_REQ, EncryptionAction::Refuse, required},
		{EncryptMode::Mandatory, EncryptionOption::ENCRYPT_ON, EncryptionAction::StartTls, nullptr},
		{EncryptMode::Mandatory, EncryptionOption::ENCRYPT_REQ, EncryptionAction::StartTls, nullptr},
		{EncryptMode::Mandatory, EncryptionOption::ENCRYPT_OFF, EncryptionAction::Refuse, declined},
		{EncryptMode::Mandatory, EncryptionOption::ENCRYPT_NOT_SUP, EncryptionAction::Refuse, not_sup},
		// Strict: SQL Server 2025 answers ENCRYPT_NOT_SUP whatever was sent (measured, E2). No answer refuses.
		{EncryptMode::Strict, EncryptionOption::ENCRYPT_NOT_SUP, EncryptionAction::AlreadyEncrypted, nullptr},
		{EncryptMode::Strict, EncryptionOption::ENCRYPT_OFF, EncryptionAction::AlreadyEncrypted, nullptr},
		{EncryptMode::Strict, EncryptionOption::ENCRYPT_ON, EncryptionAction::AlreadyEncrypted, nullptr},
		{EncryptMode::Strict, EncryptionOption::ENCRYPT_REQ, EncryptionAction::AlreadyEncrypted, nullptr},
	};
	for (const auto &row : rows) {
		const EncryptionDecision decision = DecideEncryption(row.mode, row.answer);
		const bool reason_ok =
			row.reason ? (decision.reason && std::string(decision.reason) == row.reason) : decision.reason == nullptr;
		Check(decision.action == row.action && reason_ok, "mode " + std::to_string(static_cast<int>(row.mode)) +
															  ", answer " +
															  std::to_string(static_cast<int>(row.answer)));
	}
	Check(EncryptionToSend(EncryptMode::Off) == EncryptionOption::ENCRYPT_NOT_SUP &&
			  EncryptionToSend(EncryptMode::Mandatory) == EncryptionOption::ENCRYPT_ON &&
			  EncryptionToSend(EncryptMode::Strict) == EncryptionOption::ENCRYPT_ON,
		  "the ENCRYPTION byte sent: NOT_SUP when off, ON otherwise");
	Check(ConnectionSecurity().encrypt == EncryptMode::Mandatory && ConnectionSecurity().tls.verify_certificate,
		  "a connection's default: TLS under TDS 7.4, the certificate verified");
}

void TestAcknowledgedVersion() {
	std::cout << "the TDS version a LOGINACK acknowledges" << std::endl;
	// What is EXPECTED; a version that is not is reported as a warning and the login stands (the connection's
	// side of that is in test_login_routing_hops.cpp).
	Check(AcknowledgedVersionExpected(EncryptMode::Strict, TDS_VERSION_8_0), "strict expects TDS 8.0");
	Check(!AcknowledgedVersionExpected(EncryptMode::Strict, TDS_VERSION_7_4),
		  "a LOGINACK of TDS 7.4 under strict is not the expected one");
	Check(!AcknowledgedVersionExpected(EncryptMode::Strict, 0) &&
			  !AcknowledgedVersionExpected(EncryptMode::Strict, 0x08000001),
		  "nor any other version");
	Check(AcknowledgedVersionExpected(EncryptMode::Mandatory, TDS_VERSION_7_4) &&
			  AcknowledgedVersionExpected(EncryptMode::Off, TDS_VERSION_7_4) &&
			  AcknowledgedVersionExpected(EncryptMode::Mandatory, 0x73000003),
		  "TDS 7.x modes take what the server acknowledges, as before (an older server answers 7.3)");
	Check(
		AcknowledgedVersionWarning(TDS_VERSION_7_4)
					.find("Encrypt=Strict: the server acknowledged TDS version 0x74000004, not TDS 8.0 (0x08000000)") ==
				0 &&
			AcknowledgedVersionWarning(TDS_VERSION_7_4).find("used as it is") != std::string::npos,
		"the warning names the version it got and says the session stands (" +
			AcknowledgedVersionWarning(TDS_VERSION_7_4) + ")");
	Check(AcknowledgedVersionWarning(0x0000000F).find("0x0000000F") != std::string::npos, "padded to eight digits");
}

void TestKeyExchangePolicy() {
	std::cout << "TlsKeyExchange: what is taken beside which Encrypt, and what it becomes" << std::endl;
	Check(ValidateKeyExchangePolicy("", EncryptMode::Off).empty() &&
			  ValidateKeyExchangePolicy("any", EncryptMode::Mandatory).empty() &&
			  ValidateKeyExchangePolicy(" Any ", EncryptMode::Strict).empty(),
		  "unset and 'any' are taken with every mode");
	Check(ValidateKeyExchangePolicy("pq", EncryptMode::Strict).empty() &&
			  ValidateKeyExchangePolicy("PQ", EncryptMode::Strict).empty(),
		  "pq is taken with Encrypt=Strict");
	Check(ValidateKeyExchangePolicy("pq", EncryptMode::Mandatory).find("needs Encrypt=Strict") != std::string::npos,
		  "pq with Encrypt=true is refused: TDS 7.4 is TLS 1.2");
	Check(ValidateKeyExchangePolicy("pq", EncryptMode::Off).find("needs TLS") != std::string::npos &&
			  ValidateKeyExchangePolicy("x25519", EncryptMode::Off).find("needs TLS") != std::string::npos,
		  "any policy with Encrypt=false is refused: there is no key exchange");
	Check(ValidateKeyExchangePolicy("x25519:secp384r1", EncryptMode::Mandatory).empty() &&
			  ValidateKeyExchangePolicy("X25519MLKEM768", EncryptMode::Strict).empty(),
		  "a group list is taken with either TLS mode");
	Check(!ValidateKeyExchangePolicy("x25519;Password=p", EncryptMode::Mandatory).empty() &&
			  !ValidateKeyExchangePolicy("x25519,secp384r1", EncryptMode::Mandatory).empty() &&
			  !ValidateKeyExchangePolicy("?x25519", EncryptMode::Mandatory).empty(),
		  "anything but names and colons is refused");
	for (const char *directive : {"DEFAULT", "default", "x25519:DEFAULT", "DEFAULT:-X25519", "x25519:-secp384r1"}) {
		Check(ValidateKeyExchangePolicy(directive, EncryptMode::Strict).find("not OpenSSL's directives") !=
				  std::string::npos,
			  std::string("an OpenSSL directive in a group list is refused: ") + directive);
	}
	Check(ValidateKeyExchangePolicy("P-256:x25519", EncryptMode::Mandatory).empty(),
		  "a '-' inside a group name is not a directive (P-256)");

	TlsOptions none;
	ApplyKeyExchangePolicy("any", none);
	Check(!none.require_tls13 && none.groups.empty() && none.required_groups.empty(), "'any' changes nothing");
	TlsOptions pq;
	ApplyKeyExchangePolicy("pq", pq);
	Check(pq.require_tls13 && pq.groups == PQ_KEY_EXCHANGE_GROUPS && pq.required_groups == PQ_KEY_EXCHANGE_GROUPS,
		  "pq is three things: TLS 1.3 at least, only the ML-KEM groups offered, the negotiated one checked");
	Check(std::string(PQ_KEY_EXCHANGE_GROUPS).find("X25519MLKEM768") == 0, "X25519MLKEM768 leads the list");
	TlsOptions listed;
	ApplyKeyExchangePolicy(" X25519 : SecP384r1MLKEM1024 ", listed);
	Check(!listed.require_tls13 && listed.groups == "X25519:SecP384r1MLKEM1024" &&
			  listed.required_groups == listed.groups,
		  "a group list is offered as given and the negotiated group must be one of it; no minimum raised");
}

void TestPreloginBytes() {
	std::cout << "BuildPrelogin, byte for byte as before the merge" << std::endl;
	PreloginRequest fedauth;
	fedauth.fedauth_required = true;
	Check(Hex(TdsProtocol::BuildPrelogin(EncryptionOption::ENCRYPT_NOT_SUP)) == "00000b00060100110001ff0f000000000002",
		  "SQL / integrated login, Encrypt off");
	Check(Hex(TdsProtocol::BuildPrelogin(EncryptionOption::ENCRYPT_ON)) == "00000b00060100110001ff0f000000000001",
		  "SQL / integrated login, Encrypt on");
	Check(Hex(TdsProtocol::BuildPrelogin(EncryptionOption::ENCRYPT_ON, fedauth)) ==
			  "000024000601002a000102002b000103002c0004040030000105003100240600550001ff060009010000010000000000004d1108"
			  "698305404c8d4c408d680532cde456daab27ff423da6b9887b29506b810000000001",
		  "Azure AD login, Encrypt on");
	Check(Hex(TdsProtocol::BuildPrelogin(EncryptionOption::ENCRYPT_NOT_SUP, fedauth)) ==
			  "000024000601002a000102002b000103002c0004040030000105003100240600550001ff060009010000020000000000004d1108"
			  "698305404c8d4c408d680532cde456daab27ff423da6b9887b29506b810000000001",
		  "Azure AD login, Encrypt off");
}

}  // namespace

int main() {
	TestDecision();
	TestAcknowledgedVersion();
	TestKeyExchangePolicy();
	TestPreloginBytes();
	if (failures) {
		std::cout << failures << " check(s) failed" << std::endl;
		return 1;
	}
	std::cout << "all passed" << std::endl;
	return 0;
}
