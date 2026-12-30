# Redis Parser Fuzzing

Feeds random input to the Redis parsers, including the Cluster and Sentinel ones, and looks for crashes and
wrong results. It needs Clang, but no Redis server.

```sh
cmake -S . -B build/redis-fuzz -G Ninja -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_BUILD_TYPE=Release -DWEAVE_MODULES=redis -DWEAVE_ENABLE_ASAN=ON \
  -DWEAVE_REDIS_BUILD_FUZZER=ON
cmake --build build/redis-fuzz --target weave_redis_protocol_fuzz
python modules/redis/tests/fuzz/run.py build/redis-fuzz/modules/redis/weave_redis_protocol_fuzz \
  --output build/redis-fuzz/evidence --seconds 60
```

On Windows, configure with `-G "Visual Studio 17 2022" -A x64 -T ClangCL` and
`-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded`, and build with `--config Release`.

If it finds a crash, it saves the input in the output folder. Pass that file to the fuzzer to repeat it.

The last runs, on 2026-10-16, tried about 700,000 to 800,000 inputs in 60 seconds each and found nothing.
That doesn't prove the parser is free of bugs.
