#!/usr/bin/env python3
"""Offline analysis of a 2K.6 / 2K.6b / 2K.6c / 2K.6d-diag capture (CONFIG_SPUC_DIAG_2K6): reconstructs, from
each ring dumped by the device, what audio_afe was doing while an AFE reset was pending and
classifies the stall against the 2K.6 hypotheses.

Usage: d2k6_analyze.py <uart.log> [--json]

audio_afe states (never inferred from the mere absence of events or from a pending reset):
  running    switched in on a core and not yet switched out;
  ready      runnable without CPU: preempted (another task switched in on its core while it
             was running and it had not blocked/suspended), or re-queued in a ready list by a
             priority change of a task already ready;
  blocked:S  waiting on S = queue (receive/send/peek, incl. mutexes), event_group, delay or
             notify, from its own blocking point;
  blocked:inferred  waiting on an unrecorded site: proven only by a later Ready transition that
             is not a resume nor a priority re-queue (the kernel only moves a Blocked task to a
             ready list on unblock), back to the last recorded state;
  suspended  explicit vTaskSuspend (suspend event, or a Ready preceded by a resume);
  unknown    nothing recorded yet decides it. 2K.6b dumps carry the eTaskGetState sample
             taken at the oldest reset request ("anchor"), which decides it from that moment.
Time of the stall [request, served] that precedes the first ring event is "uncovered" and is
excluded from the shares; the coverage and a confidence level are reported.

Signatures (docs/esp32s3-n16r8-dual-mic-phase2k6-diagnostico.md, ...-phase2k6b-...):
  A-PI  ready most of the stall while its core runs taskLVGL at an effective priority above
        audio_afe's, inherited (inheritance to taskLVGL at/before the stall start).
  A     ready most of the stall while its core runs other task(s) of priority >= audio_afe's.
  A-anomaly  ready while lower-priority work runs (scheduler anomaly).
  B     running most of the stall without progress (no reset attempt): memory/cache contention.
  C     blocked on a queue/mutex/semaphore most of the stall.
  D     blocked on an event group / notification / delay most of the stall.
  wait  blocked most of the stall, site not recorded (blocked:inferred) or split between sites.
Class: A-PI/A/A-anomaly = cpu-starvation; C/D/wait = internal-wait; B = running-no-progress.
A result needs >= 60 % of the covered stall in one state family; otherwise "mixed".

2K.6c stage 1 dumps (kernel=0) have no scheduler events: every scheduler state is "unknown"
and the result is the audio_afe CODE REGION that dominates the stall instead
("region:fetch", "region:credit-wait", "region:active-wait", "region:loop", "region:mixed";
class "sched-unknown"). Inside fetch or a wait audio_afe may still be blocked, ready or
running; only stage 2 (kernel=1) can tell. Both report the last audio_afe marker before the
serve, the LVGL refreshes overlapping the stall and the input-lock busy retries.

2K.6d dumps also carry the trigger reason (latency | drop), MMR drops (kMmrDrop) and ingress
waits for a pending reset (kIngressWait*). With an anchor, the stall is [request, first serve at
or after it] whatever the trigger; the serve may lie after a drop trigger, inside the post-roll.
Reported correlations: MMR drops, ingress waits, LVGL refreshes, busy retries and the longest
gap between audio_afe markers inside the stall, all relative to the request, plus the
pre-request context available in the ring ("pre_context_us").
"""
import json
import re
import sys
from collections import defaultdict

AFE, LVGL, MAIN = 0, 2, 3
K = dict(switch=1, ready=2, bq=3, beg=4, bdelay=5, bnotify=6, inherit=7, disinherit=8,
         tfail=9, req=10, busy=11, served=12, refr0=13, refr1=14, fw0=15, fw1=16, trigger=17,
         suspend=18, resume=19, state=20, await0=21, loop=22, cwait0=23, cwait1=24,
         fetch0=25, fetch1=26, mmrdrop=27, iwait0=28, iwait1=29)
REGION_START = {K["await0"]: "active-wait", K["loop"]: "loop", K["cwait0"]: "credit-wait",
                K["cwait1"]: "loop", K["fetch0"]: "fetch", K["fetch1"]: "loop"}
