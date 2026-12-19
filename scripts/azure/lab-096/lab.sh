#!/usr/bin/env bash
# Spec 096's Azure lab: the platforms whose managed or workload identity the extension acquires tokens from, brought
# up only for as long as a check needs them. One resource group (lab.env's LAB_RG), within its monthly budget.
#
#   lab.sh up      <component...>   create (the base -- storage, an identity, the Azure SQL database -- comes first)
#   lab.sh start   <component...>   bring stopped components back (a stopped VM, a stopped ML instance; AKS and
#                                   Service Fabric, which cost while they exist, are created again)
#   lab.sh stop    <component...>   to what costs nothing but disks: VMs deallocated, the ML instance stopped, the web
#                                   app stopped; AKS and Service Fabric deleted
#   lab.sh down    <component...>   delete them; `down all` every component, `down base` the base too
#   lab.sh status                   what exists, its state, this month's spend against the budget
#   lab.sh artifacts <run-id> [linux|windows]   a CI run's extension and DuckDB CLI into ./artifacts/<os>
#   lab.sh run     <component> [--extension F] [--cli F] [--sql F]
#                                   probe.sh / probe.ps1 on the platform: its identity variables, its endpoint's
#                                   answers (no token text) and -- given the extension and the CLI, by default
#                                   ./artifacts/<os> -- an ATTACH with that token; the report printed and kept in
#                                   the storage account's `results` container. --sql: a file of your own instead of the
#                                   ATTACH ({EXTENSION}, {SQL_SERVER}, {SQL_DATABASE} replaced): spec 096's providers
#   lab.sh sql     "<T-SQL>"        run a statement on the lab database as yourself (a member of the SQL admin group)
#   lab.sh grant   <principal>      a database user for an identity: CREATE USER ... FROM EXTERNAL PROVIDER
#
# Components: vm, arc, containerapp, aks, appservice, functions, functions-windows, ml, servicefabric, cloudshell
# (`all` = every one). cloudshell creates nothing: `run cloudshell` prints what to paste into your Cloud Shell.
#
# Configuration: lab.env beside this script (not committed; lab.env.example lists every key). Needs az (logged in, Owner
# on the resource group), python3, and for `sql` / `grant` a DuckDB CLI with the extension (build/release/duckdb); `run`
# uses it to wake the database first when it is there.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${HERE}/../../.." && pwd)"
# shellcheck disable=SC1091
[ -f "${HERE}/lab.env" ] && . "${HERE}/lab.env"
: "${LAB_SUBSCRIPTION:?set LAB_SUBSCRIPTION in lab.env}"
LAB_RG="${LAB_RG:-rg-mssql-096-lab}"
LAB_LOCATION="${LAB_LOCATION:-northeurope}"
# The SQL server's region: a region may refuse new servers (North Europe did, 2026-12-14) while it takes the rest.
LAB_SQL_LOCATION="${LAB_SQL_LOCATION:-germanywestcentral}"
# App Service and Functions' region: the subscription's App Service quota is 0 in North Europe and Germany West
# Central (measured 2026-12-14; Sweden Central takes F1 and B1).
LAB_APPSERVICE_LOCATION="${LAB_APPSERVICE_LOCATION:-swedencentral}"
LAB_PREFIX="${LAB_PREFIX:-mssql096}"
LAB_SQL_ADMIN_GROUP="${LAB_SQL_ADMIN_GROUP:-mssql-096-sql-admins}"
LAB_VM_SIZE="${LAB_VM_SIZE:-Standard_F1als_v7}"
LAB_AKS_NODE_SIZE="${LAB_AKS_NODE_SIZE:-Standard_D2als_v7}"
LAB_APPSERVICE_SKU="${LAB_APPSERVICE_SKU:-F1}"
LAB_ML_SIZE="${LAB_ML_SIZE:-Standard_DS2_v2}"
LAB_SF_VM_SIZE="${LAB_SF_VM_SIZE:-Standard_D2als_v7}"
LAB_DUCKDB="${LAB_DUCKDB:-${ROOT}/build/release/duckdb}"
LAB_RUN_TIMEOUT="${LAB_RUN_TIMEOUT:-900}"
ALL_COMPONENTS="vm arc containerapp aks appservice functions functions-windows ml servicefabric cloudshell"

log() { printf '>> %s\n' "$*" >&2; }
SQL_TMP=""
# A run in progress: the function app holding its settings, the stamp of its uploads. Both are cleared when the run
# ends normally; when it does not (Ctrl-C, an error), they are removed on the way out (issue #791).
RUN_APP=""
RUN_UPLOADS=""
RUN_FILES="" # a function app run's request files: the function key's header among them
PROBE_SETTING_NAMES="PROBE_PLATFORM PROBE_URL RESULT_URL SQL_SERVER SQL_DATABASE UAMI_CLIENT_ID EXT_URL CLI_URL SQL_URL"
cleanup() {
	# shellcheck disable=SC2086
	rm -f "${SQL_TMP}" ${RUN_FILES}
	if [ -n "${RUN_APP}" ]; then
		# shellcheck disable=SC2086
		az functionapp config appsettings delete -g "${LAB_RG}" -n "${RUN_APP}" --setting-names ${PROBE_SETTING_NAMES} >/dev/null 2>&1 || true
	fi
	if [ -n "${RUN_UPLOADS}" ]; then
		az storage blob delete-batch -s artifacts --pattern "${RUN_UPLOADS}/*" -o none >/dev/null 2>&1 || true
	fi
}
trap cleanup EXIT
trap 'exit 130' INT TERM
die() {
	printf 'ERROR: %s\n' "$*" >&2
	exit 1
}
need() { command -v "$1" >/dev/null 2>&1 || die "$1 is needed"; }
quiet() { "$@" >/dev/null; }
tags() { echo "purpose=mssql-extension-spec-096-lab component=$1"; }

need az
need python3
az account show >/dev/null 2>&1 || die "not logged in: az login (az login --tenant <tenant> for a guest)"
quiet az account set --subscription "${LAB_SUBSCRIPTION}"
SUB_ID="$(az account show --query id -o tsv)"
TENANT_ID="$(az account show --query tenantId -o tsv)"
SUFFIX="$(printf '%s' "${SUB_ID}${LAB_RG}" | shasum | cut -c1-6)"

# Names: one place.
ST="$(printf '%sst%s' "${LAB_PREFIX}" "${SUFFIX}" | tr -cd 'a-z0-9' | cut -c1-24)"
UAMI="${LAB_PREFIX}-uami"
SQLSRV="${LAB_PREFIX}-sql-$(printf '%s' "${SUFFIX}${LAB_SQL_LOCATION}" | shasum | cut -c1-6)" # by region: a refused create keeps its name a while
SQLDB="lab"
VNET="${LAB_PREFIX}-vnet"
VM="${LAB_PREFIX}-vm"
ARCVM="${LAB_PREFIX}-arcvm"
ARC="${LAB_PREFIX}-arc"
CAE="${LAB_PREFIX}-cae"
CAJOB="${LAB_PREFIX}-job"
AKS="${LAB_PREFIX}-aks"
PLAN_LINUX="${LAB_PREFIX}-plan-linux"
WEB="${LAB_PREFIX}-web-${SUFFIX}"
FNLIN="${LAB_PREFIX}-fnlin-${SUFFIX}"
FNWIN="${LAB_PREFIX}-fnwin-${SUFFIX}"
MLW="${LAB_PREFIX}-mlw"
MLCLUSTER="probe-cluster"
MLCI="${LAB_PREFIX}ci${SUFFIX}"
SF="${LAB_PREFIX}-sf-${SUFFIX}"

