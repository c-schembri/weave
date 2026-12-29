"""Coordinate two ephemeral loopback listeners. No network or installation required."""
import subprocess
import sys
from contextlib import contextmanager


@contextmanager
def peer(*args):
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as proc:
        try:
            yield proc
            if proc.wait(timeout=10):
                raise RuntimeError(f"{args[0]} failed")
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()


def line(proc):
    value = proc.stdout.readline().strip()
    if not value:
        raise RuntimeError(f"{proc.args[0]} closed the coordination pipe")
    return value


def check(weave, go, scheme, version):
    with peer(weave, scheme, version) as local:
        directory, port = line(local), line(local)
        with peer(go, scheme, version, directory, port) as remote:
            print(line(remote), file=local.stdin, flush=True)
            print(line(local), file=remote.stdin, flush=True)


if __name__ == "__main__":
    check(*sys.argv[1:])
