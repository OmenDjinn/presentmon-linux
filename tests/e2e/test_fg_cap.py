# SPDX-License-Identifier: MIT
"""The frame cap on a game with frame generation (src/layer/frame_cap.cpp, src/common/include/pml/fg_status.hpp).

vk_truth --framegen M plays a frame generator: every rendered frame is M presents (M-1 generated, then the real one).
--framegen-shape burst presents them back to back on the game's thread (a generator that runs in the game's thread,
before the layer); async hands the frame to a presenter thread that paces the M presents itself, the generated one
first, with a pacer modelled on FidelityFX frame interpolation's.  The generator is simulated: nothing is
interpolated and it has no GPU load.  The cap is the PRESENTED rate, the game renders at cap / M.

Cases (cap CAP fps, M presents per game frame):
  - burst + Reflex, layer automatic: after three windows of 16 game frames the layer knows M presents per Reflex sleep
    and puts cap / M into the Reflex interval ceil(1e6 * M / cap) us: real frames at cap / M, presents at cap;
  - burst + Reflex, PRESENTMON_CAP_REFLEX=0: the layer waits once per game frame, in the M-th present after each Reflex
    sleep, on an absolute grid of M / cap s; until it has counted M it does not wait at all;
  - async + Reflex: Reflex only, same numbers; once more with a present id on every present, so that the generated
    frames have screen times; with PRESENTMON_CAP_REFLEX=0 the cap is NOT applied (nothing safe to wait on) and the
    status says so;
  - async without Reflex (layout below-async by hand, or recognised by the presenter thread's name): cap not applied,
    frame times as without a cap from the run's first present on, `presentmon cap status` prints "cap not applied:";
  - no frame generation in the app, PRESENTMON_CAP_FG=2 + layout above (the generator sits after the layer): the layer
    sees one present per game frame and paces them at cap / 2;
  - PRESENTMON_CAP_FG=off: the cap acts per game frame as before frame generation was known;
  - async + Reflex with --framegen-oob (every present between out-of-band present markers that carry its game
    frame's id, as vkd3d-proton does for DLSS frame generation): a driver that is told so spaces the PRESENTS by the
    Reflex interval (measured on The Witcher 3, docs/FINDINGS.md), so the interval must then be 1 / cap and not
    M / cap.  Whichever of the two this driver does with the test app, the presents must end up at the cap;
  - two negative controls, the wait in every present of a burst app, once after the driver's present (layout above
    forced) and once before it (early placement): the checks made for each place must catch it.

Not covered by a live test: a real frame-generating game (the marked-presents case was measured on one by hand), FIFO present modes, VRR and fullscreen, a GPU-bound game,
the Multi layout, a burst generator in a game without Reflex in automatic mode, an async generator with M >= 3.

Checks, each against runs where the APP caps itself (--fps cap / M, no layer cap): PAIRS pairs of runs, app-capped and
layer-capped in turn (compare()).  Each violation text starts with the name of its check:
  order    every app present has exactly one layer record, in the order of the app's present calls.  This compares
           the layer's records with the app's calls over the whole run; it does not see what the driver or the
           screen does with them (shown, with on_screen, is the check on the screen);
  drops    where the app has a hand-off mailbox that can drop (async, --framegen-handoff drop): no generated frame
           dropped after SETTLE_S beyond what the app-capped runs drop.  It sees a presenter held up until a second
           frame arrives while one still waits (more than a game frame), not a short wait: cadence is the check for
           that.  The burst shape and the block hand-off cannot drop anything, so the check is not made there;
  shown    no more real frames without a screen time than app-capped; where every present has a present id
           (on_screen): the same for generated frames, no present on screen before the present made before it, no
           more presents sharing a refresh with the one before than app-capped.  Without ids on the generated
           presents the driver reports no screen time for them and none of this is known for them;
  rate     median real-frame interval vs M / cap (REFLEX_RATE_TOL_MS, WAIT_RATE_TOL_MS);
  cadence  the offsets between the presents of one game frame (present_pre of the truth rows) within CADENCE_MS of
           the app-capped runs;
  hold     real frame start to its present call: the median of the WORST layer-capped run (HOLD_MS) and the 99th
           percentile of the median run (P99_MS), against the median app-capped run;
  submit   the same up to the driver's end of the present's queue operations (VK_PRESENT_STAGE_QUEUE_OPERATIONS_END,
           the capture's MsRenderPresentLatency).  No screen and no compositor is in hold and submit; their medians
           repeat to 0.02 ms with the burst shape and 0.04 ms with the async one.  A wait that holds the real frame
           back, before the present call or inside it before the driver's present, shows here;
  screen   real frame start to screen, median and p95 (LATENCY_MED_MS / LATENCY_P95_MS): the median of each side's
           CALM runs, the half of its runs in which the compositor took the frames latest (calm_runs(), below);
  start    no more of a run's first START_PRESENTS presents wait in the call than app-capped (before the layer knows
           the layout it must not wait in a present).
order, drops, shown and start are counts of the WORST run: one bad run fails.  A number that is missing in every run
of a side (no screen times) fails as "no measurement", not as a verdict; a single run without it is left out of that
number's median.  violations() itself is tested without a window on made-up numbers (class Violations below).

The cap of the latency cases is not a round number.  On a fixed-refresh screen a frame waits for the next refresh, 0 to
one refresh interval depending on where in the interval it was presented.  A game frame interval that is a multiple of
the refresh interval (60 fps on 120 Hz) keeps that phase for a whole app-capped run, a different one each run, while
the Reflex interval, 0.05 ms long, drifts through all phases in about 2.7 s.  Such runs cannot be compared.  So the
game frame interval is set to (k + BEAT) refresh intervals (beat_cap): every run then passes through all phases every
100 frames and the medians compare.

Why the screen latency is taken from the calm runs and the runs alternate.  The compositor decides how long before a
refresh it takes a window's newest frame (its lead; here the 5th percentile of screen time - driver's end of the
present over a run's real frames, lead_ms).  Measured 2026-12-13 (RTX 5070 Ti, KWin, 120 Hz fixed refresh, window
composited) in 200 runs of the compared cases: mostly 4.6 to 5.8 ms for this app's bursts (once 3.9) and 3.3 to
5.6 ms for its presenter thread, and a run's median to the screen follows its lead one for one.  In 16 of
the 200 (7 of 100 layer-capped, 9 of 100 app-capped; uncapped runs have it too) the lead was 1.1 to 10.2 ms above the
median of its side's calm runs from the run's first frame to its last, 4.9 to 14.5 ms, and the median to the screen
1.1 to 11.0 ms higher.  They come in groups: once the lead was 6.0, 6.6 and 10.8 ms in three of a case's five
layer-capped runs (4.7 and 5.1 in the other two) and 11.2 ms in two of its five app-capped ones, which put the
median of the layer-capped five 1.06 ms above the other side's with every number up to the driver unchanged.  It is
desktop state, not the cap.  So the screen numbers of a side are the median over calm_runs(): the 3 of its 5 runs
(2 of 3) with the lowest lead.  The runs are picked by the lead and not by their latency, so that a run is not left
out for what a cap did to it before the compositor: the wait in every present, in either control, raises the
latency by 15 to 16 ms and LOWERS the lead by 0.7 to 2.8 ms (0.7 to 1.8 before the driver, 2.3 to 2.8 after it),
so such runs are among the calm ones.  What this cannot see: a cap that raised the latency in one or two of a
side's five runs; one that raised it in three of five is caught when two of the three are calm (7 of 10 ways to
place them; the median of all five caught every one); one that delayed every frame of some runs after the driver
had it looks like the compositor's lead.  hold and submit, on the worst run, cover everything up to the driver in
every run.  With the sides in turn a group of raised runs falls on both.  Every run's numbers are printed
([measure] ... lat_runs, lead_runs, and screen_runs: the runs the screen numbers come from).

The first SETTLE_S seconds of a run are left out of everything but order, start and the slowest
stretch (the layer needs three windows of 16 game frames to lock the layout).

The bounds below say where each comes from; they were measured on a 120 Hz fixed-refresh screen.  Runs on an
otherwise idle machine; skipped on a shared desktop (PML_E2E_SHARED_DESKTOP=1), when the screens sleep, or when the
driver has no VK_NV_low_latency2 (Reflex cases).  PML_E2E_KEEP=<dir> keeps the run directories.
The vk_truth window needs the KWin test rule (~/.claude/scripts/kwin-test-rule add vk_truth) before a run on the desktop.
"""
import math
import os
import re
import threading
import time
import unittest