exists() { az resource show --ids "$1" >/dev/null 2>&1; }
rid() { echo "/subscriptions/${SUB_ID}/resourceGroups/${LAB_RG}/providers/$1"; }

# ------------------------------------------------------------------ the base
storage_key() { az storage account keys list -g "${LAB_RG}" -n "${ST}" --query '[0].value' -o tsv; }
# az storage reads the account and its key from the environment: neither goes on a command line.
storage_env() {
	export AZURE_STORAGE_ACCOUNT="${ST}"
	AZURE_STORAGE_KEY="$(storage_key)"
	export AZURE_STORAGE_KEY
}
uami_id() { az identity show -g "${LAB_RG}" -n "${UAMI}" --query id -o tsv; }
uami_client() { az identity show -g "${LAB_RG}" -n "${UAMI}" --query clientId -o tsv; }
uami_principal() { az identity show -g "${LAB_RG}" -n "${UAMI}" --query principalId -o tsv; }

base_up() {
	az group show -n "${LAB_RG}" >/dev/null 2>&1 || die "resource group ${LAB_RG} does not exist (the owner makes it)"
	if ! exists "$(rid Microsoft.Storage/storageAccounts/${ST})"; then
		log "storage account ${ST} (artifacts and results)"
		quiet az storage account create -g "${LAB_RG}" -n "${ST}" -l "${LAB_LOCATION}" --sku Standard_LRS --kind StorageV2 \
			--allow-blob-public-access false --min-tls-version TLS1_2 --tags $(tags base)
	fi
	storage_env
	for c in artifacts results; do
		quiet az storage container create -n "${c}"
	done
	if ! exists "$(rid Microsoft.ManagedIdentity/userAssignedIdentities/${UAMI})"; then
		log "user-assigned identity ${UAMI}"
		quiet az identity create -g "${LAB_RG}" -n "${UAMI}" -l "${LAB_LOCATION}" --tags $(tags base)
	fi
	if ! exists "$(rid Microsoft.Sql/servers/${SQLSRV})"; then
		local group
		group="$(az ad group list --display-name "${LAB_SQL_ADMIN_GROUP}" --query '[0].id' -o tsv)"
		[ -n "${group}" ] || die "Entra group ${LAB_SQL_ADMIN_GROUP} not found (the owner makes it)"
		log "Azure SQL server ${SQLSRV}: Entra only, admin ${LAB_SQL_ADMIN_GROUP}"
		quiet az sql server create -g "${LAB_RG}" -n "${SQLSRV}" -l "${LAB_SQL_LOCATION}" --enable-ad-only-auth \
			--external-admin-principal-type Group --external-admin-name "${LAB_SQL_ADMIN_GROUP}" --external-admin-sid "${group}"
	fi
	quiet az sql server firewall-rule create -g "${LAB_RG}" -s "${SQLSRV}" -n AllowAzureServices \
		--start-ip-address 0.0.0.0 --end-ip-address 0.0.0.0
	if ! exists "$(rid Microsoft.Sql/servers/${SQLSRV}/databases/${SQLDB})"; then
		log "database ${SQLDB}: serverless, the free offer, paused when it runs out"
		quiet az sql db create -g "${LAB_RG}" -s "${SQLSRV}" -n "${SQLDB}" --edition GeneralPurpose --compute-model Serverless \
			--family Gen5 --capacity 1 --auto-pause-delay 60 --backup-storage-redundancy Local \
			--use-free-limit true --free-limit-exhaustion-behavior AutoPause --tags $(tags base)
	fi
	grant "${UAMI}"
}

base_down() {
	log "deleting the base: ${SQLSRV}, ${ST}, ${UAMI}"
	az sql server delete -g "${LAB_RG}" -n "${SQLSRV}" --yes 2>/dev/null || true
	az storage account delete -g "${LAB_RG}" -n "${ST}" --yes 2>/dev/null || true
	az identity delete -g "${LAB_RG}" -n "${UAMI}" 2>/dev/null || true
	az network vnet delete -g "${LAB_RG}" -n "${VNET}" 2>/dev/null || true
}

ensure_vnet() {
	if ! exists "$(rid Microsoft.Network/virtualNetworks/${VNET})"; then
		log "network ${VNET} (default outbound access on: the VMs have no public address)"
		quiet az network vnet create -g "${LAB_RG}" -n "${VNET}" -l "${LAB_LOCATION}" --address-prefixes 10.96.0.0/16 \
			--subnet-name default --subnet-prefixes 10.96.0.0/24 --tags $(tags base)
		quiet az network vnet subnet update -g "${LAB_RG}" --vnet-name "${VNET}" -n default --default-outbound-access true
	fi
}

# A throwaway SSH key for az vm create (run-command needs none; nothing is kept).
throwaway_key() {
	local d
	d="$(mktemp -d)"
	ssh-keygen -q -t ed25519 -N '' -f "${d}/k" >/dev/null
	rm -f "${d}/k"
	echo "${d}/k.pub"
}

# ------------------------------------------------------------------ SQL on the lab database, as yourself
# The rules sql() adds for the caller's address, removed by stop and down (issue #791); the next sql() adds its again.
client_rules_down() {
	local names n
	names="$(az sql server firewall-rule list -g "${LAB_RG}" -s "${SQLSRV}" --query "[?starts_with(name, 'client-')].name" -o tsv 2>/dev/null || true)"
	for n in ${names}; do
		log "removing the SQL firewall rule ${n}"
		quiet az sql server firewall-rule delete -g "${LAB_RG}" -s "${SQLSRV}" -n "${n}" || true
	done
}
sql() {
	[ -x "${LAB_DUCKDB}" ] || die "no DuckDB CLI at ${LAB_DUCKDB} (LAB_DUCKDB): build the extension, or point at one"
	local tok out f
	tok="$(az account get-access-token --resource https://database.windows.net/ --query accessToken -o tsv)"
	f="$(mktemp)"
	SQL_TMP="${f}" # it holds your token: removed at exit, however the script ends
	# Called in a subshell (grant, wake_db), the script's trap does not run there: its own.
	if [ "${BASH_SUBSHELL}" -gt 0 ]; then
		trap 'rm -f "${SQL_TMP}"' EXIT
		trap 'exit 130' INT TERM
	fi
	chmod 600 "${f}"
	local q="'"
	local escaped="${1//${q}/${q}${q}}"
	printf "ATTACH 'Server=%s.database.windows.net;Database=%s' AS lab (TYPE mssql, ACCESS_TOKEN '%s');\nSELECT 'ok:' || mssql_exec('lab', '%s') AS done;\n" \
		"${SQLSRV}" "${SQLDB}" "${tok}" "${escaped}" >"${f}"
	for attempt in 1 2; do
		out="$("${LAB_DUCKDB}" -no-agent -unsigned -csv -bail -c ".read ${f}" 2>&1)" && break
		local ip
		ip="$(printf '%s' "${out}" | grep -oE "Client with IP address '[0-9.]+'" | grep -oE '[0-9.]+' | head -1 || true)"
		if [ "${attempt}" = 1 ] && [ -n "${ip}" ]; then
			log "allowing your address ${ip} on ${SQLSRV}"
			quiet az sql server firewall-rule create -g "${LAB_RG}" -s "${SQLSRV}" -n "client-${ip//./-}" \
				--start-ip-address "${ip}" --end-ip-address "${ip}"
			sleep 20
			continue
		fi
		rm -f "${f}"
		die "SQL failed: $(printf '%s' "${out}" | sed -E 's/eyJ[A-Za-z0-9._-]{20,}/<token>/g' | tail -5)"
	done
	rm -f "${f}"
	printf '%s\n' "${out}" | grep -q '^ok:' || die "SQL said: $(printf '%s' "${out}" | sed -E 's/eyJ[A-Za-z0-9._-]{20,}/<token>/g')"
}

