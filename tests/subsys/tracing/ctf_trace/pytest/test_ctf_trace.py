# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

"""
Decode the CTF stream emitted by the ctf_trace application and assert that the
expected events are present with sane fields.

"""

import contextlib
import glob
import io
import logging
import os
import re
import sys
import time

logger = logging.getLogger(__name__)

ZEPHYR_BASE = os.getenv("ZEPHYR_BASE")
sys.path.insert(0, os.path.join(ZEPHYR_BASE, "scripts", "tracing"))
import trace_viewer as tv  # noqa: E402

METADATA = os.path.join(ZEPHYR_BASE, "subsys", "tracing", "ctf", "tsdl", "metadata")

# One representative event per object type the app exercises.
EXPECTED_EVENTS = [
    "thread_create",
    "semaphore_give_enter",
    "semaphore_take_exit",
    "mutex_lock_enter",
    "queue_init",
    "queue_append_enter",
    "queue_get_exit",
    "fifo_init_enter",
    "fifo_put_enter",
    "lifo_put_enter",
    "stack_push_enter",
    "heap_alloc_enter",
    "heap_alloc_exit",
]

# Enter/exit event pairs, and the fields an exit event repeats from its enter event.
ZBUS_PAIRS = {
    "zbus_chan_pub": ("id", "timeout"),
    "zbus_chan_read": ("id", "timeout"),
    "zbus_chan_notify": ("id", "timeout"),
    "zbus_chan_claim": ("id", "timeout"),
    "zbus_chan_finish": ("id",),
    "zbus_sub_wait": ("id", "timeout"),
    "zbus_sub_wait_msg": ("id", "timeout"),
    "zbus_obs_notify": ("id", "chan"),
    "zbus_async_listener": ("id", "chan"),
}
EXPECTED_EVENTS += [f"{pair}_{end}" for pair in ZBUS_PAIRS for end in ("enter", "exit")]


def _zbus_values(lines, tag, base):
    """Parse the name=value pairs of the "ZBUS <tag>" line the app prints."""
    line = next((ln for ln in lines if f"ZBUS {tag} " in ln), None)
    assert line, f"zbus {tag} not printed"
    values = re.findall(r"(\w+)=(-?[0-9a-f]+)", line.split(f"ZBUS {tag} ", 1)[1])
    return {name: int(value, base) for name, value in values}


def _find_trace(build_dir):
    candidates = [os.path.join(str(build_dir), "channel0_0")]
    candidates += glob.glob(os.path.join(str(build_dir), "**", "channel0_0"), recursive=True)
    for c in candidates:
        if os.path.isfile(c) and os.path.getsize(c) > 0:
            return c
    return None


def test_ctf_trace(dut):
    # Wait for the app to finish emitting its tracepoints.
    lines = dut.readlines_until(regex=".*CTF TRACE DONE", timeout=30)
    zbus_ids = _zbus_values(lines, "ids", 16)
    zbus_rets = _zbus_values(lines, "rets", 10)

    build_dir = dut.device_config.app_build_dir or dut.device_config.build_dir

    trace = None
    for _ in range(25):
        trace = _find_trace(build_dir)
        if trace:
            break
        time.sleep(0.2)
    assert trace, f"CTF trace file (channel0_0) not found under {build_dir}"
    logger.info("decoding CTF trace %s (%d bytes)", trace, os.path.getsize(trace))

    assert os.path.isfile(METADATA), f"CTF metadata not found at {METADATA}"
    defs = tv.parse_metadata(METADATA)
    tr = tv.parse_trace(trace, defs, has_ts=True)

    names = [e.name for e in tr.events]
    seen = set(names)
    logger.info("decoded %d CTF events, %d distinct types", len(tr.events), len(seen))
    assert len(tr.events) > 0, "no CTF events decoded"

    missing = [e for e in EXPECTED_EVENTS if e not in seen]
    assert not missing, f"missing expected CTF events {missing}; decoded types: {sorted(seen)}"

    assert "queue_get_blocking" not in names, "K_NO_WAIT queue get emitted a blocking event"

    # Field sanity: queue_get_exit must carry the object id, timeout and return value.
    get_exit = next(e for e in tr.events if e.name == "queue_get_exit")
    for field in ("id", "timeout", "ret"):
        assert field in get_exit.fields, f"queue_get_exit missing field {field}: {get_exit.fields}"

    # Ordering sanity: the queue is initialised before it is read from.
    idx = {n: names.index(n) for n in ("queue_init", "queue_get_exit")}
    assert idx["queue_init"] < idx["queue_get_exit"], "queue_init must precede queue_get_exit"

    _check_zbus(tr.events, zbus_ids, zbus_rets)

    logger.info("CTF trace validated: all %d expected event types present", len(EXPECTED_EVENTS))

    # Render the text view as well. Decoding a trace and drawing it are separate
    # code paths, and a section that comes out empty is easy to miss by eye, so
    # assert that both the CPU section and the per-thread section produced rows
    # and that the thread table lists the threads the trace mentions.
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        tv.run_text(tr, 100)
    rendered = out.getvalue()

    assert "CPU 0" in rendered, f"no CPU section rendered:\n{rendered}"
    table = rendered.split("Threads\n", 1)
    assert len(table) == 2, f"no thread table rendered:\n{rendered}"
    listed = [ln for ln in table[1].splitlines() if ln.startswith("  0x")]
    assert listed, f"thread table is empty:\n{rendered}"

    bars = set("\u2588\u2593\u2592\u2591")
    states = rendered.split("Thread states", 1)
    assert len(states) == 2, f"no thread state section rendered:\n{rendered}"
    # The heading line carries the legend, which shows every glyph, so only the
    # lanes between the time axis and the thread table count.
    rows = states[1].split("Threads\n", 1)[0].splitlines()
    axis = next((i for i, ln in enumerate(rows) if ln.startswith("THREAD")), None)
    assert axis is not None, f"thread state section has no time axis:\n{rendered}"
    assert any(bars & set(ln) for ln in rows[axis + 1 :]), (
        f"thread state section drew no bars:\n{rendered}"
    )
    logger.info("text view rendered: %d threads listed", len(listed))


