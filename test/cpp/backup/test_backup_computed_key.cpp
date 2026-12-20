// Spec 087 D11-D14: a backup read through a `mssql_backup_key` whose storage computes the unwrap
// (duckdb-ext-common's secret_compute, spec 020; tresor spec 048 its first provider). A test secret storage stands for
// a tresor service as tresor serves one: its listing carries no params (the owner's call of 2026-11-28: no public
// params), a secret by name its material -- its certificates, `private_key` its reference (mint+unwrap://…) --, each
// as a class of the test's own (so mssql reads them through serialization, never a cast). A test provider registered
// for it unwraps with the committed sample's test-only PVK (through mssql's own crypto), rebuilds the PLAINTEXTKEYBLOB,
// and records every request. No SQL Server.
//
// Checked: a secret written IN the service (its reference in `private_key`, a certificate by path, a `certificates`
// list);
// each request's storage, secret, param, input (the wrapped blob as stored) and context["thumbprint"]; the backup
// read; the key kept while the opened backup lives (a second statement asks nothing, D13); the TDE DEK and the backup
// key asked separately; an uncompressed TDE backup; a local secret with a reference refused at CREATE; a secret of
// another storage listing the same public thumbprint never reusing the kept key (D13, review); DENIED / UNAVAILABLE /
// INVALID_INPUT worded; a dropped secret refused (D4); a storage with no provider refused by name.

#include "backup/backup_bytes.hpp"
#include "backup/backup_container.hpp"
#include "backup/backup_crypto.hpp"
#include "backup/backup_key_secret.hpp"
#include "duckdb.hpp"
#include "duckdb/common/types/blob.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "duckdb/main/secret/secret_storage.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "mssql_extension.hpp"
#include "secret_compute.hpp"

#include <atomic>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <vector>

using namespace duckdb;
using namespace duckdb::secret_compute;

namespace {

int failures = 0;

void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	if (!ok) {
		failures++;
	}
}

const std::string DIR = "test/data/backup/encryption/";

