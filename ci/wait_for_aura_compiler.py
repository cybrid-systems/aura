#!/usr/bin/env python3
"""Poll this Actions run until aura-bin has uploaded the aura-compiler artifact.

Same contract as the former issue-farm heredoc (#4819 / #5650): 20s poll,
40 minute deadline, retry HTTP and URL errors, fail when aura-bin is
skipped or ends in failure, cancelled, timed_out, or startup_failure.
Needs actions: read (GH_TOKEN) plus GITHUB_REPOSITORY and GITHUB_RUN_ID.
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
    headers = {
        "Authorization": f"Bearer {token}",
        "Accept": "application/vnd.github+json",
        "X-GitHub-Api-Version": "2022-11-28",
        "User-Agent": "aura-ci",
    }
    jobs_url = f"https://api.github.com/repos/{repo}/actions/runs/{run_id}/jobs?per_page=100"
    arts_url = f"https://api.github.com/repos/{repo}/actions/runs/{run_id}/artifacts?per_page=100"
    deadline = time.time() + 40 * 60

    def fetch(url: str) -> dict:
        req = urllib.request.Request(url, headers=headers)
        with urllib.request.urlopen(req, timeout=60) as resp:
            return json.load(resp)

    while True:
        try:
            payload = fetch(jobs_url)
            jobs = [j for j in payload.get("jobs", []) if j.get("name") == "aura-bin"]
            if not jobs:
                print("aura-bin not listed yet", flush=True)
            else:
                job = jobs[-1]
                conclusion = job.get("conclusion") or ""
                status = job.get("status") or ""
                print(f"aura-bin status={status} conclusion={conclusion or '-'}", flush=True)
                if conclusion in ("failure", "cancelled", "timed_out", "startup_failure"):
                    raise SystemExit(f"aura-bin {conclusion}")
                if conclusion == "skipped":
                    raise SystemExit("aura-bin skipped")
                if status == "completed" and conclusion == "success":
                    arts = fetch(arts_url).get("artifacts", [])
                    ready = any(a.get("name") == "aura-compiler" and not a.get("expired") for a in arts)
                    if ready:
                        print("aura-compiler artifact ready", flush=True)
                        break
                    print("aura-bin succeeded; artifact not listed yet", flush=True)
        except urllib.error.HTTPError as exc:
            if exc.code in (401, 403):
                raise SystemExit(
                    f"waiting for aura-bin failed: HTTP {exc.code} (this job needs actions: read)"
                ) from exc
            print(f"list jobs HTTP {exc.code}; retrying", flush=True)
        except urllib.error.URLError as exc:
            print(f"list jobs error: {exc.reason}; retrying", flush=True)
        if time.time() > deadline:
            raise SystemExit("timed out waiting for aura-bin")
        time.sleep(20)


if __name__ == "__main__":
    main()