def _check_zbus(events, ids, rets):
    """Check the decoded zbus event fields against the values the app printed."""
    chan, vchan = ids["chan"], ids["vchan"]
    lis, sub, msub, alis, rt = (ids[name] for name in ("lis", "sub", "msub", "alis", "rt"))

    def seq(name, *keys):
        return [tuple(e.fields[k] for k in keys) for e in events if e.name == name]

    assert all(ret < 0 for ret in rets.values()), f"a call expected to fail did not: {rets}"

    # Every enter event has its exit event, for the same object.
    for pair, keys in ZBUS_PAIRS.items():
        entered, exited = seq(f"{pair}_enter", *keys), seq(f"{pair}_exit", *keys)
        assert entered == exited, f"{pair}: enter {entered} != exit {exited}"

    # Only the first publication waits: K_MSEC(10), recorded in microseconds after rounding up
    # to whole ticks.
    timeouts = []
    for pair, keys in ZBUS_PAIRS.items():
        if "timeout" in keys:
            timeouts += [t for (t,) in seq(f"{pair}_enter", "timeout")]
    assert 10000 <= timeouts[0] < 11000 and not any(timeouts[1:]), f"timeouts: {timeouts}"

    # (id, ret) of each exit event, in the order of the calls the app makes.
    expected = {
        "zbus_chan_pub_exit": [
            (chan, 0),
            (chan, rets["pub_full"]),
            (chan, rets["pub_busy"]),
            (vchan, rets["pub_invalid"]),
        ],
        "zbus_chan_notify_exit": [(chan, 0), (chan, rets["notify_busy"])],
        "zbus_chan_claim_exit": [(chan, 0), (chan, rets["claim_busy"])],
        "zbus_chan_read_exit": [(chan, rets["read_busy"])],
        "zbus_chan_finish_exit": [(chan, 0)],
    }
    for name, calls in expected.items():
        assert seq(name, "id", "ret") == calls, f"{name}: {seq(name, 'id', 'ret')}"

    # A wait that fails reports no channel.
    for name, obs, ret in (
        ("zbus_sub_wait_exit", sub, rets["sub_empty"]),
        ("zbus_sub_wait_msg_exit", msub, rets["msub_empty"]),
    ):
        waits = seq(name, "id", "chan", "ret")
        assert waits == [(obs, 0, ret), (obs, chan, 0)], f"{name}: {waits}"

    # Two publications and a notification each notify the observers in ZBUS_OBSERVERS() order,
    # then the runtime one. The last round finds the queue of the subscriber full.
    order = (lis, sub, msub, alis, rt)
    delivered = [(obs, chan, 0) for obs in order]
    full = [(obs, chan, rets["pub_full"] if obs == sub else 0) for obs in order]
    notified = seq("zbus_obs_notify_exit", "id", "chan", "ret")
    assert notified == delivered * 2 + full, f"zbus_obs_notify_exit: {notified}"

    ran = seq("zbus_async_listener_enter", "id", "chan")
    assert ran == [(alis, chan)] * 3, f"zbus_async_listener_enter: {ran}"