std::vector<uint8_t> File(const std::string &path) {
	std::ifstream in(path, std::ios::binary);
	return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::string Password() {
	std::ifstream in(DIR + "pvk_password");
	std::string line;
	std::getline(in, line);
	return line;
}

std::string ThumbprintOf(const std::string &cer) {
	return mssql::backup::ThumbprintHex(mssql::backup::ReadCertificate(File(DIR + cer), cer).thumbprint);
}

//! A class of this image, standing for another extension's (tresor's) secret class.
class ServedSecret : public KeyValueSecret {
public:
	using KeyValueSecret::KeyValueSecret;
	unique_ptr<const BaseSecret> Clone() const override {
		return make_uniq<ServedSecret>(*this);
	}
};

//! A storage served as tresor serves one (spec 048, 050): what a CREATE SECRET … IN it stores is kept whole; its
//! listing has no params, a lookup by name the material (counted per name) as written.
class ServiceStorage : public SecretStorage {
public:
	//! `delivers`: mode B of the tresor plan -- the service keeps the certificate and its key and hands the secret's
	//! material back as its params (mssql unwraps locally), never a reference.
	ServiceStorage(const string &name, int64_t tie_break, bool delivers_ = false)
		: SecretStorage(name, tie_break), delivers(delivers_) {
		persistent = true;
	}
	//! A test's own change to a stored secret's param: a key the service keeps that is not its certificate's.
	void Tamper(const string &name, const string &key, const Value &value) {
		std::lock_guard<std::mutex> guard(lock);
		auto copy = stored[name]->Clone();
		auto *kv = const_cast<KeyValueSecret *>(&copy->Cast<KeyValueSecret>());
		kv->secret_map[Identifier(key)] = value;
		stored[name] = std::move(copy);
	}

	unique_ptr<SecretEntry> StoreSecret(unique_ptr<const BaseSecret> secret, OnCreateConflict,
										optional_ptr<CatalogTransaction>) override {
		std::lock_guard<std::mutex> guard(lock);
		const string name = secret->GetName().GetIdentifierName();
		stored[name] = secret->Clone();
		return Entry(Served(*stored[name], false));
	}
	vector<SecretEntry> AllSecrets(optional_ptr<CatalogTransaction> transaction) override {
		std::lock_guard<std::mutex> guard(lock);
		vector<SecretEntry> out;
		const bool interrupt_here = interrupt_lookups || (interrupt_list_at > 0 && ++list_calls == interrupt_list_at);
		if (interrupt_here && transaction && transaction->context) {
			transaction->context->Interrupt();
			return out;
		}
		for (auto &kv : stored) {
			out.push_back(*Entry(Served(*kv.second, false)));
		}
		return out;
	}
	void DropSecretByName(const Identifier &name, OnEntryNotFound, optional_ptr<CatalogTransaction>) override {
		std::lock_guard<std::mutex> guard(lock);
		stored.erase(name.GetIdentifierName());
	}
	SecretMatch LookupSecret(const string &, const string &, optional_ptr<CatalogTransaction>) override {
		return SecretMatch();
	}
	unique_ptr<SecretEntry> GetSecretByName(const string &name, optional_ptr<CatalogTransaction> transaction) override {
		std::lock_guard<std::mutex> guard(lock);
		auto it = stored.find(name);
		fetched[name]++;
		if (interrupt_fetch_at > 0 && ++fetch_calls == interrupt_fetch_at && transaction && transaction->context) {
			transaction->context->Interrupt();
			return nullptr;
		}
		if (throws == "io") {
			throw IOException("the service timed out");
		}
		if (throws == "permission") {
			throw PermissionException("no grant on it");
		}
		if (throws == "std") {
			throw std::runtime_error("the storage's own failure");
		}
		return it == stored.end() ? nullptr : Entry(Served(*it->second, true));
	}
	int Fetched(const string &name) {
		std::lock_guard<std::mutex> guard(lock);
		return fetched[name];
	}

	//! A fetch's failure, for the tests of D3's rule (review of #692): "", "io" or "permission".
	std::string throws;
	//! Ctrl-C during the storage's own wait (tresor's login or grant): while it lists (`interrupt_lookups`), or at its
	//! `interrupt_fetch_at`-th fetch by name (1-based, 0 none): it answers nothing.
	bool interrupt_lookups = false;
	int interrupt_fetch_at = 0;
	int fetch_calls = 0;
	//! The same at its `interrupt_list_at`-th listing (1-based, 0 none).
	int interrupt_list_at = 0;
	int list_calls = 0;

private:
	std::map<string, int> fetched;
	bool delivers = false;
	std::mutex lock;
	std::map<string, unique_ptr<const BaseSecret>> stored;

	unique_ptr<SecretEntry> Entry(unique_ptr<const BaseSecret> secret) {
		auto entry = make_uniq<SecretEntry>(std::move(secret));
		entry->storage_mode = storage_name;
		entry->persist_type = SecretPersistType::PERSISTENT;
		return entry;
	}
	//! The listing's descriptor (no params) or the material (as written), as a class of this image.
	unique_ptr<const BaseSecret> Served(const BaseSecret &secret, bool material) const {
		const auto &kv = secret.Cast<KeyValueSecret>();
		auto out = make_uniq<ServedSecret>(secret.GetScope(), secret.GetType(), secret.GetProvider(), secret.GetName());
		Value v;
		if (material && delivers) {
			// The delivered material whole, its thumbprints with it.
			for (const char *param :
				 {"thumbprints", "thumbprint", "certificate", "certificates", "private_key", "password"}) {
				if (kv.TryGetValue(param, v)) {
					out->secret_map[param] = v;
				}
			}
			out->redact_keys.insert("private_key");
			out->redact_keys.insert("password");
		} else if (material) {
			// The certificates alone, no thumbprint: mssql chooses by the certificates' own.
			for (const char *param : {"certificate", "certificates"}) {
				if (kv.TryGetValue(param, v)) {
					out->secret_map[param] = v;
				}
			}
			if (kv.TryGetValue("private_key", v)) {
				out->secret_map["private_key"] = v;	 // the reference as written: its mint+unwrap:// computes
			}
			Value certs;
			if (!kv.TryGetValue("certificates", certs) || ListValue::GetChildren(certs).empty()) {
				if (kv.TryGetValue("thumbprints", v)) {
					out->secret_map["thumbprints"] = v;	 // an EKM key's: no certificate to derive it from
				}
			}
		}
		return std::move(out);
	}
};

enum class Mode { Unwrap, Deny, Unavailable, Invalid, Garbage, Interrupted };

//! The service: unwraps with the sample certificates' test-only keys, by the request's thumbprint.
class TestProvider : public SecretComputeProvider {
public:
	std::mutex lock;
	std::vector<ComputeRequest> seen;
	std::atomic<int> calls{0};
	Mode mode = Mode::Unwrap;
	//! What Mode::Interrupted answers: tresor's main UNAVAILABLE, its 0.2.0 FAILED (a login wait) or DENIED (a
	//! grant's).
	ComputeErrorKind interrupted_kind = ComputeErrorKind::UNAVAILABLE;

	bool Compute(ClientContext &context, const ComputeRequest &request, ComputedValue &out,
				 ComputeError &error) noexcept override {
		calls++;
		{
			std::lock_guard<std::mutex> guard(lock);
			seen.push_back(request);
		}
		if (mode == Mode::Deny) {
			error.Set(ComputeErrorKind::DENIED, "no use grant on it");
			return false;
		}
		if (mode == Mode::Unavailable) {
			error.Set(ComputeErrorKind::UNAVAILABLE, "the service is down");
			return false;
		}
		if (mode == Mode::Interrupted) {
			// Ctrl-C while the service waited (a pending login): it answers UNAVAILABLE (tresor #105).
			context.Interrupt();
			error.Set(interrupted_kind, "the wait was interrupted");
			return false;
		}
		if (mode == Mode::Invalid) {
			error.Set(ComputeErrorKind::INVALID_INPUT, "the input does not compute");
			return false;
		}
		if (mode == Mode::Garbage) {
			// A decrypt that succeeded on a wrong padding (no implicit rejection): 44 bytes that are no key blob.
			uint8_t junk[44];
			for (int i = 0; i < 44; i++) {
				junk[i] = static_cast<uint8_t>(0xA5 ^ i);
			}
			return out.Set(junk, sizeof(junk));
		}
		try {
			auto it = request.context.find("thumbprint");
			const std::string cert = it == request.context.end()						 ? ""
									 : it->second == ThumbprintOf("sample_enc_cert.cer") ? "sample_enc_cert"
									 : it->second == ThumbprintOf("sample_tde_cert.cer") ? "sample_tde_cert"
																						 : "";
			if (cert.empty()) {
				error.Set(ComputeErrorKind::INVALID_INPUT, "the input does not compute");
				return false;
			}
			auto key = mssql::backup::ReadPrivateKey(File(DIR + cert + ".pvk"), Password(), cert);
			auto content = mssql::backup::UnwrapContentKey(key, reinterpret_cast<const uint8_t *>(request.input.data()),
														   request.input.size(), cert);
			// The PLAINTEXTKEYBLOB the service answers: bType 8, version 2, aiKeyAlg, the length, the key, zeros to 44.
			const uint32_t alg = content.algorithm == mssql::backup::KeyAlgorithm::Aes128	? 0x660E
								 : content.algorithm == mssql::backup::KeyAlgorithm::Aes192 ? 0x660F
								 : content.algorithm == mssql::backup::KeyAlgorithm::Aes256 ? 0x6610
																							: 0x6603;
			uint8_t blob[44] = {8, 2, 0, 0};
			std::memcpy(blob + 4, &alg, 4);
			const uint32_t n = static_cast<uint32_t>(content.key.size());
			std::memcpy(blob + 8, &n, 4);
			std::memcpy(blob + 12, content.key.data(), n);
			const bool set = out.Set(blob, sizeof(blob));
			mssql::backup::Wipe(blob, sizeof(blob));
			return set;
		} catch (...) {
			error.Set(ComputeErrorKind::FAILED, "the test provider failed");
			return false;
		}
	}
};

std::string ErrorOf(Connection &conn, const std::string &sql) {
	auto result = conn.Query(sql);
	return result->HasError() ? result->GetError() : std::string();
}

bool Ok(Connection &conn, const std::string &sql) {
	const std::string error = ErrorOf(conn, sql);
	if (!error.empty()) {
		std::cout << "    " << error << std::endl;
	}
	return error.empty();
}

std::string Count(Connection &conn, const std::string &sql) {
	auto result = conn.Query(sql);
	if (result->HasError()) {
		return "error: " + result->GetError();
	}
	auto chunk = result->Fetch();
	return chunk && chunk->size() ? chunk->GetValue(0, 0).ToString() : std::string("(no row)");
}

//! The two secrets, as an admin writes them through a service: the storage's reference in `private_key`, the backup
//! key's certificate by path, the TDE certificate as a `certificates` list (base64 DER).
std::string Secrets() {
	const auto der = File(DIR + "sample_tde_cert.cer");
	const std::string b64 =
		Blob::ToBase64(string_t(reinterpret_cast<const char *>(der.data()), static_cast<uint32_t>(der.size())));
	return "CREATE PERSISTENT SECRET ck_enc IN testsvc (TYPE mssql_backup_key, CERTIFICATE "
		   "'test/data/backup/encryption/sample_enc_cert.cer', PRIVATE_KEY 'mint+unwrap://key/enc', SCOPE "
		   "'test/data/backup/encryption/');"
		   "CREATE PERSISTENT SECRET ck_tde IN testsvc (TYPE mssql_backup_key, CERTIFICATES ['" +
		   b64 + "'], PRIVATE_KEY 'mint+unwrap://key/tde', SCOPE 'test/data/backup/encryption/');";
}

const char *ENC_SCAN =
	"SELECT count(*) FROM mssql_backup_scan('test/data/backup/encryption/enc_sample.bak', 'dbo', 't')";

//! The delivering and the computing storage of the last Instance() (the secret manager keeps its storages private).
ServiceStorage *delivering = nullptr;
ServiceStorage *computing = nullptr;
ServiceStorage *other = nullptr;

//! A DuckDB with mssql and the test storages (testsvc, othersvc, deliversvc), loaded before the secret manager is
//! used.
unique_ptr<DuckDB> Instance() {
	auto db = make_uniq<DuckDB>(nullptr);
	db->LoadStaticExtension<MssqlExtension>();
	auto &manager = SecretManager::Get(*db->instance);
	auto service = make_uniq<ServiceStorage>("testsvc", 30);
	computing = service.get();
	manager.LoadSecretStorage(std::move(service));
	auto second = make_uniq<ServiceStorage>("othersvc", 31);
	other = second.get();
	manager.LoadSecretStorage(std::move(second));
	auto storage = make_uniq<ServiceStorage>("deliversvc", 32, true);
	delivering = storage.get();
	manager.LoadSecretStorage(std::move(storage));
	return db;
}

//! The test provider, for testsvc only (othersvc computes nothing).
shared_ptr<TestProvider> Provided(DuckDB &db) {
	std::string why;
	auto registry = SecretCompute::Reach(db.instance->GetObjectCache(), why);
	auto provider = make_shared_ptr<TestProvider>();
	Check(registry && registry->Provide("testsvc", provider), "the test provider registered for storage 'testsvc'");
	return provider;
}

}  // namespace

