/**
 * @copyright Copyright (c) 2022, Alibaba Group Holding Limited
 */

#ifndef _XQC_DATAGRAM_TEST_H_INCLUDED_
#define _XQC_DATAGRAM_TEST_H_INCLUDED_

void xqc_test_receive_invalid_dgram();
void xqc_test_datagram_send_on_path();
void xqc_test_datagram_frame_path_pinning();
void xqc_test_receive_dgram_at_valid_encryption_level();
void xqc_test_reject_dgram_at_invalid_encryption_level();
void xqc_test_datagram_backlog_cap();
void xqc_test_datagram_backlog_time_cap(void);
void xqc_test_datagram_backlog_time_cap_bounds(void);
void xqc_test_datagram_backlog_time_cap_working_paths(void);
void xqc_test_datagram_backlog_time_cap_path_share(void);
void xqc_test_datagram_backlog_time_cap_lone_path(void);
void xqc_test_datagram_backlog_cap_ignores_stream();
void xqc_test_datagram_backlog_cap_skips_0rtt_resend();
void xqc_test_datagram_backlog_cap_refill_not_app_limited(void);
void xqc_test_datagram_backlog_cap_refill_paced(void);
void xqc_test_datagram_backlog_cap_renotify_after_send();
void xqc_test_datagram_backlog_cap_renotify_batched();
void xqc_test_datagram_backlog_cap_renotify_mmsg_disabled();
void xqc_test_dgram_mss_zero_notified_once();
void xqc_test_datagram_backlog_time_cap_age(void);

#endif /* _XQC_DATAGRAM_TEST_H_INCLUDED_ */
