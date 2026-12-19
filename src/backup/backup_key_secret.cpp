// Spec 087 D1 - D4: the mssql_backup_key secret and its selection (backup_key_secret.hpp). [DuckDB]

#include "backup/backup_key_secret.hpp"

#include "duckdb/common/string_util.hpp"

#include "backup/backup_bytes.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/serializer/binary_deserializer.hpp"
#include "duckdb/common/serializer/binary_serializer.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"
#include "duckdb/common/types/blob.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/secret/secret.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "secret_compute.hpp"

#include <algorithm>
#include <functional>
#include <map>
#include <mutex>

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

constexpr const char *TYPE = "mssql_backup_key";
constexpr const char *CERTIFICATE = "certificate";
constexpr const char *CERTIFICATE_DATA = "certificate_data";
constexpr const char *PRIVATE_KEY = "private_key";
constexpr const char *PRIVATE_KEY_DATA = "private_key_data";
constexpr const char *PASSWORD = "password";
constexpr const char *THUMBPRINT = "thumbprint";
//! A computed secret covering several key versions (a rotated certificate; tresor spec 048): its certificates'
//! thumbprints, as a list (in its material: a service lists no params, owner 2026-11-28).
constexpr const char *THUMBPRINTS = "thumbprints";
constexpr const char *CERTIFICATES = "certificates";
//! A secret whose storage computes the unwrap (duckdb-ext-common's secret_compute; the owner, 2026-11-28): its
//! `private_key` is a reference to the operation that unwraps with the key, `mint+unwrap://…`, beside the
//! certificates or thumbprints, with no password -- the key never reaches DuckDB. Mode B's `private_key` is the key.
constexpr const char *COMPUTED_PREFIX = "mint+unwrap://";

//! True when a `private_key` is a reference its storage computes (secret_compute's rule: the value names its
//! operation, `mint+<operation>://`, and this one is unwrap; a generated param's `mint+login://` is not).
bool IsComputed(const std::string &private_key) {
	return duckdb::secret_compute::IsComputed(private_key, "unwrap");
}
//! A key container or certificate larger than this is not one (a PVK of RSA-16384 is under 10 KB).
constexpr idx_t MAX_KEY_FILE = 1 << 20;

std::vector<uint8_t> ReadKeyFile(ClientContext &context, const std::string &path, const char *what) {
	auto &fs = FileSystem::GetFileSystem(context);
	auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
	const idx_t size = static_cast<idx_t>(handle->GetFileSize());
	if (size == 0 || size > MAX_KEY_FILE) {
		throw InvalidInputException("CREATE SECRET (TYPE %s): the %s \"%s\" is %llu bytes: not a %s", TYPE, what, path,
									static_cast<unsigned long long>(size), what);
	}
	std::vector<uint8_t> bytes(size);
	handle->Read(bytes.data(), size, 0);
	return bytes;
}

std::vector<uint8_t> FromBase64(const std::string &text, const char *what) {
	try {
		std::string decoded = Blob::FromBase64(string_t(text));
		WipeOnExit wipe(nullptr, &decoded);
		return std::vector<uint8_t>(decoded.begin(), decoded.end());
	} catch (std::exception &) {
		throw InvalidInputException("CREATE SECRET (TYPE %s): %s is not base64", TYPE, what);
	}
}

std::string ToBase64(const std::vector<uint8_t> &bytes) {
	return Blob::ToBase64(string_t(reinterpret_cast<const char *>(bytes.data()), static_cast<uint32_t>(bytes.size())));
}

std::string Option(const CreateSecretInput &input, const char *key) {
	auto it = input.options.find(key);
	if (it == input.options.end() || it->second.IsNull()) {
		return std::string();
	}
	return it->second.ToString();
}

//! The material of `input`: the certificate (DER) and the key container's bytes, from the paths or the
//! base64 data, exactly one of each (a PFX may stand for the certificate too).
void Material(ClientContext &context, const CreateSecretInput &input, std::vector<uint8_t> &certificate,
			  std::vector<uint8_t> &container) {
	const std::string cert_path = Option(input, CERTIFICATE);
	const std::string cert_data = Option(input, CERTIFICATE_DATA);
	const std::string key_path = Option(input, PRIVATE_KEY);
	const std::string key_data = Option(input, PRIVATE_KEY_DATA);
	if (!cert_path.empty() && !cert_data.empty()) {
		throw InvalidInputException("CREATE SECRET (TYPE %s): give certificate or certificate_data, not both", TYPE);
	}
	if (key_path.empty() == key_data.empty()) {
		throw InvalidInputException(
			"CREATE SECRET (TYPE %s): give one of private_key (a PVK, PFX, PEM or PKCS#8 DER file) or private_key_data "
			"(its "
			"bytes, base64)",
			TYPE);
	}
	if (!cert_path.empty()) {
		certificate = ReadKeyFile(context, cert_path, "certificate");
	} else if (!cert_data.empty()) {
		certificate = FromBase64(cert_data, CERTIFICATE_DATA);
	}
	container =
		key_path.empty() ? FromBase64(key_data, PRIVATE_KEY_DATA) : ReadKeyFile(context, key_path, "private key");
}

//! The type's own class: a key-value secret, so a storage that serves it (tresor builds a served secret through its
//! type's deserializer) hands this extension an object of its own image, read without a cast to another's class.
class BackupKeySecret : public KeyValueSecret {
public:
	using KeyValueSecret::KeyValueSecret;
	unique_ptr<const BaseSecret> Clone() const override {
		return make_uniq<BackupKeySecret>(*this);
	}
};