# A database user for an identity (its display name: the resource's name for a system-assigned one).
grant() {
	local p="$1"
	log "database user for ${p}"
	local q="'" try err
	err="$(mktemp)" # set here: an assignment inside the subshell's redirection did not reach this shell
	# A new identity reaches Entra ID's directory a while after its resource (error 33130 until then).
	for try in 1 2 3 4 5 6; do
		if (sql "IF NOT EXISTS (SELECT 1 FROM sys.database_principals WHERE name = N'${p//${q}/${q}${q}}') CREATE USER [${p}] FROM EXTERNAL PROVIDER; ALTER ROLE db_datareader ADD MEMBER [${p}];") 2>"${err}"; then
			rm -f "${err}"
			return 0
		fi
		grep -q -E '33130|40613' "${err}" || {
			cat "${err}" >&2
			rm -f "${err}"
			exit 1
		}
		log "${p} not in the directory yet, or the database resuming; again in 30 s (${try}/6)"
		sleep 30
	done
	cat "${err}" >&2
	rm -f "${err}"
	exit 1
}

# ------------------------------------------------------------------ components
vm_up() {
	ensure_vnet
	if ! exists "$(rid Microsoft.Compute/virtualMachines/${VM})"; then
		log "VM ${VM}: system-assigned and ${UAMI}"
		quiet az vm create -g "${LAB_RG}" -n "${VM}" -l "${LAB_LOCATION}" --image Ubuntu2404 --size "${LAB_VM_SIZE}" \
			--vnet-name "${VNET}" --subnet default --public-ip-address "" --nsg "" --admin-username labuser \
			--ssh-key-values "$(throwaway_key)" --assign-identity '[system]' "$(uami_id)" --storage-sku StandardSSD_LRS \
			--tags $(tags vm)
	fi
	grant "${VM}"
}
vm_start() { quiet az vm start -g "${LAB_RG}" -n "${VM}"; }
vm_stop() { quiet az vm deallocate -g "${LAB_RG}" -n "${VM}"; }
vm_down() {
	az vm delete -g "${LAB_RG}" -n "${VM}" --yes 2>/dev/null || true
	delete_leftovers "${VM}"
}
vm_run() { run_command_vm "${VM}" vm; }

run_command_vm() { # $1 = VM, $2 = platform
	vm_power_on "$1"
	log "probe on $1 through run-command"
	az vm run-command invoke -g "${LAB_RG}" -n "$1" --command-id RunShellScript \
		--scripts "$(probe_exports "$2" | sed "s/^\\([^=]*\\)=\\(.*\\)\$/export \\1='\\2'/"); curl -fsSL \"\$PROBE_URL\" -o /tmp/probe.sh && bash /tmp/probe.sh" \
		--query 'value[0].message' -o tsv | tail -5 >&2 || true
}
vm_power_on() {
	local s
	s="$(az vm get-instance-view -g "${LAB_RG}" -n "$1" --query "instanceView.statuses[?starts_with(code,'PowerState')].code | [0]" -o tsv)"
	[ "${s}" = "PowerState/running" ] || {
		log "starting $1"
		quiet az vm start -g "${LAB_RG}" -n "$1"
	}
}
# A deleted VM's disk and NIC (az vm delete leaves them unless told).
delete_leftovers() {
	local n
	for n in $(az resource list -g "${LAB_RG}" --query "[?starts_with(name, '$1') && (type=='Microsoft.Compute/disks' || type=='Microsoft.Network/networkInterfaces')].id" -o tsv); do
		az resource delete --ids "${n}" >/dev/null 2>&1 || true
	done
}

# Azure Arc on an Azure VM, the way Microsoft documents for evaluation: the VM's own identity onboards it (its token
# taken from the instance metadata service first), then that service is blocked, so the agent takes the machine for one
# outside Azure and the probe sees Arc's endpoint alone.
arc_up() {
	ensure_vnet
	if ! exists "$(rid Microsoft.Compute/virtualMachines/${ARCVM})"; then
		log "VM ${ARCVM} for Arc"
		quiet az vm create -g "${LAB_RG}" -n "${ARCVM}" -l "${LAB_LOCATION}" --image Ubuntu2404 --size "${LAB_VM_SIZE}" \
			--vnet-name "${VNET}" --subnet default --public-ip-address "" --nsg "" --admin-username labuser \
			--ssh-key-values "$(throwaway_key)" --assign-identity '[system]' --storage-sku StandardSSD_LRS --tags $(tags arc)
		local principal
		principal="$(az vm show -g "${LAB_RG}" -n "${ARCVM}" --query identity.principalId -o tsv)"
		quiet az role assignment create --assignee-object-id "${principal}" --assignee-principal-type ServicePrincipal \
			--role "Azure Connected Machine Onboarding" --scope "/subscriptions/${SUB_ID}/resourceGroups/${LAB_RG}"
		sleep 60 # the role assignment to reach Arc's service
	fi
	if ! exists "$(rid Microsoft.HybridCompute/machines/${ARC})"; then
		log "onboarding ${ARCVM} as Arc-enabled server ${ARC}"
		az vm run-command invoke -g "${LAB_RG}" -n "${ARCVM}" --command-id RunShellScript --query 'value[0].message' -o tsv --scripts "
set -e
# A connect that failed after the block (a role not there yet) is run again: the block lifted for the token first.
iptables -D OUTPUT -d 169.254.169.254 -j REJECT 2>/dev/null || true
TOKEN=\$(curl -s -H Metadata:true 'http://169.254.169.254/metadata/identity/oauth2/token?api-version=2018-02-01&resource=https://management.azure.com/' | python3 -c 'import json,sys; print(json.load(sys.stdin)[\"access_token\"])')
grep -q MSFT_ARC_TEST /etc/environment || echo 'MSFT_ARC_TEST=true' >> /etc/environment
export MSFT_ARC_TEST=true
cat > /etc/systemd/system/block-imds.service <<'UNIT'
[Unit]
Description=Block the instance metadata service (Azure Arc evaluation on an Azure VM)
Before=himdsd.service
[Service]
Type=oneshot
ExecStart=/usr/sbin/iptables -I OUTPUT -d 169.254.169.254 -j REJECT
RemainAfterExit=yes
[Install]
WantedBy=multi-user.target
UNIT
systemctl daemon-reload && systemctl enable block-imds.service && systemctl restart block-imds.service
curl -fsSL https://gbl.his.arc.azure.com/azcmagent-linux -o /tmp/install_azcmagent.sh
bash /tmp/install_azcmagent.sh >/tmp/azcmagent-install.log 2>&1
azcmagent connect --resource-group '${LAB_RG}' --tenant-id '${TENANT_ID}' --location '${LAB_LOCATION}' \
  --subscription-id '${SUB_ID}' --resource-name '${ARC}' --cloud AzureCloud --access-token \"\$TOKEN\" --tags 'purpose=mssql-extension-spec-096-lab,component=arc'
azcmagent show | head -20
" | tail -20 >&2
	fi
	grant "${ARC}"
}
arc_start() { quiet az vm start -g "${LAB_RG}" -n "${ARCVM}"; }
arc_stop() { quiet az vm deallocate -g "${LAB_RG}" -n "${ARCVM}"; }
arc_down() {
	# arc_up's role assignment, for the VM's own identity only (issue #791): read before the VM goes.
	local principal ids
	principal="$(az vm show -g "${LAB_RG}" -n "${ARCVM}" --query identity.principalId -o tsv 2>/dev/null || true)"
	if [ -n "${principal}" ]; then
		ids="$(az role assignment list --scope "/subscriptions/${SUB_ID}/resourceGroups/${LAB_RG}" \
			--role "Azure Connected Machine Onboarding" --query "[?principalId=='${principal}'].id" -o tsv 2>/dev/null || true)"
		# shellcheck disable=SC2086
		[ -z "${ids}" ] || quiet az role assignment delete --ids ${ids}
	fi
	az resource delete --ids "$(rid Microsoft.HybridCompute/machines/${ARC})" >/dev/null 2>&1 || true
	az vm delete -g "${LAB_RG}" -n "${ARCVM}" --yes 2>/dev/null || true
	delete_leftovers "${ARCVM}"
}
arc_run() { run_command_vm "${ARCVM}" arc; }

