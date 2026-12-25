"""Record the actual checkout, including parents in a shallow clone."""

import os
import subprocess
from pathlib import Path


def main() -> None:
    head = subprocess.check_output(["git", "rev-parse", "HEAD"], text=True).strip()
    commit = subprocess.check_output(["git", "cat-file", "-p", head], text=True)
    header = commit.split("\n\n", 1)[0].splitlines()
    parents = " ".join(line[7:] for line in header if line.startswith("parent "))
    fields = {
        "HEAD": head,
        "Parents": parents,
        "EventSHA": os.environ["GITHUB_SHA"],
        "Run": os.environ["GITHUB_RUN_ID"],
        "Attempt": os.environ["GITHUB_RUN_ATTEMPT"],
        "Job": os.environ["GITHUB_JOB"],
    }
    path = Path("ci-evidence/revision.txt")
    path.parent.mkdir(parents=True, exist_ok=True)
    value = "".join(f"{key}={value}\n" for key, value in fields.items())
    path.write_text(value, encoding="utf-8")
    print(value, end="")


if __name__ == "__main__":
    main()
