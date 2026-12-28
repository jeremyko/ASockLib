# Benchmark result: ASock 2.4.0 and Asio 1.38.2

Requests per second (higher is better) and p99 latency (lower is better): 99% of the
requests were answered within this time.
"In flight" is the number of requests on the way per connection.

## Linux (Ubuntu 22.04 in WSL2, g++ 11.4)

| connections | body | in flight | ASock req/s | Asio req/s | ASock / Asio | ASock p99 | Asio p99 |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 64 B | 1 | 22,036 | 22,224 | 0.99 | 0.09 ms | 0.09 ms |
| 100 | 64 B | 1 | 526,149 | 502,914 | 1.05 | 0.67 ms | 0.67 ms |
| 100 | 64 B | 32 | 611,639 | 654,473 | 0.93 | 8.98 ms | 7.90 ms |
| 100 | 1 KB | 1 | 486,505 | 458,018 | 1.06 | 0.74 ms | 0.84 ms |
| 100 | 1 KB | 32 | 436,590 | 426,853 | 1.02 | 10.94 ms | 10.68 ms |
| 100 | 16 KB | 1 | 219,447 | 196,581 | 1.12 | 4.11 ms | 4.55 ms |
| 100 | 16 KB | 32 | 176,632 | 160,262 | 1.10 | 24.77 ms | 25.82 ms |

## Windows (Windows 11, MSVC 19.52)

| connections | body | in flight | ASock req/s | Asio req/s | ASock / Asio | ASock p99 | Asio p99 |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 64 B | 1 | 32,204 | 31,748 | 1.01 | 0.06 ms | 0.06 ms |
| 100 | 64 B | 1 | 72,628 | 73,602 | 0.99 | 2.34 ms | 2.38 ms |
| 100 | 64 B | 32 | 223,308 | 221,126 | 1.01 | 26.87 ms | 26.61 ms |
| 100 | 1 KB | 1 | 71,997 | 73,902 | 0.97 | 2.28 ms | 2.31 ms |
| 100 | 1 KB | 32 | 75,757 | 76,942 | 0.98 | 147.85 ms | 139.46 ms |
| 100 | 16 KB | 1 | 58,650 | 60,793 | 0.96 | 2.83 ms | 2.83 ms |
| 100 | 16 KB | 32 | 51,499 | 50,525 | 1.02 | 156.24 ms | 154.14 ms |

## Send batching

Requests per second if the answers are sent one by one, and if they are collected
(`SetSendBatching(true)`). 100 connections, 32 requests in flight.
"speedup" compares the two columns to the left of it.

Asio has no such option. For comparison, "hand-written" is a server that sends the received data
back in one piece. Only an echo server can do that, because its answers are the same as the
received data.

Linux

| body | receive buffer | ASock, one by one | ASock (batching) | speedup | Asio, one by one | Asio, hand-written (echo only) | speedup |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 64 B | 1404 B | 584,404 | 7,150,056 | 12.2x | 643,105 | 7,175,301 | 11.2x |
| 64 B | 64 KB | 589,652 | 11,005,703 | 18.7x | 648,298 | 12,923,444 | 19.9x |
| 1 KB | 1404 B | 422,420 | 434,926 | 1.0x | 424,686 | 424,672 | 1.0x |
| 1 KB | 64 KB | 528,148 | 3,809,674 | 7.2x | 577,516 | 3,790,402 | 6.6x |

Windows

| body | receive buffer | ASock, one by one | ASock (batching) | speedup | Asio, one by one | Asio, hand-written (echo only) | speedup |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 64 B | 1404 B | 222,050 | 1,191,518 | 5.4x | 214,995 | 1,258,621 | 5.9x |
| 64 B | 64 KB | 208,204 | 2,026,844 | 9.7x | 211,621 | 2,157,295 | 10.2x |
| 1 KB | 1404 B | 75,522 | 74,708 | 1.0x | 77,065 | 76,949 | 1.0x |
| 1 KB | 64 KB | 202,464 | 1,492,178 | 7.4x | 204,937 | 1,624,352 | 7.9x |

- Batching helps only if the receive buffer holds several packets. The default of 1404 bytes
  holds about 20 packets of 64 bytes, but only one of 1 KB. The size is the third parameter
  of `RunTcpServer()`.

## Conditions

- Intel Core i7-9700 (8 cores, 3.0 GHz), 32 GB RAM (16 GB for WSL2). Server and load
  generator on the same PC, over 127.0.0.1.
- The server used 2 cores and the load generator the other 6, so that the server is the limit
  with 100 connections.
- Default number of threads for both servers: 2 on Linux, 8 on Windows. Both use them in the
  same way: on Linux, every thread handles its own connections. On Windows, all threads share
  one completion port.
- Release build, receive buffer 1404 bytes, `TCP_NODELAY` on, no send batching, unless
  stated otherwise.
- Median of 5 runs of 2 seconds, each after a warm-up of 1 second.
- Options of [run_bench.py](../README.md): `--servers asock asio --conns 100 --warmup 1 --secs 2 --repeat 5
  --server-cpus 0-1 --loadgen-cpus 2-7 --loadgen-threads 6`.
  For 1 connection: `--conns 1 --sizes 64 --inflight 1` instead of `--conns 100`.
  For send batching: `--servers asock asock_batch asio asio_batch --conns 100 --sizes 64 1024 --inflight 32`,
  and `--buffer 65536` for 64 KB.

## How to read it

- Differences of a few percent are within the variation between runs.
- There was no real network, and Linux ran in a virtual machine. Use the numbers only to
  compare the two servers with each other, not Linux with Windows.