containerapp_up() {
	if ! exists "$(rid Microsoft.App/managedEnvironments/${CAE})"; then
		log "Container Apps environment ${CAE} (consumption, no logs)"
		quiet az containerapp env create -g "${LAB_RG}" -n "${CAE}" -l "${LAB_LOCATION}" --logs-destination none --tags $(tags containerapp)
	fi
	if ! exists "$(rid Microsoft.App/jobs/${CAJOB})"; then
		log "Container Apps job ${CAJOB}: system-assigned and ${UAMI}"
		# From YAML: the CLI takes no "-c" among --args' values.
		local yaml
		yaml="$(mktemp -d)/job.yaml"
		cat >"${yaml}" <<EOF
location: ${LAB_LOCATION}
identity:
  type: SystemAssigned,UserAssigned
  userAssignedIdentities:
    $(uami_id): {}
properties:
  environmentId: $(rid Microsoft.App/managedEnvironments/${CAE})
  configuration:
    triggerType: Manual
    replicaTimeout: 900
    replicaRetryLimit: 0
    manualTriggerConfig:
      parallelism: 1
      replicaCompletionCount: 1
  template:
    containers:
    - name: probe
      image: mcr.microsoft.com/azure-cli:latest
      command: ["/bin/bash", "-c", "curl -fsSL \"\$PROBE_URL\" -o /tmp/probe.sh && bash /tmp/probe.sh"]
      resources:
        cpu: 0.5
        memory: 1Gi
tags:
  purpose: mssql-extension-spec-096-lab
  component: containerapp
EOF
		quiet az containerapp job create -g "${LAB_RG}" -n "${CAJOB}" --yaml "${yaml}"
	fi
	grant "${CAJOB}"
}
containerapp_start() { :; }
containerapp_stop() { :; } # a manual job costs nothing between its executions
containerapp_down() {
	az containerapp job delete -g "${LAB_RG}" -n "${CAJOB}" --yes 2>/dev/null || true
	az containerapp env delete -g "${LAB_RG}" -n "${CAE}" --yes 2>/dev/null || true
}
containerapp_run() {
	log "probe as a Container Apps job execution (its environment set first)"
	local args=()
	while IFS= read -r line; do args+=("${line}"); done < <(probe_exports containerapp)
	quiet az containerapp job update -g "${LAB_RG}" -n "${CAJOB}" --container-name probe --set-env-vars "${args[@]}"
	quiet az containerapp job start -g "${LAB_RG}" -n "${CAJOB}"
}

# AKS costs while it exists (its load balancer and address even when stopped): `stop` deletes it, `start` makes it.
aks_up() {
	if ! exists "$(rid Microsoft.ContainerService/managedClusters/${AKS})"; then
		log "AKS ${AKS}: one node, OIDC issuer, workload identity (~6 min)"
		quiet az aks create -g "${LAB_RG}" -n "${AKS}" -l "${LAB_LOCATION}" --tier free --node-count 1 \
			--node-vm-size "${LAB_AKS_NODE_SIZE}" --enable-oidc-issuer --enable-workload-identity \
			--ssh-key-value "$(throwaway_key)" --tags $(tags aks)
	fi
	local issuer
	issuer="$(az aks show -g "${LAB_RG}" -n "${AKS}" --query oidcIssuerProfile.issuerUrl -o tsv)"
	az identity federated-credential delete -g "${LAB_RG}" --identity-name "${UAMI}" -n aks-probe --yes >/dev/null 2>&1 || true
	quiet az identity federated-credential create -g "${LAB_RG}" --identity-name "${UAMI}" -n aks-probe \
		--issuer "${issuer}" --subject system:serviceaccount:default:lab-probe --audiences api://AzureADTokenExchange
}
aks_start() { aks_up; }
aks_stop() { aks_down; }
aks_down() {
	if exists "$(rid Microsoft.ContainerService/managedClusters/${AKS})"; then
		quiet az aks delete -g "${LAB_RG}" -n "${AKS}" --yes # its node group (MC_...) goes with it
	fi
	az identity federated-credential delete -g "${LAB_RG}" --identity-name "${UAMI}" -n aks-probe --yes >/dev/null 2>&1 || true
}
aks_run() {
	local yaml
	yaml="$(mktemp -d)/probe.yaml"
	{
		cat <<EOF
apiVersion: v1
kind: ServiceAccount
metadata:
  name: lab-probe
  annotations:
    azure.workload.identity/client-id: "$(uami_client)"
---
apiVersion: batch/v1
kind: Job
metadata:
  name: lab-probe
spec:
  backoffLimit: 0
  template:
    metadata:
      labels:
        azure.workload.identity/use: "true"
    spec:
      serviceAccountName: lab-probe
      restartPolicy: Never
      containers:
      - name: probe
        image: mcr.microsoft.com/azure-cli:latest
        command: ["/bin/bash", "-c", "curl -fsSL \"\$PROBE_URL\" -o /tmp/probe.sh && bash /tmp/probe.sh"]
        env:
EOF
		probe_exports aks | while IFS='=' read -r k v; do printf '        - name: %s\n          value: "%s"\n' "${k}" "${v}"; done
	} >"${yaml}"
	log "probe as an AKS job with workload identity"
	az aks command invoke -g "${LAB_RG}" -n "${AKS}" --file "${yaml}" \
		--command "kubectl delete job lab-probe --ignore-not-found && kubectl apply -f probe.yaml" -o tsv --query logs | tail -5 >&2
}

