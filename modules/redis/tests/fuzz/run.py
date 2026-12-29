"""Run the opt-in RESP libFuzzer target, retaining its corpus, log and crash artifacts."""

import argparse
import hashlib
import json
from pathlib import Path
import subprocess


HERE = Path(__file__).resolve().parent


def prepare_corpus(output):
    corpus = output / "corpus"
    corpus.mkdir(parents=True, exist_ok=True)
    for text in json.loads((HERE / "corpus.json").read_text(encoding="utf-8")):
        data = text.encode("utf-8")
        target = corpus / hashlib.sha256(data).hexdigest()
        if not target.exists():
            target.write_bytes(data)
    return corpus


def command(binary, output, corpus, seconds):
    return [
        str(binary), str(corpus), f"-max_total_time={seconds}", "-max_len=8192",
        "-timeout=5", "-rss_limit_mb=1024", f"-dict={HERE / 'resp.dict'}",
        f"-artifact_prefix={output}/",
    ]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--seconds", type=int, default=60)
    args = parser.parse_args()
    if args.seconds <= 0:
        parser.error("--seconds must be positive")
    binary = args.binary.resolve(strict=True)
    output = args.output.resolve()
    corpus = prepare_corpus(output)
    arguments = command(binary, output, corpus, args.seconds)
    with (output / "fuzzer.log").open("w", encoding="utf-8") as log:
        try:
            result = subprocess.run(arguments, stdout=log, stderr=subprocess.STDOUT, timeout=args.seconds + 60)
        except subprocess.TimeoutExpired:
            print(f"Fuzzer exceeded its outer deadline. Evidence: {output}")
            return 1
    print(f"Fuzzer exit {result.returncode}. Evidence: {output}")
    return result.returncode


if __name__ == "__main__":
    raise SystemExit(main())
