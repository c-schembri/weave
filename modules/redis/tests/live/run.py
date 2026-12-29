"""Qualify only owned, disposable loopback Redis/Valkey deployments (POSIX)."""

import argparse
from dataclasses import dataclass
import hashlib
import json
import os
import platform
from pathlib import Path
import re
import secrets
import shutil
import signal
import socket
import subprocess
import tempfile
import time


DATA_PASSWORD = "weave-live-data-password"
SENTINEL_PASSWORD = "weave-live-sentinel-password"


def digest(path):
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def environment(password=None):
    result = {key: value for key, value in os.environ.items()
              if not key.upper().startswith(("REDIS", "VALKEY"))}
    if password is not None:
        result.update(REDISCLI_AUTH=password, VALKEYCLI_AUTH=password)
    return result


def quote(value):
    return json.dumps(str(value), ensure_ascii=False)


def reserve_ports(count):
    sockets = []
    try:
        for _ in range(count):
            allocation = socket.socket()
            sockets.append(allocation)
            allocation.bind(("127.0.0.1", 0))
        return [allocation.getsockname()[1] for allocation in sockets]
    finally:
        for allocation in sockets:
            allocation.close()


def parse_info(text):
    return dict(line.split(":", 1) for line in text.splitlines() if line and not line.startswith("#") and ":" in line)


def validate_report(text, mode, driver):
    report = json.loads(text)
    minimum = {"standalone": 100, "cluster": 10, "sentinel": 10}[mode]
    if (not isinstance(report, dict) or report.get("mode") != mode or report.get("driver") != driver
            or type(report.get("checks")) is not int or report["checks"] < minimum):
        raise RuntimeError(f"Incomplete client qualification report: {report!r}")
    return report


@dataclass
class Instance:
    name: str
    port: int
    process: subprocess.Popen
    log: Path
    output: object
    ca: Path | None
    sentinel: bool