BLOCK = {K["bq"]: "queue", K["beg"]: "event_group", K["bdelay"]: "delay", K["bnotify"]: "notify"}
ANCHOR_STATE = {0: "running", 1: "ready", 2: "blocked:inferred", 3: "suspended"}
ORIGINS = {"other": 0, "close": 1, "open": 2, "speak": 3, "afe": 4}
ORIGIN_NAMES = {v: k for k, v in ORIGINS.items()}
SAME_US = 50  # events this close belong to the same kernel operation
CLASS = {"A-PI": "cpu-starvation", "A": "cpu-starvation", "A-anomaly": "cpu-starvation",
         "C": "internal-wait", "D": "internal-wait", "wait": "internal-wait",
         "B": "running-no-progress"}

EV = re.compile(r"D2K6: ev (\d+) t=(\d+) k=(\d+) id=(\d+) c=(\d+) a=(\d+) o=([0-9a-f]+)")
TASK = re.compile(r"D2K6: task h=([0-9a-f]+) id=(\d+) name=(\S+) base=(\d+) eff=(\d+) core=(-?\d+)")
KERNEL = re.compile(r"kernel=(\d)")
REASON = re.compile(r"reason=(latency|drop)")
ANCHOR = re.compile(r"anchor t=(\d+) origin=(\w+) afe_state=(\d+) occ=(\d+) occ_prio=(\d+) "
                    r"mask=([0-9a-f]+) latency=(\d+)")


def parse(text):
    """Returns a list of captures: {events, tasks, anchor} (one per 'dump begin' ... 'dump end')."""
    captures, cur = [], None
    for line in text.splitlines():
        if "D2K6: dump begin" in line:
            cur = {"events": [], "tasks": {}, "anchor": None, "complete": False, "kernel": None}
            k = KERNEL.search(line)
            if k:
                cur["kernel"] = int(k.group(1))
            rr = REASON.search(line)
            cur["reason"] = rr.group(1) if rr else None
            m = ANCHOR.search(line)
            if m:
                cur["anchor"] = dict(t=int(m.group(1)), origin=m.group(2), afe_state=int(m.group(3)),
                                     occ=int(m.group(4)), occ_prio=int(m.group(5)),
                                     mask=int(m.group(6), 16), latency=int(m.group(7)))
            captures.append(cur)
            continue
        if cur is None:
            continue
        m = TASK.search(line)
        if m:
            cur["tasks"][int(m.group(1), 16)] = {"id": int(m.group(2)), "name": m.group(3),
                                                 "base": int(m.group(4)), "core": int(m.group(6))}
            continue
        m = EV.search(line)
        if m:
            cur["events"].append(dict(t=int(m.group(2)), k=int(m.group(3)), id=int(m.group(4)),
                                      c=int(m.group(5)), a=int(m.group(6)), o=int(m.group(7), 16)))
        if "D2K6: dump end" in line:
            cur["complete"] = True
            cur = None
    return captures


def unwrap(events):
    """esp_timer low 32 bits -> monotonic µs within the capture."""
    out, base, last = [], 0, None
    for e in events:
        if last is not None and e["t"] < last and last - e["t"] > 1 << 31:
            base += 1 << 32
        last = e["t"]
        out.append(dict(e, t=e["t"] + base))
    return out


