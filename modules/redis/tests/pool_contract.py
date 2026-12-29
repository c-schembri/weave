"""Verify Redis pool ownership contracts in isolated private-loopback processes."""

import argparse
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--executable", required=True)
    args = parser.parse_args()
    for mode in ("move", "release", "discard", "destroy", "context"):
        result = subprocess.run(
            [args.executable, f"--pool-contract={mode}"], capture_output=True, timeout=10
        )
        if result.returncode == 0 or b"Weave contract:" not in result.stderr:
            raise AssertionError(f"{mode} did not enforce ownership: {result.returncode}, {result.stderr!r}")
        if mode == "context" and b"incompatible execution Context" not in result.stderr:
            raise AssertionError(f"{mode} failed before checking the execution Context: {result.stderr!r}")


if __name__ == "__main__":
    main()
