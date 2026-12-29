"""Short local persistent-connection comparison. Output is JSON Lines, including failures."""

import argparse
import json
import subprocess
from pathlib import Path


def sample(server, client, role, version):
    with subprocess.Popen([server, "server", version], stdout=subprocess.PIPE, text=True) as peer:
        try:
            port = peer.stdout.readline().strip()
            if not port.isdecimal():
                raise RuntimeError("server did not announce a port")
            result = subprocess.run([client, role, version, port], check=True,
                                    timeout=28, text=True, stdout=subprocess.PIPE)
            if peer.wait(timeout=5):
                raise RuntimeError("server failed validation")
            rate, p50, p99 = map(float, result.stdout.split())
            return {"req_s": rate, "p50_us": p50, "p99_us": p99}
        finally:
            if peer.poll() is None:
                peer.kill()
                peer.wait()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("before", type=Path)
    parser.add_argument("after", type=Path)
    args = parser.parse_args()
    before, after = args.before.resolve(), args.after.resolve()
    cases = [("before", after, before, "client"), ("after", after, after, "client"),
             ("curl", after, after, "curl"), ("old_server", before, after, "curl")]
    failed = False
    for version in ("1", "2"):
        for repetition in range(5):
            for name, server, client, role in cases:
                row = {"http": version, "case": name, "repetition": repetition + 1}
                try:
                    row.update(sample(server, client, role, version))
                except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
                    failed = True
                    row["error"] = str(error)
                print(json.dumps(row), flush=True)
            cases.append(cases.pop(0))
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