import pmltest as pt
from pmltest import med, num, pct, show

CAP = 120.0          # presented frames per second the layer is asked for
M = 2                # presents per game frame
APP = ["--present-mode", "mailbox", "--cpu-ms", "1", "--size", "1280x720"]
REPS = 3             # runs per configuration, the metric is the median of them
PAIRS = 5            # compare(): app-capped and layer-capped runs in turn, this many of each
CONTROL_PAIRS = 3    # the same for the negative controls: they move a number by 8 to 17 ms, fewer runs tell that
SECONDS = 9          # length of one run
SETTLE_S = 2.0       # discarded at the start of a run
STATUS_AT_S = 5.0    # when `presentmon cap status` is read (layout locked by then)
START_PRESENTS = 88  # the presents at a run's start looked at for a wait in the call: nearly all of the 96 presents
                     # (three windows of 16 game frames, M = 2) the layer needs before it knows the layout.  Not
                     # more: from the 96th on the cap's own wait is in the call where that is the right place
                     # (test_burst_wait_in_present), and the app-capped side has none
START_CALL_MS = 2.0  # a present call longer than this waited.  A choice between the two measured sides: the longest of
                     # the first calls of a run without a wait was under 0.2 ms, the cap's wait in the controls is 9
                     # to 17 ms
BIN_S = 0.25         # the whole run in pieces of this length, for the slowest stretch (metrics: slow_ms)

# What the status texts must contain, per reason.  The exact sentences come from fgNotAppliedReason / describeFgStatus in
# src/common/include/pml/fg_status.hpp and get reworded: the tests match these short keywords only, so a rewording is
# one edit here.  Matched case-sensitively against the reason after "cap not applied: " (REASON) or the whole status.
REASON_ASYNC_NO_REFLEX = "no Reflex"      # FgWhy::AsyncNoReflex: presenter thread and the game has no Reflex
REASON_REFLEX_OFF = "turned off"          # FgWhy::ReflexOff: presenter thread and Reflex use turned off
REASON_NOT_COUNTED = "cannot be counted"  # FgWhy::NoTicks, automatic layout: a multiplier, no Reflex calls, no hint
STATUS_NOT_APPLIED = "cap not applied:"   # CLI line, printed only for a notable status the layer has acknowledged
STATUS_IN_FORCE = "in force:"
# the method on the "in force: N fps via ..." part (methodName in src/collector/src/cap_cmd.cpp).  Not the bare word
# "Reflex": the frame-generation line says "(Reflex calls)" whatever carries the cap
STATUS_REFLEX = "via Reflex interval"
STATUS_PRESENT_WAIT = "via wait after the present"
STATUS_PRESENT_PACED = "driver spaces the presented frames"   # FgStatus::presentPaced (describeFgStatus)
MARKED_SECONDS = 16  # length of a marked-presents run: the layer needs the 96 presents of the layout, then up to four
MARKED_SETTLE_S = 8.0  # windows of 0.5 s to see how the driver spaces the presents (FgPaceProbe), and may change the
                       # interval once; what is measured starts after that
MARKED_RATE_TOL_PCT = 1.5  # presents per second against the cap.  The driver's own pacing ran 0.4 % fast on the game
                           # (FINDINGS); the fault this test is for is a factor of M


def not_applied_reason(status):
    """The text after 'cap not applied:' in `presentmon cap status` output, None when there is no such line."""
    for line in (status or "").splitlines():
        if line.startswith(STATUS_NOT_APPLIED):
            return line[len(STATUS_NOT_APPLIED):].strip()
    return None


# Bounds.  "Measured" is 2026-12-13 on an RTX 5070 Ti, driver 620.85.02, KWin, 120 Hz fixed refresh, with this file's
# app; every bound itself is a choice, some multiple of what was measured.
# NVIDIA enforces the Reflex interval a constant 0.05 ms long (measured 0.051 ms at 8.334 ms and 0.050 to 0.053 ms at
# 18.250 ms; docs/FINDINGS.md section 6), not a percentage.  Bound: about twice that.
REFLEX_RATE_TOL_MS = 0.1
# The layer's own wait runs on an absolute grid.  Measured: within 0.0002 ms of the target.  Bound: 100 times that.
WAIT_RATE_TOL_MS = 0.02
UNCAPPED_TOL_PCT = 3.0      # "frame times unchanged": real-frame interval of a capped-but-not-applied run vs no cap.
                            # Measured: under 0.1 %
SLOW_PCT = 20.0             # the same for the slowest BIN_S of the whole run, start included (worst run against the
                            # median run without a cap).  Measured: under 3 %.  A wait in the first presents, before
                            # the layer knows the layout, slowed the simulated generator to about 88 game frames per
                            # second at the start, 11 times slower than uncapped, and it took 4.7 s to recover
                            # (docs/FINDINGS.md section 6): 50 times this bound
CADENCE_MS = 0.1            # offsets between the presents of one game frame, vs the app-capped runs.  Measured:
                            # differences up to 0.03 ms; the wrong place (negative control) moves them by 8 to 17 ms
LATENCY_MED_MS = 1.0        # median of frame start to screen, median of the calm runs (file comment), above the
                            # app-capped runs.  Measured in 20 comparisons: -0.22 to +0.26 ms (-0.58 to +1.06 ms
                            # with the median of all runs); the calm runs of one side differ by up to 0.6 ms, once
                            # 1.2 and once 1.6 ms.  The bound is a choice above that
LATENCY_P95_MS = 1.5        # p95 of the same.  Measured: -0.30 to +0.20 ms (-0.53 to +1.57 ms with all runs)
HOLD_MS = 0.2               # median of real frame start to its present call, worst run, above the app-capped runs.
                            # Measured: within 0.04 ms; the wrong place adds 8 to 17 ms
SUBMIT_MS = 0.2             # the same up to the driver's end of the present's queue operations.  Measured: 0.07 to
                            # 0.08 ms after the present call's start with and without a 17 ms wait after the driver
P99_MS = 0.5                # 99th percentile of the same two, median run, above the app-capped runs: a wait that
                            # holds back one real frame in 50 and leaves the median alone.  Measured: the p99 of runs
                            # of one configuration differ by 0.2 to 0.6 ms, the two sides' medians by under 0.3 ms
ORDER_HOLES_MAX = 3         # presents between a run's first and last record without a layer record, whole run.
                            # Measured: 0 in every run, with and without a cap; the margin is a choice (a full ring
                            # would lose hundreds)
