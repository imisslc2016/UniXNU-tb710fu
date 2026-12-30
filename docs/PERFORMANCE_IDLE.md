# CPU and GPU idle policy on TB710FU

## Short work and display bursts

The governor and scheduler serialize EPSS writes per domain. The scheduler
uses a try-lock, checks the current cap again, and only raises a vote.
A missing lock leaves the periodic governor in charge. Automatic mode keeps
the existing 35% table knee for an isolated user-initiated task on the X4.
A long-running foreground task gets one opportunity to raise its request at
quantum expiry. The callback adds no periodic timer.

Automatic mode retains the ordinary frame tail by default.
`kern.tb710fu_auto_short_tail` selects the shorter isolated-frame policy
for a controlled comparison. Keep mode, display rate and workload constant.
Count actual `short_frame_tails` before interpreting timing changes.
The governor reads the power mode after waiting. A new work interval,
interaction or panel notification can wake an armed wait early.

## A750 and thermal sampling

GMU acknowledgement loops consume the sampled interrupt value. Fence
retirement and waiter registration share a critical section.
A first accepted submission wakes the idle GPU worker. Submissions while
the backlight is off do not request a display interaction boost.
Sample age, outstanding work, bandwidth demand and thermal headroom bound
the longer waits. Unknown or stale values keep the shorter path.

## Observability

Run `python3 scripts/run-host-tests.py` for policy and driver replays.
`kern.tb710fu_idle_stats` returns dispatch totals, CPU and A750 decisions,
radio wait classes, sensor waits and CDC backoffs. The optional Wi-Fi and
sensor readers must both be available. Missing CDC data uses -1. Counters
measure decisions and waits, not energy or individual hardware wakeups.

The panel bridge also notifies the touch, keyboard and sensor workers on a
confirmed physical edge. With the companion drivers, radio waits distinguish
suspended, disabled, burst and quiet operation. Audio uses GLINK and PCM events
when the graph is idle. See the field tool documentation for awake time,
platform sleep time and battery publication age.

## Sources

The [OPPO Pad Mini power policy](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/tree/d717fd6a85d47127bab047015ce098a06aebae1f)
and [OnePlus Pad power work](https://github.com/yzddmr6/onepluspad-2pro-macos/tree/7e6ee045c7da64aacc8f24fb7ec8e6a7ea2e34e0)
informed the idle and wake decisions. This implementation uses the TB710FU
six-core topology, existing A750 thermal limits and local driver interfaces.
