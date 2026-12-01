#!/usr/bin/env python3
"""Poll this Actions run until the aura producer has uploaded its artifact.

Same contract as the former issue-farm heredoc (#4819 / #5650): 20s poll,
deadline from AURA_WAIT_MINUTES (default 40), retry HTTP and URL errors,
fail when the producer is skipped or ends in failure, cancelled,
timed_out, or startup_failure.
Needs actions: read (GH_TOKEN) plus GITHUB_REPOSITORY and GITHUB_RUN_ID.

AURA_WAIT_JOB defaults to aura-bin. AURA_WAIT_ARTIFACT defaults to
aura-compiler. AURA_WAIT_MINUTES defaults to 40. The arm64 producer
(#5564) sets the job and the artifact, and waits longer than 40:
that build's own budget is 90 minutes.
"""

from __future__ import annotations

import json
import os
import time
import urllib.error
import urllib.request


def main() -> None:
    repo = os.environ["GITHUB_REPOSITORY"]
    run_id = os.environ["GITHUB_RUN_ID"]
    token = os.environ["GH_TOKEN"]
    job_name = os.environ.get("AURA_WAIT_JOB", "aura-bin")
    artifact_name = os.environ.get("AURA_WAIT_ARTIFACT", "aura-compiler")
    wait_minutes = int(os.environ.get("AURA_WAIT_MINUTES", "40"))
    headers = {
        "Authorization": f"Bearer {token}",
        "Accept": "application/vnd.github+json",
        "X-GitHub-Api-Version": "2022-11-28",
        "User-Agent": "aura-ci",
    }
    jobs_url = f"https://api.github.com/repos/{repo}/actions/runs/{run_id}/jobs?per_page=100"
    arts_url = f"https://api.github.com/repos/{repo}/actions/runs/{run_id}/artifacts?per_page=100"
    deadline = time.time() + wait_minutes * 60

    def fetch(url: str) -> dict:
        req = urllib.request.Request(url, headers=headers)
        with urllib.request.urlopen(req, timeout=60) as resp:
            return json.load(resp)

    while True:
        try:
            payload = fetch(jobs_url)
            jobs = [j for j in payload.get("jobs", []) if j.get("name") == job_name]
            if not jobs:
                print(f"{job_name} not listed yet", flush=True)
            else:
                job = jobs[-1]
                conclusion = job.get("conclusion") or ""
                status = job.get("status") or ""
                print(f"{job_name} status={status} conclusion={conclusion or '-'}", flush=True)
                if conclusion in ("failure", "cancelled", "timed_out", "startup_failure"):
                    raise SystemExit(f"{job_name} {conclusion}")
                if conclusion == "skipped":
                    raise SystemExit(f"{job_name} skipped")
                if status == "completed" and conclusion == "success":
                    arts = fetch(arts_url).get("artifacts", [])
                    ready = any(a.get("name") == artifact_name and not a.get("expired") for a in arts)
                    if ready:
                        print(f"{artifact_name} artifact ready", flush=True)
                        break
                    print(f"{job_name} succeeded; artifact not listed yet", flush=True)
        except urllib.error.HTTPError as exc:
            if exc.code in (401, 403):
                raise SystemExit(
                    f"waiting for {job_name} failed: HTTP {exc.code} (this job needs actions: read)"
                ) from exc
            print(f"list jobs HTTP {exc.code}; retrying", flush=True)
        except urllib.error.URLError as exc:
            print(f"list jobs error: {exc.reason}; retrying", flush=True)
        except OSError as exc:
            # RemoteDisconnected / connection resets surface as OSError, not
            # URLError; a transient API blip must not fail the AOT job.
            print(f"list jobs network error: {exc}; retrying", flush=True)
        if time.time() > deadline:
            raise SystemExit(f"timed out waiting for {job_name}")
        time.sleep(20)


if __name__ == "__main__":
    main()
