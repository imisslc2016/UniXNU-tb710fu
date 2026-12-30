// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <sys/param.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

#include "Tb710fuBacklightControl.h"
#include "Tb710fuInput.h"
#include "Tb710fuPogoLed.h"

extern int tb710fu_pogo_led_status_snapshot(struct tb710fu_pogo_led_status *out);

static int panel_brightness_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;

    int percent;
    if (req->oldptr) {
        const int error = tb710fu_backlight_panel_get(&percent);
        if (error) return error;
        const int copy_error = SYSCTL_OUT(req, &percent, sizeof(percent));
        if (copy_error) return copy_error;
    } else if (!req->newptr) {
        return SYSCTL_OUT(req, NULL, sizeof(percent));
    }

    if (!req->newptr) return 0;
    if (req->newlen != sizeof(percent)) return EINVAL;
    const int error = SYSCTL_IN(req, &percent, sizeof(percent));
    return error ? error : tb710fu_backlight_panel_set(percent);
}

/* The handler applies normal IOService console/root policy to writes. */
SYSCTL_PROC(_kern, OID_AUTO, tb710fu_brightness,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, panel_brightness_sysctl, "I", "TB710FU panel brightness in percent");

static int auto_brightness_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    int val = tb710fu_backlight_auto_get_enabled();
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    tb710fu_backlight_auto_enable(val != 0);
    return 0;
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_auto_brightness,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, auto_brightness_sysctl, "I", "TB710FU ambient-light auto-brightness enable (0/1)");

static int cover_closed_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    int val = tb710fu_cover_is_closed();
    return SYSCTL_OUT(req, &val, sizeof(val));
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_cover_closed,
    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, cover_closed_sysctl, "I", "TB710FU flip-cover Hall sensor GPIO66 (1=closed 0=open -1=unmapped)");

static int torch_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    int val = tb710fu_torch_get_ma();
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    return tb710fu_torch_set_ma(val);
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_torch,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, torch_sysctl, "I", "TB710FU PM8550 rear torch LED current in mA (0=off, 1..200)");

static int double_tap_wake_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    int val = tb710fu_double_tap_wake_get();
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    tb710fu_double_tap_wake_set(val != 0);
    return 0;
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_double_tap_wake,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, double_tap_wake_sysctl, "I", "TB710FU double-tap-to-wake enable (0/1)");

static int no_sleep_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    int val = tb710fu_no_sleep_get();
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    tb710fu_no_sleep_set(val != 0);
    return 0;
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_no_sleep,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, no_sleep_sysctl, "I", "TB710FU keep-awake mode (1=screen-off only, skip deep standby)");

static int standby_status_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    if (req->newptr) return EPERM;
    char status[448];
    const size_t length = tb710fu_standby_status(status, sizeof(status));
    if (!length) return EAGAIN;
    return SYSCTL_OUT(req, status, length + 1u);
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_standby_status,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, standby_status_sysctl, "A", "TB710FU backlight uptime and standby transitions");

static int pen_sleep_sysctl SYSCTL_HANDLER_ARGS
{
    (void)arg1;
    (void)arg2;
    int val = tb710fu_pen_sleep_get();
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val != 0 && val != 1) return EINVAL;
    tb710fu_pen_sleep_set(val);
    return 0;
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_pen_sleep,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, pen_sleep_sysctl, "I", "TB710FU Pro BLE pointer parking during sleep entry (1 default, 0 off)");

static int pen_sleep_status_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    if (req->newptr) return EPERM;
    char status[384];
    const size_t n = tb710fu_pen_sleep_status(status, sizeof(status));
    if (!n) return EAGAIN;
    return SYSCTL_OUT(req, status, n + 1u);
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_pen_sleep_status,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, pen_sleep_status_sysctl, "A", "TB710FU Pro BLE sleep transitions");

static int pen_sleep_detail_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    if (req->newptr) return EPERM;
    char detail[384];
    const size_t n = tb710fu_pen_sleep_detail(detail, sizeof(detail));
    if (!n) return EAGAIN;
    return SYSCTL_OUT(req, detail, n + 1u);
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_pen_sleep_detail,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, pen_sleep_detail_sysctl, "A", "TB710FU Pro BLE sleep end reasons and hold duration");

static int pen_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    int val = tb710fu_pen_get();
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    tb710fu_pen_set(val != 0);
    return 0;
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_pen,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, pen_sysctl, "I", "TB710FU active stylus (Tab Pen Plus) enable (0/1)");