UNRECORDED_MAX = 8          # presents of the whole run without a record, the ends included (which the holes above do
                            # not see).  Measured: 2 in every run (a capture ends before the run's last presents are
                            # written out); the margin is a choice
LOST_MAX = 2                # presents without a screen time, beyond the app-capped runs.  Measured: 1 a run on both
                            # sides (the run's last present), 2 in one run of 25 with the cap; the margin is a choice
BEAT = 0.19                 # game frame interval = (k + BEAT) refresh intervals: 100 phases, each every 100 frames
REFRESH_MS = 1000.0 / 120   # the screen the bounds above were measured on (fixed refresh)


def beat_cap(nominal, m, refresh_ms):
    """The cap nearest to `nominal` (presented fps, m presents per game frame) whose game frame interval is
    (k + BEAT) refresh intervals, k >= 1."""
    k = max(1, round(1000.0 * m / nominal / refresh_ms))
    return 1000.0 * m / ((k + BEAT) * refresh_ms)


def last_cap_line(log):
    """The layer's last "frame cap: ... fps on swapchain" log line (it writes one per change of its decision)."""
    lines = [l for l in (log or "").splitlines() if "frame cap: " in l and " fps on swapchain " in l]
    return lines[-1] if lines else ""


def layer_env(cap=CAP, fg=None, layout=None, reflex=True, **extra):
    env = {"PRESENTMON_FPS_CAP": "off" if cap is None else "%g" % cap, "PRESENTMON_LOG": "info"}
    if fg is not None:
        env["PRESENTMON_CAP_FG"] = str(fg)
    if layout is not None:
        env["PRESENTMON_CAP_FG_LAYOUT"] = layout
    if not reflex:
        env["PRESENTMON_CAP_REFLEX"] = "0"
    env.update(extra)
    return env


def fg_app(shape="burst", ll2=True, m=M, handoff=None, fps=None, thread_name=None, ids=False, oob=False):
    """ids: every present carries a present id (--app-present-id), so generated presents get a screen time too; with
    --ll2 alone only the real present has one.  oob: out-of-band present markers around every present (--framegen-oob)."""
    a = APP + ["--framegen", str(m), "--framegen-shape", shape]
    if ll2:
        a.append("--ll2")
    if oob:
        a.append("--framegen-oob")
    if ids:
        a.append("--app-present-id")
    if shape == "async":
        a += ["--framegen-handoff", handoff or "block"]
        if thread_name:
            a += ["--framegen-thread-name", thread_name]
    if fps:
        a += ["--fps", "%g" % fps]
    return a


def can_drop(app):
    """Only an async app with the drop hand-off can lose a generated frame (a mailbox overwritten); burst and block never."""
    return "--framegen-handoff" in app and app[app.index("--framegen-handoff") + 1] == "drop"


def nan_fields(m, base):
    """Names of the numbers a latency/cadence comparison needs that are missing (NaN) in m or base."""
    bad = []
    for name, d in (("capped", m), ("app-capped", base)):
        for k in ("lat_med", "lat_p95", "real_ms", "hold_ms", "submit_ms", "hold_p99", "submit_p99"):
            if not d[k] == d[k]:
                bad.append("%s %s" % (name, k))
        for j, o in enumerate(d["offsets"]):
            if not o == o:
                bad.append("%s offset %d" % (name, j + 1))
    return bad


