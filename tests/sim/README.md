# Deterministic simulation

`xqc_sim` runs a client engine and a server engine in one process, over two
simulated links and a virtual clock. The seed decides the losses, the outages
and the traffic, so a run that fails repeats exactly. While it runs, the
simulation reads the state of both connections and checks what always has to
hold. XQUIC itself has no hook for it.

The settings follow mqvpn, which pins this fork: multipath, datagrams, BBR2,
and XOR FEC when it is built in. A run lasts 12 simulated seconds, and 48 in
the `handshake` scenario, whose heavy loss backs the retransmissions off.
The `blackout` scenario also sets `mp_ack_on_any_path`, which mqvpn does not:
without it, the runs of that scenario that fail today, with `wlb-resume` and
with the `bbr2-pacing` of seed 4, pass.

## Run it

The program reads `server.key` and `server.crt` from the current directory.
Configure with `-DXQC_ENABLE_TESTING=1 -DXQC_ENABLE_BBR2=1
-DXQC_ENABLE_FEC=1 -DXQC_ENABLE_XOR=1`, and build the target `xqc_sim`.
A `Release` build is about three times as fast as a `Debug` build.

```bash
xqc_sim                          # the fixed runs, as on a pull request
xqc_sim --self-test              # each check finds a state broken on purpose
xqc_sim --seed 1000 --seeds 200  # other seeds
xqc_sim --scheduler wlb --scenario close --seed 1 --verbose
```

A failure prints the command that repeats it. `--verbose` prints each packet
and each violation, and a second `--verbose` adds the XQUIC debug log.

The scenarios are listed in `xqc_sim_scenario.c`, and the checks in
`xqc_sim.h`. Without `--verbose`, the first seed of each combination runs
twice, and both runs must send the same packets at the same times and fail the
same checks. The second run starts the program anew, so that its memory layout
differs.

A run that crashes, that a sanitizer fails (leaks included), or that takes more
than 60 seconds of CPU time is a failure. After one that does not end, no other
run starts.

## Limits of the checks on progress

- `stall`: a path that may send, has packets, and has none in flight, sends
  within 200 ms.
- `resume`: both ends send datagrams all the time, so they also arrive all the
  time while a path is usable. Leaving a dead path takes three PTOs, up to
  180 ms on these links, and the limit is 250 ms. Loss also hits probes and
  ACKs, and each one lost doubles the PTO, so on links with loss the limit is
  1000 ms. After an outage of every path, the length of the outage is added.
  In the `handshake` scenario it is three times the length of the loss: the
  loss delays ACKs, and the RTT samples grow with it.
  Links slower than the traffic, and links with more than 10% loss, are left
  out.
- `connected`: the connection is open at the end of the run, or until the
  client closes it.
- `stream`: all the data of the streams has arrived by the end of the run. The
  scenarios `close`, `narrow` and `blackout` are left out: the links may not
  have had the time.

`amplification` does not ask XQUIC whether an address is validated. On the
first path, a Handshake or 1-RTT packet of the client validates it. On another
path, so does any datagram that the client sent after one of the server reached
it: the simulation cannot see whether it holds the PATH_RESPONSE.

## Known violations

`xqc_sim_defect_t` lists the defects that XQUIC has today. When a check fails,
`xqc_sim_check.c` looks at the state of the connection for what is specific to
one of them, and the output names the defect, or says `new`. A violation that
is `new` fails its run, in the same scenario too. A known defect fails the
whole of the runs once, with `FAIL <defect>: known defect`: they stay red until
it is fixed, and a `FAIL` line of a run is something else.

The fixed runs have to show each defect of `xqc_sim_shown[]`: when one does not
appear, they fail, and the change that fixed it also removes its condition.
`bbr2-pacing` and `wlb-ack-behind` are not in that list, as an unrelated change
can be enough to hide them: remove them by hand.

| Defect | What happens |
| --- | --- |
| `copy-leak` | A packet that cannot move off a closed path is freed without releasing its original (`xqc_packet_out_on_specific_path()`). The original stays unacknowledged until the connection ends. |
| `amplification` | Before the client's address is validated, the server sends more than three times the bytes it received (RFC 9000 Section 8.1). mqvpn/xquic#212 fixes it. |
| `bbr2-pacing` | BBR2 takes a bandwidth of a few bytes per second from a single sample, and the pacing timer then holds the path for up to 30 seconds. A later, higher rate does not shorten the timer. Seed 4 of `blackout` shows it. |
| `wlb-stall` | After three PTOs on a path, WLB holds every packet without a flow hash. During the handshake and while closing nothing probes that path, so the packets wait without end: the CONNECTION_CLOSE never leaves (mqvpn/xquic#214). A client's anti-deadlock probe can also miss the path whose PTO fired (mqvpn/xquic#194). |
| `wlb-resume` | With WLB on both ends, one path and `mp_ack_on_any_path`, each end holds back the ACK that the other one waits for, and the connection does not recover after an outage. mqvpn/xquic#216 fixes it. |
| `wlb-ack-behind` | The same wait as `wlb-resume`, without `mp_ack_on_any_path`: once WLB keeps off every path, a packet that it places nowhere stays first in the queue, and `xqc_conn_schedule_packets()` stops there. The ACKs behind it, which are bound to their path, do not leave either. Seed 1026 of `handshake` shows it. |
| `backup-fec-dead-path` | The `backup_fec` scheduler keeps sending on a path that stopped delivering, and the data of a stream can stay there. |
