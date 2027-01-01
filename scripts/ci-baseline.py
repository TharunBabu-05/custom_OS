"""Record the hosted verification verdict for an exact OurOS revision."""
import argparse
import json
from pathlib import Path
import re
import subprocess
from urllib.request import urlopen


REQUIRED = {"documentation-evidence", "linux-native", "windows-fixtures", "clang-sanitizers",
            "traces-performance-reproducibility", "release-summary", "performance-history"} | {
    f"release-target ({target})" for target in ("aarch64", "riscv64", "x86_64", "pi5")
} | {
    f"windows-qemu ({group})"
    for group in ("boot-platform", "storage", "userland", "userland-tools", "network", "kernel-memory", "kernel-sched")
}


def verdict(run, jobs, revision):
    problems = []
    if run.get("head_sha") != revision or run.get("path") != ".github/workflows/verify.yml":
        problems.append("Workflow identity differs from the requested revision")
    if run.get("status") != "completed" or run.get("conclusion") != "success":
        problems.append(f"Workflow status={run.get('status')} conclusion={run.get('conclusion')}")
    rows = {}
    for job in jobs:
        name = job["name"]
        if name in rows:
            problems.append(f"Duplicate job: {name}")
        rows[name] = {"status": job.get("status"), "conclusion": job.get("conclusion"),
                      "id": job.get("id"), "url": job.get("html_url"),
                      "failed_steps": [step["name"] for step in job.get("steps", [])
                                       if step.get("conclusion") == "failure"]}
    for name in sorted(REQUIRED):
        result = rows.get(name)
        if not result or result["status"] != "completed" or result["conclusion"] != "success":
            problems.append(f"{name}: {result['conclusion'] or result['status'] if result else 'missing'}")
    return {"revision": revision, "run_id": run.get("id"), "run_attempt": run.get("run_attempt"),
            "url": run.get("html_url"), "jobs": rows, "errors": problems,
            "verdict": "PASS" if not problems else "UNQUALIFIED"}


def get(url):
    with urlopen(url, timeout=30) as response:
        return json.load(response)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo", default="TharunBabu-05/custom_OS")
    parser.add_argument("--revision", default=subprocess.check_output(["git", "rev-parse", "HEAD"], text=True).strip())
    parser.add_argument("--run-id", type=int)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if not re.fullmatch(r"[0-9a-f]{40}", args.revision) or not re.fullmatch(r"[\w.-]+/[\w.-]+", args.repo):
        parser.error("A full commit SHA and owner/repository are required")
    base = f"https://api.github.com/repos/{args.repo}/actions"
    if args.run_id:
        run = get(f"{base}/runs/{args.run_id}")
    else:
        runs = get(f"{base}/workflows/verify.yml/runs?head_sha={args.revision}&per_page=100")["workflow_runs"]
        if not runs:
            parser.error("No hosted verification run for this revision")
        run = max(runs, key=lambda item: item["run_number"])
    jobs = get(f"{base}/runs/{run['id']}/attempts/{run['run_attempt']}/jobs?per_page=100")["jobs"]
    report = verdict(run, jobs, args.revision)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"{report['verdict']}: {report['url']}")
    for problem in report["errors"]:
        print(problem)
    return bool(report["errors"])


if __name__ == "__main__":
    raise SystemExit(main())
