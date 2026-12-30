# Benchmark: ASock vs Asio

TCP and UDP echo servers, all measured with the same load generator.

| program | role |
|---|---|
| `echo_asock` | echo server made with ASock (`--batch 1`: `SetSendBatching(true)`) |
| `echo_asio` | echo server made with standalone Asio (`--batch 1`: see below) |
| `loadgen` | sends requests, checks the answers, measures throughput and latency |
| `run_bench.py` | runs everything on one PC and prints a table (Python 3.7+) |

## Build

Asio is required: `vcpkg install asio`, `apt install libasio-dev` or `brew install asio`.
You can also pass `-DASIO_INCLUDE_DIR=<folder of asio.hpp>`.

```
cmake -S . -B out/bench -DCMAKE_BUILD_TYPE=Release -DJEREMYKO_ASOCK_BUILD_BENCH=ON -DJEREMYKO_ASOCK_BUILD_TESTS=OFF -DJEREMYKO_ASOCK_BUILD_SAMPLES=OFF
cmake --build out/bench --config Release
```

With vcpkg, also add `-DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake`.

## Run on one PC

```
python bench/run_bench.py --bin out/bench/bench/Release     (Windows)
python3 bench/run_bench.py --bin out/bench/bench            (Linux, macOS)
```

The expected time is printed first. Every run is also saved to `bench_results.csv` in the `--bin` folder.

| option | default | |
|---|---|---|
| `--udp` | `0` | 1: UDP instead of TCP, see below |
| `--servers` | `asock asock_batch asio asio_batch` | `asock asock` shows the measurement noise |
| `--sizes` | `64 1024 16384` | body length in bytes, 8 or more |
| `--conns` | `1 100` | number of connections |
| `--inflight` | `1 32` | requests on the way per connection. 1: latency, 32: throughput |
| `--buffer` | `0` | receive buffer of the servers. 0: the default of ASock (1404) |
| `--nodelay` | `1` | `TCP_NODELAY` of the servers. ASock itself does not set it, `echo_asock` does |
| `--spin` | `1` | 1: the load generator never sleeps and uses its cpus completely, see below |
| `--warmup` `--secs` `--repeat` | `3` `10` `3` | use `5 30 5` for numbers you want to publish |
| `--asock-threads` | `0` | `SetServerThreadCount()` of ASock. 0: not called |
| `--asio-threads` | `0` | threads of Asio. 0: the default of ASock |
| `--server-cpus` `--loadgen-cpus` | first half / the rest | Windows and Linux only |

## Run on two PCs

Server PC (type `quit` to stop it):

```
echo_asock --host 0.0.0.0
```

Load PC:

```
loadgen --host <ip of the server> --size 1024 --conns 100 --inflight 32
```

## How to read the result

- One request and its answer count as 1. MB/s is the body in one direction.
- `server CPU` 100% means that one cpu was busy. `CPU us/req` is the cost of one request.
- `loadgen busy` is the share of time in which the load generator had work. Above 90% it means that the load generator may be the limit, not the server.
- On one PC, a sleeping load generator must be woken up by the kernel. On Linux this happens
  within `send()` of the server and can take longer than the server itself. That is why the
  load generator does not sleep. `--spin 0` shows the difference. Do not give it more
  threads than cpus.
- Differences smaller than the bracketed range mean nothing.
- On one PC there is no real network, so use the numbers only to compare servers with each other.

## UDP

```
python bench/run_bench.py --bin out/bench/bench/Release --udp 1
```

- The defaults are `--servers asock asio --sizes 64 1024 --conns 1 16 --inflight 1 8`. A connection
  is one socket of the load generator.
- Datagrams can get lost. If there is no answer within 0.5 seconds, the load generator counts the
  request as lost and sends a new one. The latency does not contain lost requests.
- Usually they get lost because more requests are on the way than the receive buffer of the server
  can hold. Both servers ask for 1 MB, but Linux gives them less if `net.core.rmem_max` is smaller.
- Both servers use only one thread to receive. The Asio server does it in the fastest way that Asio
  has: it receives and answers until nothing is left, and it sends the answer from the receive
  buffer, without copying it.

## What is compared

TCP:

- `asock` and `asio` answer every message with its own send.
- `asio_batch` sends all received messages back at once, without copying them. Only an echo
  server can do that, because its answers are the same as the received data. 
- `asock_batch`, on the other hand, copies every answer once to collect them, and then sends
  them at once (`SetSendBatching(true)`). This also works for a real server that creates its
  own answers.
- By default, both use the same number of threads: the number of logical processors
  (on Linux, only those of `--server-cpus`). They also use them in the same way: every
  thread handles its own connections, on Windows all threads share one completion port.
