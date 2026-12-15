- [x] baseline and draft mapping
- [ ] deterministic tests and controller
- [ ] differential, stateful, sanitizer, multipath
- [ ] comparison, independent review and retest
- [x] Isolate optional RTT exits in dev/bbr3. Compare with flags clear on
  MinRTT with identical echo, per-path state, 128 us floor and trace evidence
  for both transitions. Keep all other picoquic changes out of the experiment.
- [x] Validate MinRTT over two independent shaped veth pairs. Keep strict
  dual-direction checks and report completed transfers separately, including
  zero STREAM share. Six orders for three CCs. No product changes.