appservice_up() {
	if ! exists "$(rid Microsoft.Web/serverFarms/${PLAN_LINUX})"; then
		log "App Service plan ${PLAN_LINUX} (Linux, ${LAB_APPSERVICE_SKU})"
		quiet az appservice plan create -g "${LAB_RG}" -n "${PLAN_LINUX}" -l "${LAB_APPSERVICE_LOCATION}" --is-linux --sku "${LAB_APPSERVICE_SKU}" --tags $(tags appservice)
	fi
	if ! exists "$(rid Microsoft.Web/sites/${WEB})"; then
		log "web app ${WEB}: system-assigned and ${UAMI}; its startup runs the probe"
		quiet az webapp create -g "${LAB_RG}" -p "${PLAN_LINUX}" -n "${WEB}" --runtime "PYTHON:3.12" \
			--assign-identity '[system]' "$(uami_id)" --tags $(tags appservice)
	fi
	quiet az webapp config set -g "${LAB_RG}" -n "${WEB}" \
		--startup-file 'bash -c "if [ -n \"$PROBE_URL\" ]; then curl -fsSL \"$PROBE_URL\" -o /tmp/probe.sh && bash /tmp/probe.sh; fi; exec python -m http.server 8000"'
	quiet az webapp config appsettings set -g "${LAB_RG}" -n "${WEB}" --settings WEBSITES_PORT=8000 SCM_DO_BUILD_DURING_DEPLOYMENT=false
	grant "${WEB}"
}
appservice_start() { quiet az webapp start -g "${LAB_RG}" -n "${WEB}"; }
appservice_stop() { quiet az webapp stop -g "${LAB_RG}" -n "${WEB}"; }
appservice_down() {
	az webapp delete -g "${LAB_RG}" -n "${WEB}" 2>/dev/null || true
	az appservice plan delete -g "${LAB_RG}" -n "${PLAN_LINUX}" --yes 2>/dev/null || true
}
appservice_run() {
	log "probe in ${WEB}'s startup (settings changed: the app restarts)"
	local args=()
	while IFS= read -r line; do args+=("${line}"); done < <(probe_exports appservice)
	quiet az webapp config appsettings set -g "${LAB_RG}" -n "${WEB}" --settings "${args[@]}"
	quiet az webapp start -g "${LAB_RG}" -n "${WEB}"
	sleep 20
	curl -s -m 120 -o /dev/null "https://$(az webapp show -g "${LAB_RG}" -n "${WEB}" --query defaultHostName -o tsv)/" || true
}

functions_up() { function_app_up "${FNLIN}" linux; }
functions_windows_up() { function_app_up "${FNWIN}" windows; }
function_app_up() { # $1 = name, $2 = linux | windows
	if ! exists "$(rid Microsoft.Web/sites/$1)"; then
		log "function app $1 (${2}): system-assigned and ${UAMI}"
		# --disable-app-insights: else az makes an Application Insights here and a Log Analytics workspace in
		# DefaultResourceGroup-<region>, outside the lab's group and its budget.
		if [ "$2" = linux ]; then
			quiet az functionapp create -g "${LAB_RG}" -n "$1" --storage-account "${ST}" --flexconsumption-location "${LAB_APPSERVICE_LOCATION}" \
				--runtime python --runtime-version 3.11 --disable-app-insights true --tags $(tags functions)
		else
			quiet az functionapp create -g "${LAB_RG}" -n "$1" --storage-account "${ST}" --consumption-plan-location "${LAB_APPSERVICE_LOCATION}" \
				--os-type Windows --runtime powershell --runtime-version 7.6 --functions-version 4 --disable-app-insights true --tags $(tags functions-windows)
		fi
	fi
	quiet az functionapp identity assign -g "${LAB_RG}" -n "$1" --identities '[system]' "$(uami_id)"
	# The probe's own URL is checked against the lab's storage account too; the run's values come with lab.sh run.
	quiet az functionapp config appsettings set -g "${LAB_RG}" -n "$1" --settings "LAB_ARTIFACTS=https://${ST}.blob.core.windows.net/artifacts/"
	if [ -z "$(az functionapp function list -g "${LAB_RG}" -n "$1" --query '[].name' -o tsv 2>/dev/null)" ] || [ "${LAB_REDEPLOY:-}" = 1 ]; then
		local zip
		zip="$(mktemp -d)/fn.zip"
		(cd "${HERE}/function-${2}" && zip -qr "${zip}" .)
		if [ "$2" = linux ]; then
			quiet az functionapp deployment source config-zip -g "${LAB_RG}" -n "$1" --src "${zip}" --build-remote true
		else
			quiet az functionapp deployment source config-zip -g "${LAB_RG}" -n "$1" --src "${zip}"
		fi
	fi
	grant "$1"
}
functions_start() { :; }
functions_stop() { :; } # consumption: nothing between calls
functions_windows_start() { :; }
functions_windows_stop() { :; }
functions_down() { az functionapp delete -g "${LAB_RG}" -n "${FNLIN}" 2>/dev/null || true; }
functions_windows_down() { az functionapp delete -g "${LAB_RG}" -n "${FNWIN}" 2>/dev/null || true; }
functions_run() { function_app_run "${FNLIN}" functions; }
functions_windows_run() { function_app_run "${FNWIN}" functions-windows; }
# The run's values go to the function as app settings, removed after the run (issue #791): the function takes nothing
# from a request but the run's stamp, which it only compares with PROBE_URL, so the function key starts the probe this
# script configured and nothing else, and between runs nothing at all (a run cut short: cleanup).
function_app_run() { # $1 = name, $2 = platform
	local host key settings=() line
	host="$(az resource show -g "${LAB_RG}" -n "$1" --resource-type Microsoft.Web/sites --query properties.defaultHostName -o tsv)"
	key="$(az functionapp keys list -g "${LAB_RG}" -n "$1" --query functionKeys.default -o tsv)"
	while IFS= read -r line; do settings+=("${line}"); done < <(probe_exports "$2")
	log "the run's settings on $1 (the app restarts)"
	RUN_APP="$1"
	# shellcheck disable=SC2086
	quiet az functionapp config appsettings delete -g "${LAB_RG}" -n "$1" --setting-names ${PROBE_SETTING_NAMES}
	quiet az functionapp config appsettings set -g "${LAB_RG}" -n "$1" --settings "${settings[@]}"
	log "probe through $1's HTTP function"
	local hdr out answer status secs attempt
	hdr="$(mktemp)"
	out="$(mktemp)"
	RUN_FILES="${hdr} ${out}"
	chmod 600 "${hdr}"
	printf 'x-functions-key: %s\n' "${key}" >"${hdr}"
	# An instance started before the settings changed answers 404 (none) or 409 (another run's): asked again. A 502 /
	# 503 / 504 / no answer only when it came at once (the app restarting): the front end's 502 at 230 s leaves the
	# probe running, and asking again would start a second one.
	for attempt in $(seq 1 18); do
		answer="$(curl -sS -m 240 -o "${out}" -w '%{http_code} %{time_total}' -X POST "https://${host}/api/probe?stamp=${RUN_STAMP}" -H @"${hdr}" || true)"
		status="${answer%% *}"
		secs="${answer##* }"
		case "${status}" in
		404 | 409) sleep 10 && continue ;;
		502 | 503 | 504 | 000) [ "${secs%%.*}" -lt 30 ] && sleep 10 && continue ;;
		esac
		break
	done
	log "the function answered ${status} after ${secs} s"
	tail -3 "${out}" >&2 || true
	rm -f "${hdr}" "${out}"
	RUN_FILES=""
	# A 200 is a probe that uploaded its report, and a gateway's answer that took its time one that may still run. A 500
	# is a probe that ended without its report (Linux: the upload failed, or it was stopped at 220 s; Windows: the
	# function failed), any other answer one that never started: no report will come (cleanup removes the settings and
	# the uploads).
	case "${status}" in
	200) ;;
	502 | 503 | 504 | 000) [ "${secs%%.*}" -ge 30 ] || die "${2}: the function app did not come up (${status}): no probe ran" ;;
	500) die "${2}: the function answered 500: the probe ended without its report (its output above)" ;;
	*) die "${2}: the function answered ${status}: no probe ran" ;;
	esac
	# The settings stay until the report is in (wait_result): removing them restarts the app, which would stop a probe
	# still running behind the front end's 502 (a Windows probe has the 5 minutes of functionTimeout).
}

