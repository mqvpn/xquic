# Deterministic simulation

`xqc_sim` runs a client engine and a server engine in one process, over two
simulated links and a virtual clock. The seed decides the losses, the outages
and the traffic, so a run that fails repeats exactly. While it runs, the
simulation reads the state of both connections and checks what always has to
hold. XQUIC itself has no hook for it.

The settings follow mqvpn, which pins this fork: multipath, datagrams, BBR2,
and XOR FEC when it is built in. Each run lasts 12 simulated seconds.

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
same checks.

## Limits of the two checks on progress

- `stall`: a path that may send, has packets, and has none in flight, sends
  within 200 ms.
- `resume`: both ends send datagrams all the time, so they also arrive all the
  time while a path is usable. Leaving a dead path takes three PTOs, up to
  180 ms on these links, and the limit is 250 ms. Loss also hits probes and
  ACKs, and each one lost doubles the PTO, so on links with loss the limit is
  1000 ms. After an outage of every path, the length of the outage is added.
  Links slower than the traffic, and links with more than 10% loss, are left
  out.

## Known violations

`xqc_sim_known[]` in `xqc_sim_main.c` lists what XQUIC violates today, by
defect. A known violation does not fail a run. An entry marked `always` must
still show in the fixed runs: when it does not, they fail, and the change that
fixed the defect removes its entries. An entry hides every violation of the
same check in its scenario, so keep the list short.

| Defect | What happens |
| --- | --- |
| `copy-leak` | A packet that cannot move off a closed path is freed without releasing its original (`xqc_packet_out_on_specific_path()`). The original stays unacknowledged until the connection ends. |
| `amplification` | Before the client's address is validated, the server sends more than three times the bytes it received (RFC 9000 Section 8.1). mqvpn/xquic#212 fixes it. |
| `bbr2-pacing` | BBR2 takes a bandwidth of a few bytes per second from a single sample, and the pacing timer then holds the path for up to 30 seconds. A later, higher rate does not shorten the timer. |
| `wlb-stall` | After three PTOs on a path, WLB holds every packet without a flow hash. During the handshake and while closing nothing probes that path, so the packets wait without end: the CONNECTION_CLOSE never leaves (mqvpn/xquic#214). A client's anti-deadlock probe can also miss the path whose PTO fired (mqvpn/xquic#194). |
| `wlb-resume` | With WLB on both ends, one path and `mp_ack_on_any_path`, each end holds back the ACK that the other one waits for, and the connection does not recover after an outage. mqvpn/xquic#216 fixes it. |
| `backup-fec-dead-path` | The `backup_fec` scheduler keeps sending on a path that stopped delivering. |