//! A secret whose storage unwraps its key (D11; tresor spec 048 / 050, "the secret as DuckDB holds it"):
//! `private_key` is the storage's reference to the key, written as given (`mint+unwrap://key/<name>`,
//! `mint+unwrap://azkv/<vault>/<key>` -- the storage's syntax), and the certificates of the key's versions
//! (`certificate` / `certificate_data`, or the list `certificates`, base64 DER or PEM), their thumbprints computed (a
//! `thumbprints` list given must agree). Only an external storage computes one (`CREATE SECRET … IN <storage>`): in
//! DuckDB's memory / local_file storage it is refused here, since nothing there could unwrap it (and a listed
//! thumbprint proves no key, D13). The storage serves the secret back as written: the reference's mint+unwrap:// is
//! what computes (secret_compute's rule).
unique_ptr<BaseSecret> CreateComputedKeySecret(ClientContext &context, CreateSecretInput &input) {
	std::string storage = input.storage_type.GetIdentifierName();
	if (storage.empty()) {
		// No IN: a PERSISTENT secret goes to default_secret_storage (review of #692: refused although it went there).
		Value value;
		if (input.persist_type == SecretPersistType::PERSISTENT &&
			context.TryGetCurrentSetting("default_secret_storage", value) && !value.IsNull()) {
			storage = value.ToString();
		}
	}
	if (storage.empty() || StringUtil::CIEquals(storage, "memory") || StringUtil::CIEquals(storage, "local_file")) {
		throw InvalidInputException(
			"CREATE SECRET (TYPE %s): a private_key mint+unwrap:// names a key a secrets service holds: create the "
			"secret IN that service's storage (CREATE SECRET … IN <storage>), not in DuckDB's "
			"own, where nothing unwraps it",
			TYPE);
	}
	const std::string reference = Option(input, PRIVATE_KEY);
	if (!Option(input, PRIVATE_KEY_DATA).empty() || !Option(input, PASSWORD).empty()) {
		throw InvalidInputException(
			"CREATE SECRET (TYPE %s): a private_key that is a reference (mint+unwrap://…) takes no private_key_data "
			"or password: its storage holds the key",
			TYPE);
	}
	// The certificates: one (a path or base64) or a list (base64 DER or PEM), each read and its thumbprint computed.
	std::vector<std::vector<uint8_t>> raw;
	const std::string cert_path = Option(input, CERTIFICATE);
	const std::string cert_data = Option(input, CERTIFICATE_DATA);
	if (!cert_path.empty()) {
		raw.push_back(ReadKeyFile(context, cert_path, "certificate"));
	}
	if (!cert_data.empty()) {
		raw.push_back(FromBase64(cert_data, CERTIFICATE_DATA));
	}
	auto list = input.options.find(CERTIFICATES);
	if (list != input.options.end() && !list->second.IsNull()) {
		for (const auto &v : ListValue::GetChildren(list->second)) {
			const std::string text = v.ToString();
			if (text.find("-----BEGIN") != std::string::npos) {
				raw.emplace_back(text.begin(), text.end());
			} else {
				raw.push_back(FromBase64(text, CERTIFICATES));
			}
		}
	}
	auto given = input.options.find(THUMBPRINTS);
	const bool thumbprints_given = given != input.options.end() && !given->second.IsNull();
	if (raw.empty() && !thumbprints_given) {
		throw InvalidInputException(
			"CREATE SECRET (TYPE %s): a private_key reference (mint+unwrap://…) takes its certificates (certificate, "
			"certificate_data or certificates) or, for an asymmetric key in an EKM provider, its thumbprints (as "
			"sys.asymmetric_keys gives them): they select it (D3)",
			TYPE);
	}
	vector<Value> certificates, thumbprints;
	try {
		for (size_t i = 0; i < raw.size(); i++) {
			const Certificate c = ReadCertificate(raw[i], "certificate " + std::to_string(i + 1));
			certificates.emplace_back(ToBase64(c.der));
			thumbprints.emplace_back(ThumbprintHex(c.thumbprint));
		}
	} catch (FormatError &e) {
		throw InvalidInputException("CREATE SECRET (TYPE %s): %s", TYPE, e.what());
	}
	if (raw.empty()) {
		// An EKM asymmetric key (spec 050, measured on SQL Server 2022 with SQL Server Connector): no certificate, and
		// its thumbprint not derivable from its public key -- taken as given, each 40 hex digits.
		for (const auto &v : ListValue::GetChildren(given->second)) {
			const std::string tp = StringUtil::Upper(v.IsNull() ? std::string() : v.ToString());
			bool hex = tp.size() == 40;
			for (size_t i = 0; hex && i < tp.size(); i++) {
				hex = StringUtil::CharacterIsHex(tp[i]);
			}
			if (!hex) {
				throw InvalidInputException(
					"CREATE SECRET (TYPE %s): thumbprints holds '%s', not a thumbprint (40 hex digits)", TYPE, tp);
			}
			thumbprints.emplace_back(tp);
		}
		if (thumbprints.empty()) {
			throw InvalidInputException("CREATE SECRET (TYPE %s): thumbprints is empty", TYPE);
		}
	} else if (thumbprints_given) {
		const auto &children = ListValue::GetChildren(given->second);
		bool agree = children.size() == thumbprints.size();
		for (size_t i = 0; agree && i < children.size(); i++) {
			agree = StringUtil::Upper(children[i].ToString()) == thumbprints[i].ToString();
		}
		if (!agree) {
			throw InvalidInputException(
				"CREATE SECRET (TYPE %s): thumbprints are not the certificates' (upper-case hex "
				"SHA-1 of each DER, in their order)",
				TYPE);
		}
	}
	auto result = make_uniq<BackupKeySecret>(input.scope, input.type, input.provider, input.name);
	result->secret_map[CERTIFICATES] = Value::LIST(LogicalType::VARCHAR, std::move(certificates));
	result->secret_map[THUMBPRINTS] = Value::LIST(LogicalType::VARCHAR, std::move(thumbprints));
	// The reference is not redacted: it names what computes and holds nothing secret (secret_compute).
	result->secret_map[PRIVATE_KEY] = Value(reference);
	return std::move(result);
}

