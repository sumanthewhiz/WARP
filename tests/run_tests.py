"""
Runs WARP's Python tests.

Usage:
    python tests/run_tests.py              # every deterministic test (catalog, corpus, evaluation rules, Phase C)
    python tests/run_tests.py --layer l3   # only the evaluation layer
    python tests/run_tests.py --list       # list the tests
    python tests/run_tests.py -v           # extra arguments are passed to pytest

Tests marked `live` (they need a running WARP) and the real-model summary evaluation (it needs
WARP_EVAL_EXE) skip themselves unless configured; see tests/README.md. Exits non-zero on failure.
"""

from __future__ import annotations

import argparse
import pathlib
import subprocess
import sys

TESTS_DIR = pathlib.Path(__file__).parent.resolve()


def main(argv: list[str]) -> int:
    p = argparse.ArgumentParser(description=__doc__.splitlines()[1])
    p.add_argument("--layer", choices=["l1", "l3"], default=None)
    p.add_argument("--list", action="store_true")
    args, extra = p.parse_known_args(argv)
    cmd = [sys.executable, "-m", "pytest", "-c", str(TESTS_DIR / "pytest.ini"), "--rootdir", str(TESTS_DIR)]
    marker = "not live" if not args.layer else f"{args.layer} and not live"
    cmd += ["-m", marker]
    if args.list:
        cmd += ["--collect-only", "-q"]
    cmd += extra
    print(f"[run_tests] {' '.join(cmd)}", flush=True)
    return subprocess.call(cmd, cwd=str(TESTS_DIR))


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
