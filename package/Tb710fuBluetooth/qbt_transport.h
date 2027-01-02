/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QBT_TRANSPORT_H
#define QBT_TRANSPORT_H
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
struct qbt_transport_ops {
    void *context;
    void (*wake)(void *);
    /* Queue power transition on the UART worker; never call back inline. */
    int (*power)(void *, bool);
};
extern volatile uint32_t qbt_transport_activity[4];
/* Board worker publishes nonidentifying counters, never packets or peer IDs. */
enum { QBT_LE_COUNTERS = 17 };
extern int qbt_le_compat;
extern uint32_t qbt_le_sequence;
extern uint32_t qbt_le_counts[QBT_LE_COUNTERS];
/* Cumulative counters for the current boot, including across TTY reopens. */
struct qbt_sco_stats {
    uint32_t setup, linked, rejected, blocked;
    uint32_t tx, rx, overlap, tx_fail, hw_error;
};
extern int qbt_sco_block;
void qbt_transport_sco_report(const struct qbt_sco_stats *);
int qbt_transport_init(const struct qbt_transport_ops *);
void qbt_transport_boot_result(int error, const char *firmware, uint32_t baud);
void qbt_transport_power_result(bool enabled, int error, const char *firmware, uint32_t baud);
uint32_t qbt_transport_receive(const uint8_t *, uint32_t);
uint32_t qbt_transport_tx_pending(void);
uint32_t qbt_transport_tx_take(uint8_t *, uint32_t);
bool qbt_transport_active(void);
/* Zero while closed or powered down. Changes even on a fast close/reopen. */
uint64_t qbt_transport_session(void);
/* Sample session and TX occupancy under the same TTY lock. */
uint64_t qbt_transport_session_state(bool *tx_pending);
uint32_t qbt_transport_receive_session(uint64_t, const uint8_t *, uint32_t);
uint32_t qbt_transport_tx_take_session(uint64_t, uint8_t *, uint32_t);
#ifdef __cplusplus
}
#endif
#endif
