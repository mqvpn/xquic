#ifndef XQC_BBR2_TEST_H_INCLUDED
#define XQC_BBR2_TEST_H_INCLUDED

void xqc_test_bbr2_probe_wait_fast_convergence(void);
void xqc_test_bbr2_min_rtt_delayed_ack(void);
void xqc_test_bbr2_min_rtt_rise_ack_delay(void);
void xqc_test_bbr2_min_rtt_expires_on_queue(void);
void xqc_test_bbr2_min_rtt_ack_only_largest(void);
void xqc_test_bbr2_min_rtt_fall_ack_delay(void);
void xqc_test_bbr2_min_rtt_steady_ack_delay(void);
void xqc_test_bbr2_probe_wait_bounds(void);
void xqc_test_bbr2_probe_up_log(void);
void xqc_test_bbr2_rttvar_compensation_slow_path(void);
void xqc_test_bbr2_rttvar_compensation_own_queue(void);
void xqc_test_bbr2_startup_recovery_pacing_rate_floor(void);

#endif /* XQC_BBR2_TEST_H_INCLUDED */
