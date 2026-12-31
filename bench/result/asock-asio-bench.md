# Benchmark result: ASock and Asio

| Library | Version |
|---|---|
| ASock | 2.5.0 |
| Asio (standalone) | 1.38.2 |

Requests per second (higher is better) and p99 latency (lower is better): 99% of the
requests were answered within this time.
"In flight" is the number of requests on the way per connection.

## TCP, Linux (Ubuntu 22.04 in WSL2, g++ 11.4)

| connections | body | in flight | ASock req/s | Asio req/s | ASock / Asio | ASock p99 | Asio p99 |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 64 B | 1 | 21,096 | 21,242 | 0.99 | 0.09 ms | 0.09 ms |
| 100 | 64 B | 1 | 492,721 | 475,192 | 1.04 | 0.80 ms | 0.75 ms |
| 100 | 64 B | 32 | 586,464 | 642,172 | 0.91 | 8.45 ms | 8.36 ms |
| 100 | 1 KB | 1 | 482,390 | 454,641 | 1.06 | 0.85 ms | 0.81 ms |
| 100 | 1 KB | 32 | 426,311 | 420,778 | 1.01 | 9.90 ms | 10.81 ms |
| 100 | 16 KB | 1 | 244,295 | 229,815 | 1.06 | 1.56 ms | 1.60 ms |
| 100 | 16 KB | 32 | 173,535 | 159,092 | 1.09 | 26.08 ms | 27.66 ms |

## TCP, Windows (Windows 11, MSVC 19.52)

| connections | body | in flight | ASock req/s | Asio req/s | ASock / Asio | ASock p99 | Asio p99 |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 64 B | 1 | 31,341 | 31,405 | 1.00 | 0.05 ms | 0.06 ms |
| 100 | 64 B | 1 | 78,451 | 77,796 | 1.01 | 2.44 ms | 2.18 ms |
| 100 | 64 B | 32 | 202,681 | 209,845 | 0.97 | 30.28 ms | 26.61 ms |
| 100 | 1 KB | 1 | 70,699 | 73,435 | 0.96 | 2.47 ms | 2.28 ms |
| 100 | 1 KB | 32 | 73,737 | 74,769 | 0.99 | 141.56 ms | 160.43 ms |
| 100 | 16 KB | 1 | 55,472 | 57,913 | 0.96 | 3.56 ms | 3.42 ms |
| 100 | 16 KB | 32 | 46,979 | 47,388 | 0.99 | 168.82 ms | 164.63 ms |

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
| 64 B | 1404 B | 587,686 | 7,277,689 | 12.4x | 640,639 | 7,226,012 | 11.3x |
| 64 B | 64 KB | 575,471 | 10,688,353 | 18.6x | 652,135 | 12,668,327 | 19.4x |
| 1 KB | 1404 B | 427,300 | 432,149 | 1.0x | 423,107 | 420,975 | 1.0x |
| 1 KB | 64 KB | 521,643 | 3,665,531 | 7.0x | 572,802 | 3,642,414 | 6.4x |

Windows

| body | receive buffer | ASock, one by one | ASock (batching) | speedup | Asio, one by one | Asio, hand-written (echo only) | speedup |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 64 B | 1404 B | 196,294 | 1,137,935 | 5.8x | 207,346 | 1,215,658 | 5.9x |
| 64 B | 64 KB | 197,311 | 1,874,395 | 9.5x | 196,791 | 2,128,114 | 10.8x |
| 1 KB | 1404 B | 73,423 | 72,618 | 1.0x | 74,846 | 74,431 | 1.0x |
| 1 KB | 64 KB | 193,353 | 1,425,106 | 7.4x | 179,412 | 1,550,450 | 8.6x |

- Batching helps only if the receive buffer holds several packets. The default of 1404 bytes
  holds about 20 packets of 64 bytes, but only one of 1 KB. The size is the third parameter
  of `RunTcpServer()`.

## UDP

A connection is one socket of the load generator. Both servers use one thread to receive. No
request was lost.

Linux

| connections | body | in flight | ASock req/s | Asio req/s | ASock / Asio | ASock p99 | Asio p99 |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 64 B | 1 | 27,305 | 28,773 | 0.95 | 0.08 ms | 0.08 ms |
| 16 | 64 B | 1 | 356,070 | 378,737 | 0.94 | 0.11 ms | 0.11 ms |
| 16 | 64 B | 8 | 345,766 | 374,615 | 0.92 | 1.24 ms | 1.19 ms |
| 16 | 1 KB | 1 | 324,543 | 354,751 | 0.91 | 0.12 ms | 0.12 ms |
| 16 | 1 KB | 8 | 328,675 | 351,286 | 0.94 | 1.30 ms | 1.27 ms |

Windows

| connections | body | in flight | ASock req/s | Asio req/s | ASock / Asio | ASock p99 | Asio p99 |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 64 B | 1 | 29,436 | 29,533 | 1.00 | 0.07 ms | 0.07 ms |
| 16 | 64 B | 1 | 72,696 | 76,508 | 0.95 | 0.39 ms | 0.37 ms |
| 16 | 64 B | 8 | 76,686 | 80,798 | 0.95 | 2.28 ms | 2.11 ms |
| 16 | 1 KB | 1 | 72,205 | 75,331 | 0.96 | 0.42 ms | 0.38 ms |
| 16 | 1 KB | 8 | 75,541 | 79,651 | 0.95 | 2.38 ms | 2.15 ms |

- With 1 connection and 8 requests in flight, the load generator was the limit and not the server.
  These results are left out.

## Conditions

- Intel Core i7-9700 (8 cores, 3.0 GHz), 32 GB RAM (16 GB for WSL2). Server and load
  generator on the same PC, over 127.0.0.1.
- The server used 2 cores and the load generator the other 6, so that the server is the limit
  with 100 connections.
- TCP: default number of threads for both servers, 2 on Linux, 8 on Windows. Both use them in the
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
  For UDP: `--udp 1 --servers asock asio --conns 1 16 --sizes 64 1024 --inflight 1 8`.

## How to read it

- Differences of a few percent are within the variation between runs.
- There was no real network, and Linux ran in a virtual machine. Use the numbers only to
  compare the two servers with each other, not Linux with Windows.