unique_ptr<BaseSecret> CreateBackupKeySecret(ClientContext &context, CreateSecretInput &input) {
	for (const auto &option : input.options) {
		const std::string key = option.first;
		if (key != CERTIFICATE && key != CERTIFICATE_DATA && key != PRIVATE_KEY && key != PRIVATE_KEY_DATA &&
			key != PASSWORD && key != CERTIFICATES && key != THUMBPRINTS) {
			throw InvalidInputException(
				"CREATE SECRET (TYPE %s): '%s' is not a parameter (certificate, "
				"certificate_data, certificates, thumbprints, private_key, private_key_data, password, scope)",
				TYPE, key);
		}
	}
	const std::string private_key = Option(input, PRIVATE_KEY);
	if (IsComputed(private_key)) {
		return CreateComputedKeySecret(context, input);
	}
	// Another operation's reference, or this one's in another case (the contract's operation is lower case): named,
	// not read as a file path. A path is one only without "://" after its mint+ (review).
	const std::string folded = StringUtil::Lower(private_key);
	if (StringUtil::StartsWith(folded, "mint+") && folded.find("://") != std::string::npos) {
		throw InvalidInputException(
			"CREATE SECRET (TYPE %s): private_key '%s' references another operation than mint+unwrap:// (lower "
			"case), the one that unwraps a backup's key",
			TYPE, private_key);
	}
	if (StringUtil::StartsWith(StringUtil::Lower(Option(input, PRIVATE_KEY_DATA)), "mint+")) {
		throw InvalidInputException(
			"CREATE SECRET (TYPE %s): private_key_data is the key's base64; a reference (mint+unwrap://…) is "
			"written as private_key",
			TYPE);
	}
	if (input.options.count(CERTIFICATES) || input.options.count(THUMBPRINTS)) {
		throw InvalidInputException(
			"CREATE SECRET (TYPE %s): certificates / thumbprints describe a key a secrets service holds, with "
			"private_key its reference (mint+unwrap://…); a secret holding its key takes certificate or "
			"certificate_data",
			TYPE);
	}
	std::vector<uint8_t> certificate_bytes;
	std::vector<uint8_t> container;
	Material(context, input, certificate_bytes, container);
	std::string password = Option(input, PASSWORD);
	WipeOnExit wipe(&container, &password);
	Certificate certificate;
	try {
		std::vector<uint8_t> pfx_certificate;
		PrivateKey key = ReadPrivateKey(container, password, "the private key", &pfx_certificate);
		if (certificate_bytes.empty()) {
			if (pfx_certificate.empty()) {
				throw FormatError("no certificate: give certificate or certificate_data (only a PFX carries its own)");
			}
			certificate_bytes = pfx_certificate;
		}
		certificate = ReadCertificate(certificate_bytes, "the certificate");
		if (!key.Matches(certificate.der)) {
			throw FormatError(
				"the private key is not the certificate's (its modulus differs): another certificate's "
				"key, or a wrong password");
		}
	} catch (FormatError &e) {
		throw InvalidInputException("CREATE SECRET (TYPE %s): %s", TYPE, e.what());
	}
	auto result = make_uniq<BackupKeySecret>(input.scope, input.type, input.provider, input.name);
	result->secret_map[CERTIFICATE] = Value(ToBase64(certificate.der));
	result->secret_map[PRIVATE_KEY] = Value(ToBase64(container));
	result->secret_map[PASSWORD] = Value(password);
	result->secret_map[THUMBPRINT] = Value(ThumbprintHex(certificate.thumbprint));
	result->redact_keys.insert(PRIVATE_KEY);
	result->redact_keys.insert(PASSWORD);
	return std::move(result);
}

//! `secret`'s parameters as this type's own object. One this extension built is copied; one another image built (a
//! storage's class, duckdb-ext-common R2) is serialized -- a virtual call -- and read back through this type's
//! deserializer, so no cast to a class of another image is made; the buffer is wiped (it holds the material).
std::unique_ptr<const BackupKeySecret> ParamsOf(const BaseSecret &secret) {
	if (auto own = dynamic_cast<const BackupKeySecret *>(&secret)) {
		return make_uniq<BackupKeySecret>(*own);
	}
	// Sized past any secret this type holds, so the stream is never reallocated: a buffer left behind by a growth
	// would not be wiped (review of #692).
	MemoryStream stream(1 << 20);
	struct WipeStream {
		MemoryStream &stream;
		~WipeStream() {
			Wipe(stream.GetData(), stream.GetCapacity());
		}
	} wipe{stream};
	BinarySerializer serializer(stream);
	serializer.Begin();
	secret.Serialize(serializer);
	serializer.End();
	stream.Rewind();
	BinaryDeserializer deserializer(stream);
	deserializer.Begin();
	auto type = deserializer.ReadProperty<Identifier>(100, "type");
	auto provider = deserializer.ReadProperty<Identifier>(101, "provider");
	auto name = deserializer.ReadProperty<Identifier>(102, "name");
	vector<string> scope;
	deserializer.ReadList(103, "scope",
						  [&](Deserializer::List &list, idx_t) { scope.push_back(list.ReadElement<string>()); });
	deserializer.ReadPropertyWithExplicitDefault(104, "serialization_type", SecretSerializationType::KEY_VALUE_SECRET);
	auto read = KeyValueSecret::Deserialize<BackupKeySecret>(deserializer, BaseSecret(scope, type, provider, name));
	deserializer.End();
	return std::unique_ptr<const BackupKeySecret>(static_cast<BackupKeySecret *>(read.release()));
}

std::string TextOf(const BackupKeySecret &secret, const char *key) {
	const Value v = secret.TryGetValue(key);
	return v.IsNull() ? std::string() : v.ToString();
}