def metrics(run, m, settle_s=SETTLE_S):
    """Numbers of one run, from the truth rows paired with the layer's records.  Times after the first settle_s
    seconds of real frames only."""
    t = pt.fg_rows(run.truth) if m > 1 else []
    out = {"ok": False}
    if not t:
        return out
    t0 = t[0]["cpu_start_ns"] + int(settle_s * 1e9)
    real = [r for r in t if r["kind"] == 0 and r["cpu_start_ns"] >= t0]
    if len(real) < 20:
        return out
    iv = [(real[i]["cpu_start_ns"] - real[i - 1]["cpu_start_ns"]) / 1e6 for i in range(1, len(real))]
    allp = [r for r in t if r["cpu_start_ns"] >= t0]
    piv = [(allp[i]["present_pre_ns"] - allp[i - 1]["present_pre_ns"]) / 1e6 for i in range(1, len(allp))]
    groups = [g for g in pt.fg_groups(run.truth, m) if g[0]["cpu_start_ns"] >= t0]
    offsets = []
    for j in range(1, m):
        offsets.append(med([(g[j]["present_pre_ns"] - g[j - 1]["present_pre_ns"]) / 1e6 for g in groups]))
    pairs, orphans = pt.pair_records(run.rows, run.truth)
    lat, submit, lead = [], [], []
    gen_n, screen = 0, []          # generated presents, and the screen time of every present that has one, in call order
    for r, tr in pairs:
        if tr["cpu_start_ns"] < t0:
            continue
        until = num(r.get("MsUntilDisplayed"))
        if until is not None:
            screen.append(int(num(r["TimeInQPC"])) + until * 1e6)
        if tr["kind"] != 0:
            gen_n += 1
            continue
        call = int(num(r["TimeInQPC"])) - tr["cpu_start_ns"]   # frame start to the present call, ns
        ready = num(r.get("MsRenderPresentLatency"))           # present call to the driver's end of its queue operations
        if until is not None:
            lat.append(call / 1e6 + until)
        if ready:                                              # 0: the driver reported no time for this present
            submit.append(call / 1e6 + ready)
            if until is not None:
                lead.append(until - ready)
    hold = [(r["present_pre_ns"] - r["cpu_start_ns"]) / 1e6 for r in real]
    rank = {r["present_seq_enter"]: i for i, r in enumerate(t)}   # present_seq_enter also counts the exits
    seqs = [rank[tr["present_seq_enter"]] for _, tr in pairs]
    # The whole run, start included: presents whose call waited among the first START_PRESENTS, and the slowest
    # BIN_S of real frames (the last piece is cut short by the run's end and left out).
    calls = [(r["present_post_ns"] - r["present_pre_ns"]) / 1e6 for r in t]
    first, step, counts = t[0]["present_pre_ns"], int(BIN_S * 1e9), {}
    for r in t:
        if r["kind"] == 0:
            counts[(r["present_pre_ns"] - first) // step] = counts.get((r["present_pre_ns"] - first) // step, 0) + 1
    fewest = min([counts.get(b, 0) for b in range((t[-1]["present_pre_ns"] - first) // step)] or [0])
    out.update({
        "ok": True,
        "real_ms": (real[-1]["cpu_start_ns"] - real[0]["cpu_start_ns"]) / 1e6 / (len(real) - 1),
        "real_med_ms": med(iv),
        "present_ms": sum(piv) / len(piv) if piv else float("nan"),
        "offsets": offsets,
        "lat_med": med(lat),
        "lat_p95": pct(lat, 95),
        "real_lost": len(real) - len(lat),          # real frames without a screen time
        "gen_lost": gen_n - (len(screen) - len(lat)),   # generated presents without one (all of them without ids)
        "screen_back": sum(1 for a, b in zip(screen, screen[1:]) if b < a),
        "screen_same": sum(1 for a, b in zip(screen, screen[1:]) if 0 <= b - a < 1e5),
        "hold_ms": med(hold),
        "hold_p99": pct(hold, 99),
        "submit_ms": med(submit),
        "submit_p99": pct(submit, 99),
        "lead_ms": pct(lead, 5),
        "groups": len(groups),
        "dropped": sum(r["dropped_before"] for r in t if r["cpu_start_ns"] >= t0),
        "start_waits": sum(1 for c in calls[:START_PRESENTS] if c > START_CALL_MS),
        "slow_ms": 1000.0 * BIN_S / fewest if fewest else float("inf"),
        "presents": len(t),
        "records": len(run.rows),
        "orphans": len(orphans),
        "unrecorded": len(t) - len({tr["present_seq_enter"] for _, tr in pairs}),
        "order_gaps": sum(1 for a, b in zip(seqs, seqs[1:]) if b <= a),
        "order_holes": sum(1 for a, b in zip(seqs, seqs[1:]) if b > a + 1),
    })
    return out


# Counts of something wrong: the worst run counts.
WORST_KEYS = ("order_gaps", "order_holes", "orphans", "unrecorded", "dropped", "real_lost", "gen_lost", "screen_back", "screen_same",
              "start_waits")
ALSO_WORST_KEYS = ("hold_ms", "submit_ms", "slow_ms")   # median here, and the worst run as hold_worst / ...


SCREEN_KEYS = ("lat_med", "lat_p95")   # taken from the calm runs only


def calm_runs(samples):
    """The half of a side's runs (3 of 5, 2 of 3) with the lowest compositor lead: the runs its screen numbers come
    from (file comment).  A run without a lead (no driver or screen times) comes last."""
    def lead(s):
        return math.inf if math.isnan(s["lead_ms"]) else s["lead_ms"]
    return sorted(samples, key=lead)[:(len(samples) + 1) // 2]


def aggregate(samples):
    """One dict from the runs of a configuration: the median of each number, except WORST_KEYS (max) and SCREEN_KEYS
    (median of calm_runs()).  A run without a value (NaN) is left out of that number.  "runs" keeps the single runs,
    "calm" the positions of the calm ones."""
    def vals(k, runs=samples):
        return [s[k] for s in runs if not (isinstance(s[k], float) and math.isnan(s[k]))] or [float("nan")]
    calm = calm_runs(samples)
    keys = [k for k in samples[0] if k not in ("ok", "offsets")]
    out = {k: med(vals(k, calm if k in SCREEN_KEYS else samples)) for k in keys if k not in WORST_KEYS}
    out["calm"] = sorted(i for i, s in enumerate(samples) if any(s is c for c in calm))
    for k in WORST_KEYS:
        out[k] = max(s[k] for s in samples)
    for k in ALSO_WORST_KEYS:
        out[k.replace("_ms", "_worst")] = max(vals(k))
    out["offsets"] = [med([s["offsets"][j] for s in samples]) for j in range(len(samples[0]["offsets"]))]
    out["runs"] = samples
    return out


def violations(m, base, target_ms, rate_tol_ms, check_drops=False, on_screen=False):
    """Everything the checks object to in the aggregated metrics m, against the app-capped base.  Every text starts
    with the name of its check and a colon (tags()).  on_screen: every present of the app carries a present id, so
    the generated presents have screen times too."""
    v = []
    if m["order_gaps"] or m["orphans"]:
        v.append("order: %d records out of order, %d in no present call" % (m["order_gaps"], m["orphans"]))
    if m["order_holes"] > ORDER_HOLES_MAX:
        v.append("order: %d presents without a record" % m["order_holes"])
    if m["unrecorded"] > UNRECORDED_MAX:
        v.append("order: %d presents of the whole run without a record" % m["unrecorded"])
    if check_drops and m["dropped"] > base["dropped"]:
        v.append("drops: %d generated frames dropped by the app, %d without a layer cap" % (m["dropped"], base["dropped"]))
    if m["real_lost"] > base["real_lost"] + LOST_MAX:
        v.append("shown: %d real frames without a screen time, %d with the app capped" % (m["real_lost"], base["real_lost"]))
    if on_screen:
        if m["gen_lost"] > base["gen_lost"] + LOST_MAX:
            v.append("shown: %d generated frames without a screen time, %d with the app capped" % (m["gen_lost"], base["gen_lost"]))
        if m["screen_back"] > base["screen_back"]:
            v.append("shown: %d presents on screen before the present made before them, %d with the app capped" % (m["screen_back"], base["screen_back"]))
        if m["screen_same"] > base["screen_same"] + LOST_MAX:
            v.append("shown: %d presents in the same refresh as the one before, %d with the app capped" % (m["screen_same"], base["screen_same"]))
    if target_ms and not abs(m["real_ms"] - target_ms) <= rate_tol_ms:
        v.append("rate: real frames every %.4f ms, the cap is %.4f ms (bound %.2f ms)" % (m["real_ms"], target_ms, rate_tol_ms))
    for j, (a, b) in enumerate(zip(m["offsets"], base["offsets"])):
        if not abs(a - b) <= CADENCE_MS:
            v.append("cadence: present %d of a frame %.3f ms after the previous, %.3f ms with the app capped (bound %.2f ms)" % (j + 1, a, b, CADENCE_MS))
    if not m["lat_med"] - base["lat_med"] <= LATENCY_MED_MS:
        v.append("screen: median %.2f ms from frame start to screen in the calm runs, %.2f ms with the app capped (bound +%.1f ms)" % (m["lat_med"], base["lat_med"], LATENCY_MED_MS))
    if not m["lat_p95"] - base["lat_p95"] <= LATENCY_P95_MS:
        v.append("screen: p95 %.2f ms from frame start to screen in the calm runs, %.2f ms with the app capped (bound +%.1f ms)" % (m["lat_p95"], base["lat_p95"], LATENCY_P95_MS))
    if not m["hold_worst"] - base["hold_ms"] <= HOLD_MS:
        v.append("hold: real frame presented %.3f ms after its start in the worst run, %.3f ms with the app capped (bound +%.1f ms)" % (m["hold_worst"], base["hold_ms"], HOLD_MS))
    if not m["hold_p99"] - base["hold_p99"] <= P99_MS:
        v.append("hold: p99 %.3f ms from a real frame's start to its present, %.3f ms with the app capped (bound +%.1f ms)" % (m["hold_p99"], base["hold_p99"], P99_MS))
    if not m["submit_worst"] - base["submit_ms"] <= SUBMIT_MS:
        v.append("submit: the driver had the real frame's present %.3f ms after the frame's start in the worst run, %.3f ms with the app capped (bound +%.1f ms)" % (m["submit_worst"], base["submit_ms"], SUBMIT_MS))
    if not m["submit_p99"] - base["submit_p99"] <= P99_MS:
        v.append("submit: p99 %.3f ms from a real frame's start to the driver having its present, %.3f ms with the app capped (bound +%.1f ms)" % (m["submit_p99"], base["submit_p99"], P99_MS))
    if m["start_waits"] > base["start_waits"]:
        v.append("start: %d of the run's first %d presents waited in the call, %d with the app capped" % (m["start_waits"], START_PRESENTS, base["start_waits"]))
    return v


def tags(v):
    """The checks that objected: the part before the colon of every violation."""
    return {x.split(":")[0] for x in v}


class Violations(unittest.TestCase):
    """violations() on made-up numbers, no window: each check objects to its own fault and to nothing else, so a
    check that the live runs never trip (order, drops, shown) is known to work."""

    TARGET = 1000.0 * M / CAP

    @staticmethod
    def side(**change):
        """Aggregated metrics of a faultless side (the shape aggregate() returns), with `change` applied."""
        d = {"real_ms": Violations.TARGET, "offsets": [0.05], "lat_med": 10.0, "lat_p95": 13.5, "lead_ms": 5.0,
             "hold_ms": 1.08, "hold_worst": 1.08, "hold_p99": 1.2, "submit_ms": 1.15, "submit_worst": 1.15, "submit_p99": 1.3,
             "order_gaps": 0, "order_holes": 0, "orphans": 0, "unrecorded": 2, "dropped": 0, "real_lost": 1, "gen_lost": 1,
             "screen_back": 0, "screen_same": 0, "start_waits": 0}
        d.update(change)
        return d

    def found(self, check_drops=True, on_screen=True, base=None, **change):
        return tags(violations(self.side(**change), base or self.side(), self.TARGET, WAIT_RATE_TOL_MS,
                               check_drops=check_drops, on_screen=on_screen))

    def test_a_faultless_side_passes(self):
        self.assertEqual(self.found(), set())
        self.assertEqual(self.found(order_holes=ORDER_HOLES_MAX, unrecorded=UNRECORDED_MAX, real_lost=1 + LOST_MAX,
                                    gen_lost=1 + LOST_MAX, screen_same=LOST_MAX), set())

    def test_each_fault_is_caught_by_its_check(self):
        nan = float("nan")
        for want, change in (
                ("order", dict(order_gaps=1)), ("order", dict(orphans=1)),
                ("order", dict(order_holes=ORDER_HOLES_MAX + 1)), ("order", dict(unrecorded=UNRECORDED_MAX + 1)),
                ("drops", dict(dropped=1)),
                ("shown", dict(real_lost=2 + LOST_MAX)), ("shown", dict(gen_lost=2 + LOST_MAX)),
                ("shown", dict(screen_back=1)), ("shown", dict(screen_same=1 + LOST_MAX)),
                ("rate", dict(real_ms=self.TARGET + 2 * WAIT_RATE_TOL_MS)), ("rate", dict(real_ms=nan)),
                ("cadence", dict(offsets=[0.05 + 2 * CADENCE_MS])), ("cadence", dict(offsets=[nan])),
                ("screen", dict(lat_med=10.0 + 1.1 * LATENCY_MED_MS)), ("screen", dict(lat_p95=13.5 + 1.1 * LATENCY_P95_MS)),
                ("screen", dict(lat_med=nan)),
                ("hold", dict(hold_worst=1.08 + 2 * HOLD_MS)), ("hold", dict(hold_p99=1.2 + 2 * P99_MS)),
                ("submit", dict(submit_worst=1.15 + 2 * SUBMIT_MS)), ("submit", dict(submit_p99=1.3 + 2 * P99_MS)),
                ("start", dict(start_waits=1))):
            with self.subTest(want=want, change=change):
                self.assertEqual(self.found(**change), {want})

    def test_what_the_app_capped_side_does_too_is_no_fault(self):
        """Drops, lost and out-of-order screen times count beyond the app-capped runs only."""
        base = self.side(dropped=3, real_lost=4, gen_lost=5, screen_back=2, screen_same=6, start_waits=2)
        self.assertEqual(self.found(base=base, dropped=3, real_lost=4 + LOST_MAX, gen_lost=5 + LOST_MAX, screen_back=2,
                                    screen_same=6 + LOST_MAX, start_waits=2), set())
        self.assertEqual(self.found(base=base, dropped=4), {"drops"})
        self.assertEqual(self.found(base=base, screen_back=3), {"shown"})

    def test_checks_that_are_not_asked_for_stay_silent(self):
        """Without a hand-off that can drop, and without a screen time on every present, those numbers say nothing."""
        self.assertEqual(self.found(check_drops=False, dropped=5), set())
        self.assertEqual(self.found(on_screen=False, gen_lost=500, screen_back=9, screen_same=99), set())
        self.assertEqual(self.found(on_screen=False, real_lost=2 + LOST_MAX), {"shown"})

    def test_a_missing_number_is_named(self):
        nan = float("nan")
        self.assertEqual(nan_fields(self.side(lat_med=nan, offsets=[nan]), self.side(submit_p99=nan)),
                         ["capped lat_med", "capped offset 1", "app-capped submit_p99"])
        self.assertEqual(nan_fields(self.side(), self.side()), [])

    def test_worst_run_counts(self):
        """aggregate(): a count is the worst run's, a time up to the driver the median run's, with the worst kept
        beside it."""
        runs = [dict(self.side(order_gaps=g, hold_ms=h, slow_ms=1.0), ok=True) for g, h in ((0, 1.0), (0, 1.1), (2, 9.0))]
        for r in runs:
            del r["hold_worst"], r["submit_worst"]
        a = aggregate(runs)
        self.assertEqual((a["order_gaps"], a["hold_ms"], a["hold_worst"]), (2, 1.1, 9.0))
        self.assertEqual(tags(violations(a, self.side(), self.TARGET, WAIT_RATE_TOL_MS)), {"order", "hold"})

    def runs(self, lat, lead, add=0.0):
        """Runs as metrics() returns them, with these medians to the screen and compositor leads."""
        out = [dict(self.side(lat_med=a + add, lat_p95=a + add + 3.5, lead_ms=b, slow_ms=1.0), ok=True) for a, b in zip(lat, lead)]
        for r in out:
            del r["hold_worst"], r["submit_worst"]
        return out

    # The runs of the case that failed on 2026-12-13 with nothing wrong up to the driver (file comment): median to
    # the screen and lead of every run, layer-capped and app-capped.
    LAT, LEAD = (11.68, 9.99, 9.83, 11.47, 17.72), (6.60, 5.05, 4.71, 6.02, 10.81)
    BASE_LAT, BASE_LEAD = (18.24, 10.21, 10.01, 18.46, 10.41), (11.21, 5.16, 4.94, 11.21, 5.43)

    def test_screen_numbers_come_from_the_calm_runs(self):
        """aggregate(): the screen numbers are the median of the runs with the lowest lead, so runs the compositor
        held up do not decide; a cap that is late in every run, or in the calm ones, still fails."""
        nan = float("nan")
        base = aggregate(self.runs(self.BASE_LAT, self.BASE_LEAD))
        a = aggregate(self.runs(self.LAT, self.LEAD))
        self.assertEqual((a["calm"], a["lat_med"], base["calm"], base["lat_med"]), ([1, 2, 3], 9.99, [1, 2, 4], 10.21))
        self.assertEqual(a["lat_p95"], 9.99 + 3.5)
        self.assertEqual(tags(violations(a, base, self.TARGET, WAIT_RATE_TOL_MS)), set())
        late = aggregate(self.runs(self.LAT, self.LEAD, add=1.1 * LATENCY_MED_MS + 0.22))
        self.assertEqual(tags(violations(late, base, self.TARGET, WAIT_RATE_TOL_MS)), {"screen"})
        # late before the compositor in two of the three calm runs: the lead does not show it, the latency does
        some = self.runs(self.LAT, self.LEAD)
        for i in (1, 2):
            some[i]["lat_med"] += 3.0
        self.assertEqual(tags(violations(aggregate(some), base, self.TARGET, WAIT_RATE_TOL_MS)), {"screen"})
        # three runs: two are calm, and the number is their mean
        three = aggregate(self.runs((10.0, 18.0, 10.4), (5.0, 11.0, 5.2)))
        self.assertEqual((three["calm"], three["lat_med"]), ([0, 2], 10.2))
        # a run without a lead is taken last; without any screen time in the calm runs there is no number
        gaps = aggregate(self.runs((nan, 10.0, 10.1, 10.2, 17.0), (nan, 5.0, 5.1, 5.2, 11.0)))
        self.assertEqual((gaps["calm"], gaps["lat_med"]), ([1, 2, 3], 10.1))
        none = aggregate(self.runs((nan, nan, nan), (nan, nan, nan)))
        self.assertTrue(math.isnan(none["lat_med"]))
        self.assertEqual(tags(violations(none, base, self.TARGET, WAIT_RATE_TOL_MS)), {"screen"})


@pt.not_on_shared_desktop("the cap checks measure timing and need an otherwise idle machine")
class FgCap(pt.LiveCase):
    _cache = {}

    def cap_for(self, m=M, nominal=CAP):
        """The cap of the latency cases: near `nominal`, off the refresh grid of the window's screen (beat_cap).  The
        refresh interval is the driver's, from the layer's log of a short run."""
        if "refresh_ms" not in self._cache:
            run = pt.run_scenario(["--seconds", "3"] + APP, env_extra=layer_env(None))
            self.need(run)
            found = re.search(r"refresh cycle (\d+) ns", run.stderr or "")
            self._cache["refresh_ms"] = int(found.group(1)) / 1e6 if found else None
        refresh = self._cache["refresh_ms"]
        if not refresh:
            self.skipTest("no refresh cycle from the driver: the latency of two runs cannot be compared")
        if abs(refresh - REFRESH_MS) > 0.05 and not self._cache.get("refresh_noted"):
            self._cache["refresh_noted"] = True
            show("note: the bounds of this file were measured on a 120 Hz fixed-refresh screen, this one differs", refresh_ms=refresh)
        return beat_cap(nominal, m, refresh)

    def run_one(self, app, env, seconds=SECONDS, status=False):
        """One vk_truth run with a capture; with status, `presentmon cap status` is read while it runs.
        Returns (run, status text or None)."""
        before = set(pt.pgrep("vk_truth"))
        got = {}

        def drive():
            pid, end = None, time.time() + 20
            while pid is None and time.time() < end:
                for p in pt.pgrep("vk_truth"):
                    if p not in before and os.path.exists(pt.SEGMENT_FMT % p):
                        pid = p
                time.sleep(0.05)
            if pid is None:
                return
            time.sleep(STATUS_AT_S)
            rc, out, err = pt.run_pm(["cap", "status", "--process_id", str(pid)])
            got["status"] = (rc, out + err)

        th = None
        if status:
            th = threading.Thread(target=drive, daemon=True)
            th.start()
        run = pt.run_scenario(["--seconds", str(seconds)] + app, env_extra=env)
        if th:
            th.join(15)
        self.need(run)
        self.assertRun(run)
        text = None
        if status:
            self.assertIn("status", got, "the CLI ran while the app did\n" + run.describe())
            self.assertEqual(got["status"][0], 0, "presentmon cap status: %s" % got["status"][1])
            text = got["status"][1]
        return run, text

    def sample(self, app, env, m, status=False):
        """Metrics of one run; (metrics, status text or None, layer log).  Skips when the run cannot be set up."""
        run, st = self.run_one(app, env, status=status)
        one = metrics(run, m)
        self.assertTrue(one["ok"], "no usable frames\n" + run.describe())
        return one, st, run.stderr

    def measure(self, app, env, m=M, reps=REPS, status=False):
        """Aggregated metrics of reps runs (first status text too)."""
        samples, text, log = [], None, None
        for i in range(reps):
            one, st, log = self.sample(app, env, m, status=status and i == 0)
            text = st if st is not None else text
            samples.append(one)
        agg = aggregate(samples)
        agg["status"], agg["log"] = text, log
        return agg

    def compare(self, app, env, m=M, cap=CAP, status=False, pairs=PAIRS):
        """`pairs` pairs of runs in turn: the app capping itself at cap / m with no layer cap, then the same app under
        env.  Returns (layer-capped, app-capped), both aggregated.  In turn and not in two blocks: see the file comment."""
        capped, base, text, log = [], [], None, None
        for i in range(pairs):
            base.append(self.sample(app + ["--fps", "%g" % (cap / m)], layer_env(None), m)[0])
            one, st, log = self.sample(app, env, m, status=status and i == 0)
            text = st if st is not None else text
            capped.append(one)
        agg = aggregate(capped)
        agg["status"], agg["log"] = text, log
        return agg, aggregate(base)

    def uncapped(self, app, m=M):
        key = ("uncapped", tuple(app), m)
        if key not in self._cache:
            self._cache[key] = self.measure(app, layer_env(None), m)
        return self._cache[key]

    def plain_interval_ms(self, run):
        """Mean interval between the presents of an app without frame generation, SETTLE_S discarded."""
        t = run.truth
        self.assertGreater(len(t), 100, run.describe())
        t0 = t[0]["present_pre_ns"] + int(SETTLE_S * 1e9)
        p = [r["present_pre_ns"] for r in t if r["present_pre_ns"] >= t0]
        self.assertGreater(len(p), 100, run.describe())
        return (p[-1] - p[0]) / 1e6 / (len(p) - 1)

    def report(self, label, m, base, **kv):
        show(label, real_ms=m["real_ms"], present_ms=m["present_ms"], offsets=m["offsets"], base_offsets=base["offsets"],
             lat_med=m["lat_med"], base_lat_med=base["lat_med"], lat_p95=m["lat_p95"], base_lat_p95=base["lat_p95"],
             hold_worst=m["hold_worst"], base_hold_ms=base["hold_ms"], hold_p99=m["hold_p99"], base_hold_p99=base["hold_p99"],
             submit_worst=m["submit_worst"], base_submit_ms=base["submit_ms"],
             submit_p99=m["submit_p99"], base_submit_p99=base["submit_p99"],
             dropped=m["dropped"], base_dropped=base["dropped"], start_waits=m["start_waits"],
             order_holes=m["order_holes"], base_order_holes=base["order_holes"],
             unrecorded=m["unrecorded"], base_unrecorded=base["unrecorded"],
             real_lost=m["real_lost"], base_real_lost=base["real_lost"], gen_lost=m["gen_lost"], base_gen_lost=base["gen_lost"],
             screen_back=m["screen_back"], screen_same=m["screen_same"], base_screen_same=base["screen_same"],
             records=m["records"], presents=m["presents"], **kv)
        runs = lambda d, k: " ".join("%.2f" % r[k] for r in d["runs"])
        show(label + ", every run", lat_runs=runs(m, "lat_med"), base_lat_runs=runs(base, "lat_med"),
             p95_runs=runs(m, "lat_p95"), base_p95_runs=runs(base, "lat_p95"),
             lead_runs=runs(m, "lead_ms"), base_lead_runs=runs(base, "lead_ms"),
             screen_runs=" ".join(str(i + 1) for i in m["calm"]), base_screen_runs=" ".join(str(i + 1) for i in base["calm"]),
             hold_p99_runs=runs(m, "hold_p99"), base_hold_p99_runs=runs(base, "hold_p99"),
             submit_p99_runs=runs(m, "submit_p99"), base_submit_p99_runs=runs(base, "submit_p99"))

    def measured(self, label, m, base):
        """A missing number (NaN: no screen times, no driver times) is no measurement, and must fail as that: a
        comparison with NaN objects to nothing in a real case and to everything in a control."""
        bad = nan_fields(m, base)
        self.assertEqual(bad, [], "%s: no measurement for %s (not a verdict on the cap)" % (label, ", ".join(bad)))

    def check(self, label, app, m_=M, nominal=CAP, tol=REFLEX_RATE_TOL_MS, status=True, on_screen=False, pairs=PAIRS, **env):
        """Runs capped by the layer (cap_for(m_, nominal), **env to layer_env) against the app capping itself at the
        same rate; returns (metrics, base, violations)."""
        cap = self.cap_for(m_, nominal)
        m, base = self.compare(app, layer_env(cap=cap, **env), m_, cap, status=status, pairs=pairs)
        v = violations(m, base, 1000.0 * m_ / cap, tol, check_drops=can_drop(app), on_screen=on_screen)
        self.report(label, m, base, cap=cap, violations=len(v))
        self.measured(label, m, base)
        return m, base, v

    # -- layer cap through Reflex ------------------------------------------------------------

    def test_burst_reflex_auto(self):
        """Burst + Reflex, layout found by the layer: Reflex interval ceil(1e6 * M / cap) us, no wait in the present."""
        m, base, v = self.check("burst reflex auto", fg_app("burst"))
        self.assertEqual(v, [], "\n".join(v))
        self.assertIn(STATUS_IN_FORCE, m["status"])
        self.assertIn(STATUS_REFLEX, m["status"])
        self.assertIn("via Reflex interval", m["log"])
        self.assertNotIn(STATUS_NOT_APPLIED, m["status"])

    def test_burst_reflex_auto_three_presents(self):
        """The same with M = 3 (cap near 180: real frames near 60)."""
        m, base, v = self.check("burst reflex M=3", fg_app("burst", m=3), m_=3, nominal=180.0)
        self.assertEqual(v, [], "\n".join(v))
        self.assertIn(STATUS_REFLEX, m["status"])
        self.assertNotIn(STATUS_NOT_APPLIED, m["status"])

    def test_async_reflex(self):
        """Async presenter thread + Reflex: paced through Reflex only, the same numbers."""
        # drop hand-off: the one mode in which a generated frame can be lost, so the dropped-frames check can fail.
        # It fails for a presenter held up for more than a game frame; a shorter wait in its presents is cadence's.
        m, base, v = self.check("async reflex", fg_app("async", handoff="drop"))
        self.assertEqual(v, [], "\n".join(v))
        self.assertIn(STATUS_IN_FORCE, m["status"])
        self.assertIn(STATUS_REFLEX, m["status"])
        self.assertNotIn(STATUS_NOT_APPLIED, m["status"])

    def test_async_reflex_on_screen(self):
        """The same with a present id on every present of the app (--app-present-id): the generated frames have a
        screen time too.  No present reaches the screen before the one made before it, and no more presents go
        without a screen time, or share a refresh with the one before, than with the app capping itself."""
        m, base, v = self.check("async reflex, ids", fg_app("async", handoff="drop", ids=True), on_screen=True)
        self.assertEqual(v, [], "\n".join(v))
        # the check is empty when the generated presents have no screen times at all
        self.assertLess(base["gen_lost"], 10, "the app-capped runs have no screen times for generated presents")
        self.assertIn(STATUS_REFLEX, m["status"])
        self.assertNotIn(STATUS_NOT_APPLIED, m["status"])

    def marked(self, label, m_):
        """Presents marked as their game frame's (--framegen-oob), cap CAP.  Returns, for each of REPS runs,
        (presents per second, game frames x M per second) after MARKED_SETTLE_S, and (status text, layer log)."""
        rates, texts = [], []
        for i in range(REPS):
            run, st = self.run_one(fg_app("async", m=m_, oob=True), layer_env(), seconds=MARKED_SECONDS, status=True)
            one = metrics(run, m_, settle_s=MARKED_SETTLE_S)
            self.assertTrue(one["ok"], "no usable frames\n" + run.describe())
            rates.append((1000.0 / one["present_ms"], m_ * 1000.0 / one["real_ms"]))
            texts.append((st or "", run.stderr or ""))
        show(label, presents_per_s=" ".join("%.2f" % r[0] for r in rates), real_x_m_per_s=" ".join("%.2f" % r[1] for r in rates),
             cap=CAP, paced_at_end=" ".join("presents" if STATUS_PRESENT_PACED in last_cap_line(t[1]) else "frames" for t in texts))
        return rates, texts

    def check_marked(self, label, m_):
        """What this test can and cannot show: vk_truth's generator is not the driver's, so whether this driver spaces
        its presents is not known beforehand, and without the layer's handling of the markers the rate would be right
        here too (the driver spacing the sleeps).  The test guards the other direction: the layer takes the markers
        at their word at first (it must have: its log says so, the only sign that the markers reached it), and where
        the driver does not space the presents it has to notice and end at the cap all the same.  The interval at
        1 / cap where the driver does space them was measured by hand on a game (docs/FINDINGS.md)."""
        rates, texts = self.marked(label, m_)
        for (present_rate, real_rate), (status, log) in zip(rates, texts):
            self.assertIn(STATUS_PRESENT_PACED, log, "the layer never took the presents for spaced by the driver: the "
                          "markers did not reach it\n" + log[-2500:])
            self.assertLessEqual(abs(real_rate / CAP - 1.0) * 100.0, MARKED_RATE_TOL_PCT,
                                 "game frames x %d at %.2f per second under a cap of %g (every run: %s)"
                                 % (m_, real_rate, CAP, " ".join("%.2f" % r[1] for r in rates)))
            if m_ == M:
                self.assertIn(STATUS_IN_FORCE, status)
            self.assertNotIn(STATUS_NOT_APPLIED, status)

    def test_marked_presents_reach_the_cap(self):
        """The generator tells the driver which presents are one game frame's.  Whatever the driver makes of it, the
        presents come at the cap: not at cap / M (the interval multiplied where the driver spaces the presents
        itself, the fault found on a DLSS frame generation game) and not above it."""
        self.check_marked("marked presents", M)

    def test_marked_presents_three_per_frame(self):
        """The same with M = 3, the multiplier of the game it was found on."""
        self.check_marked("marked presents M=3", 3)

    def test_cap_fg_off(self):
        """PRESENTMON_CAP_FG=off: the cap counts game frames as before frame generation was known: real frames at the
        cap, like an app without frame generation under the same cap."""
        m = self.measure(fg_app("burst"), layer_env(fg="off"))
        plain = med([self.plain_interval_ms(self.run_one(APP + ["--ll2"], layer_env())[0]) for _ in range(REPS)])
        target = 1000.0 / CAP
        show("fg off", real_ms=m["real_ms"], plain_ms=plain, target_ms=target, present_ms=m["present_ms"])
        self.assertLessEqual(abs(m["real_ms"] - target), REFLEX_RATE_TOL_MS, "real frames every %.4f ms, the cap is %.4f ms" % (m["real_ms"], target))
        self.assertLessEqual(abs(m["real_ms"] - plain), WAIT_RATE_TOL_MS, "real frames every %.4f ms, %.4f ms without frame generation" % (m["real_ms"], plain))

    # -- layer cap by its own wait ------------------------------------------------------------

    def test_burst_wait_in_present(self):
        """Burst + Reflex, PRESENTMON_CAP_REFLEX=0: one wait per game frame, in the M-th present after each Reflex sleep,
        on an absolute grid: the rate holds exactly."""
        m, base, v = self.check("burst wait", fg_app("burst"), tol=WAIT_RATE_TOL_MS, reflex=False)
        self.assertEqual(v, [], "\n".join(v))
        self.assertIn(STATUS_IN_FORCE, m["status"])
        self.assertIn(STATUS_PRESENT_WAIT, m["status"])
        self.assertNotIn(STATUS_NOT_APPLIED, m["status"])

    def test_above_layout_no_framegen_app(self):
        """The generator sits after the layer (the app presents once per game frame): PRESENTMON_CAP_FG=2 with layout
        above and cap 120 paces the app's presents at 60."""
        samples = []
        for i in range(REPS):
            run, st = self.run_one(APP, layer_env(fg=2, layout="above"))
            samples.append(run)
        ivs = []
        for run in samples:
            ivs.append(self.plain_interval_ms(run))
        target = 1000.0 * 2 / CAP
        show("above, no framegen", present_ms=med(ivs), target_ms=target)
        self.assertLessEqual(abs(med(ivs) - target), WAIT_RATE_TOL_MS, "presents every %.4f ms, expected %.4f ms" % (med(ivs), target))

    # -- cap not applied ----------------------------------------------------------------------

    def assert_not_applied(self, label, app, env, reason_key):
        """The cap must not change the frame times AND the status must say why: reason_key is a keyword of the reason
        text (the constants REASON_* above)."""
        un = self.uncapped(app)
        m = self.measure(app, env, status=True)
        diff = (m["real_med_ms"] / un["real_med_ms"] - 1.0) * 100.0
        show(label, real_med_ms=m["real_med_ms"], uncapped_med_ms=un["real_med_ms"], diff_pct=diff,
             status=" | ".join(m["status"].split("\n")))
        self.assertLessEqual(abs(diff), UNCAPPED_TOL_PCT, "frame times changed by a cap that is not applied")
        # ... over the whole run, start included: the median above does not see a slow first few seconds
        slow = (m["slow_worst"] / un["slow_ms"] - 1.0) * 100.0
        show(label + ", whole run", slowest_bin_ms=m["slow_worst"], uncapped_slowest_bin_ms=un["slow_ms"], slow_pct=slow,
             start_waits=m["start_waits"], uncapped_start_waits=un["start_waits"])
        self.assertLessEqual(slow, SLOW_PCT, "the slowest %.2f s of a run has real frames every %.3f ms, %.3f ms without a cap"
                             % (BIN_S, m["slow_worst"], un["slow_ms"]))
        self.assertLessEqual(m["start_waits"], un["start_waits"],
                             "%d of the first %d presents waited in the call under a cap that is not applied" % (m["start_waits"], START_PRESENTS))
        self.assertGreater(1000.0 * M / CAP, m["real_med_ms"] * 1.2, "the run was capped after all")
        reason = not_applied_reason(m["status"])
        self.assertIsNotNone(reason, "no 'cap not applied' line in the status:\n%s" % m["status"])
        self.assertIn(reason_key, reason, "wrong reason for the cap not applied: %r" % reason)
        self.assertNotIn("in force: %.3f" % CAP, m["status"])
        return m

    def test_async_without_reflex_by_layout(self):
        """Async presenter thread, the game has no Reflex, layout set by hand: nothing safe to wait on."""
        self.assert_not_applied("async no reflex, layout", fg_app("async", ll2=False),
                                layer_env(fg=2, layout="below-async"), REASON_ASYNC_NO_REFLEX)

    def test_async_without_reflex_by_thread_name(self):
        """The same recognised by the presenter thread's name ('AMD FSR Presenter Thread', 15 characters in the
        kernel), no layout variable.  Only the name tells the layer this is a presenter thread without Reflex, so a
        control run with the same app and another thread name must NOT get that reason: if the detection by name did
        not happen, the first part fails on the reason, and a layer that says it for every unnamed thread fails the
        second.  The control's own verdict is fixed too: a multiplier, no Reflex calls and nothing that tells the
        layout is "cannot be counted", and that cap is not applied either (frame times as without a cap)."""
        self.assert_not_applied("async no reflex, FSR thread", fg_app("async", ll2=False, thread_name="AMD FSR Presenter Thread"),
                                layer_env(fg=2), REASON_ASYNC_NO_REFLEX)
        m = self.assert_not_applied("async no reflex, other thread name", fg_app("async", ll2=False, thread_name="game-presenter"),
                                    layer_env(fg=2), REASON_NOT_COUNTED)
        reason = not_applied_reason(m["status"])
        self.assertNotIn(REASON_ASYNC_NO_REFLEX, reason, "an unrecognised thread name got the presenter-thread reason: %r" % reason)

    def test_async_reflex_off(self):
        """Async + Reflex, but PRESENTMON_CAP_REFLEX=0: the layer must not wait in the presenter's presents: cap not
        applied, the app runs uncapped."""
        self.assert_not_applied("async reflex off", fg_app("async"), layer_env(reflex=False), REASON_REFLEX_OFF)

    # -- negative control ---------------------------------------------------------------------

    # The two controls put the wait where it must not be, once after the driver's present and once before it, and
    # each must be caught by the checks made for that place.  The submit check fires for both: it is measured from
    # the frame's start, so a real frame held back in the app's thread by an earlier present's wait (hold) is in it.
    # The part of SUBMIT inside the present call (in_call) tells the two apart: only a wait before the driver is in
    # it, and each control asserts that number.

    def control(self, label, env):
        app = fg_app("burst", ll2=False)
        cap = self.cap_for()
        m, base = self.compare(app, layer_env(cap=cap, **env), cap=cap, pairs=CONTROL_PAIRS)
        v = violations(m, base, 1000.0 * M / cap, WAIT_RATE_TOL_MS)
        in_call, base_in_call = m["submit_ms"] - m["hold_ms"], base["submit_ms"] - base["hold_ms"]
        self.report(label, m, base, cap=cap, violations=len(v), in_call_ms=in_call, base_in_call_ms=base_in_call,
                    caught=" ".join(sorted(tags(v))))
        # A missing measurement (NaN) must not count as the expected violation: the control would pass vacuously.
        self.measured(label, m, base)
        return v, in_call - base_in_call

    def test_negative_control_above_on_burst(self):
        """PRESENTMON_CAP_FG_LAYOUT=above forced onto a burst app (no Reflex, so the layer waits in the presents): it
        waits in every present of the burst, after the driver's present, so the burst turns into evenly spaced
        presents and the real frame, the last of the burst, is held back.  The cadence, hold and screen checks must
        each catch that, or they cannot tell a wrong place from the right one."""
        v, in_call = self.control("negative control, wait after the driver", dict(fg=M, layout="above"))
        self.assertLessEqual({"cadence", "hold", "screen", "start"}, tags(v),
                             "layout above on a burst app passed a check that must catch it: %s" % v)
        self.assertLess(abs(in_call), SUBMIT_MS, "a wait after the driver's present shows inside the present call")

    def test_negative_control_wait_before_the_driver(self):
        """PRESENTMON_CAP_PLACEMENT=early on a burst app the layer knows nothing about (no Reflex, no frame-generation
        setting): the cap waits in every present BEFORE the driver's present, the place that delays the frame the
        present carries.  The submit check must catch it, and the time from the present call to the driver's end of
        the present must grow by the wait, about one present interval."""
        v, in_call = self.control("negative control, wait before the driver", dict(PRESENTMON_CAP_PLACEMENT="early"))
        self.assertLessEqual({"cadence", "hold", "submit", "screen", "start"}, tags(v),
                             "a wait before the driver in every present passed a check that must catch it: %s" % v)
        self.assertGreater(in_call, 5.0, "the wait before the driver's present does not show in the driver's time")


if __name__ == "__main__":
    unittest.main()
