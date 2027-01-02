"""Replay the repository's Windows workflow commands with local tools and artifacts.

The workflow is the source of the commands. This reader supports its literal
PowerShell blocks and current matrix conditions; unfamiliar syntax fails closed.
GitHub-hosted setup and artifact actions are represented by local prerequisites.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess


ROOT = Path(__file__).resolve().parents[1]
WORKFLOW = ROOT / ".github/workflows/verify.yml"
MATRICES = {"windows-qemu": ("group", ("boot-platform", "storage", "userland", "userland-tools", "network",
                                       "kernel-memory", "kernel-sched")),
            "release-target": ("target", ("aarch64", "riscv64", "x86_64", "pi5"))}


def workflow_steps(path):
    jobs = {}
    job = step = None
    lines = path.read_text(encoding="utf-8").splitlines()
    for index, line in enumerate(lines):
        if match := re.fullmatch(r"  ([\w-]+):", line):
            # Only job declarations after jobs: have steps.
            if "jobs:" in lines[:index]:
                job = jobs.setdefault(match[1], [])
                step = None
        elif job is not None and (match := re.fullmatch(r"      - (name|uses): (.+)", line)):
            step = {match[1]: match[2], "line": index + 1}
            job.append(step)
        elif step is not None and (match := re.fullmatch(r"        (run|if|shell|id|uses): (.+)", line)):
            key, value = match.groups()
            if key == "run" and value == "|":
                body = []
                for following in lines[index + 1:]:
                    if following and not following.startswith("          "):
                        break
                    body.append(following[10:])
                value = "\n".join(body).rstrip()
            step[key] = value
        elif step is not None and line in ("        env:", "        with:"):
            section = {}
            for following in lines[index + 1:]:
                if following and not following.startswith("          "):
                    break
                if match := re.fullmatch(r"          ([\w-]+): (.+)", following):
                    section[match[1]] = match[2]
            step[line.strip()[:-1]] = section
    return jobs


def selected(step, matrix, failed, outcomes, needs, fail_group):
    condition = step.get("if", "")
    if not condition:
        return not failed
    always = condition.startswith("always()")
    if failed and not always:
        return False
    for term in condition.split(" && "):
        if term == "always()":
            continue
        if term == "inputs.fail_group == matrix.group":
            if matrix.get("group") != fail_group:
                return False
        elif term == "inputs.linux_build == true":
            # Optional hosted Linux build is replayed directly with build-portable.py.
            return False
        elif match := re.fullmatch(r"matrix\.(\w+) == '([^']+)'", term):
            if matrix.get(match[1]) != match[2]:
                return False
        elif match := re.fullmatch(r"needs\.([\w-]+)\.result == 'success'", term):
            if needs.get(match[1], {}).get("result") != "success":
                return False
        elif term == "steps.windows-logs.outputs.artifact-url != ''":
            # A local replay has no hosted artifact URL.
            return False
        elif term == "startsWith(github.ref, 'refs/tags/v')":
            # Tag-triggered release publication runs only in hosted tag pipelines.
            return False
        else:
            raise ValueError(f"Unsupported workflow condition: {term}")
    return True


def expand(value, matrix, revision, outcomes, needs):
    def replace(match):
        expression = match[1].strip()
        if expression.startswith("matrix."):
            return matrix[expression.split(".")[1]]
        if expression == "github.sha":
            return revision
        if expression == "toJSON(needs)":
            return json.dumps(needs)
        if field := re.fullmatch(r"steps\.([\w-]+)\.outcome", expression):
            return outcomes.get(field[1], "skipped")
        raise ValueError(f"Unsupported workflow expression: {expression}")
    return re.sub(r"\$\{\{([^}]+)\}\}", replace, value)


def update_environment(path, environment):
    if path.exists():
        for line in path.read_text(encoding="utf-8-sig").splitlines():
            name, separator, value = line.partition("=")
            if not separator:
                raise ValueError(f"Unsupported environment record: {name}")
            environment[name] = value
        path.unlink()


def local_action(step, args, matrix, environment):
    action = step["uses"].split("@")[0]
    if action in ("actions/checkout", "msys2/setup-msys2"):
        return "local checkout and installed compiler"
    if action == "actions/download-artifact":
        fields = step["with"]
        if not args.artifacts:
            raise ValueError("--artifacts must identify the local workflow artifact directory")
        destination = ROOT / fields["path"]
        if "name" in fields:
            source = args.artifacts / fields["name"]
            if destination.exists() and any(destination.iterdir()):
                raise ValueError(f"Artifact destination is not empty: {destination}")
            shutil.copytree(source, destination, dirs_exist_ok=True)
        else:
            sources = sorted(args.artifacts.glob(fields["pattern"]))
            if not sources:
                raise ValueError(f"No local artifacts matching {fields['pattern']}")
            if destination.exists() and any(destination.iterdir()):
                raise ValueError(f"Artifact destination is not empty: {destination}")
            for source in sources:
                shutil.copytree(source, destination / source.name, dirs_exist_ok=True)
        return "copied local input artifacts"
    if action == "actions/upload-artifact":
        # Keep logs in the workspace; materialize the producer artifacts used
        # by subsequent local jobs with the same directory layout.
        if args.artifacts and args.job == "windows-fixtures":
            destination = args.artifacts / "windows-fixtures"
            destination.mkdir(parents=True, exist_ok=False)
            for name in ("fixtures.tar", "fixtures.sha256", "components.json"):
                shutil.copy2(ROOT / "build/ci-fixture" / name, destination / name)
        elif args.artifacts and args.job == "release-target":
            destination = args.artifacts / f"release-target-{matrix['target']}"
            destination.mkdir(parents=True, exist_ok=False)
            for name in (matrix["target"], "sdk") if matrix["target"] == "aarch64" else (matrix["target"],):
                source = ROOT / "build/release" / name
                if source.is_dir():
                    shutil.copytree(source, destination / "build/release" / name, dirs_exist_ok=True,
                                    ignore=shutil.ignore_patterns("tmp*"))
            if not (destination / "build/release" / matrix["target"]).is_dir():
                raise ValueError(f"Missing release artifact for {matrix['target']}")
        return "local artifact and log paths retained"
    raise ValueError(f"Unsupported action: {action}")


def replay(args, steps, matrix):
    revision = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip()
    dirty = bool(subprocess.check_output(["git", "status", "--porcelain"], cwd=ROOT))
    args.output.mkdir(parents=True, exist_ok=False)
    env = dict(os.environ, GITHUB_SHA=revision, GITHUB_RUN_ID=args.run_id,
               GITHUB_REPOSITORY="TharunBabu-05/custom_OS", GITHUB_ENV=str(args.output / "env.txt"),
               GITHUB_PATH=str(args.output / "path.txt"), GITHUB_STEP_SUMMARY=str(args.output / "summary.md"))
    for key, default in (("OUROS_HOST_CC", ".dist/host-gcc15/mingw64/bin/gcc.exe"),
                         ("OUROS_CLANG", ".dist/msys-clang/clang64/bin/clang.exe")):
        env[key] = str(Path(env.get(key, ROOT / default)).resolve())
    if args.offline:
        env["OUROS_OFFLINE"] = "1"
        env["PIP_NO_INDEX"] = "1"
        env["PIP_FIND_LINKS"] = str(ROOT / ".dist/python-wheels")
        env["PIP_DISABLE_PIP_VERSION_CHECK"] = "1"
    needs = json.loads(args.needs.read_text(encoding="utf-8-sig")) if args.needs else {}
    records, outcomes, failed = [], {}, False
    report = {"kind": "local-replay", "revision": revision, "working_tree_modified": dirty,
              "workflow_sha256": hashlib.sha256(WORKFLOW.read_bytes()).hexdigest(),
              "job": args.job, "matrix": matrix, "steps": records}
    for index, step in enumerate(steps, 1):
        name = step.get("name", step.get("uses"))
        if args.step and name not in args.step:
            continue
        record = {"name": name, "line": step["line"]}
        records.append(record)
        try:
            if not selected(step, matrix, failed, outcomes, needs, args.fail_group):
                record["result"] = "skipped"
            elif "uses" in step:
                record.update(result="success", detail=local_action(step, args, matrix, env))
            elif step.get("shell") == "msys2 {0}":
                # These workflow steps only locate already-installed tools.
                for key in ("OUROS_HOST_CC", "OUROS_CLANG"):
                    if key in step["run"] and not Path(env[key]).is_file():
                        raise ValueError(f"Missing local compiler: {env[key]}")
                record.update(result="success", detail="local compiler paths validated")
            else:
                command = expand(step["run"], matrix, revision, outcomes, needs)
                bash = step.get("shell") == "bash"
                if bash and os.name == "nt":
                    raise ValueError("Replay Linux-native steps inside a Linux/WSL checkout")
                script = args.output / f"{index:02d}{'.sh' if bash else '.ps1'}"
                log = script.with_suffix(".log")
                if bash:
                    script.write_text("set -euo pipefail\n" + command + "\n", encoding="utf-8")
                else:
                    script.write_text("$ErrorActionPreference = 'Stop'\n" + command +
                                      "\nif ($null -ne $LASTEXITCODE) { exit $LASTEXITCODE }\n", encoding="utf-8-sig")
                step_env = {**env, **{key: expand(value, matrix, revision, outcomes, needs)
                                      for key, value in step.get("env", {}).items()}}
                with log.open("wb") as stream:
                    launcher = ["bash", script] if bash else ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", script]
                    result = subprocess.run(launcher,
                                            cwd=ROOT, env=step_env, stdout=stream, stderr=subprocess.STDOUT)
                record.update(result="success" if result.returncode == 0 else "failure",
                              exit_code=result.returncode, log=log.name, script=script.name)
                update_environment(Path(env["GITHUB_ENV"]), env)
                path = Path(env["GITHUB_PATH"])
                if path.exists():
                    env["PATH"] = os.pathsep.join(path.read_text(encoding="utf-8-sig").splitlines() + [env["PATH"]])
                    path.unlink()
        except (OSError, ValueError, KeyError) as error:
            record.update(result="failure", error=str(error))
        failed |= record["result"] == "failure"
        if "id" in step:
            outcomes[step["id"]] = record["result"]
        print(f"{record['result'].upper()}: {name}", flush=True)
        report["result"] = "failure" if failed else "success"
        (args.output / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    if not records or not any(row["result"] != "skipped" for row in records):
        raise ValueError("No executable steps selected")
    return failed


def main():
    jobs = workflow_steps(WORKFLOW)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--job", choices=jobs)
    parser.add_argument("--matrix")
    parser.add_argument("--step", action="append", help="Replay only the named step; prerequisites must already exist")
    parser.add_argument("--output", type=Path)
    parser.add_argument("--artifacts", type=Path)
    parser.add_argument("--needs", type=Path, help="Job result map for local release-summary replay")
    parser.add_argument("--run-id", default="local-replay")
    parser.add_argument("--fail-group", default="none", choices=("none", *MATRICES["windows-qemu"][1]))
    parser.add_argument("--offline", action="store_true")
    parser.add_argument("--list", action="store_true")
    args = parser.parse_args()
    if args.list:
        print(json.dumps(jobs if not args.job else {args.job: jobs[args.job]}, indent=2))
        return 0
    if not args.job or args.output is None:
        parser.error("--job and --output are required for replay")
    if args.step:
        names = {step.get("name", step.get("uses")) for step in jobs[args.job]}
        missing = set(args.step) - names
        if missing:
            parser.error(f"Unknown workflow step: {', '.join(sorted(missing))}")
    matrix = {}
    if args.job in MATRICES:
        key, values = MATRICES[args.job]
        if args.matrix not in values:
            parser.error(f"--matrix must be one of {', '.join(values)}")
        matrix[key] = args.matrix
    elif args.matrix:
        parser.error("This job has no matrix")
    args.output = args.output.resolve()
    if args.artifacts:
        args.artifacts = args.artifacts.resolve()
    return replay(args, jobs[args.job], matrix)


if __name__ == "__main__":
    raise SystemExit(main())