static int torch_status_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    if (req->newptr) return EPERM;
    char status[192];
    const size_t length = tb710fu_torch_status(status, sizeof(status));
    return SYSCTL_OUT(req, status, length + 1u);
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_torch_status,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, torch_status_sysctl, "A", "TB710FU PM8550 rear torch gate, last request and register target");

static int pen_status_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    if (req->newptr) return EPERM;
    char status[1536];
    const size_t length = tb710fu_pen_status(status, sizeof(status));
    return SYSCTL_OUT(req, status, length + 1u);
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_pen_status,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, pen_status_sysctl, "A", "TB710FU NT36532 pen command, HID and report status");

static int touch_status_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    if (req->newptr) return EPERM;
    char status[512];
    const size_t length = tb710fu_touch_status(status, sizeof(status));
    return SYSCTL_OUT(req, status, length + 1u);
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_touch_status,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, touch_status_sysctl, "A", "TB710FU NT36532 native and keyboard contacts, mode and HID delivery");

static int pen_activity_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    uint32_t activity = tb710fu_pen_activity();
    return SYSCTL_OUT(req, &activity, sizeof(activity));
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_pen_activity,
    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, pen_activity_sysctl, "IU", "TB710FU pen approach sequence and dock state");

static int pen_pairing_sysctl SYSCTL_HANDLER_ARGS
{
    (void)arg1;
    (void)arg2;
    int val = tb710fu_pen_pairing_get();
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (!err && req->newptr) tb710fu_pen_pairing_set(val != 0);
    return err;
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_pen_pairing,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, pen_pairing_sysctl, "I", "TB710FU manual pen discovery request (0=stop, 1=up to 30s)");

static int pen_ink_sysctl SYSCTL_HANDLER_ARGS
{
    (void)arg1;
    (void)arg2;
    int val = tb710fu_pen_ink_get();
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val != 0 && val != 1) return EINVAL;
    tb710fu_pen_ink_set(val);
    return 0;
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_pen_ink,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, pen_ink_sysctl, "I", "Native pen coordinates (0=steady taps, 1=exact ink, from next down)");

static int pen_quiet_sysctl SYSCTL_HANDLER_ARGS
{
    (void)arg1;
    (void)arg2;
    int val = tb710fu_pen_quiet_get();
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val != 0 && val != 1) return EINVAL;
    tb710fu_pen_quiet_set(val);
    return 0;
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_pen_quiet,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, pen_quiet_sysctl, "I", "Coalesce steady pen samples during desktop taps (0=off, 1=on)");

static int pen_profile_sysctl SYSCTL_HANDLER_ARGS
{
    (void)arg1;
    (void)arg2;
    int val = tb710fu_pen_profile_get();
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val != 0 && val != 1) return EINVAL;
    if (val && !tb710fu_pen_get()) return EBUSY;
    tb710fu_pen_profile_set(val);
    return 0;
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_pen_profile,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, pen_profile_sysctl, "I", "SPI pen profile (0=automatic, 1=Tab Pen Pro until disabled or reboot)");

static int pen_pro_sysctl SYSCTL_HANDLER_ARGS
{
    (void)arg1;
    (void)arg2;
    int val = tb710fu_pen_pro_get();
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (!err && req->newptr) {
        if (val != 0 && val != 1) return EINVAL;
        tb710fu_pen_pro_set(val);
    }
    return err;
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_pen_pro_link,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, pen_pro_sysctl, "I", "TB710FU Lenovo Tab Pen Pro link (0=release, 1=renew for 65s)");

static int pogo_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    int val = tb710fu_pogo_get();
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    tb710fu_pogo_set(val != 0);
    return 0;
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_pogo,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, pogo_sysctl, "I", "TB710FU 3-pin Pogo keyboard/touchpad enable (0/1)");

static int pogo_attached_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    int val = tb710fu_pogo_attached_get();
    return SYSCTL_OUT(req, &val, sizeof(val));
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_pogo_attached,
    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, pogo_attached_sysctl, "I", "TB710FU Pogo keyboard plug sensor GPIO81 (1=attached 0=detached -1=unmapped)");

static int pogo_led_status_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    struct tb710fu_pogo_led_status status;
    const int error = tb710fu_pogo_led_status_snapshot(&status);
    if (error) return error;
    return SYSCTL_OUT(req, &status, sizeof(status));
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_pogo_led_status,
    CTLTYPE_STRUCT | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, pogo_led_status_sysctl, "S,tb710fu_pogo_led_status",
    "TB710FU Pogo LED host value, applied value and link/send counters");