int main() {
	const std::string enc_tp = ThumbprintOf("sample_enc_cert.cer");
	const std::string tde_tp = ThumbprintOf("sample_tde_cert.cer");

	std::cout << "[1] a backup read through a computed key" << std::endl;
	{
		auto instance = Instance();
		auto provider = Provided(*instance);
		Connection conn(*instance);
		Check(Ok(conn, Secrets()), "two secrets written IN the service: a reference, no private key, no password");
		const std::string first = Count(conn, ENC_SCAN);
		Check(first != "0" && first.rfind("error", 0) != 0 && first != "(no row)",
			  "enc_sample read through its storage's unwrap: " + first);
		Check(provider->calls == 1, "one request for the backup's key");
		Check(computing->Fetched("ck_enc") >= 1 && computing->Fetched("ck_tde") == 0,
			  "two secrets of one scope, listed with no params: fetched by name in order, none after the first "
			  "holding the backup's certificate");
		{
			std::lock_guard<std::mutex> guard(provider->lock);
			const auto &r = provider->seen.front();
			auto it = r.context.find("thumbprint");
			Check(r.storage == "testsvc" && r.secret == "ck_enc" && r.param == "private_key" && r.operation == "unwrap",
				  "routed to storage 'testsvc', secret ck_enc, param private_key, operation unwrap: chosen by the "
				  "certificates of "
				  "its material, fetched by name, and its reference read from it");
			Check(r.input.size() == 384, "input: the wrapped blob as stored (384 bytes, RSA 3072)");
			Check(it != r.context.end() && it->second == enc_tp, "context thumbprint: the backup's certificate");
		}
		Check(Count(conn, ENC_SCAN) == first && provider->calls == 1,
			  "a second statement reads with the key kept (D13): no second request");

		std::cout << "[2] a TDE backup encrypted too: its DEK and its key asked separately" << std::endl;
		const std::string tde =
			Count(conn,
				  "SELECT count(*) FROM mssql_backup_scan('test/data/backup/encryption/tde_sample_enc.bak', "
				  "'dbo', 't', fuzzy := 'ignore')");
		Check(tde != "0" && tde.rfind("error", 0) != 0, "tde_sample_enc read: " + tde);
		Check(computing->Fetched("ck_tde") >= 1, "the DEK's secret fetched by name too, the same scope's");
		{
			std::lock_guard<std::mutex> guard(provider->lock);
			bool enc = false, dek = false;
			for (size_t i = 1; i < provider->seen.size(); i++) {
				auto it = provider->seen[i].context.find("thumbprint");
				enc = enc || (it != provider->seen[i].context.end() && it->second == enc_tp &&
							  provider->seen[i].secret == "ck_enc");
				dek = dek || (it != provider->seen[i].context.end() && it->second == tde_tp &&
							  provider->seen[i].secret == "ck_tde");
			}
			Check(enc && dek,
				  "one request with the backup key's certificate (ck_enc), one with the DEK's (ck_tde, "
				  "its certificate given as a certificates list)");
		}
		const int before = provider->calls;
		const std::string plain_tde =
			Count(conn,
				  "SELECT count(*) FROM mssql_backup_scan('test/data/backup/encryption/tde_sample.bak', 'dbo', "
				  "'t', fuzzy := 'ignore')");
		Check(plain_tde != "0" && plain_tde.rfind("error", 0) != 0 && provider->calls == before + 1,
			  "an uncompressed TDE backup (its DEK from its SFIN, before the index): one request, read: " + plain_tde);

		std::cout << "[2b] D13 (review): a kept key is reused only under the secret that unwrapped it" << std::endl;
		Check(ErrorOf(conn,
					  "CREATE SECRET fake (TYPE mssql_backup_key, CERTIFICATE "
					  "'test/data/backup/encryption/sample_enc_cert.cer', PRIVATE_KEY 'mint+unwrap://key/x', SCOPE "
					  "'test/data/backup/encryption/enc_sample.bak')")
					  .find("create the secret IN that service's storage") != std::string::npos,
			  "a local secret whose private_key is a reference: refused at CREATE (nothing in DuckDB's own storage "
			  "unwraps)");
		Check(Ok(conn, "ATTACH 'test/data/backup/encryption/enc_sample.bak' AS es_held (TYPE mssql_backup)"),
			  "attached while ck_enc is the one D3 selects");
		Check(Ok(conn,
				 "CREATE PERSISTENT SECRET lookalike IN othersvc (TYPE mssql_backup_key, CERTIFICATE "
				 "'test/data/backup/encryption/sample_enc_cert.cer', PRIVATE_KEY 'mint+unwrap://key/enc', SCOPE "
				 "'test/data/backup/encryption/enc_sample.bak')"),
			  "a secret of another storage listing the same public thumbprint, at a longer scope");
		const std::string moved = ErrorOf(conn, ENC_SCAN);
		Check(moved.find("which the path no longer selects") == std::string::npos &&
				  moved.find("secret lookalike of storage othersvc") != std::string::npos,
			  "a read over files: the kept key not reused, the backup opened again through the secret D3 selects "
			  "now (review of #692), which fails by name: " +
				  moved.substr(0, 160));
		Check(ErrorOf(conn, "SELECT count(*) FROM es_held.dbo.t")
					  .find("its key was unwrapped by the mssql_backup_key secret ck_enc of storage "
							"testsvc, which the path no longer selects") != std::string::npos,
			  "an attached backup: the kept key not reused under it, refused by name (DETACH / ATTACH)");
		Check(Ok(conn, "DETACH es_held"), "detached");
		Check(Ok(conn, "DROP PERSISTENT SECRET lookalike FROM othersvc"), "the lookalike dropped");
		Check(Count(conn, ENC_SCAN) == first, "read again under ck_enc");
		const int requests = provider->calls;
		Check(Ok(conn,
				 "CREATE PERSISTENT SECRET ck_enc_file IN testsvc (TYPE mssql_backup_key, CERTIFICATE "
				 "'test/data/backup/encryption/sample_enc_cert.cer', PRIVATE_KEY 'mint+unwrap://key/enc', SCOPE "
				 "'test/data/backup/encryption/enc_sample.bak')"),
			  "a second holder at a longer scope (a secret moved, or a narrower one added)");
		Check(Count(conn, ENC_SCAN) == first && provider->calls == requests + 1,
			  "read through it: the cached entry a miss, its key unwrapped again (review of #692)");
		{
			std::lock_guard<std::mutex> guard(provider->lock);
			Check(provider->seen.back().secret == "ck_enc_file", "the request routed to ck_enc_file");
		}
		Check(Ok(conn, "DROP PERSISTENT SECRET ck_enc_file FROM testsvc"), "ck_enc_file dropped");
		Check(Count(conn, ENC_SCAN) == first, "read under ck_enc again");
		const int kept = provider->calls;
		Check(Ok(conn,
				 "CREATE PERSISTENT SECRET ck_a_first IN testsvc (TYPE mssql_backup_key, CERTIFICATE "
				 "'test/data/backup/encryption/sample_enc_cert.cer', PRIVATE_KEY 'mint+unwrap://key/enc', SCOPE "
				 "'test/data/backup/encryption/')"),
			  "a second holder in ck_enc's scope, listed before it");
		Check(Count(conn, ENC_SCAN) == first && provider->calls == kept,
			  "the key kept: ck_enc still a holder of the scope D3 takes, though listed after the first (review of "
			  "#692)");
		// Its second lookup (RequireBackupKeySecret lists again for the origin) interrupted: the interrupt, never "the
		// path no longer selects" it (review of #735). Every listing of the statement interrupted in turn.
		int interrupted = 0;
		for (int at = 1; at <= 4; at++) {
			computing->interrupt_list_at = at;
			computing->list_calls = 0;
			const std::string error = ErrorOf(conn, ENC_SCAN);
			const bool reached = computing->list_calls >= at;
			computing->interrupt_list_at = 0;
			interrupted += reached ? 1 : 0;
			Check(!reached || (error.find("Interrupted") != std::string::npos &&
							   error.find("no longer selects") == std::string::npos),
				  "listing " + std::to_string(at) +
					  (reached ? " interrupted: the interrupt: " + error.substr(0, 80) : std::string(" not reached")));
		}
		Check(interrupted >= 2,
			  "the statement lists more than once (the second lookup reached): " + std::to_string(interrupted));
		Check(Count(conn, ENC_SCAN) == first && provider->calls == kept,
			  "the opened backup kept through the interrupts: no key unwrapped again (" +
				  std::to_string(provider->calls - kept) + " requests)");
		// An attached backup, whose key ck_enc unwrapped at its ATTACH: there an interrupted second lookup was refused
		// by name -- "which the path no longer selects …: drop that secret, or open the backup again".
		Check(Ok(conn, "DROP PERSISTENT SECRET ck_a_first FROM testsvc") &&
				  Ok(conn, "ATTACH 'test/data/backup/encryption/enc_sample.bak' AS es_kept (TYPE mssql_backup)") &&
				  Ok(conn,
					 "CREATE PERSISTENT SECRET ck_a_first IN testsvc (TYPE mssql_backup_key, CERTIFICATE "
					 "'test/data/backup/encryption/sample_enc_cert.cer', PRIVATE_KEY 'mint+unwrap://key/enc', "
					 "SCOPE 'test/data/backup/encryption/')"),
			  "attached under ck_enc, then a second holder listed before it");
		int attached_interrupted = 0;
		for (int at = 1; at <= 4; at++) {
			computing->interrupt_list_at = at;
			computing->list_calls = 0;
			const std::string error = ErrorOf(conn, "SELECT count(*) FROM es_kept.dbo.t");
			const bool reached = computing->list_calls >= at;
			computing->interrupt_list_at = 0;
			attached_interrupted += reached ? 1 : 0;
			Check(!reached || (error.find("Interrupted") != std::string::npos &&
							   error.find("no longer selects") == std::string::npos),
				  "the attached backup's listing " + std::to_string(at) +
					  (reached ? " interrupted: the interrupt: " + error.substr(0, 80) : std::string(" not reached")));
		}
		Check(attached_interrupted >= 1 && Count(conn, "SELECT count(*) FROM es_kept.dbo.t") == first,
			  "the attached backup's lookups reached and interrupted, then read as before");
		Check(Ok(conn, "DETACH es_kept"), "es_kept detached");
		Check(Ok(conn, "DROP PERSISTENT SECRET ck_a_first FROM testsvc"), "ck_a_first dropped");

		std::cout << "[3] D4: a dropped secret refused, the key kept" << std::endl;
		Check(Ok(conn, "DROP PERSISTENT SECRET ck_enc FROM testsvc"), "DROP SECRET ck_enc");
		Check(ErrorOf(conn, ENC_SCAN).find("no mssql_backup_key secret whose scope matches the path holds its key") !=
				  std::string::npos,
			  "the next statement refused, by name");
	}

	std::cout << "[4] the provider's errors, worded by mssql" << std::endl;
	std::string invalid_error, garbage_error;
	for (auto mode : {Mode::Deny, Mode::Unavailable, Mode::Invalid, Mode::Garbage}) {
		auto instance = Instance();
		auto provider = Provided(*instance);
		provider->mode = mode;
		Connection conn(*instance);
		Ok(conn, Secrets());
		const std::string error = ErrorOf(conn, ENC_SCAN);
		const char *want = mode == Mode::Deny		   ? "its storage refused to compute the key: no use grant on it"
						   : mode == Mode::Unavailable ? "its storage cannot compute the key now: the service is down"
													   : "the key does not unwrap with the secret's key";
		Check(error.find(want) != std::string::npos &&
				  error.find("secret ck_enc of storage testsvc") != std::string::npos,
			  std::string("refused: ") + want);
		(mode == Mode::Invalid ? invalid_error : garbage_error) =
			mode == Mode::Invalid || mode == Mode::Garbage ? error
														   : (mode == Mode::Invalid ? invalid_error : garbage_error);
	}
	Check(!invalid_error.empty() && invalid_error == garbage_error &&
			  invalid_error.find("the input does not compute") == std::string::npos,
		  "the input refused and an answer that is no key blob: one message, without the service's words (review of "
		  "#692: no padding oracle)");
	{
		// Earlier, and likelier: the interrupt ends the storage's wait while it lists its secrets, which then lists
		// none -- the interrupt, not "no secret holds its key".
		auto instance = Instance();
		auto provider = Provided(*instance);
		Connection conn(*instance);
		Ok(conn, Secrets());
		computing->interrupt_lookups = true;
		const std::string error = ErrorOf(conn, ENC_SCAN);
		computing->interrupt_lookups = false;
		Check(error.find("Interrupted") != std::string::npos && error.find("holds its key") == std::string::npos,
			  "an interrupt that ended the storage's listing is the interrupt, not a missing key: " + error);
	}
	// The fetches by name (review of #735): a computed secret's thumbprints when the listing carries none
	// (FindCandidates), and a delivered secret's material for the local unwrap (UnwrapChosen) -- each interrupted at
	// its first and second fetch, which reach both. Each reads as the interrupt, never "none holds it" or "is gone".
	for (const bool deliver : {false, true}) {
		for (int at = 1; at <= 2; at++) {
			auto instance = Instance();
			auto provider = Provided(*instance);
			Connection conn(*instance);
			const bool created =
				deliver ? Ok(conn,
							 "CREATE PERSISTENT SECRET dk_enc IN deliversvc (TYPE mssql_backup_key, CERTIFICATE "
							 "'test/data/backup/encryption/sample_enc_cert.cer', PRIVATE_KEY "
							 "'test/data/backup/encryption/sample_enc_cert.p8', PASSWORD '" +
								 Password() + "', SCOPE 'test/data/backup/encryption/')")
						: Ok(conn, Secrets());
			Check(created, std::string(deliver ? "the delivered" : "the computed") + " secret created");
			ServiceStorage &storage = deliver ? *delivering : *computing;
			storage.interrupt_fetch_at = at;
			storage.fetch_calls = 0;
			const std::string error = ErrorOf(conn, ENC_SCAN);
			const bool reached = storage.fetch_calls >= at;
			storage.interrupt_fetch_at = 0;
			Check(reached && error.find("Interrupted") != std::string::npos &&
					  error.find("is gone") == std::string::npos && error.find("holds its key") == std::string::npos,
				  std::string(deliver ? "a delivered" : "a computed") + " secret's fetch " + std::to_string(at) +
					  (reached ? " interrupted: the interrupt: " + error
							   : " not reached (" + std::to_string(storage.fetch_calls) + " fetches)"));
		}
	}
	for (auto kind : {ComputeErrorKind::UNAVAILABLE, ComputeErrorKind::FAILED, ComputeErrorKind::DENIED}) {
		auto instance = Instance();
		auto provider = Provided(*instance);
		provider->mode = Mode::Interrupted;
		provider->interrupted_kind = kind;
		Connection conn(*instance);
		Ok(conn, Secrets());
		const std::string error = ErrorOf(conn, ENC_SCAN);
		Check(error.find("Interrupted") != std::string::npos && error.find("compute the key") == std::string::npos &&
				  error.find("does not unwrap") == std::string::npos,
			  "an interrupt that ended the service's wait is the interrupt, whatever it answered (" +
				  std::to_string(static_cast<int>(kind)) + "): " + error);
	}
	std::cout << "[5] a storage with no provider: refused by name" << std::endl;
	{
		auto instance = Instance();
		Connection conn(*instance);
		Ok(conn, Secrets());
		Check(ErrorOf(conn, ENC_SCAN).find("its storage computes no key for it") != std::string::npos,
			  "a storage that computes nothing: refused, never another secret");
	}

	std::cout << "[5b] EKM: an asymmetric key's thumbprint alone; a shorter scope never fetched; mint+ required"
			  << std::endl;
	{
		auto instance = Instance();
		auto provider = Provided(*instance);
		Connection conn(*instance);
		Check(ErrorOf(conn,
					  "CREATE PERSISTENT SECRET noprefix IN testsvc (TYPE mssql_backup_key, CERTIFICATE "
					  "'test/data/backup/encryption/sample_enc_cert.cer', PRIVATE_KEY 'mint+login://key/enc', SCOPE "
					  "'test/data/backup/encryption/')")
					  .find("references another operation than mint+unwrap://") != std::string::npos,
			  "a private_key referencing another operation (mint+login://): refused at CREATE");
		Check(ErrorOf(conn,
					  "CREATE PERSISTENT SECRET withpw IN testsvc (TYPE mssql_backup_key, CERTIFICATE "
					  "'test/data/backup/encryption/sample_enc_cert.cer', PRIVATE_KEY 'mint+unwrap://key/enc', "
					  "PASSWORD 'x', SCOPE 'test/data/backup/encryption/')")
					  .find("takes no private_key_data or password") != std::string::npos,
			  "a password beside a reference: refused at CREATE");
		Check(ErrorOf(conn,
					  "CREATE PERSISTENT SECRET badtp IN testsvc (TYPE mssql_backup_key, THUMBPRINTS ['xyz'], "
					  "PRIVATE_KEY 'mint+unwrap://azkv/v/k', SCOPE 'test/data/backup/encryption/')")
					  .find("not a thumbprint") != std::string::npos,
			  "a thumbprint that is not 40 hex digits: refused at CREATE");
		Check(Ok(conn, "CREATE PERSISTENT SECRET ekm IN testsvc (TYPE mssql_backup_key, THUMBPRINTS ['" + enc_tp +
						   "'], PRIVATE_KEY 'mint+unwrap://azkv/vault/key', SCOPE 'test/data/backup/encryption/')"),
			  "an EKM-style secret: thumbprints only, no certificate");
		Check(Ok(conn, "CREATE PERSISTENT SECRET wide IN testsvc (TYPE mssql_backup_key, THUMBPRINTS ['" + enc_tp +
						   "'], PRIVATE_KEY 'mint+unwrap://azkv/vault/other', SCOPE 'test/data/')"),
			  "a secret of a shorter scope holding the same thumbprint");
		const std::string rows = Count(conn, ENC_SCAN);
		Check(rows != "0" && rows.rfind("error", 0) != 0 && provider->calls == 1,
			  "enc_sample read through the thumbprint-only secret: " + rows);
		{
			std::lock_guard<std::mutex> guard(provider->lock);
			Check(!provider->seen.empty() && provider->seen.back().secret == "ekm", "the request routed to ekm");
		}
		Check(computing->Fetched("wide") == 0 && computing->Fetched("ekm") >= 1,
			  "the shorter scope's secret never fetched (D3), the longest scope's fetched");
		const int fetched = computing->Fetched("ekm");
		Count(conn, ENC_SCAN);
		Check(computing->Fetched("ekm") - fetched == 1,
			  "a second statement fetches the secret again (D4), once (review of #692: once a statement): " +
				  std::to_string(computing->Fetched("ekm") - fetched));
	}

	std::cout << "[5c] D3 per certificate (owner, 2026-11-30): a longer scope holding another key hides nothing"
			  << std::endl;
	{
		auto instance = Instance();
		auto provider = Provided(*instance);
		Connection conn(*instance);
		Check(Ok(conn, "CREATE PERSISTENT SECRET other_key IN testsvc (TYPE mssql_backup_key, THUMBPRINTS ['" + tde_tp +
						   "'], PRIVATE_KEY 'mint+unwrap://azkv/vault/tde', SCOPE "
						   "'test/data/backup/encryption/enc_sample.bak')"),
			  "the file's own scope: a secret holding another key");
		Check(Ok(conn, "CREATE PERSISTENT SECRET dir_key IN testsvc (TYPE mssql_backup_key, THUMBPRINTS ['" + enc_tp +
						   "'], PRIVATE_KEY 'mint+unwrap://azkv/vault/enc', SCOPE 'test/data/backup/encryption/')"),
			  "the directory's scope: the secret holding the backup's key");
		const std::string rows = Count(conn, ENC_SCAN);
		Check(rows != "0" && rows.rfind("error", 0) != 0,
			  "enc_sample read through the shorter scope's holder: " + rows);
		{
			std::lock_guard<std::mutex> guard(provider->lock);
			Check(!provider->seen.empty() && provider->seen.back().secret == "dir_key",
				  "the request routed to dir_key");
		}
		Check(computing->Fetched("other_key") >= 1 && computing->Fetched("dir_key") >= 1,
			  "both fetched, the longer scope's first: it holds another key");
		Check(Ok(conn, "CREATE PERSISTENT SECRET dir_key_2 IN testsvc (TYPE mssql_backup_key, THUMBPRINTS ['" + enc_tp +
						   "'], PRIVATE_KEY 'mint+unwrap://azkv/vault/enc2', SCOPE 'test/data/backup/encryption/')"),
			  "a second holder in the same scope, listed after the first");
		Count(conn, ENC_SCAN);
		Check(computing->Fetched("dir_key_2") == 0, "a scope's secrets after its first holder are not fetched: " +
														std::to_string(computing->Fetched("dir_key_2")));
	}

	std::cout << "[6] mode B: the certificate and its key delivered by the service, unwrapped locally" << std::endl;
	{
		auto instance = Instance();
		auto provider = Provided(*instance);
		Connection conn(*instance);
		Check(Ok(conn,
				 "CREATE PERSISTENT SECRET dk_enc IN deliversvc (TYPE mssql_backup_key, CERTIFICATE "
				 "'test/data/backup/encryption/sample_enc_cert.cer', PRIVATE_KEY "
				 "'test/data/backup/encryption/sample_enc_cert.p8', PASSWORD '" +
					 Password() + "', SCOPE 'test/data/backup/encryption/')"),
			  "a material secret written IN the delivering service (a PKCS#8 DER key)");
		const std::string rows = Count(conn, ENC_SCAN);
		Check(rows != "0" && rows.rfind("error", 0) != 0 && provider->calls == 0,
			  "enc_sample read with the delivered key, no request to compute: " + rows);
		const std::string text = Count(conn, "SELECT secret_string FROM duckdb_secrets() WHERE name = 'dk_enc'");
		// The listing carries the public params only; were the material in it, it would show redacted.
		const bool key_hidden =
			text.find("private_key=") == std::string::npos || text.find("private_key=redacted") != std::string::npos;
		const bool password_hidden =
			text.find("password=") == std::string::npos || text.find("password=redacted") != std::string::npos;
		Check(
			text.rfind("error", 0) != 0 && key_hidden && password_hidden && text.find(Password()) == std::string::npos,
			"duckdb_secrets() shows neither the delivered private key nor its password");
	}
	{
		// The service keeps another certificate's key under it (a secret made server-side, never checked by CREATE):
		// a fresh instance, so no opened backup holds the good key.
		auto instance = Instance();
		Connection conn(*instance);
		Ok(conn,
		   "CREATE PERSISTENT SECRET dk_enc IN deliversvc (TYPE mssql_backup_key, CERTIFICATE "
		   "'test/data/backup/encryption/sample_enc_cert.cer', PRIVATE_KEY "
		   "'test/data/backup/encryption/sample_enc_cert.p8', PASSWORD '" +
			   Password() + "', SCOPE 'test/data/backup/encryption/')");
		auto &storage = *delivering;
		const auto pvk = File(DIR + "sample_tde_cert.pvk");
		storage.Tamper("dk_enc", "private_key",
					   Value(Blob::ToBase64(
						   string_t(reinterpret_cast<const char *>(pvk.data()), static_cast<uint32_t>(pvk.size())))));
		const std::string error = ErrorOf(conn, ENC_SCAN);
		Check(error.find("holds a private key that is not its certificate") != std::string::npos,
			  "a delivered key that is not its certificate's: refused by name, not a bare \"does not unwrap\"");
	}

	std::cout << "[7] one unwrap per (secret, certificate, blob) in an open" << std::endl;
	{
		auto instance = Instance();
		auto provider = Provided(*instance);
		Connection conn(*instance);
		Ok(conn, Secrets());
		const auto bytes = File(DIR + "enc_sample.bak");
		mssql::backup::MemoryAccess file("enc_sample", bytes.data(), bytes.size());
		const auto header = mssql::backup::ReadContainerHeader(file);
		const std::string path = DIR + "enc_sample.bak";
		int with_cache = -1;
		int without = -1;
		conn.context->RunFunctionInTransaction([&]() {
			mssql::backup::UnwrapCache cache;
			const int before = provider->calls;
			for (int family = 0; family < 3; family++) {  // three stripes carrying one wrapped key
				mssql::backup::SelectContentKey(*conn.context, path, header.encryptor_thumbprint, header.wrapped_key,
												"a backup", &cache);
			}
			with_cache = provider->calls - before;
			const int again = provider->calls;
			mssql::backup::SelectContentKey(*conn.context, path, header.encryptor_thumbprint, header.wrapped_key,
											"a backup");
			without = provider->calls - again;
		});
		Check(with_cache == 1,
			  "three families of one open, one wrapped key: one request (" + std::to_string(with_cache) + ")");
		Check(without == 1, "without the open's cache every unwrap asks again (" + std::to_string(without) + ")");
	}

	std::cout << "[10] D3 and a fetch that fails (review of #692): a denial passes the secret over, any other failure "
				 "is the statement's"
			  << std::endl;
	for (const std::string kind : {"io", "permission", "std"}) {
		auto instance = Instance();
		auto provider = Provided(*instance);
		Connection conn(*instance);
		Ok(conn, Secrets());
		Check(Ok(conn, "CREATE PERSISTENT SECRET flaky IN othersvc (TYPE mssql_backup_key, THUMBPRINTS ['" + enc_tp +
						   "'], PRIVATE_KEY 'mint+unwrap://azkv/vault/flaky', SCOPE "
						   "'test/data/backup/encryption/enc_sample.bak')"),
			  "a longer scope's secret in a service whose fetch fails");
		other->throws = kind;
		const std::string error = ErrorOf(conn, ENC_SCAN);
		if (kind == "io" || kind == "std") {
			Check(error.find(kind == "io" ? "the service timed out" : "the storage's own failure") != std::string::npos,
				  "an outage or a storage's own exception (" + kind +
					  "): the statement fails with it, no shorter scope's secret taken");
		} else {
			Check(error.empty() && provider->calls == 1,
				  "a denial: the secret passed over, the shorter scope's holder read" +
					  (error.empty() ? std::string() : ": " + error.substr(0, 160)));
		}
		other->throws.clear();
	}

	std::cout << "[11] spec 101 part 5: a TDE database's log through the service's unwrap" << std::endl;
	{
		auto instance = Instance();
		auto provider = Provided(*instance);
		Connection conn(*instance);
		const auto der = File(DIR + "sample_tde_cert.cer");
		const std::string b64 =
			Blob::ToBase64(string_t(reinterpret_cast<const char *>(der.data()), static_cast<uint32_t>(der.size())));
		Check(Ok(conn, "CREATE PERSISTENT SECRET ck_tde_tail IN testsvc (TYPE mssql_backup_key, CERTIFICATES ['" + b64 +
						   "'], PRIVATE_KEY 'mint+unwrap://key/tde', SCOPE 'test/data/backup/tde_tail/')"),
			  "the TDE certificate's secret IN the service, scoped to tde_tail");
		const std::string records =
			"SELECT count(*) FROM mssql_backup_transaction_records('test/data/backup/tde_tail/tde_tail_log.trn')";
		const int start = provider->calls;
		const std::string log = Count(conn, records);
		Check(log == "3879" && provider->calls == start + 1,
			  "a log backup's log read (3879 records, fn_dump_dblog's): its DEK -- its VLFs' MSTL blocks and its SFIN "
			  "name one wrapped key -- unwrapped by the service once: " +
				  log);
		{
			std::lock_guard<std::mutex> guard(provider->lock);
			const auto &last = provider->seen.back();
			auto it = last.context.find("thumbprint");
			Check(last.secret == "ck_tde_tail" && it != last.context.end() && it->second == tde_tp,
				  "the request: ck_tde_tail, with the DEK's certificate");
		}
		const int once = provider->calls;
		Check(Count(conn, records) == "3879" && provider->calls == once,
			  "a second statement: the key kept with the opened backup (D13), nothing asked");
		const std::string recovered =
			Count(conn,
				  "SELECT count(*) FROM mssql_backup_scan('test/data/backup/tde_tail/tde_tail_full.bak', 'dbo', "
				  "'wide', recovery := true)");
		Check(recovered == "210" && provider->calls == once + 1,
			  "a full under recovery (210 rows): one request, its pages and its log under the one DEK (" +
				  std::to_string(provider->calls - once) + " requests): " + recovered);
		Check(Ok(conn, "DROP PERSISTENT SECRET ck_tde_tail FROM testsvc"), "the secret dropped");
		Check(ErrorOf(conn, records).find("is a backup of a TDE database") != std::string::npos,
			  "D4: the log refused by name, the kept key not reused");
	}

	std::cout << "[11b] spec 101 part 5 (the final review of #829): a log's key moved is the open's miss, as a page's"
			  << std::endl;
	{
		auto instance = Instance();
		auto provider = Provided(*instance);
		Connection conn(*instance);
		const auto der = File(DIR + "sample_tde_cert.cer");
		const std::string b64 =
			Blob::ToBase64(string_t(reinterpret_cast<const char *>(der.data()), static_cast<uint32_t>(der.size())));
		Check(Ok(conn, "CREATE PERSISTENT SECRET ck_tde_moved IN testsvc (TYPE mssql_backup_key, CERTIFICATES ['" +
						   b64 + "'], PRIVATE_KEY 'mint+unwrap://key/tde', SCOPE 'test/data/backup/tde_tail/')"),
			  "the TDE certificate's secret IN the service, scoped to tde_tail");
		const std::string records =
			"SELECT count(*) FROM mssql_backup_transaction_records('test/data/backup/tde_tail/tde_tail_log.trn')";
		const std::string info =
			"SELECT count(*) FROM mssql_backup_info('test/data/backup/tde_tail/tde_tail_full.bak')";
		const std::string scan =
			"SELECT count(*) FROM mssql_backup_scan('test/data/backup/tde_tail/tde_tail_full.bak', "
			"'dbo', 'wide', fuzzy := 'ignore')";
		Check(Count(conn, records) == "3879", "a log backup's log read: its key held by the opened backup");
		Check(Count(conn, info) == "1",
			  "a full's header and tail read (its D11 status), its pages not: its log's key held");
		// A secret of another storage listing the same certificate, at a longer scope: D3 selects it now, and it holds
		// no key of its own (othersvc computes nothing).
		for (const std::string &file : {std::string("tde_tail_log.trn"), std::string("tde_tail_full.bak")}) {
			Check(Ok(conn, "CREATE PERSISTENT SECRET lookalike_" + file.substr(9, 3) +
							   " IN othersvc (TYPE mssql_backup_key, CERTIFICATES ['" + b64 +
							   "'], PRIVATE_KEY 'mint+unwrap://key/tde', SCOPE 'test/data/backup/tde_tail/" + file +
							   "')"),
				  "a lookalike secret scoped to " + file);
		}
		// Files opened by path: the entry dropped at the open (KeysStillHeld), the files opened again through the
		// secret D3 selects now, which fails by name -- not "which the path no longer selects" at every later statement
		// (the log's key was not among the open's: nothing dropped the entry).
		const std::string moved_log = ErrorOf(conn, records);
		Check(moved_log.find("which the path no longer selects") == std::string::npos &&
				  moved_log.find("secret lookalike_log of storage othersvc") != std::string::npos,
			  "a log backup's log after its key moved: opened again, refused through the lookalike: " +
				  moved_log.substr(0, 200));
		const std::string moved_pages = ErrorOf(conn, scan);
		Check(moved_pages.find("which the path no longer selects") == std::string::npos &&
				  moved_pages.find("secret lookalike_ful of storage othersvc") != std::string::npos,
			  "a full's pages after its log's key moved: opened again, refused through the lookalike: " +
				  moved_pages.substr(0, 200));
		Check(Ok(conn, "DROP PERSISTENT SECRET lookalike_log FROM othersvc") &&
				  Ok(conn, "DROP PERSISTENT SECRET lookalike_ful FROM othersvc"),
			  "the lookalikes dropped");
		Check(Count(conn, records) == "3879", "the log read again under ck_tde_moved");
		const std::string rows = Count(conn, scan);
		Check(rows != "0" && rows.rfind("error", 0) != 0, "the full's pages read under ck_tde_moved: " + rows);
		Check(Ok(conn, "DROP PERSISTENT SECRET ck_tde_moved FROM testsvc"), "the secret dropped");
	}

	std::cout << (failures ? "FAILED (" + std::to_string(failures) + " failure(s))" : "PASSED") << std::endl;
	return failures ? 1 : 0;
}
