/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Entry points exported by Tb710fuInputProbe.cpp for the boot-time service
 * list in package/Macos27Services.cpp. Everything else in this directory is
 * plain C and is meant to be called only from those three functions.
 */
#ifndef TB710FU_INPUT_H
#define TB710FU_INPUT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Reads tb710fu-touch / tb710fu-keys (and the tuning args) from the boot
 * arguments and starts the subsystems that are switched on. Returns 0 in every
 * case: this subsystem reports by log line, never by failing the boot. */
int tb710fu_input_start(void);

/* Terminal stop: both worker threads end with thread_terminate(), so a stopped
 * subsystem cannot be restarted in the same boot. */
void tb710fu_input_stop(void);

/* Optional: validate the stock novatek_nt36532_fw.bin packed by the merge as an
 * addon blob. Never uploads anything to the controller. Returns 0 when the
 * image parses and the DLM checksum matches. */
int tb710fu_input_firmware_check(const void *image, unsigned bytes);

/* Shared IOLock-protected SM8650 GCC QUP1 clock vote register (0x152008). */
uint32_t tb710fu_qup1_vote_update(uint32_t mask, uint32_t value);

/* Dual SY7758 backlight power & brightness control (i2c6 master + i2c2 slave). */
void tb710fu_backlight_init(void);
bool tb710fu_backlight_power(bool on);
bool tb710fu_backlight_park(uint32_t *offGeneration);
bool tb710fu_backlight_unpark(uint32_t offGeneration);
bool tb710fu_backlight_is_off(void);
uint32_t tb710fu_backlight_power_gen(void);
/* Returns 1 for dark, 0 for lit, -1 for a busy or unavailable controller. */
int tb710fu_backlight_snapshot(uint32_t *edges, uint64_t *awakeMs, uint64_t *darkMs, uint32_t *failures);
void tb710fu_touch_panel_changed(void);
bool tb710fu_backlight_native_is_zero(void);
int tb710fu_backlight_set_level(uint32_t level);
void tb710fu_backlight_report(void);
int tb710fu_backlight_panel_get(int *percent);
int tb710fu_backlight_panel_set(int percent);
bool tb710fu_backlight_start_native(int *percent);
void tb710fu_backlight_submit_native(uint64_t bits);

/* Ambient-light auto-brightness control (fed by Tb710fuSensors STK6B9X ALS). */
void tb710fu_backlight_auto_enable(int enabled);
int  tb710fu_backlight_auto_get_enabled(void);
void tb710fu_backlight_auto_lux(uint32_t milli_lux);
bool tb710fu_backlight_auto_tick(void);
void tb710fu_backlight_auto_get_info(uint32_t *out_mlux, int32_t *out_trim,
                                     uint32_t *out_goal, uint32_t *out_cur);

/* Native IOHIDDevice sensor bridges (AppleUSBALSService for CoreBrightness
 * System Settings auto-brightness toggle + 3D Accelerometer HID sensor). */
bool tb710fu_hid_als_ready(void);
/* Publish the raw GetReport value even when a push is deferred. Returns
 * the host's current HID Report Interval in milliseconds. */
uint32_t tb710fu_hid_als_cache(uint32_t milli_lux);
bool tb710fu_hid_als_report(uint32_t milli_lux);
bool tb710fu_hid_accel_ready(void);
void tb710fu_hid_accel_report(int16_t gx_mg, int16_t gy_mg, int16_t gz_mg);

/* Flip-cover Hall sensor (TLMM GPIO66) and PM8550 rear torch LED (0..200 mA). */
int tb710fu_cover_is_closed(void);
int tb710fu_torch_get_ma(void);
int tb710fu_torch_set_ma(int ma);

/* Double-tap-to-wake enable (0/1). */
int tb710fu_double_tap_wake_get(void);
void tb710fu_double_tap_wake_set(int enabled);

/* Keep-awake / no-sleep mode (0/1): screen off only, skip deep standby sleep. */
int tb710fu_no_sleep_get(void);
void tb710fu_no_sleep_set(int enabled);

/* NT36532 active stylus and CPS8601 magnetic charging dock. */
int tb710fu_pen_get(void);
int tb710fu_pen_sleep_get(void);
void tb710fu_pen_sleep_set(int enabled);
size_t tb710fu_pen_sleep_status(char *dst, size_t capacity);
size_t tb710fu_pen_sleep_detail(char *dst, size_t capacity);
uint32_t tb710fu_pen_activity(void);
uint32_t tb710fu_pen_dock_state(void);
// Internal HCI matching only. +/-1 is the dock, +/-2 is an off-dock
// tip page from this search. No identifier is returned to userspace.
int tb710fu_pen_dock_compare(const uint8_t *address, uint64_t now_ms);
uint64_t tb710fu_pen_search_tip(void);
/* One cached snapshot. No hardware reads, device identifiers or coordinates. */
struct tb710fu_pen_dock_snapshot {
    int hall, hall_age_ms;
    unsigned activity;
    const char *phase, *reason, *charging;
    int percent, age_ms;
    unsigned peer_state; /* 0 absent, 1 attached, 2 recently removed */
};
struct tb710fu_pen_dock_snapshot tb710fu_pen_dock_read(uint64_t now_ms);
size_t tb710fu_torch_status(char *dst, size_t capacity);
size_t tb710fu_standby_status(char *dst, size_t capacity);
size_t tb710fu_pen_status(char *dst, size_t capacity);
size_t tb710fu_touch_status(char *dst, size_t capacity);
void tb710fu_pen_set(int enabled);
int tb710fu_pen_pairing_get(void);
void tb710fu_pen_pairing_set(int searching);
int tb710fu_pen_quiet_get(void);
void tb710fu_pen_quiet_set(int quiet);
int tb710fu_pen_ink_get(void);
void tb710fu_pen_ink_set(int ink);
int tb710fu_pen_profile_get(void);
void tb710fu_pen_profile_set(int manual);
int tb710fu_pen_pro_get(void);
void tb710fu_pen_pro_set(int connected);
void tb710fu_pen_dock_init(void);
void tb710fu_pen_dock_poll(uint64_t now_ms);
void tb710fu_pen_dock_suspend(int sleeping);
void tb710fu_pen_dock_off(void);

/* Original 3-pin Pogo keyboard/touchpad enable (0/1) and plug state. */
int tb710fu_pogo_get(void);
void tb710fu_pogo_set(int enabled);
int tb710fu_pogo_attached_get(void);

/* COM5 diagnostic report for touch and hardware keys. */
void tb710fu_input_report(void);

#ifdef __cplusplus
}
#endif

#endif /* TB710FU_INPUT_H */