ml_up() {
	az extension show -n ml >/dev/null 2>&1 || az extension add -n ml -y >/dev/null
	if ! az ml workspace show -g "${LAB_RG}" -n "${MLW}" >/dev/null 2>&1; then
		log "Azure ML workspace ${MLW} (it makes its own storage, key vault and insights)"
		quiet az ml workspace create -g "${LAB_RG}" -n "${MLW}" -l "${LAB_LOCATION}" --tags $(tags ml)
	fi
	if ! az ml compute show -g "${LAB_RG}" -w "${MLW}" -n "${MLCLUSTER}" >/dev/null 2>&1; then
		log "compute cluster ${MLCLUSTER} (0..1 nodes): system-assigned and ${UAMI}"
		quiet az ml compute create -g "${LAB_RG}" -w "${MLW}" -n "${MLCLUSTER}" --type AmlCompute --size "${LAB_ML_SIZE}" \
			--min-instances 0 --max-instances 1 --idle-time-before-scale-down 120 \
			--identity-type SystemAssigned,UserAssigned --user-assigned-identities "$(uami_id)"
	fi
	grant "${MLW}/computes/${MLCLUSTER}"
	if ! az ml compute show -g "${LAB_RG}" -w "${MLW}" -n "${MLCI}" >/dev/null 2>&1; then
		log "compute instance ${MLCI}: system-assigned and ${UAMI} (stopped once made)"
		quiet az ml compute create -g "${LAB_RG}" -w "${MLW}" -n "${MLCI}" --type ComputeInstance --size "${LAB_ML_SIZE}" \
			--identity-type SystemAssigned,UserAssigned --user-assigned-identities "$(uami_id)"
	fi
	grant "${MLW}/computes/${MLCI}"
}
# A stopped compute instance still bills its disk, public address and load balancer (Microsoft): `stop` deletes it,
# `start` makes it again (~5 min). The cluster at 0 nodes costs nothing.
ml_start() { ml_up; }
ml_stop() {
	if az ml compute show -g "${LAB_RG}" -w "${MLW}" -n "${MLCI}" >/dev/null 2>&1; then
		quiet az ml compute delete -g "${LAB_RG}" -w "${MLW}" -n "${MLCI}" --yes
	fi
}
ml_down() { az ml workspace delete -g "${LAB_RG}" -n "${MLW}" --all-resources --permanently-delete --yes 2>/dev/null || true; }
ml_run() { # ML_TARGET=instance runs on the compute instance (started for it), else on the cluster
	local target="${MLCLUSTER}" yml
	if [ "${ML_TARGET:-cluster}" = instance ]; then
		target="${MLCI}"
		az ml compute show -g "${LAB_RG}" -w "${MLW}" -n "${MLCI}" --query state -o tsv 2>/dev/null | grep -qi running || ml_up
	fi
	yml="$(mktemp -d)/job.yml"
	{
		echo 'command: >-'
		echo '  bash -c '"'"'curl -fsSL "$PROBE_URL" -o /tmp/probe.sh && bash /tmp/probe.sh'"'"
		echo 'environment:'
		echo '  image: mcr.microsoft.com/azureml/openmpi4.1.0-ubuntu22.04:latest'
		echo "compute: azureml:${target}"
		echo 'identity:'
		echo '  type: managed'
		echo 'environment_variables:'
		probe_exports "ml-${ML_TARGET:-cluster}" | while IFS='=' read -r k v; do printf '  %s: "%s"\n' "${k}" "${v}"; done
	} >"${yml}"
	log "probe as an Azure ML command job on ${target}"
	quiet az ml job create -g "${LAB_RG}" -w "${MLW}" -f "${yml}"
}