std::string JoinComma(const std::vector<std::string> &items) {
	std::string out;
	for (const auto &item : items) {
		out += (out.empty() ? "" : ", ") + item;
	}
	return out;
}

//! The certificates a secret holds the key of, by thumbprint: `thumbprints` (a list: the key versions a storage
//! computes for) and `thumbprint` (one), upper-case hex.
std::vector<std::string> ThumbprintsOf(const BackupKeySecret &secret) {
	std::vector<std::string> out;
	const Value list = secret.TryGetValue(THUMBPRINTS);
	if (!list.IsNull() && list.type().id() == LogicalTypeId::LIST) {
		for (const auto &v : ListValue::GetChildren(list)) {
			if (!v.IsNull()) {
				out.push_back(StringUtil::Upper(v.ToString()));
			}
		}
	}
	const std::string one = TextOf(secret, THUMBPRINT);
	if (!one.empty()) {
		out.push_back(StringUtil::Upper(one));
	}
	return out;
}

//! The DER of the certificate `secret` lists under `certificate` or `certificates` whose thumbprint is `wanted`;
//! empty when it lists none (a secret may list thumbprints only). Each value is base64 of a DER or PEM certificate.
std::vector<uint8_t> CertificateOf(const BackupKeySecret &secret, const std::string &wanted) {
	std::vector<std::string> texts;
	const Value list = secret.TryGetValue(CERTIFICATES);
	if (!list.IsNull() && list.type().id() == LogicalTypeId::LIST) {
		for (const auto &v : ListValue::GetChildren(list)) {
			if (!v.IsNull()) {
				texts.push_back(v.ToString());
			}
		}
	}
	const std::string one = TextOf(secret, CERTIFICATE);
	if (!one.empty()) {
		texts.push_back(one);
	}
	for (const auto &text : texts) {
		try {
			const Certificate cert = ReadCertificate(FromBase64(text, CERTIFICATE), "the secret's certificate");
			if (ThumbprintHex(cert.thumbprint) == wanted) {
				return cert.der;
			}
		} catch (std::exception &) {
			// one that does not parse is no match; the unwrap names the failure if none is
		}
	}
	return std::vector<uint8_t>();
}

//! The certificates a secret holds, by thumbprint: its `thumbprint(s)` params, else those of the certificates it
//! carries (a service may serve the material with no thumbprint param: tresor serves no public params since the
//! owner's call of 2026-11-28, so a candidate is fetched and judged by what it holds).
std::vector<std::string> HeldThumbprints(const BackupKeySecret &secret) {
	auto out = ThumbprintsOf(secret);
	if (!out.empty()) {
		return out;
	}
	std::vector<std::string> texts;
	const Value list = secret.TryGetValue(CERTIFICATES);
	if (!list.IsNull() && list.type().id() == LogicalTypeId::LIST) {
		for (const auto &v : ListValue::GetChildren(list)) {
			if (!v.IsNull()) {
				texts.push_back(v.ToString());
			}
		}
	}
	const std::string one = TextOf(secret, CERTIFICATE);
	if (!one.empty()) {
		texts.push_back(one);
	}
	for (const auto &text : texts) {
		try {
			out.push_back(ThumbprintHex(ReadCertificate(FromBase64(text, CERTIFICATE), "certificate").thumbprint));
		} catch (std::exception &) {
			// one that does not parse holds no certificate to choose by
		}
	}
	return out;
}

struct Candidate {
	std::string name;
	//! The storage the secret manager names for it: a lookup by name, and a computed key's call, go to that one
	//! (two storages may hold one name).
	std::string storage;
	std::vector<std::string> thumbprints;
	int64_t score = 0;
	//! The public facts the selection needs, never the material (review of #670: every candidate was cloned,
	//! password included, even for a thumbprint compare). The chosen one's material is fetched by name from its
	//! storage when a key is unwrapped (SelectContentKey).
	std::string unwrap;		 // "" for a secret holding its key, a mint+ reference for one its storage unwraps
	bool holds_key = false;	 // its key is in the listing (a local storage's, checked at CREATE): D13
};

//! A candidate's public facts, read without copying the secret where it is this extension's own class (a local
//! storage's: its material stays where DuckDB keeps it); one another image built goes through ParamsOf, whose
//! buffer is wiped.
void PublicFacts(const BaseSecret &secret, const std::string &storage, std::vector<std::string> &thumbprints,
				 std::string &unwrap, bool &holds_key) {
	std::unique_ptr<const BackupKeySecret> read;
	const BackupKeySecret *params = dynamic_cast<const BackupKeySecret *>(&secret);
	if (!params) {
		read = ParamsOf(secret);
		params = read.get();
	}
	thumbprints = HeldThumbprints(*params);
	const std::string key = TextOf(*params, PRIVATE_KEY);
	unwrap = IsComputed(key) ? key : std::string();
	// Only DuckDB's own storages' keys went through this type's CREATE check (D2, D13; review of #692).
	holds_key = !key.empty() && !IsComputed(key) &&
				(StringUtil::CIEquals(storage, "memory") || StringUtil::CIEquals(storage, "local_file"));
}

}  // namespace

void RegisterBackupKeySecret(ExtensionLoader &loader) {
	SecretType type;
	type.name = TYPE;
	type.deserializer = KeyValueSecret::Deserialize<BackupKeySecret>;
	type.default_provider = "config";
	loader.RegisterSecretType(type);

	CreateSecretFunction create;
	create.secret_type = TYPE;
	create.provider = "config";
	create.function = CreateBackupKeySecret;
	create.named_parameters[CERTIFICATE] = LogicalType::VARCHAR;
	create.named_parameters[CERTIFICATE_DATA] = LogicalType::VARCHAR;
	create.named_parameters[PRIVATE_KEY] = LogicalType::VARCHAR;
	create.named_parameters[PRIVATE_KEY_DATA] = LogicalType::VARCHAR;
	create.named_parameters[PASSWORD] = LogicalType::VARCHAR;
	create.named_parameters[CERTIFICATES] = LogicalType::LIST(LogicalType::VARCHAR);
	create.named_parameters[THUMBPRINTS] = LogicalType::LIST(LogicalType::VARCHAR);
	loader.RegisterFunction(std::move(create));
}

