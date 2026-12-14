# Spec 096's lab: an HTTP function that runs probe.sh in the function's own process environment (Linux, Flex
# Consumption): the identity variables the platform gives it, its endpoint's answers, an ATTACH with that token.
import os
import subprocess

import azure.functions as func

app = func.FunctionApp(http_auth_level=func.AuthLevel.FUNCTION)

KEYS = ("PROBE_PLATFORM", "PROBE_URL", "RESULT_URL", "SQL_SERVER", "SQL_DATABASE", "UAMI_CLIENT_ID", "EXT_URL",
        "CLI_URL", "SQL_URL", "PROBE_RESOURCE")


@app.route(route="probe", methods=["POST"])
def probe(req: func.HttpRequest) -> func.HttpResponse:
    params = req.get_json()
    env = {k: v for k, v in os.environ.items() if k not in KEYS}
    env.update({k: str(params[k]) for k in KEYS if params.get(k)})
    # Only the lab's own storage account (LAB_ARTIFACTS, an app setting): the function key alone runs nothing else.
    if not env.get("PROBE_URL", "").startswith(os.environ.get("LAB_ARTIFACTS", "https://invalid/")):
        return func.HttpResponse("PROBE_URL is not in the lab storage account", status_code=400)
    script = 'curl -fsSL "$PROBE_URL" -o /tmp/probe.sh && bash /tmp/probe.sh'
    done = subprocess.run(["bash", "-c", script], env=env, capture_output=True, text=True, timeout=220)
    return func.HttpResponse(done.stdout[-4000:] + done.stderr[-2000:], status_code=200, mimetype="text/plain")
