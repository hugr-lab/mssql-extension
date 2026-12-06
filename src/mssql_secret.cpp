#include "mssql_secret.hpp"
#include "azure/azure_secret_reader.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/main/secret/secret.hpp"
#include "mssql_storage.hpp"

namespace duckdb {

//===----------------------------------------------------------------------===//
// Validation
//===----------------------------------------------------------------------===//

string ValidateMSSQLSecretFields(ClientContext &context, const CreateSecretInput &input) {
	// Check for access_token parameter first (Spec 032: takes precedence over azure_secret)
	auto token_it = input.options.find(MSSQL_SECRET_ACCESS_TOKEN);
	bool has_access_token = token_it != input.options.end() && !token_it->second.ToString().empty();

	// Check for azure_secret parameter
	auto azure_it = input.options.find(MSSQL_SECRET_AZURE_SECRET);
	bool has_azure_secret = azure_it != input.options.end() && !azure_it->second.ToString().empty();

	// Spec 042: Check for Integrated Authentication
	auto auth_it = input.options.find(MSSQL_SECRET_AUTHENTICATOR);
	bool has_authenticator = auth_it != input.options.end() && !auth_it->second.ToString().empty();
	if (has_authenticator) {
		auto auth_value = StringUtil::Lower(auth_it->second.ToString());
		if (auth_value != "krb5" && auth_value != "winsspi") {
			return StringUtil::Format(
				"Unsupported 'authenticator' value '%s'. Supported: krb5 (POSIX), winsspi (Windows).",
				auth_it->second.ToString());
		}
		if (has_access_token || has_azure_secret) {
			return "'authenticator' cannot be combined with access_token / azure_secret. Choose one auth method.";
		}
		// Integrated auth mode - only require host + database (and we don't require user/password)
		const char *required_fields[] = {MSSQL_SECRET_HOST, MSSQL_SECRET_DATABASE};
		for (auto field : required_fields) {
			auto it = input.options.find(field);
			if (it == input.options.end() || it->second.ToString().empty()) {
				return StringUtil::Format("Missing required field '%s'.", field);
			}
		}
		// Skip the access_token / azure_secret / SQL-auth branches below
	} else if (has_access_token) {
		// Manual token auth mode (Spec 032) - only require host, port, database
		// Token validation (JWT format, audience) is done at connection time
		const char *required_fields[] = {MSSQL_SECRET_HOST, MSSQL_SECRET_DATABASE};
		for (auto field : required_fields) {
			auto it = input.options.find(field);
			if (it == input.options.end()) {
				return StringUtil::Format("Missing required field '%s'. Provide %s parameter when creating secret.",
										  field, field);
			}
			auto str_val = it->second.ToString();
			if (str_val.empty()) {
				return StringUtil::Format("Field '%s' cannot be empty.", field);
			}
		}
	} else if (has_azure_secret) {
		// Azure auth mode - validate Azure secret exists and is correct type
		std::string azure_name = azure_it->second.ToString();

		// Check if secret exists and is TYPE azure
		if (!mssql::azure::ValidateAzureSecretExists(context, azure_name)) {
			// Check if it exists but is wrong type
			std::string actual_type = mssql::azure::GetAzureSecretType(context, azure_name);
			if (!actual_type.empty()) {
				return StringUtil::Format("Error: Secret '%s' is not an Azure secret (type: %s)", azure_name,
										  actual_type);
			}
			return StringUtil::Format("Error: Azure secret '%s' not found", azure_name);
		}

		// user/password are optional with Azure auth
		// Only require host, port, database
		const char *required_fields[] = {MSSQL_SECRET_HOST, MSSQL_SECRET_DATABASE};
		for (auto field : required_fields) {
			auto it = input.options.find(field);
			if (it == input.options.end()) {
				return StringUtil::Format("Missing required field '%s'. Provide %s parameter when creating secret.",
										  field, field);
			}
			auto str_val = it->second.ToString();
			if (str_val.empty()) {
				return StringUtil::Format("Field '%s' cannot be empty.", field);
			}
		}
	} else {
		// SQL auth mode - require user and password
		auto user_it = input.options.find(MSSQL_SECRET_USER);
		auto pass_it = input.options.find(MSSQL_SECRET_PASSWORD);

		bool has_user = user_it != input.options.end() && !user_it->second.ToString().empty();
		bool has_password = pass_it != input.options.end() && !pass_it->second.ToString().empty();

		if (!has_user && !has_password) {
			return "Either user/password or azure_secret required";
		}

		// Check required string fields for SQL auth
		const char *required_string_fields[] = {MSSQL_SECRET_HOST, MSSQL_SECRET_DATABASE, MSSQL_SECRET_USER,
												MSSQL_SECRET_PASSWORD};

		for (auto field : required_string_fields) {
			auto it = input.options.find(field);
			if (it == input.options.end()) {
				return StringUtil::Format("Missing required field '%s'. Provide %s parameter when creating secret.",
										  field, field);
			}
			auto str_val = it->second.ToString();
			if (str_val.empty()) {
				return StringUtil::Format("Field '%s' cannot be empty.", field);
			}
		}
	}

	// Check port field (optional, defaults to 1433)
	auto port_it = input.options.find(MSSQL_SECRET_PORT);
	if (port_it != input.options.end()) {
		// Validate port range if provided
		int64_t port_value;
		try {
			port_value = port_it->second.GetValue<int64_t>();
		} catch (...) {
			return StringUtil::Format("Port must be a valid integer. Got: %s", port_it->second.ToString());
		}

		if (port_value < 1 || port_value > 65535) {
			return StringUtil::Format("Port must be between 1 and 65535. Got: %lld", port_value);
		}
	}

	return "";	// Valid
}

//===----------------------------------------------------------------------===//
// Secret creation
//===----------------------------------------------------------------------===//

unique_ptr<BaseSecret> CreateMSSQLSecretFromConfig(ClientContext &context, CreateSecretInput &input) {
	// Validate all fields (with context for Azure secret validation)
	string error = ValidateMSSQLSecretFields(context, input);
	if (!error.empty()) {
		throw InvalidInputException("MSSQL Error: %s", error);
	}

	// Create KeyValueSecret with all fields
	auto scope = input.scope;
	auto result = make_uniq<KeyValueSecret>(scope, input.type, input.provider, input.name);

	// Copy all values to the secret (TrySetValue looks up the key from input.options)
	result->TrySetValue(MSSQL_SECRET_HOST, input);
	result->TrySetValue(MSSQL_SECRET_PORT, input);
	result->TrySetValue(MSSQL_SECRET_DATABASE, input);

	// user/password are optional if access_token or azure_secret is provided
	auto token_it = input.options.find(MSSQL_SECRET_ACCESS_TOKEN);
	bool has_access_token = token_it != input.options.end() && !token_it->second.ToString().empty();

	auto azure_it = input.options.find(MSSQL_SECRET_AZURE_SECRET);
	bool has_azure_secret = azure_it != input.options.end() && !azure_it->second.ToString().empty();

	if (has_access_token) {
		// Spec 032: Manual token authentication - store access_token
		result->TrySetValue(MSSQL_SECRET_ACCESS_TOKEN, input);
		// Mark access_token as redacted (hidden in duckdb_secrets() output)
		result->redact_keys.insert(MSSQL_SECRET_ACCESS_TOKEN);
	} else if (has_azure_secret) {
		result->TrySetValue(MSSQL_SECRET_AZURE_SECRET, input);
		// Also store azure_tenant_id if provided (required for interactive auth)
		result->TrySetValue(MSSQL_SECRET_AZURE_TENANT_ID, input);
	}

	// Only set user/password if provided
	auto user_it = input.options.find(MSSQL_SECRET_USER);
	if (user_it != input.options.end() && !user_it->second.ToString().empty()) {
		result->TrySetValue(MSSQL_SECRET_USER, input);
	}
	auto pass_it = input.options.find(MSSQL_SECRET_PASSWORD);
	if (pass_it != input.options.end() && !pass_it->second.ToString().empty()) {
		result->TrySetValue(MSSQL_SECRET_PASSWORD, input);
	}

	// Handle optional use_encrypt parameter (defaults to true for security)
	auto use_ssl_it = input.options.find(MSSQL_SECRET_USE_ENCRYPT);
	// A NULL use_encrypt is "not given": it is stored and read as the default, as before spec 098. Reading it
	// as a boolean threw an InternalException (review 2836).
	const bool use_encrypt_given = use_ssl_it != input.options.end() && !use_ssl_it->second.IsNull();
	if (use_ssl_it != input.options.end()) {
		result->TrySetValue(MSSQL_SECRET_USE_ENCRYPT, input);
	} else {
		// Set default value of true (TLS enabled by default for security)
		result->secret_map[MSSQL_SECRET_USE_ENCRYPT] = Value::BOOLEAN(true);
	}

	// Spec 098 D1: `encrypt` ('false' / 'true' / 'strict') beside the boolean use_encrypt. Both given and
	// contradicting each other is an error here, where what the user wrote is still known (use_encrypt is
	// always present in the stored secret, by its default).
	// `encrypt NULL` is "not given", as `use_encrypt NULL` is (second review of #734): its text, "NULL", used to
	// be parsed as a word, read as mandatory, and refused beside `use_encrypt false` as a contradiction.
	auto encrypt_it = input.options.find(MSSQL_SECRET_ENCRYPT);
	if (encrypt_it != input.options.end() && encrypt_it->second.IsNull()) {
		encrypt_it = input.options.end();
	}
	if (encrypt_it != input.options.end()) {
		tds::EncryptMode mode = tds::EncryptMode::Mandatory;
		const string encrypt_error = MSSQLParseEncryptMode(encrypt_it->second.ToString(), mode);
		if (!encrypt_error.empty()) {
			throw InvalidInputException("MSSQL Error: %s", encrypt_error);
		}
		if (use_encrypt_given && use_ssl_it->second.GetValue<bool>() != (mode != tds::EncryptMode::Off)) {
			throw InvalidInputException(
				"MSSQL Error: the secret's 'encrypt' (%s) and 'use_encrypt' (%s) contradict "
				"each other. Give one of them.",
				encrypt_it->second.ToString(), use_ssl_it->second.ToString());
		}
		result->TrySetValue(MSSQL_SECRET_ENCRYPT, input);
		if (!use_encrypt_given) {
			// use_encrypt was not written: store what `encrypt` means, not the default set above. Left at
			// true, duckdb_secrets() showed use_encrypt=true for a secret whose login goes out in the clear
			// -- the contradiction refused just above when the user writes both (review 2815).
			result->secret_map[MSSQL_SECRET_USE_ENCRYPT] = Value::BOOLEAN(mode != tds::EncryptMode::Off);
		}
		auto trust_it = input.options.find(MSSQL_SECRET_TRUST_SERVER_CERTIFICATE);
		if (mode == tds::EncryptMode::Strict && trust_it != input.options.end() && !trust_it->second.IsNull() &&
			trust_it->second.GetValue<bool>()) {
			throw InvalidInputException("MSSQL Error: %s", MSSQLStrictWithTrustError());
		}
	}

	// Spec 074: optional certificate policy. Absent means verify the server's
	// certificate against the platform store and the host dialled.
	result->TrySetValue(MSSQL_SECRET_TRUST_SERVER_CERTIFICATE, input);
	result->TrySetValue(MSSQL_SECRET_HOST_NAME_IN_CERTIFICATE, input);

	// Spec 098 D3: the pinned certificate's PATH. Its combination with the other options is refused here; the
	// file is read at ATTACH (the secret may be created where the file is not yet in place, and a secret
	// persisted to disk must not carry a copy of a certificate that is later replaced).
	auto pin_it = input.options.find(MSSQL_SECRET_SERVER_CERTIFICATE);
	if (pin_it != input.options.end() && !pin_it->second.IsNull()) {
		tds::EncryptMode pin_mode = tds::EncryptMode::Mandatory;
		if (encrypt_it != input.options.end()) {
			MSSQLParseEncryptMode(encrypt_it->second.ToString(), pin_mode);	 // checked above
		} else if (use_encrypt_given && !use_ssl_it->second.GetValue<bool>()) {
			pin_mode = tds::EncryptMode::Off;
		}
		auto trust_given = input.options.find(MSSQL_SECRET_TRUST_SERVER_CERTIFICATE);
		const bool trusts =
			trust_given != input.options.end() && !trust_given->second.IsNull() && trust_given->second.GetValue<bool>();
		const string pin_error = MSSQLValidateServerCertificate(pin_it->second.ToString(), pin_mode, trusts);
		if (!pin_error.empty()) {
			throw InvalidInputException("MSSQL Error: %s", pin_error);
		}
		result->TrySetValue(MSSQL_SECRET_SERVER_CERTIFICATE, input);
	}

	// Spec 098 D6: the key exchange policy, refused here against the secret's own Encrypt so that a secret
	// that could never connect is not created (`pq` needs encrypt 'strict').
	auto key_exchange_it = input.options.find(MSSQL_SECRET_TLS_KEY_EXCHANGE);
	if (key_exchange_it != input.options.end() && !key_exchange_it->second.IsNull()) {
		tds::EncryptMode policy_mode = tds::EncryptMode::Mandatory;
		if (encrypt_it != input.options.end()) {
			MSSQLParseEncryptMode(encrypt_it->second.ToString(), policy_mode);	// checked above
		} else if (use_encrypt_given && !use_ssl_it->second.GetValue<bool>()) {
			policy_mode = tds::EncryptMode::Off;
		}
		const string policy_error = MSSQLValidateTlsKeyExchange(key_exchange_it->second.ToString(), policy_mode);
		if (!policy_error.empty()) {
			throw InvalidInputException("MSSQL Error: %s", policy_error);
		}
		result->TrySetValue(MSSQL_SECRET_TLS_KEY_EXCHANGE, input);
	}

	// Handle optional catalog parameter (defaults to true if not provided)
	// When false, catalog integration is disabled (raw query mode only)
	auto catalog_it = input.options.find(MSSQL_SECRET_CATALOG);
	if (catalog_it != input.options.end()) {
		result->TrySetValue(MSSQL_SECRET_CATALOG, input);
	} else {
		// Set default value of true (enable catalog integration)
		result->secret_map[MSSQL_SECRET_CATALOG] = Value::BOOLEAN(true);
	}

	// Handle optional catalog visibility filters (Spec 033)
	result->TrySetValue(MSSQL_SECRET_SCHEMA_FILTER, input);
	result->TrySetValue(MSSQL_SECRET_TABLE_FILTER, input);
	result->TrySetValue(MSSQL_SECRET_TRANSACTION_ISOLATION, input);
	result->TrySetValue(MSSQL_SECRET_DATETIME2_7_AS, input);
	result->TrySetValue(MSSQL_SECRET_DEFAULT_SCHEMA, input);

	// Spec 042: Integrated Authentication fields (all optional, no secrets to redact)
	result->TrySetValue(MSSQL_SECRET_AUTHENTICATOR, input);
	result->TrySetValue(MSSQL_SECRET_KRB5_CONFIGFILE, input);
	result->TrySetValue(MSSQL_SECRET_KRB5_KEYTABFILE, input);
	result->TrySetValue(MSSQL_SECRET_KRB5_CREDCACHEFILE, input);
	result->TrySetValue(MSSQL_SECRET_KRB5_REALM, input);
	result->TrySetValue(MSSQL_SECRET_SPN, input);

	// Spec 047 FR-014: LOGIN7 program_name. Both canonical and fallback
	// names persist into the secret; FromSecret then reads the canonical
	// first and falls back to the spaceless form if the canonical is unset.
	result->TrySetValue(MSSQL_SECRET_APPLICATION_NAME, input);
	result->TrySetValue(MSSQL_SECRET_APPLICATION_NAME_FALLBACK, input);

	// Mark password as redacted (hidden in duckdb_secrets() output)
	result->redact_keys.insert(MSSQL_SECRET_PASSWORD);

	return std::move(result);
}

//===----------------------------------------------------------------------===//
// Registration
//===----------------------------------------------------------------------===//

void RegisterMSSQLSecretType(ExtensionLoader &loader) {
	// Register secret type
	SecretType mssql_type;
	mssql_type.name = "mssql";
	mssql_type.deserializer = KeyValueSecret::Deserialize<KeyValueSecret>;
	mssql_type.default_provider = "config";

	loader.RegisterSecretType(mssql_type);

	// Register creation function with named parameters
	CreateSecretFunction create_func;
	create_func.secret_type = "mssql";
	create_func.provider = "config";
	create_func.function = CreateMSSQLSecretFromConfig;
	create_func.named_parameters[MSSQL_SECRET_HOST] = LogicalType::VARCHAR;
	create_func.named_parameters[MSSQL_SECRET_PORT] = LogicalType::INTEGER;
	create_func.named_parameters[MSSQL_SECRET_DATABASE] = LogicalType::VARCHAR;
	create_func.named_parameters[MSSQL_SECRET_USER] = LogicalType::VARCHAR;
	create_func.named_parameters[MSSQL_SECRET_PASSWORD] = LogicalType::VARCHAR;
	create_func.named_parameters[MSSQL_SECRET_USE_ENCRYPT] = LogicalType::BOOLEAN;				 // Optional
	create_func.named_parameters[MSSQL_SECRET_ENCRYPT] = LogicalType::VARCHAR;					 // Optional, spec 098
	create_func.named_parameters[MSSQL_SECRET_TRUST_SERVER_CERTIFICATE] = LogicalType::BOOLEAN;	 // Optional, spec 074
	create_func.named_parameters[MSSQL_SECRET_HOST_NAME_IN_CERTIFICATE] = LogicalType::VARCHAR;	 // Optional, spec 074
	create_func.named_parameters[MSSQL_SECRET_TLS_KEY_EXCHANGE] = LogicalType::VARCHAR;			 // Optional, spec 098
	create_func.named_parameters[MSSQL_SECRET_SERVER_CERTIFICATE] = LogicalType::VARCHAR;		 // Optional, spec 098
	create_func.named_parameters[MSSQL_SECRET_CATALOG] = LogicalType::BOOLEAN;		 // Optional, defaults to true
	create_func.named_parameters[MSSQL_SECRET_AZURE_SECRET] = LogicalType::VARCHAR;	 // Optional, for Azure AD auth
	create_func.named_parameters[MSSQL_SECRET_AZURE_TENANT_ID] =
		LogicalType::VARCHAR;  // Optional, tenant for interactive auth
	create_func.named_parameters[MSSQL_SECRET_ACCESS_TOKEN] =
		LogicalType::VARCHAR;  // Optional, direct Azure AD JWT token (Spec 032)
	create_func.named_parameters[MSSQL_SECRET_SCHEMA_FILTER] =
		LogicalType::VARCHAR;  // Optional, regex schema visibility filter (Spec 033)
	create_func.named_parameters[MSSQL_SECRET_TABLE_FILTER] =
		LogicalType::VARCHAR;  // Optional, regex table visibility filter (Spec 033)
	create_func.named_parameters[MSSQL_SECRET_TRANSACTION_ISOLATION] =
		LogicalType::VARCHAR;  // Optional, isolation level of explicit transactions (issue #331)
	create_func.named_parameters[MSSQL_SECRET_DATETIME2_7_AS] =
		LogicalType::VARCHAR;  // Optional, the type datetime2(7) is read as (spec 093 D8)
	create_func.named_parameters[MSSQL_SECRET_DEFAULT_SCHEMA] =
		LogicalType::VARCHAR;  // Optional, schema for unqualified names (issue #322)

	// Spec 042: Integrated Authentication (Kerberos / SSPI), all optional
	create_func.named_parameters[MSSQL_SECRET_AUTHENTICATOR] = LogicalType::VARCHAR;
	create_func.named_parameters[MSSQL_SECRET_KRB5_CONFIGFILE] = LogicalType::VARCHAR;
	create_func.named_parameters[MSSQL_SECRET_KRB5_KEYTABFILE] = LogicalType::VARCHAR;
	create_func.named_parameters[MSSQL_SECRET_KRB5_CREDCACHEFILE] = LogicalType::VARCHAR;
	create_func.named_parameters[MSSQL_SECRET_KRB5_REALM] = LogicalType::VARCHAR;
	create_func.named_parameters[MSSQL_SECRET_SPN] = LogicalType::VARCHAR;

	// Spec 047 FR-014: custom LOGIN7 program_name from secret. Two names:
	// canonical underscore form + spaceless ADO.NET-style fallback.
	create_func.named_parameters[MSSQL_SECRET_APPLICATION_NAME] = LogicalType::VARCHAR;
	create_func.named_parameters[MSSQL_SECRET_APPLICATION_NAME_FALLBACK] = LogicalType::VARCHAR;

	loader.RegisterFunction(std::move(create_func));
}

}  // namespace duckdb