//! A fetch's failure, as a refusal lists it: its first line, bounded (a service's error may carry a response body).
static std::string BriefError(const std::string &message) {
	std::string line = message.substr(0, message.find('\n'));
	return line.size() > 160 ? line.substr(0, 160) + "..." : line;
}

//! A service's descriptor's certificates, from the secret fetched by name (its material dropped here, fetched again
//! by the unwrap: review of #670, a candidate holds no material; `holds_key` stays the listing's -- a fetched key
//! never went through CREATE's check, D13). `note` says why it holds none, or why it could not be fetched.
//! The descriptors fetched in the statement running (D4, review of #692): each fetched once a statement, its
//! certificates kept (public facts only, never its material), however many families, keys and checks ask.
class FetchedDescriptors : public ClientContextState {
public:
	void QueryBegin(ClientContext &) override {
		std::lock_guard<std::mutex> guard(lock);
		known.clear();
	}
	void QueryEnd(ClientContext &) override {
		std::lock_guard<std::mutex> guard(lock);
		known.clear();
	}
	struct Known {
		std::vector<std::string> thumbprints;
		std::string note;
	};
	std::mutex lock;
	std::map<std::string, Known> known;	 // storage \x1f name
};

static void FetchThumbprintsOnce(SecretManager &manager, CatalogTransaction &transaction, Candidate &c,
								 std::string &note);

static void FetchThumbprints(ClientContext &context, SecretManager &manager, CatalogTransaction &transaction,
							 Candidate &c, std::string &note) {
	auto &memo = *context.registered_state->GetOrCreate<FetchedDescriptors>("mssql_backup_key_fetched");
	const std::string key = c.storage + '\x1f' + c.name;
	{
		std::lock_guard<std::mutex> guard(memo.lock);
		auto it = memo.known.find(key);
		if (it != memo.known.end()) {
			c.thumbprints = it->second.thumbprints;
			note = it->second.note;
			return;
		}
	}
	FetchThumbprintsOnce(manager, transaction, c, note);  // what throws is the statement's: nothing kept
	std::lock_guard<std::mutex> guard(memo.lock);
	memo.known[key] = FetchedDescriptors::Known{c.thumbprints, note};
}

static void FetchThumbprintsOnce(SecretManager &manager, CatalogTransaction &transaction, Candidate &c,
								 std::string &note) {
	try {
		auto entry = manager.GetSecretByName(transaction, c.name, c.storage);
		if (!entry || !entry->secret) {
			note = "not served";
			return;
		}
		std::unique_ptr<const BackupKeySecret> read;
		const BackupKeySecret *params = dynamic_cast<const BackupKeySecret *>(entry->secret.get());
		if (!params) {
			read = ParamsOf(*entry->secret);
			params = read.get();
		}
		// Only the thumbprints: the unwrap fetches it again and reads its reference there, with the "changed since
		// selected" check (review).
		c.thumbprints = HeldThumbprints(*params);
		if (c.thumbprints.empty()) {
			note = "holds no certificate";
		}
	} catch (std::exception &e) {
		ErrorData error(e);
		// Only "this caller may not have this one" passes a secret over (a denial; one not served, above). Any other
		// failure -- Ctrl-C, a timeout or outage of any type, a storage's own exception -- is the statement's, never a
		// candidate's: it must not let D3 choose another secret, or refuse as if none held the key (review of #692:
		// it was an allow-list of types to rethrow).
		if (error.Type() != ExceptionType::PERMISSION) {
			throw;
		}
		note = "not permitted: " + BriefError(error.RawMessage());
	}
}

