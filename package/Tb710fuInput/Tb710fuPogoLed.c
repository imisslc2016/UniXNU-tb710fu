/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Tb710fuPogoLed.h"

#include <string.h>

void tb710fu_pogo_led_init(struct tb710fu_pogo_led_state *state)
{
    if (state) memset(state, 0, sizeof(*state));
}

void tb710fu_pogo_led_note_host_caps(struct tb710fu_pogo_led_state *state,
                                     unsigned caps_on)
{
    if (!state) return;
    state->desired_caps = caps_on ? 1u : 0u;
    ++state->system_updates;
}

void tb710fu_pogo_led_note_host_caps_suppressed(struct tb710fu_pogo_led_state *state)
{
    if (!state) return;
    ++state->system_updates;
}

void tb710fu_pogo_led_note_local_toggle(struct tb710fu_pogo_led_state *state)
{
    if (!state) return;
    state->desired_caps = state->desired_caps ? 0u : 1u;
}

void tb710fu_pogo_led_note_link_lost(struct tb710fu_pogo_led_state *state)
{
    if (!state) return;
    state->applied_caps = 0u;
    state->applied_epoch = 0u;
    ++state->link_losses;
}

void tb710fu_pogo_led_note_link_refresh(struct tb710fu_pogo_led_state *state)
{
    if (!state) return;
    ++state->link_epoch;
    if (state->link_epoch == 0u) state->link_epoch = 1u;
    state->applied_caps = 0u;
    state->applied_epoch = 0u;
    ++state->link_refreshes;
    if (state->had_success != 0u && state->last_success_caps == state->desired_caps) {
        ++state->resends;
    }
}

int tb710fu_pogo_led_wants_send(const struct tb710fu_pogo_led_state *state)
{
    if (!state) return 0;
    if (state->applied_epoch != state->link_epoch) return 1;
    return state->applied_caps != state->desired_caps;
}

void tb710fu_pogo_led_note_send(struct tb710fu_pogo_led_state *state,
                                unsigned sent_caps, int ok)
{
    uint8_t applied;

    if (!state) return;
    ++state->send_attempts;
    if (!ok) {
        state->applied_caps = 0u;
        state->applied_epoch = 0u;
        ++state->send_failures;
        return;
    }
    applied = sent_caps ? 1u : 0u;
    state->applied_caps = applied;
    state->applied_epoch = state->link_epoch;
    state->last_success_caps = applied;
    state->had_success = 1u;
    ++state->send_successes;
}

void tb710fu_pogo_led_snapshot(const struct tb710fu_pogo_led_state *state,
                               struct tb710fu_pogo_led_status *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!state) return;
    out->desired_caps = state->desired_caps;
    out->applied_caps = state->applied_caps;
    out->last_success_caps = state->last_success_caps;
    out->had_success = state->had_success;
    out->link_epoch = state->link_epoch;
    out->applied_epoch = state->applied_epoch;
    out->system_updates = state->system_updates;
    out->link_refreshes = state->link_refreshes;
    out->link_losses = state->link_losses;
    out->send_attempts = state->send_attempts;
    out->send_successes = state->send_successes;
    out->send_failures = state->send_failures;
    out->resends = state->resends;
}
