"""Python HTTP/1.1 buffered client, matching the persistent C++ workload."""
from http.client import HTTPConnection
import sys
from time import perf_counter_ns


def run(port, warmup, count):
    connection = HTTPConnection("127.0.0.1", port, timeout=3)
    samples = [0] * count
    for i in range(-warmup, count):
        before = perf_counter_ns()
        if i == 0:
            start = before
        connection.putrequest("GET", "/bench", skip_accept_encoding=True)
        connection.putheader("Accept", "*/*")
        connection.endheaders()
        response = connection.getresponse()
        if (response.status != 200 or response.version != 11 or
                response.read() != b"0123456789abcdef0123456789abcdef"):
            raise RuntimeError("invalid response")
        if i >= 0:
            samples[i] = perf_counter_ns() - before
    elapsed = perf_counter_ns() - start
    connection.close()
    samples.sort()
    print(count * 1e9 / elapsed, samples[count // 2 - 1] / 1000, samples[count * 99 // 100 - 1] / 1000)


if __name__ == "__main__":
    run(*map(int, sys.argv[1:]))
