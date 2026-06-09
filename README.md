# portcat

`portcat` is a user-space TCP port forwarder for one mapping:

```sh
portcat --listen 127.0.0.1:8080 --target 127.0.0.1:9000
```

The default backend is `auto`: use io_uring when available at runtime, otherwise fall back to epoll. Explicit backends are available through `--backend uring` and `--backend epoll`.

## Build

```sh
cmake --preset native-gcc16-release
cmake --build --preset native-gcc16-release
ctest --preset native-gcc16-release
```

Equivalent manual build:

```sh
cmake -S . -B build/native-gcc16 -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++-16
cmake --build build/native-gcc16
ctest --test-dir build/native-gcc16 --output-on-failure
```

## Run

```sh
./build/native-gcc16/portcat \
  --listen 127.0.0.1:8080 \
  --target 127.0.0.1:9000 \
  --backend auto \
  --log-level off
```

Supported endpoint forms:

- IPv4: `127.0.0.1:8080`
- IPv6: `[::1]:8080`

DNS names are not supported.

## Benchmark

Default run measures throughput for 5 seconds after a 1-second warmup, then runs
10,000 latency samples and 2,000 connection handshakes (~15–20 seconds total):

```sh
./build/native-gcc16/portcat_bench --backend auto --json portcat-bench.json
```

Tune measurement length:

```sh
./build/native-gcc16/portcat_bench \
  --backend uring \
  --warmup 2 \
  --duration 10 \
  --latency-iterations 20000 \
  --connection-iterations 5000
```

Quick smoke run:

```sh
./build/native-gcc16/portcat_bench \
  --backend epoll \
  --bytes 1048576 \
  --latency-iterations 20 \
  --connection-iterations 20
```