//! D3 over the `mssql_backup_key` secrets (owner, 2026-11-30, review of #670: per certificate): those whose scope
//! matches `path` and that hold `wanted`, the longest scope's kept in `candidates` -- so a file needing two
//! certificates takes each from its own scope, and a secret holding another certificate hides none at a shorter one.
//! `matching` counts every one whose scope matched; `names` lists them all (name and thumbprints, or why not).
//! A candidate the listing shows without a certificate (a secrets service's descriptor: tresor lists no params, the
//! owner's call of 2026-11-28) is fetched by name from its storage and judged by what it holds -- a caller who may
//! fetch a secret may see it. Fetched scope by scope from the longest, in the listing's order within one, and none
//! once a holder of `wanted` is found (D3 takes the first holder of the longest scope that has one).
static void FindCandidates(ClientContext &context, const std::string &path, const std::string &wanted,
						   std::vector<Candidate> &candidates, size_t &matching, std::string &names) {
	auto &manager = SecretManager::Get(context);
	auto transaction = CatalogTransaction::GetSystemCatalogTransaction(context);
	matching = 0;
	struct Listed {
		Candidate candidate;
		std::string note;  // why it is not judged by thumbprints: "" or a reason
	};
	std::vector<Listed> listed;
	for (auto &entry : manager.AllSecrets(transaction)) {
		if (!entry.secret || entry.secret->GetType().GetIdentifierName() != TYPE) {
			continue;
		}
		const int64_t score = entry.secret->MatchScore(path);
		if (score == NumericLimits<int64_t>::Minimum()) {
			continue;
		}
		matching++;
		Listed l;
		l.candidate.name = entry.secret->GetName().GetIdentifierName();
		l.candidate.storage = entry.storage_mode;
		l.candidate.score = score;
		// A secret another image built that does not read back as this type (review: one bad secret must not make
		// its scope unreadable) is passed over, named. Per certificate (D3), a shorter scope's holder can then be
		// taken: any secret holding the backup's certificate unwraps the same key.
		try {
			PublicFacts(*entry.secret, entry.storage_mode, l.candidate.thumbprints, l.candidate.unwrap,
						l.candidate.holds_key);
		} catch (std::exception &) {
			l.note = "unreadable";
		}
		listed.push_back(std::move(l));
	}
	// The scopes, longest first: the first that has a holder of `wanted` is D3's.
	std::vector<int64_t> scores;
	for (const auto &l : listed) {
		scores.push_back(l.candidate.score);
	}
	std::sort(scores.begin(), scores.end(), std::greater<int64_t>());
	scores.erase(std::unique(scores.begin(), scores.end()), scores.end());
	auto holds = [&](const Candidate &c) {
		return std::find(c.thumbprints.begin(), c.thumbprints.end(), wanted) != c.thumbprints.end();
	};
	bool found = false;
	int64_t chosen_score = NumericLimits<int64_t>::Minimum();
	for (const auto score : scores) {
		for (auto &l : listed) {
			auto &c = l.candidate;
			if (c.score != score || !l.note.empty()) {
				continue;
			}
			if (c.thumbprints.empty()) {
				if (found) {
					l.note = "not fetched: an earlier one holds it";
					continue;
				}
				FetchThumbprints(context, manager, transaction, l.candidate, l.note);
			}
			if (l.note.empty() && holds(c)) {
				found = true;
			}
		}
		if (found) {
			chosen_score = score;
			break;
		}
	}
	for (auto &l : listed) {
		auto &c = l.candidate;
		if (l.note.empty() && c.thumbprints.empty()) {
			l.note = "not fetched: a longer scope holds it";
		}
		names +=
			(names.empty() ? "" : ", ") + c.name + " (" + (l.note.empty() ? JoinComma(c.thumbprints) : l.note) + ")";
		if (found && c.score == chosen_score && l.note.empty() && holds(c)) {
			candidates.push_back(std::move(c));
		}
	}
	// A lookup the user's interrupt ended inside a storage (tresor's login or grant wait) lists nothing: the
	// interrupt, not a missing key (follow-up of #692).
	if (context.IsInterrupted()) {
		throw InterruptException();
	}
}

//! D12, a computed key: the chosen secret's storage unwraps `wrapped` (duckdb-ext-common's secret_compute, spec 020:
//! the private key never reaches DuckDB), routed by the storage the secret manager named for it, the backup's own
//! certificate in the context (a secret covering a key's versions). Fails closed, by name -- no contract, no
//! provider, any error -- never falling back to anything else. What it answers is the PLAINTEXTKEYBLOB D7 reads.
static std::shared_ptr<const ContentKey> ComputedContentKey(ClientContext &context, const Candidate &chosen,
															const Thumbprint &thumbprint,
															const std::vector<uint8_t> &wrapped,
															const std::string &path, const std::string &what) {
	using namespace duckdb::secret_compute;
	const std::string where = StringUtil::Format("mssql backup: \"%s\" (%s), the %s secret %s of storage %s", path,
												 what, TYPE, chosen.name, chosen.storage);
	std::string why;
	auto compute = SecretCompute::Reach(ObjectCache::GetObjectCache(context), why);
	if (!compute) {
		throw InvalidInputException(
			"%s: its storage computes the key (private_key mint+unwrap://…), and no secret_compute "
			"contract answers: %s",
			where, why);
	}
	ComputeRequest request;
	request.storage = chosen.storage;
	request.secret = chosen.name;
	request.param = PRIVATE_KEY;
	// The operation expected: a secret whose reference now names another one computes nothing (NOT_COMPUTED) rather
	// than something else (duckdb-ext-common e95ab7f).
	request.operation = "unwrap";
	request.input.assign(reinterpret_cast<const char *>(wrapped.data()), wrapped.size());
	request.context["thumbprint"] = ThumbprintHex(thumbprint);
	ComputedValue out;
	ComputeError error;
	// A refusal of the input and an answer that is no key blob are one message, without the service's words (review
	// of #692): under PKCS#1 v1.5 without implicit rejection their difference is a padding oracle on the user's key,
	// as the local unwrap's one message avoids (backup_crypto). What does not depend on the ciphertext -- a denial,
	// an outage, a reference that computes nothing -- is told apart.
	const std::string does_not_unwrap = where +
										": the key does not unwrap with the secret's key (not the certificate "
										"the backup was encrypted with), or its storage failed to unwrap it";
	if (!compute->Compute(context, request, out, error)) {
		// A wait the user's interrupt ended inside the service (a pending login, a session's grant) is the interrupt,
		// whatever kind it answers: tresor's main UNAVAILABLE, its 0.2.0 FAILED or DENIED
		// (https://hugr-lab.com/docs/tresor/next/reference#for-an-extension). Its lookups are checked the same way
		// (FindCandidates, UnwrapChosen, RequireBackupKeySecret's second).
		if (context.IsInterrupted()) {
			throw InterruptException();
		}
		const std::string message = BriefError(error.Message());
		switch (error.kind) {
		case ComputeErrorKind::DENIED:
			throw PermissionException("%s: its storage refused to compute the key: %s", where, message);
		case ComputeErrorKind::UNAVAILABLE:
			throw IOException("%s: its storage cannot compute the key now: %s", where, message);
		case ComputeErrorKind::NOT_COMPUTED:
			throw InvalidInputException("%s: its storage computes no key for it: %s", where, message);
		default:
			throw InvalidInputException(does_not_unwrap);
		}
	}
	try {
		ContentKey key = ReadPlaintextKeyBlob(out.Data(), out.Size(), where);
		key.origin_storage = chosen.storage;
		key.origin_name = chosen.name;
		key.computed = true;
		return std::make_shared<const ContentKey>(std::move(key));
	} catch (FormatError &) {
		if (context.IsInterrupted()) {
			throw InterruptException();	 // as a refused input does: the two stay one answer
		}
		throw InvalidInputException(does_not_unwrap);
	}
}