def afe_timeline(ev, anchor_t=None, anchor_state=None):
    """Segments (t0, t1, state, core) of audio_afe from the first to the last event."""
    segs = []
    state, core, since = "unknown", None, ev[0]["t"] if ev else 0
    afe_core = None
    pending_block = None  # block/suspend seen since the last switch-in

    def close(t, new_state, new_core=None):
        nonlocal state, since, core
        if t > since:
            segs.append([since, t, state, core])
        state, since = new_state, max(since, t)
        if new_core is not None:
            core = new_core

    def relabel_unknown(label):
        # Trailing unknown segments (back to the last decided state) become `label`.
        for s in reversed(segs):
            if s[2] != "unknown":
                break
            s[2] = label

    for i, e in enumerate(ev):
        t, k = e["t"], e["k"]
        if anchor_t is not None and state == "unknown" and since <= anchor_t <= t:
            close(anchor_t, anchor_state)
        if k == K["switch"]:
            c = e["c"] & 1
            if e["id"] == AFE:
                afe_core = c
                pending_block = None
                close(t, "running", c)
            elif state == "running" and afe_core == c:
                close(t, pending_block or "ready")
                pending_block = None
        elif e["id"] != AFE:
            continue
        elif k in BLOCK:
            pending_block = "blocked:" + BLOCK[k]
            close(t, pending_block)
        elif k == K["suspend"]:
            pending_block = "suspended"
            close(t, "suspended")
        elif k == K["ready"]:
            near = [x for x in ev[max(0, i - 4):i + 5] if abs(x["t"] - t) <= SAME_US]
            resumed = any(x["k"] == K["resume"] and x["id"] == AFE for x in near)
            requeue = any(x["k"] in (K["inherit"], K["disinherit"]) and x["id"] == AFE for x in near)
            if state == "running":
                continue  # re-queue of the running task
            if resumed:
                if state == "unknown":
                    relabel_unknown("suspended")
                    state = "suspended"
            elif requeue:
                if state == "unknown":
                    relabel_unknown("ready")
                    state = "ready"
                continue  # already ready: no transition
            elif state in ("unknown",) or state.startswith("blocked") or state == "suspended":
                if state == "unknown":
                    relabel_unknown("blocked:inferred")
                    state = "blocked:inferred"
            close(t, "ready")
    if ev:
        close(ev[-1]["t"], state)
    return segs, afe_core


def afe_regions(ev):
    """Segments (t0, t1, region) of audio_afe's loop from its own code markers."""
    segs, region, since = [], "unknown", ev[0]["t"] if ev else 0
    for e in ev:
        if e["id"] != AFE or e["k"] not in REGION_START:
            continue
        if e["t"] > since:
            segs.append((since, e["t"], region))
        region, since = REGION_START[e["k"]], e["t"]
    if ev and ev[-1]["t"] > since:
        segs.append((since, ev[-1]["t"], region))
    return segs


def overlap_share(segs, lo, hi):
    acc = defaultdict(int)
    for t0, t1, label in segs:
        a, b = max(t0, lo), min(t1, hi)
        if b > a:
            acc[label] += b - a
    total = sum(acc.values())
    return acc, total


