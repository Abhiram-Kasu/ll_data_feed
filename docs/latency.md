# Latency investigation — December 2, 2026

Measured on the Mac (Darwin 27 arm64, Apple Clang 21), with the same
CMake Release build (`-O3 -DNDEBUG`) before and after. Multicast remains
239.255.0.1:12345 on loopback; bursts remain 100 messages. Uninstrumented verification runs lasted
about 10 seconds, with `caffeinate` preventing sleep. The earlier reported
2.7ms/28us medians did not reproduce: the fresh baseline was 350us/18us.

## Temporary probes

Per-sequence timestamps recorded receipt immediately after `recvfrom`, queue
publication immediately before `push`, and successful consumer `pop`. They did
not change the wire payload. Histograms were computed after threads stopped.
Original segment runs lasted 10 seconds per rate; combined-change segment
runs lasted 3 seconds per rate. `system_clock` measurements on this Mac resolve to microseconds: 0ns below means
below that resolution, not zero execution time. Percentiles of segments do not
necessarily add to the end-to-end percentile.

| Rate | Version | Send → receive p50 | Receive → push p50 | Push → pop p50 |
| --- | --- | ---: | ---: | ---: |
| 10k/s | Original | 693,000ns | 0ns | 0ns |
| 100k/s | Original | 18,000ns | 0ns | 0ns |
| 10k/s | Socket ordering + exclusive receiver + drain | 287,000ns | 0ns | 0ns |
| 100k/s | Socket ordering + exclusive receiver + drain | 18,000ns | 0ns | 0ns |

Original low-rate burst positions 1/50/100 had receive-latency medians of
94us/748us/1,126us. The corresponding high-rate values were 26us/18us/14us.
Thus the low-rate delay accumulates during a burst; it is not queue dwell or
just the initial reader wakeup.

A separate `SO_TIMESTAMP`/`recvmsg` probe located the dominant delay before
socket delivery: send → kernel receive timestamp p50 was 711us at 10k/s and
13us at 100k/s; kernel timestamp → reader was 20us and 6us. With the combined
change, the low-rate split was 159us and 96us. These runs used ancillary data
only for diagnosis; the final reader uses `recvfrom`.

## Mechanism and controls

[XNU's multicast UDP receive path](https://github.com/apple-oss-distributions/xnu/blob/main/bsd/netinet/udp_usrreq.c#L390)
scans UDP sockets, takes each eligible socket's mutex **before** checking its
local port, and stops after delivering to a receiver without reuse enabled.
The sender's `IP_MULTICAST_IF` creates multicast options, making it eligible
for that scan despite its different local port. The original sender was created
last, ahead of the receiver in the scan. This creates avoidable contention
between multicast input and the publisher's sends.

Create the sender first and leave reuse disabled for the single-listener
configuration so delivery can stop at the receiver. For multiple configured
listeners, retain reuse. Drain each edge-triggered kqueue notification with
nonblocking receives through EAGAIN, reducing repeated readiness work and socket
locking during bursts. The measurements and source support socket-lock contention
as an avoidable contributor, but do not establish the cause of all remaining
267us, or explain the exact earlier 2.7ms observation.

Isolated controls did not eliminate the delay: level-triggered draining,
publisher sleeping between bursts, consumer yielding, reader/publisher QoS,
continuous or bounded kqueue polling, and connected UDP sending. Yielding between
sends reduced latency but only sustained about 64k/s in the 100k/s trial, so was
rejected. A trial interrupted by system suspension was excluded. None of these
experimental changes remains in the implementation.

The default single listener now owns its port exclusively; another process
cannot concurrently bind that port for multicast reception. This is the tradeoff
that enables XNU's early exit. This optimization does not apply when
`num_listeners > 1`, where reuse remains enabled.

## Uninstrumented verification

Commands, run from the build directory:

```
./ll_data_feed -m10000 -b100 --bench
./ll_data_feed -m100000 -b100 --bench
```

Before, 10k/s:

```
bench: 100100 msgs in 10.00s (10005 msgs/sec)
bench: latency ns p50 350000 p99 1106000 max 1957000 mean 419790
bench: 0 dropped (0.0000%)
```

After, 10k/s:

```
bench: 100100 msgs in 10.00s (10005 msgs/sec)
bench: latency ns p50 267000 p99 830000 max 1011000 mean 323528
bench: 0 dropped (0.0000%)
```

Before, 100k/s:

```
bench: 1000373 msgs in 10.01s (99955 msgs/sec)
bench: latency ns p50 18000 p99 125000 max 5154000 mean 32085
bench: 0 dropped (0.0000%)
```

After, 100k/s:

```
bench: 1000400 msgs in 10.01s (99962 msgs/sec)
bench: latency ns p50 18000 p99 27000 max 3047000 mean 21005
bench: 0 dropped (0.0000%)
```

Both after runs received two SIGINTs 1ms apart, exited with status 0, and printed
`Application shut down gracefully.` Publisher/reader/consumer counts matched
exactly: 100100 at 10k/s and 1000400 at 100k/s, with no failed sends or drops.
Shutdown now runs outside the signal handler and stops the reader before draining
the consumer. Queue push failures are also counted in reader diagnostics.
The CLI, bench report format, and build-only CI remain unchanged.
