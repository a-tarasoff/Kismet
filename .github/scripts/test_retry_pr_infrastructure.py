import unittest
from urllib.parse import parse_qs, urlsplit

from retry_pr_infrastructure import retry

REPO = "example/kismet"
ROOT = f"repos/{REPO}"
RUN = f"{ROOT}/actions/runs/42"
MATRIX = ".github/workflows/release-validation.yml"
CHECKS = ".github/workflows/checks.yml"
ACQUISITION = "The job was not acquired by Runner of type hosted even after multiple attempts"
TIMEOUT = "The job has exceeded the maximum execution time of 15m0s"


def step(name, conclusion):
    return {"name": name, "conclusion": conclusion}


def job(job_id, name, conclusion="cancelled", *, labels=(), runner_id=0, steps=()):
    return {
        "id": job_id,
        "name": name,
        "status": "completed",
        "conclusion": conclusion,
        "labels": list(labels),
        "runner_id": runner_id,
        "steps": list(steps),
    }


class InfrastructureRetryTests(unittest.TestCase):
    def setUp(self):
        self.run = {
            "id": 42,
            "path": MATRIX,
            "event": "pull_request",
            "status": "completed",
            "conclusion": "failure",
            "run_attempt": 1,
            "head_branch": "ci/retry",
            "head_sha": "a" * 40,
            "head_repository": {"id": 123, "owner": {"login": "example"}},
            "pull_requests": [],
        }
        self.current_run = self.run.copy()
        self.pull = {
            "number": 7,
            "state": "open",
            "head": {"ref": self.run["head_branch"], "sha": self.run["head_sha"], "repo": {"id": 123}},
        }
        self.pulls = [self.pull]
        self.jobs = []
        self.annotations = {}
        self.posts = []

    def api(self, endpoint, *, method="GET", paginate=False):
        if method == "POST":
            self.posts.append(endpoint)
            return None
        path = urlsplit(endpoint).path
        if path == f"{RUN}/attempts/1/jobs":
            self.assertTrue(paginate)
            return [{"jobs": self.jobs[:1]}, {"jobs": self.jobs[1:]}]
        if path.endswith("/annotations"):
            self.assertTrue(paginate)
            job_id = int(path.split("/")[-2])
            return [self.annotations.get(job_id, [])]
        if path == f"{ROOT}/pulls":
            self.assertTrue(paginate)
            query = parse_qs(urlsplit(endpoint).query)
            self.assertEqual(query["state"], ["open"])
            self.assertEqual(query["head"], [f"example:{self.run['head_branch']}"])
            return [self.pulls]
        if path == RUN:
            return self.current_run
        self.fail(f"Unexpected API request: {method} {endpoint}")

    def add_mac_failure(self, job_id=11, engine="5.8"):
        self.jobs.append(job(job_id, f"build / UE {engine} / Mac", labels=["macos-26"]))
        self.annotations[job_id] = [{"annotation_level": "failure", "message": ACQUISITION}]

    def add_panel_failure(self, failed_step, conclusion="cancelled"):
        self.run.update(path=CHECKS, conclusion=conclusion)
        self.current_run.update(self.run)
        self.jobs.append(job(21, "Panel behaviour tests", conclusion, runner_id=100, steps=[
            step(failed_step, conclusion),
        ]))
        self.annotations[21] = [{"annotation_level": "failure", "message": TIMEOUT}]

    def test_reruns_only_the_unassigned_macos_job(self):
        self.add_mac_failure()
        self.jobs.append(job(12, "build / UE 5.7 / Windows", "success"))
        retry(REPO, self.run, self.api)
        self.assertEqual(self.posts, [f"{ROOT}/actions/jobs/11/rerun"])

    def test_retries_multiple_macos_jobs_and_the_dependent_gate_in_one_attempt(self):
        self.add_mac_failure()
        self.add_mac_failure(13, "5.9")
        self.jobs.append(job(14, "Required CI", "failure", steps=[
            step("Require every engine and platform to pass", "failure"),
        ]))
        retry(REPO, self.run, self.api)
        self.assertEqual(self.posts, [f"{RUN}/rerun-failed-jobs"])

    def test_mixed_matrix_uses_targeted_retry_to_leave_compile_failure_alone(self):
        self.add_mac_failure()
        self.add_mac_failure(13, "5.9")
        self.jobs.append(job(15, "build / UE 5.7 / Mac", "failure", labels=["macos-26"],
                             runner_id=100, steps=[step("Compile and package Kismet", "failure")]))
        retry(REPO, self.run, self.api)
        self.assertEqual(self.posts, [f"{ROOT}/actions/jobs/11/rerun"])

    def test_compile_failure_alone_does_not_retry(self):
        self.add_mac_failure()
        self.jobs[0].update(conclusion="failure", runner_id=100, steps=[
            step("Compile and package Kismet", "failure"),
        ])
        retry(REPO, self.run, self.api)
        self.assertEqual(self.posts, [])

    def test_cancellation_without_runner_acquisition_annotation_does_not_retry(self):
        self.add_mac_failure()
        self.annotations.clear()
        retry(REPO, self.run, self.api)
        self.assertEqual(self.posts, [])

    def test_windows_runner_acquisition_failure_does_not_retry(self):
        self.add_mac_failure()
        self.jobs[0].update(name="build / UE 5.8 / Windows", labels=["windows-2022"])
        retry(REPO, self.run, self.api)
        self.assertEqual(self.posts, [])

    def test_reruns_playwright_install_timeout(self):
        self.add_panel_failure("Install Chromium and WebKit")
        self.jobs[0]["steps"].append(step("Run the panel tests", "skipped"))
        retry(REPO, self.run, self.api)
        self.assertEqual(self.posts, [f"{ROOT}/actions/jobs/21/rerun"])

    def test_panel_test_failure_does_not_retry_even_with_timeout_annotation(self):
        self.add_panel_failure("Run the panel tests", "failure")
        retry(REPO, self.run, self.api)
        self.assertEqual(self.posts, [])

    def test_browser_install_cancellation_without_timeout_does_not_retry(self):
        self.add_panel_failure("Install Chromium and WebKit")
        self.annotations[21] = [{"annotation_level": "failure", "message": "The operation was canceled."}]
        retry(REPO, self.run, self.api)
        self.assertEqual(self.posts, [])

    def test_new_pr_head_does_not_retry(self):
        self.add_mac_failure()
        self.pull["head"]["sha"] = "b" * 40
        retry(REPO, self.run, self.api)
        self.assertEqual(self.posts, [])

    def test_closed_pr_does_not_retry(self):
        self.add_mac_failure()
        self.pull["state"] = "closed"
        retry(REPO, self.run, self.api)
        self.assertEqual(self.posts, [])

    def test_rerun_since_completion_event_does_not_retry(self):
        self.add_mac_failure()
        self.current_run["run_attempt"] = 2
        retry(REPO, self.run, self.api)
        self.assertEqual(self.posts, [])

    def test_second_completion_attempt_does_not_retry(self):
        self.add_mac_failure()
        self.run["run_attempt"] = 2
        self.current_run.update(self.run)
        retry(REPO, self.run, self.api)
        self.assertEqual(self.posts, [])

    def test_unrelated_workflow_does_not_retry(self):
        self.add_mac_failure()
        self.run["path"] = ".github/workflows/release-candidate.yml"
        self.current_run.update(self.run)
        retry(REPO, self.run, self.api)
        self.assertEqual(self.posts, [])

    def test_ambiguous_open_prs_do_not_retry(self):
        self.add_mac_failure()
        self.pulls.append(dict(self.pull, number=8))
        retry(REPO, self.run, self.api)
        self.assertEqual(self.posts, [])

    def test_event_association_selects_the_matching_open_pr(self):
        self.add_mac_failure()
        self.pulls.append(dict(self.pull, number=8))
        self.run["pull_requests"] = [{"number": 7}]
        retry(REPO, self.run, self.api)
        self.assertEqual(self.posts, [f"{ROOT}/actions/jobs/11/rerun"])