# Service Fabric: a managed cluster of the Basic SKU (three nodes) costs while it exists: `stop` deletes it. The probe is
# an application whose service runs with the lab's user-assigned identity (servicefabric/: Microsoft's managed cluster
# form), deployed through ARM; its parameters change per run, so each run is an upgrade that restarts the probe. The
# first application with an identity makes the cluster set up its token service: 15 to 45 minutes (Microsoft's figure).
SF_RP_APP_ID="74cb6831-0dbb-4be1-8206-fd4df301cdc2" # Azure Service Fabric Resource Provider
sf_cert_dir() { echo "${HERE}/.sf"; }
servicefabric_up() {
	if ! exists "$(rid Microsoft.ServiceFabric/managedClusters/${SF})"; then
		local d thumb
		d="$(sf_cert_dir)"
		mkdir -p "${d}"
		chmod 700 "${d}"
		if [ ! -f "${d}/client.pem" ]; then
			openssl req -x509 -newkey rsa:2048 -nodes -days 365 -subj "/CN=${LAB_PREFIX}-sf-client" \
				-keyout "${d}/client.key" -out "${d}/client.crt" >/dev/null 2>&1
			cat "${d}/client.key" "${d}/client.crt" >"${d}/client.pem"
			chmod 600 "${d}"/*
		fi
		thumb="$(openssl x509 -in "${d}/client.crt" -noout -fingerprint -sha1 | cut -d= -f2 | tr -d ':')"
		log "Service Fabric managed cluster ${SF} (Basic, 3 x ${LAB_SF_VM_SIZE}; ~20 min)"
		quiet az sf managed-cluster create -g "${LAB_RG}" -c "${SF}" -l "${LAB_LOCATION}" --sku Basic \
			--cert-thumbprint "${thumb}" --cert-is-admin --admin-password "$(openssl rand -base64 24)" --tags $(tags servicefabric)
	fi
	if ! az sf managed-node-type show -g "${LAB_RG}" -c "${SF}" -n nt1 >/dev/null 2>&1; then
		log "node type nt1 (3 x ${LAB_SF_VM_SIZE})"
		# A Gen2 image: the v7 sizes take no other.
		quiet az sf managed-node-type create -g "${LAB_RG}" -c "${SF}" -n nt1 --instance-count 3 --primary \
			--vm-size "${LAB_SF_VM_SIZE}" --vm-image-publisher MicrosoftWindowsServer --vm-image-offer WindowsServer \
			--vm-image-sku 2022-datacenter-azure-edition --vm-image-version latest
	fi
	# The cluster's resource provider assigns the lab's identity to the application: Managed Identity Operator on it
	# (made by the owner on 2026-12-14; it lasts as long as the identity). A guest may not read the directory.
	local rp
	rp="${LAB_SF_RP_OBJECT_ID:-$(az ad sp show --id "${SF_RP_APP_ID}" --query id -o tsv 2>/dev/null || true)}"
	if [ -n "${rp}" ]; then
		az role assignment create --assignee-object-id "${rp}" --assignee-principal-type ServicePrincipal \
			--role "Managed Identity Operator" --scope "$(uami_id)" >/dev/null 2>&1 ||
			log "could not grant the Service Fabric resource provider Managed Identity Operator on ${UAMI} (present already?)"
	else
		log "the Service Fabric resource provider not found in the directory (LAB_SF_RP_OBJECT_ID): its role on ${UAMI} assumed"
	fi
}
servicefabric_start() { servicefabric_up; }
servicefabric_stop() { servicefabric_down; }
servicefabric_down() {
	if exists "$(rid Microsoft.ServiceFabric/managedClusters/${SF})"; then
		quiet az sf managed-cluster delete -g "${LAB_RG}" -c "${SF}" # its node group (SFC_...) goes with it
	fi
}
servicefabric_run() {
	local pkg params
	pkg="$(mktemp -d)/labprobe.sfpkg"
	(cd "${HERE}/servicefabric" && zip -qr "${pkg}" ApplicationManifest.xml ProbePkg)
	upload "${pkg}" "${RUN_STAMP}/labprobe.sfpkg"
	params="$(probe_exports servicefabric | grep -v '^PROBE_PLATFORM=' | python3 -c 'import json,sys; d=dict(l.rstrip("\n").split("=",1) for l in sys.stdin); d["RUN"]=sys.argv[1]; print(json.dumps(d))' "${RUN_STAMP}")"
	log "probe as a Service Fabric application (the first one with an identity waits for the cluster's token service)"
	quiet az deployment group create -g "${LAB_RG}" -n "labprobe-${RUN_STAMP}" --template-file "${HERE}/servicefabric/app.json" \
		--parameters clusterName="${SF}" packageUrl="$(sas artifacts "${RUN_STAMP}/labprobe.sfpkg" r)" identityName="${UAMI}" probe="${params}"
	LAB_RUN_TIMEOUT="${LAB_SF_RUN_TIMEOUT:-3600}"
}

cloudshell_up() { :; }
cloudshell_start() { :; }
cloudshell_stop() { :; }
cloudshell_down() { :; }
cloudshell_run() {
	log "paste into your Cloud Shell (bash):"
	probe_exports cloudshell | sed "s/^\\([^=]*\\)=\\(.*\\)$/export \\1='\\2'/"
	echo "curl -fsSL \"\$PROBE_URL\" -o /tmp/probe.sh && bash /tmp/probe.sh"
}

# ------------------------------------------------------------------ the probe's inputs
# Uploaded once per run: the probe scripts, and the extension and the CLI when given; read through SAS URLs that last
# two hours. One result blob per run, written by the probe.
RUN_STAMP="$(date -u +%Y%m%dT%H%M%SZ)"
sas() { # $1 = container, $2 = blob, $3 = permissions
	az storage blob generate-sas -c "$1" -n "$2" --permissions "$3" \
		--expiry "$(date -u -v+2H +%Y-%m-%dT%H:%MZ 2>/dev/null || date -u -d '+2 hours' +%Y-%m-%dT%H:%MZ)" --https-only --full-uri -o tsv
}
upload() { # $1 = local file, $2 = blob name
	quiet az storage blob upload -c artifacts -n "$2" -f "$1" --overwrite
}
# The serverless database pauses when idle; a probe that meets it resuming spends its time (a function's whole request
# window) waiting for it. Woken first, as yourself.
wake_db() {
	local try err
	if [ ! -x "${LAB_DUCKDB}" ]; then
		log "no DuckDB CLI at ${LAB_DUCKDB}: the database is not woken first (a paused one costs the probe its first minute)"
		return 0
	fi
	err="$(mktemp)"
	for try in 1 2 3 4 5 6; do
		if (sql "SELECT 1") 2>"${err}"; then
			rm -f "${err}"
			return 0
		fi
		grep -q 40613 "${err}" || break
		log "the database is resuming; again in 20 s (${try}/6)"
		sleep 20
	done
	cat "${err}" >&2
	rm -f "${err}"
	die "the lab database did not answer"
}
prepare_run() { # $1 = component; sets PROBE_* for probe_exports
	[ "$1" = cloudshell ] || wake_db
	storage_env
	local os=linux script=probe.sh
	case "$1" in functions-windows | servicefabric) os=windows script=probe.ps1 ;; esac
	RUN_UPLOADS="${RUN_STAMP}"
	upload "${HERE}/${script}" "${RUN_STAMP}/${script}"
	PROBE_URL="$(sas artifacts "${RUN_STAMP}/${script}" r)"
	RESULT_BLOB="${1}/${RUN_STAMP}.txt"
	RESULT_URL="$(sas results "${RESULT_BLOB}" cw)"
	EXT_URL="" CLI_URL="" SQL_URL=""
	local ext="${OPT_EXTENSION:-${ROOT}/scripts/azure/lab-096/artifacts/${os}/mssql.duckdb_extension}"
	local cli="${OPT_CLI:-${ROOT}/scripts/azure/lab-096/artifacts/${os}/duckdb$([ "${os}" = windows ] && echo .exe)}"
	if [ -f "${ext}" ] && [ -f "${cli}" ]; then
		upload "${ext}" "${RUN_STAMP}/mssql.duckdb_extension"
		upload "${cli}" "${RUN_STAMP}/duckdb-cli"
		EXT_URL="$(sas artifacts "${RUN_STAMP}/mssql.duckdb_extension" r)"
		CLI_URL="$(sas artifacts "${RUN_STAMP}/duckdb-cli" r)"
	else
		log "no ${os} extension and CLI (lab.sh artifacts <run-id> ${os}, or --extension / --cli): the endpoints alone"
	fi
	if [ -n "${OPT_SQL:-}" ]; then
		upload "${OPT_SQL}" "${RUN_STAMP}/probe.sql"
		SQL_URL="$(sas artifacts "${RUN_STAMP}/probe.sql" r)"
	fi
}
probe_exports() { # $1 = platform: KEY=value lines
	printf '%s\n' "PROBE_PLATFORM=$1" "PROBE_URL=${PROBE_URL}" "RESULT_URL=${RESULT_URL}" \
		"SQL_SERVER=${SQLSRV}.database.windows.net" "SQL_DATABASE=${SQLDB}" "UAMI_CLIENT_ID=$(uami_client)"
	[ -n "${EXT_URL}" ] && printf '%s\n' "EXT_URL=${EXT_URL}" "CLI_URL=${CLI_URL}"
	[ -n "${SQL_URL}" ] && printf '%s\n' "SQL_URL=${SQL_URL}"
	return 0
}
wait_result() {
	local waited=0
	log "waiting for the report (results/${RESULT_BLOB}, up to ${LAB_RUN_TIMEOUT} s)"
	while [ "${waited}" -lt "${LAB_RUN_TIMEOUT}" ]; do
		if [ "$(az storage blob exists -c results -n "${RESULT_BLOB}" --query exists -o tsv)" = true ]; then
			local f
			f="$(mktemp)"
			az storage blob download -c results -n "${RESULT_BLOB}" -f "${f}" -o none
			cat "${f}"
			rm -f "${f}"
			# The run's uploads (the CLI and the extension: ~200 MB) are not kept; the report is. A function app's
			# settings go now, when its probe is done.
			az storage blob delete-batch -s artifacts --pattern "${RUN_STAMP}/*" -o none 2>/dev/null || true
			RUN_UPLOADS=""
			# shellcheck disable=SC2086
			if [ -z "${RUN_APP}" ] ||
				quiet az functionapp config appsettings delete -g "${LAB_RG}" -n "${RUN_APP}" --setting-names ${PROBE_SETTING_NAMES}; then
				RUN_APP=""
			else
				log "the run's settings on ${RUN_APP} were not removed (again on the way out)"
			fi
			return 0
		fi
		sleep 10
		waited=$((waited + 10))
	done
	die "no report after ${LAB_RUN_TIMEOUT} s (the run's uploads and settings removed; a late report stays in results/${RESULT_BLOB})"
}

# ------------------------------------------------------------------ status, artifacts
status() {
	log "resource group ${LAB_RG}"
	az resource list -g "${LAB_RG}" --query "[].{name:name, type:type}" -o table
	for v in "${VM}" "${ARCVM}"; do
		az vm get-instance-view -g "${LAB_RG}" -n "${v}" --query "{vm:name, power:instanceView.statuses[1].displayStatus}" -o tsv 2>/dev/null || true
	done
	az aks show -g "${LAB_RG}" -n "${AKS}" --query "{aks:name, power:powerState.code}" -o tsv 2>/dev/null || true
	az ml compute list -g "${LAB_RG}" -w "${MLW}" --query "[].{ml:name, state:state}" -o tsv 2>/dev/null || true
	# AKS and Service Fabric keep their nodes in groups of their own, outside this group's budget.
	az group list --query "[?starts_with(name, 'MC_${LAB_RG}') || starts_with(name, 'SFC_')].{outside_the_lab_group:name}" -o tsv 2>/dev/null || true
	az rest --method get --url "https://management.azure.com/subscriptions/${SUB_ID}/resourceGroups/${LAB_RG}/providers/Microsoft.Consumption/budgets?api-version=2023-05-01" \
		--query "value[].{budget:name, amount:properties.amount, spent:properties.currentSpend.amount, unit:properties.currentSpend.unit}" -o tsv 2>/dev/null || true
}
artifacts() { # $1 = a CI run's id, $2 = linux | windows
	need gh
	local os="${2:-linux}" dir="${HERE}/artifacts/${2:-linux}" ext cli
	case "${os}" in
	linux) ext=mssql-extension-linux_amd64 cli=duckdb-cli-linux_amd64 ;;
	windows) ext=mssql-extension-windows_amd64_msvc cli=duckdb-cli-windows_amd64_msvc ;;
	*) die "artifacts: linux or windows" ;;
	esac
	rm -rf "${dir}"
	mkdir -p "${dir}"
	gh run download "$1" -R hugr-lab/mssql-extension -n "${ext}" -n "${cli}" -D "${dir}"
	find "${dir}" -type f \( -name 'mssql.duckdb_extension' -o -name 'duckdb' -o -name 'duckdb.exe' \) -exec mv {} "${dir}/" \;
	chmod +x "${dir}/duckdb" 2>/dev/null || true
	ls -l "${dir}"
}

# ------------------------------------------------------------------ main
expand() {
	local out=()
	for c in "$@"; do
		if [ "${c}" = all ]; then out+=(${ALL_COMPONENTS}); else out+=("${c}"); fi
	done
	for c in "${out[@]}"; do
		case " ${ALL_COMPONENTS} " in *" ${c} "*) ;; *) die "unknown component ${c} (${ALL_COMPONENTS})" ;; esac
	done
	printf '%s\n' "${out[@]}"
}
fn() { echo "${1//-/_}_$2"; }

cmd="${1:-}"
[ -n "${cmd}" ] || {
	sed -n '2,32p' "$0"
	exit 1
}
shift
case "${cmd}" in
up)
	comps="$(expand "$@")" || exit 1
	base_up
	for c in ${comps}; do "$(fn "${c}" up)"; done
	;;
start | stop)
	comps="$(expand "$@")" || exit 1
	failed=0
	for c in ${comps}; do
		log "${cmd} ${c}"
		("$(fn "${c}" "${cmd}")") || {
			log "${cmd} ${c} FAILED (does it exist? lab.sh status)"
			failed=1
		}
	done
	[ "${cmd}" = start ] || client_rules_down
	exit "${failed}"
	;;
down)
	if [ "${1:-}" = base ]; then
		for c in ${ALL_COMPONENTS}; do "$(fn "${c}" down)"; done
		base_down
	else
		comps="$(expand "$@")" || exit 1
		for c in ${comps}; do
			log "down ${c}"
			("$(fn "${c}" down)") || log "down ${c} FAILED"
		done
		az network vnet delete -g "${LAB_RG}" -n "${VNET}" 2>/dev/null || true
		client_rules_down
	fi
	;;
status) status ;;
artifacts) artifacts "$@" ;;
sql) sql "$1" ;;
grant) grant "$1" ;;
run)
	component="${1:?run <component>}"
	[ "${component}" != all ] || die "run takes one component"
	shift
	OPT_EXTENSION="" OPT_CLI="" OPT_SQL=""
	while [ $# -gt 0 ]; do
		case "$1" in
		--extension) OPT_EXTENSION="$2" && shift 2 ;;
		--cli) OPT_CLI="$2" && shift 2 ;;
		--sql) OPT_SQL="$2" && shift 2 ;;
		*) die "run: unknown option $1" ;;
		esac
	done
	expand "${component}" >/dev/null || exit 1
	prepare_run "${component}"
	"$(fn "${component}" run)"
	# cloudshell's paste reads the uploads: this script waits for its report as for any other, and deletes them then.
	[ "${component}" != cloudshell ] || log "waiting while you paste: the uploads go once the report is in, or with this script"
	wait_result
	;;
*) die "unknown command ${cmd}" ;;
esac
