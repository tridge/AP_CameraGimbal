"""Evidence reports from docs/gimbal-mcu.md section 7."""
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
SOURCES = ("gimbal_mcu", "sitl/gimbal_sim.py", "sitl/target_properties.py", "include/apcam",
           "tools/dev.mk", "tools/export_targets.py")


class Blocked(Exception):
    """A prerequisite is missing."""


def source_state():
    """Revision plus a hash over committed, edited and untracked relevant files."""
    def git(*args):
        return subprocess.run(["git", "-C", str(ROOT), *args], check=True, capture_output=True, text=True).stdout
    digest = hashlib.sha256()
    names = sorted(set(git("ls-files", "-co", "--exclude-standard", "--", *SOURCES).splitlines()))
    for name in names:
        path = ROOT / name
        if path.is_file():
            digest.update(f"{name}\0{hashlib.sha256(path.read_bytes()).hexdigest()}\n".encode())
    return {"revision": git("rev-parse", "HEAD").strip(), "content_sha256": digest.hexdigest(),
            "files": len(names), "local_edits": bool(git("status", "--porcelain", "--", *SOURCES).strip())}


class Evidence:
    """Collects checks for one task and writes report.json and test.log."""

    def __init__(self, task, required):
        run_id = os.environ.get("GIMBAL_RUN_ID") or datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ") + f"-{os.getpid()}"
        self.directory = ROOT / "build/gimbal_mcu" / run_id / task
        self.directory.mkdir(parents=True, exist_ok=True)
        self.log_path = self.directory / "test.log"
        self.log_path.write_text("")
        self.required = set(required)
        self.checks = []
        self.report = {"schema_version": 1, "task_id": task, "result": "blocked",
                       "source": source_state(), "argv": ["make", "-f", "tools/dev.mk", f"gimbal-mcu-{task}-test"],
                       "tools": {"python": sys.version.split()[0]}, "backend": "host", "profile": None,
                       "algorithm": None, "seed": None, "checks": self.checks, "resources": [],
                       "first_failure": None, "replay_argv": None}

    def log(self, text):
        with self.log_path.open("a") as stream:
            stream.write(text if text.endswith("\n") else text + "\n")

    def tool(self, name):
        path = shutil.which(name)
        if not path:
            raise Blocked(f"missing tool: {name}")
        self.report["tools"][Path(name).name] = subprocess.run(
            [path, "--version"], capture_output=True, text=True).stdout.splitlines()[0]
        return path

    def run(self, argv, check=True, **options):
        argv = [str(value) for value in argv]
        self.log("$ " + shlex.join(argv))
        done = subprocess.run(argv, cwd=ROOT, capture_output=True, text=True, **options)
        self.log(done.stdout + done.stderr + f"[exit {done.returncode}]")
        if check and done.returncode:
            raise RuntimeError(f"{shlex.join(argv[:3])}... exited {done.returncode}: {(done.stderr or done.stdout)[-1500:]}")
        return done

    def check(self, requirement, test, passed, expected=True, observed=None, tolerance=None, artifacts=()):
        entry = {"id": requirement, "test": test, "status": "pass" if passed else "fail", "expected": expected,
                 "tolerance": tolerance, "observed": bool(passed) if observed is None else observed,
                 "artifacts": [str(path) for path in artifacts]}
        self.checks.append(entry)
        if not passed and self.report["first_failure"] is None:
            self.report["first_failure"] = {key: entry[key] for key in ("id", "test", "expected", "observed")}
            self.report["replay_argv"] = self.report["argv"]
        return passed

    def collect(self, stdout, variant):
        """Add the JSON check lines of one test program. Returns how many there were."""
        found = 0
        for line in stdout.splitlines():
            if line.startswith('{"id"'):
                item = json.loads(line)
                self.check(item["id"], f"{variant}/{item['test']}/{item['check']}", item["status"] == "pass",
                           item["expected"], item["observed"], item["tolerance"])
                found += 1
        return found

    def finish(self, error=None):
        """Decide the result. Only a complete set of passing checks passes."""
        missing = sorted(self.required - {item["id"] for item in self.checks})
        if isinstance(error, Blocked):
            self.report["result"] = "blocked"
        elif error or missing or not self.checks or any(item["status"] != "pass" for item in self.checks):
            self.report["result"] = "fail"
        else:
            self.report["result"] = "pass"
        if error or missing:
            self.report["error"] = str(error) if error else "no checks collected for " + ", ".join(missing)
        (self.directory / "report.json").write_text(json.dumps(self.report, indent=1, allow_nan=False) + "\n")
        passed = sum(item["status"] == "pass" for item in self.checks)
        print(f"{self.report['task_id']}: {self.report['result']}, {passed}/{len(self.checks)} checks passed")
        for item in [item for item in self.checks if item["status"] != "pass"][:10]:
            print(f"  FAIL {item['id']} {item['test']}: expected {item['expected']}, observed {item['observed']}")
        if "error" in self.report:
            print("  " + self.report["error"])
        print(f"  {self.directory / 'report.json'}")
        return 0 if self.report["result"] == "pass" else 1


def run_task(task, required, body):
    evidence = Evidence(task, required)
    error = None
    try:
        body(evidence)
    except Blocked as problem:
        error = problem
    except Exception as problem:  # recorded, then reported as a failure
        error = RuntimeError(f"{type(problem).__name__}: {problem}")
    return evidence.finish(error)