def analyze(capture):
    ev = unwrap(capture["events"])
    tasks = capture["tasks"]
    names = {h: t["name"] for h, t in tasks.items()}
    afe_base = next((t["base"] for t in tasks.values() if t["id"] == AFE), 3)
    served = [e for e in ev if e["k"] == K["served"]]
    trig = next((e for e in ev if e["k"] == K["trigger"]), None)
    anchored = capture.get("anchor") is not None and capture.get("reason") is not None
    if trig is None or (not served and not anchored):
        return {"result": "no-trigger", "class": "undetermined"}
    serve = max((e for e in served if e["t"] <= trig["t"]), key=lambda e: e["t"], default=trig)
    end = serve["t"]
    latency = trig["o"]
    start = end - latency
    anchor = capture.get("anchor")
    anchor_t = anchor_state = None
    origin = ORIGIN_NAMES.get(trig["a"], "unknown") if anchor else "unrecorded (2K.6)"
    served_in_ring = True
    if anchor:
        origin = anchor["origin"]
        # anchor.t holds the low 32 bits of the request time: place it next to `start`.
        delta = (anchor["t"] - start) & 0xFFFFFFFF
        anchor_t = start + (delta - (1 << 32) if delta & 0x80000000 else delta)
        anchor_state = ANCHOR_STATE.get(anchor["afe_state"], "unknown")
        if capture.get("reason") is not None:
            # 2K.6d: the stall is [request, first serve at/after it] for either trigger.
            start = anchor_t
            after = [e for e in served if e["t"] >= start]
            if after:
                end = after[0]["t"]
            else:
                end, served_in_ring = ev[-1]["t"], False
            latency = end - start
    kernel = capture.get("kernel")
    if kernel is None:  # 2K.6 / 2K.6b dumps had kernel hooks; infer from the events otherwise
        kernel = int(any(e["k"] == K["switch"] for e in ev))
    # The anchor (eTaskGetState at the request) only seeds the timeline when kernel events can
    # record every later change; without them it is reported, never propagated.
    segs, afe_core = afe_timeline(ev, anchor_t if kernel else None, anchor_state)
    window_start = ev[0]["t"]
    covered_from = max(start, window_start)
    uncovered = max(0, min(end, window_start) - start)

    # Who ran on audio_afe's core while it was ready.
    running = {0: None, 1: None}
    run_segs = []  # (t0, t1, core, (name, prio, id))
    t_prev = window_start
    for e in ev:
        for c in (0, 1):
            if running[c]:
                run_segs.append((t_prev, e["t"], c, running[c]))
        t_prev = e["t"]
        if e["k"] == K["switch"]:
            name = names.get(e["o"], f"tcb{e['o']:08x}") if e["id"] == 63 else \
                next((t["name"] for t in tasks.values() if t["id"] == e["id"]), str(e["id"]))
            running[e["c"] & 1] = (name, e["a"], e["id"])

    acc = defaultdict(int)
    occupant = defaultdict(int)
    for t0, t1, st, core in segs:
        lo, hi = max(t0, covered_from), min(t1, end)
        if hi <= lo:
            continue
        acc[st] += hi - lo
        if st == "ready" and afe_core is not None:
            for r0, r1, c, who in run_segs:
                if c != afe_core:
                    continue
                a, b = max(lo, r0), min(hi, r1)
                if b > a:
                    occupant[who] += b - a
    covered = sum(acc.values())
    if segs and segs[-1][1] < end:  # ring ended before the serve: should not happen
        acc["unknown"] += end - max(segs[-1][1], covered_from)
        covered = sum(acc.values())
    total = max(1, covered)
    share = {s: v / total for s, v in acc.items()}

    progress = sum(1 for e in ev if e["k"] == K["busy"] and start <= e["t"] < end)
    inherit_lvgl = [e for e in ev if e["k"] == K["inherit"] and e["id"] == LVGL]
    disinherit_lvgl = [e for e in ev if e["k"] == K["disinherit"] and e["id"] == LVGL]
    lvgl_prio_max = max((e["a"] for e in ev if e["k"] == K["switch"] and e["id"] == LVGL
                         and start <= e["t"] <= end), default=0)
    lvgl_boosted = any(start - 50000 <= e["t"] <= end for e in inherit_lvgl) and \
        any(o[2] == LVGL and o[1] > afe_base for o in occupant)

    blocked = sum(v for s, v in share.items() if s.startswith("blocked"))
    top = max(share.items(), key=lambda kv: kv[1]) if share else ("unknown", 0)
    result = "mixed"
    if top[1] >= 0.6:
        st = top[0]
        if st == "ready":
            higher = sum(v for o, v in occupant.items() if o[1] >= afe_base)
            lvgl_high = sum(v for o, v in occupant.items() if o[2] == LVGL and o[1] > afe_base)
            if lvgl_boosted and lvgl_high >= 0.5 * acc["ready"]:
                result = "A-PI"
            elif higher >= 0.5 * acc["ready"]:
                result = "A"
            else:
                result = "A-anomaly"
        elif st == "running":
            result = "B" if progress <= 1 else "running-with-progress"
        elif st == "blocked:queue":
            result = "C"
        elif st in ("blocked:event_group", "blocked:notify", "blocked:delay"):
            result = "D"
        elif st == "blocked:inferred":
            result = "wait"
        elif st == "suspended":
            result = "suspended"
        elif st == "unknown":
            result = "unknown"
    elif blocked >= 0.6:
        result = "wait"
    regions = afe_regions(ev)
    racc, rtotal = overlap_share(regions, covered_from, end)
    region_share = {r: round(v / max(1, rtotal), 3) for r, v in sorted(racc.items())}
    rtop = max(racc.items(), key=lambda kv: kv[1]) if racc else ("unknown", 0)
    if not kernel:
        # No scheduler facts at all: never derive Ready/Blocked/Running.
        result = ("region:" + rtop[0]) if rtotal and rtop[1] >= 0.6 * rtotal else "region:mixed"
    afe_marks = [e for e in ev if e["id"] == AFE and e["k"] in REGION_START and e["t"] <= end]
    last_progress = max((e["t"] for e in afe_marks if e["t"] < end), default=None)
    lv_refr, open_refr = [], None
    for e in ev:
        if e["k"] == K["refr0"]:
            open_refr = e["t"]
        elif e["k"] == K["refr1"] and open_refr is not None:
            if open_refr < end and e["t"] > start:
                lv_refr.append({"start_us": open_refr - start, "dur_us": e["t"] - open_refr})
            open_refr = None
    busy = [e["t"] - start for e in ev if e["k"] == K["busy"] and start <= e["t"] <= end]
    post_end = end + 200_000  # correlations also look just after the serve (drops follow it)
    drops = [{"t_us": e["t"] - start, "blocks": e["a"], "depth": e["o"]} for e in ev
             if e["k"] == K["mmrdrop"] and start - 50_000 <= e["t"] <= post_end]
    waits, w_open = [], None
    for e in ev:
        if e["k"] == K["iwait0"]:
            w_open = e["t"]
        elif e["k"] == K["iwait1"]:
            t0 = w_open if w_open is not None else e["t"] - e["o"]
            if t0 <= post_end and e["t"] >= start - 50_000:
                waits.append({"start_us": t0 - start, "dur_us": e["t"] - t0, "reason": e["a"]})
            w_open = None
    if w_open is not None and w_open <= post_end:
        waits.append({"start_us": w_open - start, "dur_us": None, "reason": None})
    marks_in = sorted(e["t"] for e in afe_marks if start <= e["t"] <= end)
    edges = [start] + marks_in + [end]
    afe_gap = max((b - a for a, b in zip(edges, edges[1:])), default=0)
    coverage = covered / max(1, latency)
    unknown = share.get("unknown", 0.0)
    confidence = ("high" if coverage >= 0.8 and unknown < 0.1 else
                  "medium" if coverage >= 0.5 and unknown < 0.3 else "low")
    return {
        "result": result,
        "class": CLASS.get(result, "undetermined") if kernel else "sched-unknown",
        "kernel": kernel,
        "regions": region_share,
        "region_coverage": round(rtotal / max(1, latency), 3),
        "last_afe_marker_us": None if last_progress is None else last_progress - start,
        "lvgl_refreshes": lv_refr,
        "busy_retries_us": busy,
        "trigger_reason": capture.get("reason"),
        "served_in_ring": served_in_ring,
        "mmr_drops": drops,
        "ingress_waits": waits,
        "afe_marker_gap_max_us": afe_gap,
        "pre_context_us": start - window_start,
        "origin": origin,
        "stall_us": latency,
        "coverage": round(coverage, 3),
        "uncovered_us": uncovered,
        "confidence": confidence,
        "afe_core": afe_core,
        "shares": {s: round(v, 3) for s, v in sorted(share.items())},
        "occupants_while_ready": sorted(
            ({"task": o[0], "prio": o[1], "us": v} for o, v in occupant.items()),
            key=lambda x: -x["us"]),
        "lvgl_inherit_events": len(inherit_lvgl),
        "lvgl_disinherit_at_us": [e["t"] - start for e in disinherit_lvgl
                                  if start - 50000 <= e["t"] <= end + 50000],
        "lvgl_prio_max_in_stall": lvgl_prio_max,
        "afe_progress_events": progress,
        "anchor_state": anchor_state,
    }


def analyze_all(text):
    """Analyses every capture; byte-identical re-dumps (the 2K.6 DumperTask bug) are marked
    as duplicates of the first one and not analysed again."""
    results, seen = [], {}
    for i, c in enumerate(parse(text)):
        key = json.dumps(c["events"])
        if key in seen:
            results.append({"result": "duplicate", "class": "undetermined", "duplicate_of": seen[key]})
            continue
        if not c["complete"]:
            prefix = next((j for k, j in seen.items()
                           if c["events"] and k.startswith(key[:-1])), None)
            if prefix is not None:
                results.append({"result": "duplicate", "class": "undetermined",
                                "duplicate_of": prefix, "incomplete_dump": True})
                continue
        seen[key] = i
        r = analyze(c)
        if not c["complete"]:
            r["incomplete_dump"] = True
        results.append(r)
    return results


def main(argv):
    text = open(argv[1], errors="replace").read()
    results = analyze_all(text)
    if "--json" in argv:
        print(json.dumps(results, indent=2))
    else:
        for i, r in enumerate(results):
            print(f"capture {i}: {r['result']}  {json.dumps({k: v for k, v in r.items() if k != 'result'})}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
