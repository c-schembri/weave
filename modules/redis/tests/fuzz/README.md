# Parser Fuzzing

Opt-in Clang/libFuzzer + AddressSanitizer target, not a benchmark or routine CTest
campaign. It exercises the production parser in memory under RESP2/RESP3, checks
tree invariants, and compares contiguous decoding with 1-byte and 7-byte fragments.
It also exercises Cluster discovery/redirection decoding and routing-table invariants.
Sentinel address, ROLE and peer metadata decoders share the same campaign.
No Redis process or network peer is used.

```sh
cmake -S . -B build/redis-fuzz -G Ninja -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_BUILD_TYPE=Release -DWEAVE_MODULES=redis -DWEAVE_ENABLE_ASAN=ON \
  -DWEAVE_REDIS_BUILD_FUZZER=ON
cmake --build build/redis-fuzz --target weave_redis_protocol_fuzz
python modules/redis/tests/fuzz/run.py build/redis-fuzz/modules/redis/weave_redis_protocol_fuzz \
  --output build/redis-fuzz/evidence --seconds 60
```

On Windows use the VS ClangCL toolset (`-G "Visual Studio 17 2022" -A x64 -T ClangCL`)
with `-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded` and the generated Release `.exe`.
Build with `--config Release`.
The build copies the matching ASan runtime alongside it. Configure OpenSSL as for
other TLS builds. Normal library builds do not enable or install the fuzzer, fetch
test dependencies, or require Python.

Logs, evolving corpus and crash artifacts stay in the requested output directory.
Reproduce a finding by passing its artifact path directly to the fuzzer executable.

Qualified 2026-10-16 on Windows x64, ClangCL 19.1.5 with ASan:

| Coverage | Budget | Inputs | Result |
| --- | --- | --- | --- |
| RESP2/RESP3 and fragmentation | 60 seconds | 813,861 | Passed |
| RESP plus Cluster discovery/redirection | 60 seconds | 745,365 | Passed |
| RESP, Cluster and Sentinel metadata | 60 seconds | 700,974 | Passed |

No campaign found a crash, sanitizer report or invariant failure.
This is bounded test evidence, not exhaustive protocol or security qualification.
