# Spec 096's lab: an HTTP function that runs probe.sh in the function's own process environment (Linux, Flex
# Consumption): the identity variables the platform gives it, its endpoint's answers, an ATTACH with that token.
#
# The run's values (PROBE_URL, RESULT_URL, SQL_SERVER, EXT_URL, CLI_URL, SQL_URL, ...) are app settings, written by
# `lab.sh run` and removed after it (issue #791): nothing of a request is used but the run's stamp, which is only
# compared with PROBE_URL, so a request that reaches an instance started before the settings changed is told to try
# again. Whoever holds the function key starts the probe lab.sh configured, against the server it named, and nothing
# else; between runs there is nothing to start.
import os
import subprocess

import azure.functions as func

app = func.FunctionApp(http_auth_level=func.AuthLevel.FUNCTION)


@app.route(route="probe", methods=["POST"])
def probe(req: func.HttpRequest) -> func.HttpResponse:
    url = os.environ.get("PROBE_URL", "")
    if not url:
        return func.HttpResponse("no run configured (lab.sh run sets one)", status_code=404)
    stamp = req.params.get("stamp", "")
    if not stamp or f"/{stamp}/" not in url:
        return func.HttpResponse("this run's settings are not applied here yet", status_code=409)
    if not url.startswith(os.environ.get("LAB_ARTIFACTS", "https://invalid/")):
        return func.HttpResponse("PROBE_URL is not in the lab storage account", status_code=400)
    script = 'curl -fsSL "$PROBE_URL" -o /tmp/probe.sh && bash /tmp/probe.sh'
    # probe.sh ends with the report's upload: a status other than 0 is a probe that left no report (or none that ran),
    # answered 500 so that lab.sh stops waiting for one; so is a probe stopped at 220 s (the front end's 230 s).
    try:
        done = subprocess.run(["bash", "-c", script], env=dict(os.environ), capture_output=True, text=True, timeout=220)
    except subprocess.TimeoutExpired:
        return func.HttpResponse("the probe was stopped at 220 s: no report", status_code=500, mimetype="text/plain")
    status = 200 if done.returncode == 0 else 500
    return func.HttpResponse(done.stdout[-4000:] + done.stderr[-2000:], status_code=status, mimetype="text/plain")
