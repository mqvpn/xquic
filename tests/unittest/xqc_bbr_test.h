/**
 * @copyright Copyright (c) 2022, Alibaba Group Holding Limited
 * @copyright Copyright (c) 2026, mp0rta
 */

#ifndef XQC_BBR_TEST_H_INCLUDED
#define XQC_BBR_TEST_H_INCLUDED

void xqc_test_bbr_init_cwnd();
void xqc_test_bbr_min_rtt_delayed_ack(void);
void xqc_test_bbr_min_rtt_rise_ack_delay(void);
void xqc_test_bbr_min_rtt_ack_only_largest(void);
void xqc_test_bbr_min_rtt_fall_ack_delay(void);
void xqc_test_bbr_min_rtt_steady_ack_delay(void);
void xqc_test_bbr_init_cwnd_override();
void xqc_test_bbr_rttvar_compensation(void);
void xqc_test_bbr_rttvar_compensation_slow_path(void);
void xqc_test_bbr_rttvar_compensation_own_queue(void);

#endif /* XQC_BBR_TEST_H_INCLUDED */
