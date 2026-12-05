from __future__ import annotations

import json
import os
import re
import subprocess
from pathlib import Path
from urllib.parse import urlencode

MATRIX = ".github/workflows/release-validation.yml"
CHECKS = ".github/workflows/checks.yml"
FAILED = {"cancelled", "failure", "timed_out"}
RUNNER_ACQUISITION = "The job was not acquired by Runner of type hosted even after multiple attempts"
JOB_TIMEOUT = "The job has exceeded the maximum execution time of "
BROWSER_INSTALL = "Install Chromium and WebKit"
MATRIX_GATE = "Require every engine and platform to pass"


def github(path, *, method="GET", paginate=False):
    command = ["gh", "api", "--method", method, path]
    if paginate:
        command.extend(["--paginate", "--slurp"])
    result = subprocess.check_output(command, text=True)
    return json.loads(result) if result.strip() else None


def failed_steps(job):
    return [step["name"] for step in job["steps"] if step["conclusion"] in FAILED]


def failure_signature(workflow, job):
    if job["status"] != "completed" or job["conclusion"] not in FAILED:
        return None
    if (workflow == MATRIX and re.fullmatch(r"build / UE \d+\.\d+ / Mac", job["name"])
            and any(label.startswith("macos-") for label in job["labels"])
            and not job["runner_id"] and not job["steps"]):
        return RUNNER_ACQUISITION
    if (workflow == CHECKS and job["name"] == "Panel behaviour tests"
            and job["conclusion"] in {"cancelled", "timed_out"}
            and failed_steps(job) == [BROWSER_INSTALL]
            and any(step["name"] == BROWSER_INSTALL and step["conclusion"] in {"cancelled", "timed_out"}
                    for step in job["steps"])):
        return JOB_TIMEOUT
    return None


def annotation_confirms(signature, annotations):
    for annotation in annotations:
        if annotation["annotation_level"] != "failure":
            continue
        message = annotation["message"]
        if signature == RUNNER_ACQUISITION and message == signature:
            return True
        if signature == JOB_TIMEOUT and message.startswith(signature):
            return True
    return False


def is_matrix_gate(workflow, job):
    return (workflow == MATRIX and job["name"] == "Required CI"
            and job["conclusion"] == "failure" and failed_steps(job) == [MATRIX_GATE])


def current_pull_request(root, run, api):
    head = run["head_repository"]
    branch = run["head_branch"]
    query = urlencode({"state": "open", "head": f"{head['owner']['login']}:{branch}", "per_page": 100})
    associated_prs = {pr["number"] for pr in run.get("pull_requests", [])}
    matches = [
        pr for page in api(f"{root}/pulls?{query}", paginate=True) for pr in page
        if pr["state"] == "open"
        and (not associated_prs or pr["number"] in associated_prs)
        and (pr["head"]["repo"] or {}).get("id") == head["id"]
        and pr["head"]["ref"] == branch
        and pr["head"]["sha"] == run["head_sha"]
    ]
    return matches[0]["number"] if len(matches) == 1 else None


def retry(repository, run, api=github):
    workflow = run["path"]
    if (workflow not in {MATRIX, CHECKS} or run["event"] != "pull_request"
            or run["status"] != "completed" or run["conclusion"] not in FAILED
            or run["run_attempt"] != 1 or not run["head_repository"]):
        return

    root = f"repos/{repository}"
    run_path = f"{root}/actions/runs/{run['id']}"
    candidates = []
    other_failures = False
    pages = api(f"{run_path}/attempts/1/jobs?per_page=100", paginate=True)
    for job in (job for page in pages for job in page["jobs"]):
        if job["conclusion"] in {"success", "skipped"} or is_matrix_gate(workflow, job):
            continue
        signature = failure_signature(workflow, job)
        if signature:
            annotation_path = f"{root}/check-runs/{job['id']}/annotations?per_page=100"
            annotations = (item for page in api(annotation_path, paginate=True) for item in page)
            if annotation_confirms(signature, annotations):
                candidates.append(job["id"])
                continue
        other_failures = True

    if not candidates:
        print("No confirmed infrastructure failures.")
        return

    pull_number = current_pull_request(root, run, api)
    if pull_number is None:
        print("No unique open PR at the original commit.")
        return
    current_run = api(run_path)
    if (current_run["status"] != "completed" or current_run["run_attempt"] != 1
            or current_run["head_sha"] != run["head_sha"]):
        print("The original attempt is no longer current.")
        return

    # GitHub can rerun one job or all failed jobs in a single attempt.
    if len(candidates) > 1 and not other_failures:
        api(f"{run_path}/rerun-failed-jobs", method="POST")
        print(f"Queued a rerun of the failed jobs for PR #{pull_number}.")
    else:
        job_id = candidates[0]
        api(f"{root}/actions/jobs/{job_id}/rerun", method="POST")
        print(f"Queued a rerun of job {job_id} for PR #{pull_number}.")
        if len(candidates) > 1:
            print("Other infrastructure failures remain alongside unrelated failures.")


if __name__ == "__main__":
    event = json.loads(Path(os.environ["GITHUB_EVENT_PATH"]).read_text(encoding="utf-8"))
    retry(os.environ["GITHUB_REPOSITORY"], event["workflow_run"])
