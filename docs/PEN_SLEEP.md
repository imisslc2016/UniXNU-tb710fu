# Lenovo Tab Pen Pro and software sleep

The SPI digitizer and the companion BLE pointer have independent roles. Some
sleep attempts record fresh user activity from the latter immediately after
WillSleep. This experiment keeps normal SPI input, pressure, BLE pairing and
the charging dock intact.

## Behavior

- A board sleep request or WillSleep arms one four-second awake-time interval.
  A repeated notice shares the deadline. Device matching and the exclusive open
  run in a work item. The key poller handles expiry. Neither masked board code
  nor the timer interrupt performs a registry scan.
- Only the single matching Lenovo Tab Pen Pro BLE device is eligible. Both
  ends of the path must identify the 17ef/61a1 pointer. The HID interface,
  event service and mouse, physical pointer and consumer collections are
  checked. Unrelated devices, keyboards, ambiguous chains and busy clients
  do not qualify.
- The companion buttons may be unavailable during entry. Wake, rejection,
  cancellation, successful relight, pen disable, driver stop and timeout
  release ownership. The deadline uses awake time and the worker runs
  asynchronously.
- The optional series has one board-specific XNU change. It ignores only a
  fallback null-event display tickle from the exact device while the same
  ownership token is live. Other events, pointers and normal system policies
  continue through the original path. This counter can stay zero even with
  successful acquisition.
- The control is `kern.tb710fu_pen_sleep` (1 on, 0 off). It starts at 1 in
  this review candidate and resets on reboot. Changing it does not alter
  the pen preference or pressure profile.

## Verify

Read `kern.tb710fu_pen_sleep_status`, `kern.tb710fu_pen_sleep_detail` and
`kern.tb710fu_standby_status` before and after each single sleep attempt.
Compare the entry and restore deltas, OS timestamps and the difference
between continuous and awake clocks. Check a lit desktop as well as an
already dark panel. Keep the pen enabled for both settings of the control.

Confirm no pending or active ownership after wake. Check the first stroke,
pressure, double click, BLE buttons, dock state and Wi-Fi. Also exercise a
cancelled request and a second sleep cycle. A blank screen, a named activity
record or a successful exclusive open by itself cannot prove platform sleep.
This experimental series is independent of the optional audio controller.
