# Deterministic simulation

`xqc_sim` runs a client engine and a server engine in one process, over two
simulated links and a virtual clock. The seed decides the losses, the outages
and the traffic, so a run that fails repeats exactly. While it runs, the
simulation reads the state of both connections and checks what always has to
hold. XQUIC itself has no hook for it.

The settings follow mqvpn, which pins this fork: multipath, datagrams, BBR2,
and XOR FEC when it is built in. A run lasts 12 simulated seconds, 48 in
the `handshake` scenario, whose heavy loss backs the retransmissions off, and
32 in the `idle` scenario, as BBR keeps a min_rtt for 10 seconds.
The `blackout` scenario also sets `mp_ack_on_any_path`, which mqvpn does not.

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

## Checks on one link

The scenarios `idle` and `steady` have one link without loss, and the server
alone sends, on a stream. The seed sets the rate of the link, from 5 to 50
Mbit/s, and its delay, from 5 to 50 ms each way. The checks read the server's
path from the third second on:

- `min-rtt`, in `idle`, where 100 bytes leave twice a second: the min_rtt of
  BBR2 is never more than 1 ms above the round trip of the link. It is what a
  delayed ACK of the peer must not change.
- `rate`, in `steady`, where the stream always has data: the link carries 80%
  of its rate or more.
- `queue`, in `steady`: the smoothed RTT is never more than twice the round
  trip of the link, plus the time that the link takes for 8 packets.

A second path, loss and a delay that changes are not covered. The four
schedulers all run these scenarios, and with one path they differ little.

## Known violations

`xqc_sim_defect_t` lists the defects that XQUIC has today. When a check fails,
`xqc_sim_check.c` looks at the state of the connection for what is specific to
one of them, and the output names the defect, or says `new`. A violation that
is `new` fails its run, in the same scenario too. A known defect fails the
whole of the runs once, with `FAIL <defect>: known defect`: they stay red until
it is fixed, and a `FAIL` line of a run is something else.

The fixed runs have to show each defect of `xqc_sim_shown[]`: when one does not
appear, they fail, and the change that fixed it also removes its condition.

No defect is known today.