//! D3 2 / 3: among the longest scope's, the one that holds the backup's certificate (its thumbprint, or one of its
//! thumbprints: a rotated key's versions).
static const Candidate *Chosen(const std::vector<Candidate> &candidates, const std::string &wanted) {
	for (const auto &c : candidates) {
		if (std::find(c.thumbprints.begin(), c.thumbprints.end(), wanted) != c.thumbprints.end()) {
			return &c;
		}
	}
	return nullptr;
}

//! D10 (owner, 2026-11-27): reading the data needs the key -- named before any row: the thumbprint, the secrets of
//! the type that match the path, and the form of the secret that would read it.
[[noreturn]] static void RefuseNoKey(const std::string &path, const std::string &what, const std::string &wanted,
									 size_t matching, const std::string &names) {
	throw MissingBackupKey(StringUtil::Format(
		"mssql backup: \"%s\" is %s encrypted by the certificate (or EKM asymmetric key) with thumbprint %s, and no %s "
		"secret whose "
		"scope matches the path holds its key (%s): CREATE SECRET (TYPE %s, CERTIFICATE '<that certificate, "
		".cer>', PRIVATE_KEY '<its key, .pvk / .pfx / .pem>', PASSWORD '...', SCOPE '<a prefix of the path>'), or one "
		"IN a secrets service's storage with PRIVATE_KEY its reference (mint+unwrap://…); "
		"mssql_backup_info reads what the file says in clear without it",
		path, what, wanted, TYPE,
		matching == 0 ? std::string("none matches") : std::to_string(matching) + " match, none holding it: " + names,
		TYPE));
}

void RequireBackupKeySecret(ClientContext &context, const std::string &path, const Thumbprint &thumbprint,
							const std::string &what, const ContentKey *held) {
	const std::string wanted = ThumbprintHex(thumbprint);
	std::vector<Candidate> candidates;
	size_t matching = 0;
	std::string names;
	FindCandidates(context, path, wanted, candidates, matching, names);
	const Candidate *chosen = Chosen(candidates, wanted);
	if (!chosen) {
		RefuseNoKey(path, what, wanted, matching, names);
	}
	if (!held || held->origin_name.empty()) {
		return;
	}
	// D13 (review of the follow-up): a thumbprint is no secret, so a secret that only lists it proves nothing -- a
	// local `private_key 'mint+unwrap://…'` made from the .cer would. A held key is reused under the secret that
	// unwrapped it (the same storage and name, the caller's view still listing it), or under a secret that holds the
	// key itself, checked when it was created (D2: its material in the listing, a local storage's).
	// The secret that unwrapped it, still among the holders of the scope D3 takes (a second holder listed before it
	// changes nothing: review of #692), or a secret holding the key itself.
	bool same = false;
	for (const auto &c : candidates) {
		same = same || (StringUtil::CIEquals(c.storage, held->origin_storage) && c.name == held->origin_name);
	}
	if (!same && !chosen->holds_key) {
		// D3 stops at a scope's first holder, so the origin listed after it was not fetched: asked here, by name, while
		// its scope is the one D3 takes (review of #692).
		auto &manager = SecretManager::Get(context);
		auto transaction = CatalogTransaction::GetSystemCatalogTransaction(context);
		for (auto &entry : manager.AllSecrets(transaction)) {
			if (!entry.secret || entry.secret->GetType().GetIdentifierName() != TYPE ||
				!StringUtil::CIEquals(entry.storage_mode, held->origin_storage) ||
				entry.secret->GetName().GetIdentifierName() != held->origin_name ||
				entry.secret->MatchScore(path) != chosen->score) {
				continue;
			}
			Candidate origin;
			origin.name = held->origin_name;
			origin.storage = entry.storage_mode;
			std::string note;
			try {
				PublicFacts(*entry.secret, entry.storage_mode, origin.thumbprints, origin.unwrap, origin.holds_key);
			} catch (std::exception &) {
				note = "unreadable";
			}
			if (note.empty() && origin.thumbprints.empty()) {
				FetchThumbprints(context, manager, transaction, origin, note);
			}
			same = note.empty() &&
				   std::find(origin.thumbprints.begin(), origin.thumbprints.end(), wanted) != origin.thumbprints.end();
		}
	}
	if (!same && !chosen->holds_key) {
		// The second lookup's wait interrupted lists or fetches nothing: the interrupt, not a key moved -- which would
		// drop a good opened backup for files opened by path (KeysStillHeld; review of #735).
		if (context.IsInterrupted()) {
			throw InterruptException();
		}
		throw HeldKeyMovedError(StringUtil::Format(
			"mssql backup: \"%s\" (%s): its key was unwrapped by the %s secret %s of storage %s, which the path no "
			"longer selects (D3 takes %s of storage %s, which holds no key of its own): drop that secret, or open the "
			"backup again (DETACH / ATTACH) to unwrap the key through it",
			path, what, TYPE, held->origin_name, held->origin_storage, chosen->name, chosen->storage));
	}
}

bool HasBackupKeySecret(ClientContext &context, const std::string &path, const Thumbprint &thumbprint) {
	std::vector<Candidate> candidates;
	size_t matching = 0;
	std::string names;
	const std::string wanted = ThumbprintHex(thumbprint);
	FindCandidates(context, path, wanted, candidates, matching, names);
	return Chosen(candidates, wanted) != nullptr;
}