class Fleet:
    def __init__(self, root, evidence, server, cli, openssl):
        self.root, self.evidence = root, evidence
        self.server, self.cli_binary, self.openssl = server, cli, openssl
        self.instances = []

    def certificate(self, name):
        key, certificate = self.root / f"{name}.key", self.root / f"{name}.pem"
        subprocess.run([
            self.openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
            "-subj", f"/CN=weave-{name}", "-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1",
            "-addext", "basicConstraints=critical,CA:TRUE", "-keyout", str(key), "-out", str(certificate)
        ], check=True, timeout=15, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        key.chmod(0o600)
        return certificate, key

    def cli(self, instance, *command, json_output=False, timeout=10):
        arguments = [str(self.cli_binary), "--no-auth-warning", "--raw", "-h", "127.0.0.1", "-p", str(instance.port)]
        password = None
        if instance.ca is not None:
            password = SENTINEL_PASSWORD if instance.sentinel else DATA_PASSWORD
            arguments += ["--tls", "--cacert", str(instance.ca), "--user", "sentinel-app" if instance.sentinel else "app"]
        if json_output:
            arguments.append("--json")
        result = subprocess.run([*arguments, *command], env=environment(password), capture_output=True,
                                text=True, timeout=timeout, check=True)
        text = result.stdout.strip()
        if text.startswith(("ERR ", "NOAUTH ", "WRONGPASS ", "NOPERM ", "CLUSTERDOWN ")):
            raise RuntimeError(text)
        value = json.loads(text) if json_output else text
        if isinstance(value, dict) and "error" in value:
            raise RuntimeError(value["error"])
        return value

    def start(self, name, port, identity=None, extra=(), sentinel=False, trust=None):
        directory = self.root / name
        directory.mkdir(mode=0o700)
        settings = ["bind 127.0.0.1", "protected-mode yes", "daemonize no", "logfile \"\"",
                    f"dir {quote(directory)}", f"pidfile {quote(directory / 'server.pid')}"]
        if not sentinel:
            settings += ["save \"\"", "appendonly no"]
        ca = None
        if identity is None:
            settings += [f"port {port}", "user default on nopass ~* &* +@all"]
        else:
            ca, key = identity
            settings += ["port 0", f"tls-port {port}", f"tls-cert-file {quote(ca)}",
                         f"tls-key-file {quote(key)}", f"tls-ca-cert-file {quote(trust or ca)}",
                         "tls-auth-clients no", "tls-replication yes", "user default off"]
            user, password = ("sentinel-app", SENTINEL_PASSWORD) if sentinel else ("app", DATA_PASSWORD)
            settings += [f"user {user} on >{password} ~* &* +@all"]
        settings.extend(extra)
        configuration = directory / "server.conf"
        configuration.write_text("\n".join(settings) + "\n", encoding="utf-8")
        configuration.chmod(0o600)
        log = directory / "server.log"
        output = log.open("wb")
        try:
            process = subprocess.Popen([str(self.server), str(configuration), *(["--sentinel"] if sentinel else [])],
                                       cwd=directory, env=environment(), stdout=output, stderr=subprocess.STDOUT,
                                       start_new_session=True)
        except BaseException:
            output.close()
            raise
        instance = Instance(name, port, process, log, output, ca, sentinel)
        self.instances.append(instance)
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            if process.poll() is not None:
                raise RuntimeError(f"Owned {name} exited: {log.read_text(errors='replace')[-8192:]}")
            try:
                info = parse_info(self.cli(instance, "INFO", "server"))
                # A port race must never configure or mutate an unrelated service.
                if int(info.get("process_id", "0")) != process.pid:
                    raise RuntimeError(f"{name}: listening process is not the owned server")
                return instance
            except (OSError, subprocess.SubprocessError, ValueError):
                time.sleep(0.05)
        raise RuntimeError(f"Owned {name} startup timed out: {log.read_text(errors='replace')[-8192:]}")

    def wait(self, description, predicate):
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            if any(instance.process.poll() is not None for instance in self.instances):
                raise RuntimeError(f"An owned server exited while waiting for {description}")
            if predicate():
                return
            time.sleep(0.05)
        raise RuntimeError(f"Timed out waiting for {description}")

    def close(self):
        errors = []
        for instance in reversed(self.instances):
            try:
                os.killpg(instance.process.pid, signal.SIGTERM)
            except ProcessLookupError:
                pass
            except OSError as error:
                errors.append(error)
        for instance in reversed(self.instances):
            try:
                try:
                    instance.process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    try:
                        os.killpg(instance.process.pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                    instance.process.wait(timeout=5)
            except (OSError, subprocess.SubprocessError) as error:
                errors.append(error)
            finally:
                instance.output.close()
                try:
                    shutil.copyfile(instance.log, self.evidence / f"{instance.name}.log")
                except OSError as error:
                    errors.append(error)
        if errors:
            raise RuntimeError(f"Owned server cleanup failed: {errors!r}")

    def standalone(self):
        plain_port, tls_port = reserve_ports(2)
        identity = self.certificate("standalone")
        self.start("standalone-plain", plain_port)
        self.start("standalone-tls", tls_port, identity)
        return [str(plain_port), str(tls_port), str(identity[0])]

    def cluster(self):
        ports = reserve_ports(6)
        identity = self.certificate("cluster")
        nodes = [self.start(f"cluster-{index}", ports[index], identity, [
            "cluster-enabled yes", "tls-cluster yes", f"cluster-port {ports[index + 3]}",
            "cluster-node-timeout 3000", "cluster-config-file nodes.conf", "cluster-announce-ip 127.0.0.1",
            f"cluster-announce-tls-port {ports[index]}", f"cluster-announce-bus-port {ports[index + 3]}"
        ]) for index in range(3)]
        arguments = [str(self.cli_binary), "--tls", "--cacert", str(identity[0]), "--user", "app",
                     "--no-auth-warning", "--cluster", "create",
                     *(f"127.0.0.1:{node.port}" for node in nodes), "--cluster-replicas", "0", "--cluster-yes"]
        subprocess.run(arguments, env=environment(DATA_PASSWORD), check=True, capture_output=True, text=True, timeout=25)
        self.wait("all cluster slots", lambda: all(
            parse_info(self.cli(node, "CLUSTER", "INFO")).get("cluster_state") == "ok" for node in nodes))
        return [*(str(node.port) for node in nodes), str(identity[0])]

    def sentinel(self):
        primary_port, replica_port, *ports = reserve_ports(5)
        data = self.certificate("sentinel-data")
        controller = self.certificate("sentinel-controller")
        trust = self.root / "sentinel-trust.pem"
        trust.write_bytes(data[0].read_bytes() + controller[0].read_bytes())
        primary = self.start("sentinel-primary", primary_port, data, ["masteruser app", f"masterauth {DATA_PASSWORD}"])
        replica = self.start("sentinel-replica", replica_port, data, [
            f"replicaof 127.0.0.1 {primary_port}", "masteruser app", f"masterauth {DATA_PASSWORD}"
        ])
        self.wait("TLS replication", lambda: parse_info(self.cli(replica, "INFO", "replication")).get("master_link_status") == "up")
        nodes = [self.start(f"sentinel-{index}", port, controller, [
            f"sentinel monitor shipping 127.0.0.1 {primary.port} 2", "sentinel auth-user shipping app",
            f"sentinel auth-pass shipping {DATA_PASSWORD}", "sentinel down-after-milliseconds shipping 1000",
            "sentinel failover-timeout shipping 5000", "sentinel parallel-syncs shipping 1",
            "sentinel sentinel-user sentinel-app", f"sentinel sentinel-pass {SENTINEL_PASSWORD}",
            "sentinel announce-ip 127.0.0.1", f"sentinel announce-port {port}"
        ], sentinel=True, trust=trust) for index, port in enumerate(ports)]
        self.wait("Sentinel quorum and peer discovery", lambda: all(
            len(self.cli(node, "SENTINEL", "SENTINELS", "shipping", json_output=True)) == 2 for node in nodes))
        return [*(str(node.port) for node in nodes), str(controller[0]), str(data[0])]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--test", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--expect-version")
    parser.add_argument("--source-archive", type=Path, help="Verify an optional pinned source archive alongside binary evidence")
    parser.add_argument("--vendor", choices=("redis", "valkey"))
    parser.add_argument("--mode", choices=("all", "standalone", "cluster", "sentinel"), default="all")
    parser.add_argument("--driver", choices=("context", "affine", "stealing"), default="context")
    args = parser.parse_args()
    if os.name != "posix":
        parser.error("The disposable server runner currently requires POSIX process groups")
    binaries = [path.resolve(strict=True) for path in (args.server, args.cli, args.test)]
    openssl = shutil.which("openssl")
    if openssl is None:
        parser.error("OpenSSL CLI is required for private fixture certificates")
    version = subprocess.run([str(binaries[0]), "--version"], capture_output=True, text=True, check=True, timeout=10).stdout.strip()
    match = re.search(r"\bv=([0-9.]+)", version)
    if not match or (args.expect_version and match[1] != args.expect_version):
        parser.error(f"Unexpected server version: {version}")
    source = None
    if args.source_archive or args.vendor:
        if not args.source_archive or not args.vendor:
            parser.error("--source-archive and --vendor must be supplied together")
        pins = json.loads(Path(__file__).with_name("sources.json").read_text(encoding="utf-8"))
        source = pins[args.vendor]
        if source["version"] != match[1] or digest(args.source_archive) != source["sha256"]:
            parser.error("Source archive or server version does not match the selected qualification pin")
    root = args.output.resolve() / secrets.token_hex(8)
    root.mkdir(parents=True, mode=0o700)
    report = {"server_version": version, "server_sha256": digest(binaries[0]), "cli_sha256": digest(binaries[1]),
              "test_sha256": digest(binaries[2]), "runner_sha256": digest(Path(__file__)), "source": source,
              "platform": platform.platform(), "driver": args.driver, "status": "failed", "cases": []}
    modes = ("standalone", "cluster", "sentinel") if args.mode == "all" else (args.mode,)
    stage = "startup"
    try:
        with tempfile.TemporaryDirectory(prefix="weave-redis-live-") as temporary:
            fleet = Fleet(Path(temporary), root, *binaries[:2], openssl)
            try:
                for mode in modes:
                    stage = mode
                    parameters = getattr(fleet, mode)()
                    if any(instance.process.poll() is not None for instance in fleet.instances):
                        raise RuntimeError("An owned server exited before client qualification")
                    try:
                        result = subprocess.run([str(binaries[2]), mode, *parameters, args.driver], cwd=fleet.root, env=environment(),
                                                capture_output=True, text=True, timeout=90)
                    except subprocess.TimeoutExpired as error:
                        for stream in ("stdout", "stderr"):
                            content = getattr(error, stream) or b""
                            if isinstance(content, bytes):
                                content = content.decode("utf-8", errors="replace")
                            (root / f"{mode}.{stream}").write_text(content, encoding="utf-8")
                        raise
                    (root / f"{mode}.stdout").write_text(result.stdout, encoding="utf-8")
                    (root / f"{mode}.stderr").write_text(result.stderr, encoding="utf-8")
                    result.check_returncode()
                    report["cases"].append(validate_report(result.stdout, mode, args.driver))
                    if any(instance.process.poll() is not None for instance in fleet.instances):
                        raise RuntimeError("Client returned while an owned server had unexpectedly exited")
            finally:
                fleet.close()
                report["servers_reaped"] = all(instance.process.poll() is not None for instance in fleet.instances)
        if not report["servers_reaped"]:
            raise RuntimeError("Owned servers have not all been reaped")
        report["status"] = "passed"
    except BaseException as error:
        report["failure"] = {"stage": stage, "type": type(error).__name__, "message": str(error)}
        raise
    finally:
        (root / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(f"Redis live qualification {report['status']}. Evidence: {root}", flush=True)


if __name__ == "__main__":
    main()
