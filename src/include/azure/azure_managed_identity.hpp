//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_managed_identity.hpp
//
// Spec 096 PR 2, 3 and 6 to 8: a token from a managed identity. § D2 decides from the
// environment which platform's endpoint would answer; the VM's metadata service,
// App Service's (Functions and Container Apps too), Azure Arc's agent, an Azure
// Machine Learning compute's, Cloud Shell's and Service Fabric's are served.
//===----------------------------------------------------------------------===//

#pragma once

#include "azure/azure_identity_hosts.hpp"
#include "azure/azure_token_source.hpp"

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace duckdb {
namespace mssql {
namespace azure {

//! § D2's rules, in their order.
enum class ManagedIdentityPlatform {
	ServiceFabric,	   //! rule 1
	AppService,		   //! rule 2: App Service, Functions, Container Apps
	Arc,			   //! rule 3, and 6c: the agent is installed and the process has none of its variables
	Unknown,		   //! rule 4: IDENTITY_ENDPOINT with nothing that says whose
	AzureML,		   //! rule 5a, and the legacy App Service form
	CloudShell,		   //! rule 5b
	WorkloadIdentity,  //! rule 6: an AKS pod, where rule 7 would answer as the node
	VirtualMachine	   //! rule 7
};

struct ManagedIdentityEndpoint {
	ManagedIdentityPlatform platform = ManagedIdentityPlatform::VirtualMachine;
	//! Not empty: no request is made, and this is why.
	std::string refusal;
	//! With a refusal: this source has nothing to ask here (rule 4, and 6c where the setting keeps it from the agent),
	//! so a chain still choosing goes on to its next step. Not where the refusal is the point (rules 6 and 6b) or the
	//! platform's endpoint is there and its variables cannot be used.
	bool nothing_here = false;
	//! The VM's metadata service: 169.254.169.254, or AZURE_POD_IDENTITY_AUTHORITY_HOST.
	//! The others: IDENTITY_ENDPOINT's, or MSI_ENDPOINT's for Azure ML and Cloud Shell, where `localhost` may stand.
	std::string host;
	int port = 80;
	//! That variable's path, and the secret sent with the request, which no message shows: App Service's
	//! and Service Fabric's IDENTITY_HEADER, Azure ML's MSI_SECRET.
	std::string path;
	std::string header;
	//! Service Fabric's IDENTITY_SERVER_THUMBPRINT: its endpoint is HTTPS, and this certificate alone is trusted.
	std::string thumbprint;
	//! Rule 6c: no variable names this endpoint, so a chain passes over it where nothing answers.
	bool guessed = false;

	std::string Origin() const;
};

//! § D2: the first rule the environment matches. An empty variable counts as
//! not set, but for MSI_SECRET beside MSI_ENDPOINT, which is refused. An endpoint the environment names must be on a
//! host of `allowed` (mssql_azure_identity_hosts), but for Service Fabric's, which is HTTPS. Asks nothing of the
//! network; of the file system, whether Arc's agent is installed.
ManagedIdentityEndpoint ChooseManagedIdentityEndpoint(const Environment &environment, const IdentityHosts &allowed);

//! § D3: which identity a secret names, of the ids it was given (key, value):
//! none, or one of client_id, object_id, resource_id. False with `error` when
//! two are given, or one is empty: a dropped id would log in as another identity.
bool ChooseIdentityId(const std::vector<std::pair<std::string, std::string>> &given, std::string &key,
					  std::string &value, std::string &error);

//! PROVIDER managed_identity, and the chain's `managed_identity` step, whose secret names no identity. `Choosing`:
//! the VM's service is asked once, its connect cut at 1 s (M7), and is passed over unless it answers as Azure's.
std::unique_ptr<TokenSource> MakeManagedIdentitySource(const AzureSecretInfo &secret, SourceMode mode,
													   const Environment &environment, const TokenLog &log);

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