//! The chosen secret's unwrap of `wrapped`: its storage computes it (D12), or its private key, fetched by name from
//! its storage, unwraps it here.
static std::shared_ptr<const ContentKey> UnwrapChosen(ClientContext &context, const Candidate *chosen,
													  const Thumbprint &thumbprint, const std::string &wanted,
													  const std::vector<uint8_t> &wrapped, const std::string &path,
													  const std::string &what) {
	if (IsComputed(chosen->unwrap)) {
		return ComputedContentKey(context, *chosen, thumbprint, wrapped, path, what);
	}
	// The chosen secret alone, from its own storage (one name may be in two). A storage may list descriptors without
	// material (tresor), and a secret dropped and created again under the same name since the selection is another
	// key: both are seen here (review of #670).
	auto transaction = CatalogTransaction::GetSystemCatalogTransaction(context);
	auto entry = SecretManager::Get(context).GetSecretByName(transaction, chosen->name, chosen->storage);
	if (!entry || !entry->secret) {
		if (context.IsInterrupted()) {
			throw InterruptException();	 // the lookup's wait interrupted, not the secret gone
		}
		throw InvalidInputException("mssql backup: the %s secret %s of storage %s is gone", TYPE, chosen->name,
									chosen->storage);
	}
	std::unique_ptr<const BackupKeySecret> read;
	const BackupKeySecret *params = dynamic_cast<const BackupKeySecret *>(entry->secret.get());
	if (!params) {
		read = ParamsOf(*entry->secret);  // another image's class: its buffer wiped
		params = read.get();
	}
	const auto now = HeldThumbprints(*params);
	if (std::find(now.begin(), now.end(), wanted) == now.end()) {
		throw InvalidInputException(
			"mssql backup: the %s secret %s changed since it was selected (it no longer "
			"holds the certificate %s): run the statement again",
			TYPE, chosen->name, wanted);
	}
	// A storage lists descriptors without their params: a computed secret's reference comes with its
	// material, never on the listing (tresor spec 048, 050).
	if (IsComputed(TextOf(*params, PRIVATE_KEY))) {
		return ComputedContentKey(context, *chosen, thumbprint, wrapped, path, what);
	}
	// The values read where the secret keeps them: for this type's own class no Value or string copy of ours but the
	// two wiped below (the SecretEntry the lookup returns is DuckDB's own copy, as AllSecrets' are). Another image's
	// class (a service's) is read back through ParamsOf: its stream is wiped, the Values it builds are not.
	auto container_value = params->secret_map.find(PRIVATE_KEY);
	auto password_value = params->secret_map.find(PASSWORD);
	if (container_value == params->secret_map.end() || container_value->second.IsNull() ||
		StringValue::Get(container_value->second).empty()) {
		throw InvalidInputException(
			"mssql backup: \"%s\" (%s): the %s secret %s of storage %s holds neither a private "
			"key nor a reference (mint+unwrap://…) its storage computes",
			path, what, TYPE, chosen->name, chosen->storage);
	}
	std::vector<uint8_t> container = FromBase64(StringValue::Get(container_value->second), PRIVATE_KEY);
	std::string password = password_value == params->secret_map.end() || password_value->second.IsNull()
							   ? std::string()
							   : StringValue::Get(password_value->second);
	WipeOnExit wipe(&container, &password);
	try {
		PrivateKey key = ReadPrivateKey(container, password, "secret " + chosen->name + "'s private key");
		// A secret a service delivers (mode B: the certificate and its key kept in the service) never went through
		// this type's CREATE check (D2). So its key is checked against the certificate it lists for the backup's
		// thumbprint, by name, rather than failing as a bare "does not unwrap" (tresor's acceptance plan, 2026-11-28).
		// Every secret this type creates keeps its certificate, so one without it is a service's own, not checked:
		// refused rather than used unchecked (review).
		const auto der = CertificateOf(*params, wanted);
		if (der.empty()) {
			throw InvalidInputException(
				"mssql backup: \"%s\" (%s): the %s secret %s of storage %s holds a private key but not the certificate "
				"%s it is listed for, so the key cannot be checked against it",
				path, what, TYPE, chosen->name, chosen->storage, wanted);
		}
		if (!key.Matches(der)) {
			throw InvalidInputException(
				"mssql backup: \"%s\" (%s): the %s secret %s of storage %s holds a private key that is not its "
				"certificate %s's (its modulus differs)",
				path, what, TYPE, chosen->name, chosen->storage, wanted);
		}
		ContentKey content =
			UnwrapContentKey(key, wrapped.data(), wrapped.size(), "mssql backup: \"" + path + "\" (" + what + ")");
		content.origin_storage = chosen->storage;
		content.origin_name = chosen->name;
		return std::make_shared<const ContentKey>(std::move(content));
	} catch (FormatError &e) {
		throw InvalidInputException("%s", e.what());
	}
}

std::shared_ptr<const ContentKey> SelectContentKey(ClientContext &context, const std::string &path,
												   const Thumbprint &thumbprint, const std::vector<uint8_t> &wrapped,
												   const std::string &what, UnwrapCache *cache) {
	const std::string wanted = ThumbprintHex(thumbprint);
	std::vector<Candidate> candidates;
	size_t matching = 0;
	std::string names;
	FindCandidates(context, path, wanted, candidates, matching, names);
	const Candidate *chosen = Chosen(candidates, wanted);
	if (!chosen) {
		RefuseNoKey(path, what, wanted, matching, names);
	}
	// One unwrap per (secret, certificate, blob) in an open: a striped set's families carry one wrapped key, and a
	// service would be asked once per family (tresor's acceptance plan, 2026-11-28).
	std::string cache_key;
	if (cache) {
		cache_key = chosen->storage + '\0' + chosen->name + '\0' + wanted + '\0' +
					std::string(reinterpret_cast<const char *>(wrapped.data()), wrapped.size());
		if (auto hit = cache->Find(cache_key)) {
			return hit;
		}
	}
	auto key = UnwrapChosen(context, chosen, thumbprint, wanted, wrapped, path, what);
	if (cache) {
		cache->Put(cache_key, key);
	}
	return key;
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
