/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef TB710FU_POGO_LED_H
#define TB710FU_POGO_LED_H

#include <stdint.h>

/* The physical Caps Lock key edge mirrors the indicator immediately. macOS
 * treats Caps Lock as an input-source switch here and immediately echoes an
 * LED Output with Caps=0 (or no LED Output at all), so the caller suppresses
 * host Caps writes for a short window after a local toggle. Outside that
 * window the host LED Output remains authoritative. */
struct tb710fu_pogo_led_state {
    uint8_t desired_caps;
    uint8_t applied_caps;
    uint8_t last_success_caps;
    uint8_t had_success;
    uint32_t link_epoch;
    uint32_t applied_epoch;
    uint32_t system_updates;
    uint32_t link_refreshes;
    uint32_t link_losses;
    uint32_t send_attempts;
    uint32_t send_successes;
    uint32_t send_failures;
    uint32_t resends;
};

struct tb710fu_pogo_led_status {
    uint8_t desired_caps;
    uint8_t applied_caps;
    uint8_t last_success_caps;
    uint8_t had_success;
    uint32_t link_epoch;
    uint32_t applied_epoch;
    uint32_t system_updates;
    uint32_t link_refreshes;
    uint32_t link_losses;
    uint32_t send_attempts;
    uint32_t send_successes;
    uint32_t send_failures;
    uint32_t resends;
};

void tb710fu_pogo_led_init(struct tb710fu_pogo_led_state *state);
void tb710fu_pogo_led_note_host_caps(struct tb710fu_pogo_led_state *state,
                                     unsigned caps_on);
void tb710fu_pogo_led_note_host_caps_suppressed(struct tb710fu_pogo_led_state *state);
void tb710fu_pogo_led_note_local_toggle(struct tb710fu_pogo_led_state *state);
void tb710fu_pogo_led_note_link_lost(struct tb710fu_pogo_led_state *state);
void tb710fu_pogo_led_note_link_refresh(struct tb710fu_pogo_led_state *state);
int tb710fu_pogo_led_wants_send(const struct tb710fu_pogo_led_state *state);
void tb710fu_pogo_led_note_send(struct tb710fu_pogo_led_state *state,
                                unsigned sent_caps, int ok);
void tb710fu_pogo_led_snapshot(const struct tb710fu_pogo_led_state *state,
                               struct tb710fu_pogo_led_status *out);

#endif /* TB710FU_POGO_LED_H */
