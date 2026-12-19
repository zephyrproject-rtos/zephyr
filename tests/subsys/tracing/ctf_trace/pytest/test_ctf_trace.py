# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

"""
Decode the CTF stream emitted by the ctf_trace application and check it against
the expectations the application prints for every traced call.

    EXPECT <event> <field>=<value>...   the next such event must exist, in order
    COUNT <n> <event> <field>=<value>... exactly n such events exist in the stream
"""

import glob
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


def _parse_fields(tokens):
    fields = {}
    for tok in tokens:
        key, value = tok.split("=", 1)
        try:
            fields[key] = int(value, 0)
        except ValueError:
            fields[key] = value
    return fields


def _parse_expectations(lines):
    expects, counts = [], []
    for line in lines:
        tokens = line.split()
        if tokens[:1] == ["EXPECT"]:
            expects.append((tokens[1], _parse_fields(tokens[2:])))
        elif tokens[:1] == ["COUNT"]:
            counts.append((int(tokens[1]), tokens[2], _parse_fields(tokens[3:])))
    return expects, counts


def _matches(event, name, fields):
    if event.name != name:
        return False
    for key, want in fields.items():
        got = event.fields.get(key)
        if isinstance(want, int):
            # Ids and return values are emitted as 32-bit fields; negative
            # errno values and 64-bit pointers compare through the same mask.
            if got is None or (got & 0xFFFFFFFF) != (want & 0xFFFFFFFF):
                return False
        elif got != want:
            return False
    return True


def _fmt(event):
    return f"{event.name} {event.fields}"


def test_ctf_trace(dut):
    lines = dut.readlines_until(regex=".*CTF TRACE DONE", timeout=30)
    expects, counts = _parse_expectations(lines)
    assert expects, "the application printed no expectations"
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
    events = tv.parse_trace(trace, defs, has_ts=True).events
    logger.info("decoded %d CTF events, checking %d expectations", len(events), len(expects))
    assert events, "no CTF events decoded"

    # Every expected event must appear, in the order the calls were made.
    pos = 0
    for name, fields in expects:
        idx = next((i for i in range(pos, len(events)) if _matches(events[i], name, fields)), None)
        if idx is None:
            same_name = [_fmt(e) for e in events[pos:] if e.name == name]
            raise AssertionError(
                f"no {name} {fields} after event #{pos}; "
                f"later {name} events: {same_name[:5] or 'none'}"
            )
        pos = idx + 1

    # Blocking hooks fire only when the call actually pended.
    for n, name, fields in counts:
        got = sum(1 for e in events if _matches(e, name, fields))
        assert got == n, f"expected {n} {name} {fields} events, decoded {got}"

    _check_zbus(events, zbus_ids, zbus_rets)

    logger.info("CTF trace validated: %d events in order, %d counts", len(expects), len(counts))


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
