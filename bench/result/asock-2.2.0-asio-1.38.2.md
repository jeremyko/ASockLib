# Benchmark result: ASock 2.2.0 and Asio 1.38.2

Requests per second (higher is better) and p99 latency (lower is better): 99% of the
requests were answered within this time.
"In flight" is the number of requests on the way per connection.

## Linux (Ubuntu 22.04 in WSL2, g++ 11.4)

| connections | body | in flight | ASock req/s | Asio req/s | ASock / Asio | ASock p99 | Asio p99 |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 64 B | 1 | 23,631 | 19,726 | 1.20 | 0.08 ms | 0.09 ms |
| 100 | 64 B | 1 | 781,954 | 549,946 | 1.42 | 0.38 ms | 0.34 ms |
| 100 | 64 B | 32 | 1,223,241 | 1,489,102 | 0.82 | 8.59 ms | 9.24 ms |
| 100 | 1 KB | 1 | 717,918 | 534,505 | 1.34 | 0.44 ms | 0.35 ms |
| 100 | 1 KB | 32 | 837,100 | 668,462 | 1.25 | 15.14 ms | 9.37 ms |
| 100 | 16 KB | 1 | 353,668 | 311,460 | 1.14 | 0.84 ms | 0.73 ms |
| 100 | 16 KB | 32 | 216,516 | 219,426 | 0.99 | 21.36 ms | 27.13 ms |

## Windows (Windows 11, MSVC 19.52)

| connections | body | in flight | ASock req/s | Asio req/s | ASock / Asio | ASock p99 | Asio p99 |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 64 B | 1 | 29,244 | 30,778 | 0.95 | 0.07 ms | 0.07 ms |
| 100 | 64 B | 1 | 119,263 | 119,067 | 1.00 | 1.65 ms | 1.63 ms |
| 100 | 64 B | 32 | 238,959 | 243,290 | 0.98 | 43.25 ms | 45.88 ms |
| 100 | 1 KB | 1 | 116,168 | 115,704 | 1.00 | 1.71 ms | 1.71 ms |
| 100 | 1 KB | 32 | 130,170 | 138,423 | 0.94 | 57.41 ms | 55.84 ms |
| 100 | 16 KB | 1 | 95,611 | 94,346 | 1.01 | 2.07 ms | 2.15 ms |
| 100 | 16 KB | 32 | 90,164 | 89,468 | 1.01 | 66.32 ms | 65.27 ms |

## Conditions

- Intel Core i7-9700 (8 cores, 3.0 GHz), 32 GB RAM (16 GB for WSL2). Server and load
  generator on the same PC, over 127.0.0.1.
- The server used 4 cores and the load generator the other 4.
- Default number of threads for both servers: 4 on Linux, 8 on Windows.
- Release build, receive buffer 1404 bytes, `TCP_NODELAY` on, no send batching.
- Median of 5 runs of 3 seconds, each after a warm-up of 1 second.
- Options of [run_bench.py](../README.md): `--servers asock asio --conns 100 --warmup 1 --secs 3 --repeat 5`.
  For 1 connection: `--conns 1 --sizes 64 --inflight 1` instead of `--conns 100`.

## How to read it

- On Windows, the load generator was the limit in most cases with 100 connections, and on
  Linux in most cases for ASock. The servers could be faster than shown.
- Differences of a few percent are within the variation between runs.
- There was no real network, and Linux ran in a virtual machine. Use the numbers only to
  compare the two servers with each other, not Linux with Windows.
