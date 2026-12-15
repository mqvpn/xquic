# Experimental BBRv3

Enable `-DXQC_ENABLE_BBR3=ON` at build time. The default congestion
controller stays unchanged. Applications can select `xqc_bbr3_cb` in
`xqc_conn_settings_t.cong_ctrl_callback` and leave
`cc_params.cc_optimization_flags` at zero for the base algorithm.

Each path maintains its own bandwidth, RTT and inflight estimates.
The implementation targets [draft-ietf-ccwg-bbr-07, sections 5.2–5.6](https://datatracker.ietf.org/doc/html/draft-ietf-ccwg-bbr-07#section-5.2)
with [QUIC loss detection and recovery](https://www.rfc-editor.org/rfc/rfc9002.html#section-6).
Cross-path ACKs can update delivery estimates without updating the local RTT.

## Test endpoints

Use the same preset on both senders for a symmetric experiment.
For example, pass `-C -c bbr3` to both `test_client` and `test_server`.
`-C` enables pacing separately.

Use `-c bbr3-delay` to enable delay exits in STARTUP and ProbeBW UP.

## Known limitations

- Draft conformance and full sanitizer validation remain incomplete.
- The controller has no ECN feedback or coupled fairness across paths.
  Rate estimates are limited to 32-bit bytes per second.
- WLB path recovery can exceed the expected deadline in case 1311.
