"""Host-side tests for tools/ondevice/agent.py (no badge, no pyserial).

Covers frame decoding and PNG writing against a fixed sample buffer, reply
parsing with echo, prompt and log noise, the reply checksum, the single retry
after a damaged reply, the new login after a rejected command, identifying the
badge before AUTH, reconnecting after the port vanished, the sleep flow with
its reboot, unlocking with the PIN, arming DBG BOOTFAIL, the decoding of the
event, crash and charger replies, the T9 key sequences of type_text against
the firmware table, home(), main loop stall notices, the wait for the AUTH
feedback report, the repeat of a busy key, the quiet wait on a plugin canvas
and the APNG writer.

Run:  python3 -m unittest tools/tests/test_agent.py
"""

import base64
import contextlib
import importlib.util
import io
import json
import os
import re
import struct
import tempfile
import unittest
import zlib

_HERE = os.path.dirname(os.path.abspath(__file__))
_SPEC = importlib.util.spec_from_file_location(
    "agent", os.path.join(_HERE, "..", "ondevice", "agent.py"))
agent = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(agent)

WIDTH, HEIGHT, STRIDE = 296, 128, 37


def sample_frame_bytes() -> bytes:
    """White screen with black pixels at the corners, at (100, 37) and a bar."""
    data = bytearray(b"\xff" * (STRIDE * HEIGHT))
    points = [(0, 0), (WIDTH - 1, 0), (0, HEIGHT - 1), (WIDTH - 1, HEIGHT - 1), (100, 37)]
    points += [(x, 64) for x in range(10, 60)]
    for x, y in points:
        data[y * STRIDE + x // 8] &= ~(0x80 >> (x % 8)) & 0xFF
    return bytes(data)


def screen_reply(data: bytes, frame: int = 17, crc: int = None) -> dict:
    return {"dbg": 1, "cmd": "SCREEN", "ok": True, "frame": frame, "w": WIDTH, "h": HEIGHT,
            "stride": STRIDE, "enc": "b64", "len": len(data),
            "crc32": "%08x" % (zlib.crc32(data) if crc is None else crc),
            "data": base64.b64encode(data).decode("ascii")}


def read_png(blob: bytes):
    """Minimal PNG reader: returns (width, height, bit depth, color type, rows)."""
    assert blob[:8] == agent.PNG_SIGNATURE
    pos, chunks = 8, []
    while pos < len(blob):
        (length,) = struct.unpack(">I", blob[pos:pos + 4])
        tag = blob[pos + 4:pos + 8]
        payload = blob[pos + 8:pos + 8 + length]
        (crc,) = struct.unpack(">I", blob[pos + 8 + length:pos + 12 + length])
        assert crc == zlib.crc32(tag + payload), tag
        chunks.append((tag, payload))
        pos += 12 + length
    assert [tag for tag, _ in chunks] == [b"IHDR", b"IDAT", b"IEND"]
    width, height, depth, color, comp, filt, lace = struct.unpack(">IIBBBBB", chunks[0][1])
    assert (comp, filt, lace) == (0, 0, 0)
    raw = zlib.decompress(chunks[1][1])
    stride = (width + 7) // 8
    assert len(raw) == height * (stride + 1)
    rows = []
    for y in range(height):
        line = raw[y * (stride + 1):(y + 1) * (stride + 1)]
        assert line[0] == 0
        rows.append(line[1:])
    return width, height, depth, color, rows


VERSION_REPLY = ("Firmware: 0.8.2", "API level: 5",
                 "Profile: 0x03 debug=1 secure_serial=1 provisioning=0 pairing_slot=0 "
                 "flash_enc=0 secure_boot=0")
VERSION_REPLY_WITH_LEVEL = VERSION_REPLY + ("Data level: stored=1 min=1",)


def with_crc(line: str) -> str:
    """Append the "crc" field to a complete reply line that has none; other
    lines pass unchanged."""
    start = line.find(agent.REPLY_PREFIX)
    if start < 0 or not line.endswith("}") or agent.CRC_FIELD in line:
        return line
    body = line[:-1]
    return '%s,"crc":"%08x"}' % (body, zlib.crc32(body[start:].encode("utf-8")))


class FakeSerial:
    """Stands in for serial.Serial: answers each DBG request from a script.

    Like the shell of a badge with a PIN, it rejects DBG until AUTH succeeded,
    unless `logged_in`; a badge without a PIN is modelled by logged_in=True."""

    def __init__(self, script, dies_after=None, auth_reply="OK: Authenticated",
                 version_reply=VERSION_REPLY_WITH_LEVEL, logged_in=False):
        self.script = list(script)   # per request: list of lines, "{id}" is replaced
        self.logged_in = logged_in
        self.version_reply = version_reply
        self.sent = []
        self.pending = []
        self.timeout = None
        self.dies_after = dies_after  # number of accepted writes before the port vanishes
        self.auth_reply = auth_reply

    def write(self, data: bytes) -> None:
        if self.dies_after is not None and len(self.sent) >= self.dies_after:
            raise OSError("device not configured")
        line = data.decode("utf-8").rstrip("\n")
        self.sent.append(line)
        if line.startswith("AUTH"):
            self.pending.append(self.auth_reply)
            self.logged_in = self.auth_reply.startswith("OK")
        if line == "VERSION":
            self.pending.extend(self.version_reply)
        match = re.search(r"#(\d+)$", line)
        if line.startswith("DBG") and not self.logged_in:
            self.pending.extend(NOT_AUTHENTICATED)
        elif line.startswith("DBG") and self.script:
            for out in self.script.pop(0):
                self.pending.append(with_crc(out.replace("{id}", match.group(1))))

    def readline(self) -> bytes:
        return (self.pending.pop(0) + "\r\n").encode("utf-8") if self.pending else b""

    def flush(self) -> None:
        pass

    def reset_input_buffer(self) -> None:
        pass

    def close(self) -> None:
        pass


def make_agent(script, pin=None):
    link = agent.BadgeSerial(pin=pin)
    link._ser = FakeSerial(script, logged_in=True)
    return agent.Agent(link=link, pin=pin), link._ser


class FakeLink(agent.BadgeSerial):
    """BadgeSerial whose connect() hands out prepared serial objects or errors."""

    def __init__(self, first, later):
        super().__init__(pin="1234")
        self._ser = first
        self.later = list(later)
        self.connects = 0

    def connect(self):
        self.connects += 1
        nxt = self.later.pop(0)
        if isinstance(nxt, Exception):
            raise nxt
        self._ser = nxt
        return self


def ok(cmd: str, **fields) -> list:
    """Script entry: one successful reply to a DBG request."""
    return [reply_line({"dbg": 1, "cmd": cmd, "ok": True, **fields})]


def raw_event(kind: str, a8: int = 0, a: int = 0, b: int = 0, t: int = 0, boot: int = 5) -> dict:
    return {"t": t, "boot": boot, "type": kind, "a8": a8, "a": a, "b": b}


def charger_event(phase: int, ichg_ma: int, iinlim_ma: int = 500, en_ilim: bool = False) -> dict:
    """Raw CHARGER ring event with the fields the firmware decodes."""
    return dict(raw_event("CHARGER", phase, 0x9D083C08, 0x0A984B36),
                ichg_ma=ichg_ma, iinlim_ma=iinlim_ma, en_ilim=en_ilim)


NOT_AUTHENTICATED = ["ERROR: Not authenticated. Use AUTH <pin> to login."]
# Lines a login sends to a badge with a PIN: identify, probe DBG, AUTH.
LOGIN = ["VERSION", "DBG STATE", "AUTH 1234"]


def login_lines(ser: FakeSerial) -> list:
    """The first lines sent on a port, request ids removed."""
    return [line.split(" #")[0] for line in ser.sent[:len(LOGIN)]]

CRASH_REPLY = {"reset": "PANIC", "boot": 13, "fw_elf_sha": "0123abcde", "present": True,
               "check": "ESP_OK", "summary": True, "task": "main", "dump_elf_sha": "0123abcde",
               "pc": 0x4200ABCD, "exc_cause": 28, "exc_vaddr": 4, "bt_corrupted": False,
               "bt": [0x42001000, 0x42002000], "reason": "LoadProhibited"}


def reply_line(payload: dict) -> str:
    """Serialize a reply with the id placeholder right after "dbg"."""
    body = json.dumps(payload, separators=(",", ":"))
    return body.replace('{"dbg":1,', '{"dbg":1,"id":{id},', 1)


class FrameTest(unittest.TestCase):
    def test_decode_frame(self):
        data = sample_frame_bytes()
        frame = agent.decode_frame(screen_reply(data))
        self.assertEqual((frame.width, frame.height, frame.stride, frame.seq),
                         (WIDTH, HEIGHT, STRIDE, 17))
        self.assertEqual(frame.data, data)
        self.assertEqual(frame.pixel(0, 0), 0)
        self.assertEqual(frame.pixel(1, 0), 1)
        self.assertEqual(frame.pixel(100, 37), 0)
        self.assertEqual(frame.pixel(WIDTH - 1, HEIGHT - 1), 0)

    def test_decode_frame_rejects_bad_crc_and_size(self):
        data = sample_frame_bytes()
        with self.assertRaises(agent.ReplyError):
            agent.decode_frame(screen_reply(data, crc=0))
        short = screen_reply(data[:-1])
        with self.assertRaises(agent.ReplyError):
            agent.decode_frame(short)
        broken = screen_reply(data)
        del broken["crc32"]
        with self.assertRaises(agent.ReplyError):
            agent.decode_frame(broken)

    def test_png_roundtrip(self):
        data = sample_frame_bytes()
        frame = agent.decode_frame(screen_reply(data))
        width, height, depth, color, rows = read_png(agent.png_bytes(frame))
        self.assertEqual((width, height, depth, color), (WIDTH, HEIGHT, 1, 0))
        self.assertEqual(b"".join(rows), data)

    def test_png_scaled(self):
        frame = agent.decode_frame(screen_reply(sample_frame_bytes()))
        scale = 3
        width, height, depth, color, rows = read_png(agent.png_bytes(frame, scale))
        self.assertEqual((width, height, depth, color), (WIDTH * scale, HEIGHT * scale, 1, 0))
        for y in (0, 37, 64, HEIGHT - 1):
            for x in (0, 1, 9, 10, 59, 60, 100, WIDTH - 1):
                for dy in range(scale):
                    for dx in range(scale):
                        px, py = x * scale + dx, y * scale + dy
                        bit = (rows[py][px // 8] >> (7 - px % 8)) & 1
                        self.assertEqual(bit, frame.pixel(x, y), (x, y, dx, dy))

    def test_write_png_file(self):
        frame = agent.decode_frame(screen_reply(sample_frame_bytes()))
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "screen.png")
            agent.write_png(path, frame, 2)
            with open(path, "rb") as fh:
                width, height, _, _, _ = read_png(fh.read())
        self.assertEqual((width, height), (WIDTH * 2, HEIGHT * 2))


class ReplyTest(unittest.TestCase):
    def test_parse_reply(self):
        reply = agent.parse_reply("> " + with_crc('{"dbg":1,"ok":true}'))
        self.assertEqual((reply["dbg"], reply["ok"]), (1, True))
        self.assertIsNone(agent.parse_reply("DBG HELLO #1"))
        self.assertIsNone(agent.parse_reply("[D][SERIAL] Executing: DBG"))
        with self.assertRaises(agent.ReplyError):
            agent.parse_reply('{"dbg":1,"ok":tr[D][X] noise')

    def test_request_skips_echo_prompt_and_log_lines(self):
        badge, ser = make_agent([[
            "DBG STATE #{id}",
            "[D][SERIAL] Executing: DBG",
            "> " + reply_line({"dbg": 1, "cmd": "STATE", "ok": True, "depth": 1}),
        ]])
        self.assertEqual(badge.state()["depth"], 1)
        self.assertEqual(ser.sent, ["DBG STATE #1"])

    def test_request_skips_speech_output_lines(self):
        badge, _ = make_agent([[
            "> \r\x1b[KERROR shown on the badge",
            "\r\x1b[K" + '{"dbg":1,"ok":true}',
            reply_line({"dbg": 1, "cmd": "STATE", "ok": True, "depth": 3}),
        ]])
        self.assertEqual(badge.state()["depth"], 3)

    def test_collect_leaves_out_speech_output_lines(self):
        link = agent.BadgeSerial()
        link._ser = FakeSerial([])
        link._ser.pending = ["PONG", "> \r\x1b[KMain Menu", "\r\x1b[KList, 8 entries"]
        self.assertEqual(link.collect(timeout=0.5), ["PONG"])

    def test_stale_reply_with_other_id_is_skipped(self):
        badge, _ = make_agent([[
            '{"dbg":1,"id":999,"cmd":"VIEW","ok":true,"depth":9}',
            reply_line({"dbg": 1, "cmd": "VIEW", "ok": True, "depth": 2}),
        ]])
        self.assertEqual(badge.view()["depth"], 2)

    def test_crc_error_is_retried_once(self):
        data = sample_frame_bytes()
        badge, ser = make_agent([
            [reply_line(screen_reply(data, crc=0))],
            [reply_line(screen_reply(data))],
        ])
        self.assertEqual(badge.screen().data, data)
        self.assertEqual(ser.sent, ["DBG SCREEN #1", "DBG SCREEN #2"])

    def test_second_crc_error_is_reported(self):
        data = sample_frame_bytes()
        bad = [reply_line(screen_reply(data, crc=0))]
        badge, ser = make_agent([bad, bad])
        with self.assertRaises(agent.ReplyError):
            badge.screen()
        self.assertEqual(len(ser.sent), 2)

    def test_wrong_checksum_is_retried_once(self):
        good = with_crc('{"dbg":1,"id":1,"cmd":"CHARGER","ok":true,"ichg_ma":512}')
        badge, ser = make_agent([[good.replace("512", "2048")],
                                 ok("CHARGER", ichg_ma=512)])
        self.assertEqual(badge.charger()["ichg_ma"], 512)
        self.assertEqual(ser.sent, ["DBG CHARGER #1", "DBG CHARGER #2"])

    def test_reply_without_checksum_is_damaged(self):
        with self.assertRaises(agent.ReplyError):
            agent.parse_reply('{"dbg":1,"ok":true}')
        with self.assertRaises(agent.ReplyError):
            agent.parse_reply('{"dbg":1,"ok":true,"crc":"zzzzzzzz"}')

    def test_rejected_request_logs_in_again_and_is_repeated(self):
        badge, ser = make_agent([NOT_AUTHENTICATED, ok("STATE", depth=1)], pin="1234")
        self.assertEqual(badge.state()["depth"], 1)
        self.assertEqual(ser.sent, ["DBG STATE #1", "AUTH 1234", "DBG STATE #2"])

    def test_rejected_key_was_not_run_and_is_repeated(self):
        badge, ser = make_agent([["ERROR: Authentication required. Use AUTH <pin> first."],
                                 *quiet_feedback(), ok("KEY", keys="5")], pin="1234")
        self.assertEqual(badge.press("5")["keys"], "5")
        self.assertEqual(ser.sent, ["DBG KEY 5 #1", "AUTH 1234", "DBG VIEW #2", "DBG TOASTS #3",
                                    "DBG KEY 5 #4"])

    def test_second_rejection_is_reported_without_the_pin(self):
        badge, ser = make_agent([NOT_AUTHENTICATED, NOT_AUTHENTICATED], pin="1234")
        with self.assertRaises(agent.NotAuthenticated) as ctx:
            badge.state()
        self.assertNotIn("1234", str(ctx.exception))
        self.assertEqual(len([line for line in ser.sent if line.startswith("AUTH")]), 1)
        self.assertEqual(len(ser.sent), 3)

    def test_key_is_never_repeated(self):
        badge, ser = make_agent([['{"dbg":1,"id":{id},"cmd":"KEY","ok":tr']])
        with self.assertRaises(agent.ReplyError):
            badge.press("5")
        self.assertEqual(ser.sent, ["DBG KEY 5 #1"])

    def test_error_reply_carries_code(self):
        badge, ser = make_agent([[reply_line({"dbg": 1, "cmd": "KEY", "ok": False,
                                              "err": "bad_args"})]])
        with self.assertRaises(agent.AgentError) as ctx:
            badge.press("5")
        self.assertEqual(ctx.exception.code, "bad_args")
        self.assertEqual(ser.sent, ["DBG KEY 5 #1"])

    def test_no_frame_is_reported_clearly(self):
        badge, ser = make_agent(
            [[reply_line({"dbg": 1, "cmd": "SCREEN", "ok": False, "err": "no_frame"})]])
        with self.assertRaises(agent.AgentError) as ctx:
            badge.screen()
        self.assertEqual(ctx.exception.code, "no_frame")
        self.assertIn("no frame yet", str(ctx.exception))
        self.assertEqual(len(ser.sent), 1)

    def test_close_survives_a_vanished_port(self):
        badge, ser = make_agent([])
        closed = []

        def write(data):
            raise OSError("device not configured")
        ser.write = write
        ser.close = lambda: closed.append(True)
        with self.assertRaises(ValueError):
            with badge:
                raise ValueError("original error")
        self.assertEqual(closed, [True])

    def test_selftest_without_pin_is_refused(self):
        badge, ser = make_agent([])
        with self.assertRaises(agent.AgentError) as ctx:
            badge.selftest()
        self.assertIn("PIN", str(ctx.exception))
        self.assertEqual(ser.sent, [])

    def test_firmware_without_dbg(self):
        badge, _ = make_agent([["ERROR: Unknown command 'DBG'"]])
        with self.assertRaises(agent.AgentError) as ctx:
            badge.hello()
        self.assertIn("cdc_badge_agent", str(ctx.exception))

    def test_wait_settled_polls_until_settled(self):
        busy = [reply_line({"dbg": 1, "cmd": "SYNC", "ok": True, "settled": False, "frame": 17})]
        done = [reply_line({"dbg": 1, "cmd": "SYNC", "ok": True, "settled": True, "frame": 18})]
        badge, ser = make_agent([busy, busy, done])
        self.assertEqual(badge.wait_settled()["frame"], 18)
        self.assertEqual(len(ser.sent), 3)


class ReconnectTest(unittest.TestCase):
    def setUp(self):
        self._saved = (agent.RECONNECT_POLL_S, agent.SLEEP_POLL_S, agent.REPLY_TIMEOUT_S,
                       agent.IDENTIFY_TIMEOUT_S)
        agent.RECONNECT_POLL_S = 0
        agent.SLEEP_POLL_S = 0
        agent.REPLY_TIMEOUT_S = 0.2
        agent.IDENTIFY_TIMEOUT_S = 0.2

    def tearDown(self):
        (agent.RECONNECT_POLL_S, agent.SLEEP_POLL_S, agent.REPLY_TIMEOUT_S,
         agent.IDENTIFY_TIMEOUT_S) = self._saved

    def make(self, first_script, later, dies_after=None):
        first = FakeSerial(first_script, dies_after=dies_after, logged_in=True)
        link = FakeLink(first, later)
        return agent.Agent(link=link, pin="1234"), link, first

    def test_port_loss_reconnects_authenticates_and_repeats_a_read(self):
        second = FakeSerial([ok("HELLO", boot=6, uptime_ms=800), ok("STATE", depth=1)])
        badge, link, _ = self.make([ok("HELLO", boot=5, uptime_ms=9000)], [second], dies_after=1)
        badge.hello()
        self.assertEqual(badge.state()["depth"], 1)
        self.assertEqual(link.connects, 1)
        self.assertEqual(login_lines(second), LOGIN)
        self.assertTrue(second.sent[3].startswith("DBG HELLO #"))
        self.assertTrue(second.sent[4].startswith("DBG STATE #"))
        self.assertEqual(len(badge.reconnects), 1)
        self.assertIs(badge.reconnects[0]["rebooted"], True)

    def test_same_boot_and_later_uptime_is_not_a_reboot(self):
        second = FakeSerial([ok("HELLO", boot=5, uptime_ms=70000), ok("STATE", depth=1)])
        badge, _, _ = self.make([ok("HELLO", boot=5, uptime_ms=9000)], [second], dies_after=1)
        badge.hello()
        badge.state()
        self.assertIs(badge.reconnects[0]["rebooted"], False)

    def test_uptime_going_back_is_a_reboot(self):
        second = FakeSerial([ok("HELLO", boot=5, uptime_ms=700), ok("STATE", depth=1)])
        badge, _, _ = self.make([ok("HELLO", boot=5, uptime_ms=9000)], [second], dies_after=1)
        badge.hello()
        badge.state()
        self.assertIs(badge.reconnects[0]["rebooted"], True)

    def test_reboot_is_unknown_without_an_earlier_hello(self):
        second = FakeSerial([ok("HELLO", boot=5, uptime_ms=700), ok("STATE", depth=1)])
        badge, _, _ = self.make([], [second], dies_after=0)
        badge.state()
        self.assertIsNone(badge.reconnects[0]["rebooted"])

    def test_key_is_not_repeated_after_port_loss(self):
        second = FakeSerial([ok("HELLO", boot=6, uptime_ms=800)])
        badge, _, _ = self.make([], [second], dies_after=0)
        with self.assertRaises(agent.AgentError) as ctx:
            badge.press("5")
        self.assertEqual(ctx.exception.code, "port_lost")
        self.assertFalse([line for line in second.sent if "KEY" in line])

    def test_reconnect_waits_until_the_port_is_back(self):
        second = FakeSerial([ok("HELLO", boot=6, uptime_ms=800)])
        badge, link, _ = self.make([], [OSError("no such device"),
                                        RuntimeError("no USB serial port detected, use --port"),
                                        second])
        self.assertEqual(badge.reconnect()["boot"], 6)
        self.assertEqual(link.connects, 3)

    def test_reconnect_repeats_auth_while_the_badge_is_silent(self):
        silent = FakeSerial([], auth_reply="")
        second = FakeSerial([ok("HELLO", boot=6, uptime_ms=800)])
        badge, link, _ = self.make([], [silent, second])
        original = agent.BadgeSerial.authenticate

        def quick_auth(self):
            if self._ser is silent:
                raise RuntimeError("AUTH timed out (no OK response)")
            original(self)
        link.authenticate = quick_auth.__get__(link)
        self.assertEqual(badge.reconnect()["boot"], 6)
        self.assertEqual(link.connects, 2)

    def test_reconnect_gives_up_after_the_timeout(self):
        badge, link, _ = self.make([], [OSError("no such device")])
        with self.assertRaises(agent.AgentError) as ctx:
            badge.reconnect(timeout_s=0)
        self.assertIn("did not come back", str(ctx.exception))
        self.assertEqual(link.connects, 1)

    def test_refused_pin_is_never_retried(self):
        second = FakeSerial([], auth_reply="ERROR: Wrong PIN (2 attempts left)")
        badge, link, _ = self.make([], [second, FakeSerial([])])
        with self.assertRaises(RuntimeError) as ctx:
            badge.reconnect()
        self.assertIn("AUTH failed", str(ctx.exception))
        self.assertEqual(link.connects, 1)
        self.assertEqual(login_lines(second), LOGIN)
        self.assertEqual(len(second.sent), len(LOGIN))

    def test_firmware_without_dbg_after_reconnect_is_not_retried(self):
        second = FakeSerial([["ERROR: Unknown command 'DBG'"]])
        badge, link, _ = self.make([], [second, FakeSerial([])])
        with self.assertRaises(agent.AgentError) as ctx:
            badge.reconnect()
        self.assertIn("cdc_badge_agent", str(ctx.exception))
        self.assertEqual(link.connects, 1)

    def test_reboot_waits_for_a_new_boot(self):
        still_up = FakeSerial([ok("HELLO", boot=5, uptime_ms=9100)])
        fresh = FakeSerial([ok("HELLO", boot=6, uptime_ms=700, reset="SW")])
        badge, link, first = self.make([ok("HELLO", boot=5, uptime_ms=9000)], [still_up, fresh])
        hello = badge.reboot()
        self.assertEqual((hello["boot"], hello["reset"], hello["rebooted"]), (6, "SW", True))
        self.assertEqual(first.sent[-1], "REBOOT")
        self.assertEqual(link.connects, 2)

    def test_deep_sleep_waits_for_the_wakeup_boot(self):
        fresh = FakeSerial([ok("HELLO", boot=6, uptime_ms=700, reset="DEEPSLEEP")])
        badge, link, first = self.make([ok("HELLO", boot=5, uptime_ms=9000), ok("DEEPSLEEP", timer_s=10)],
                                       [fresh])
        hello = badge.deep_sleep(10)
        self.assertEqual((hello["boot"], hello["rebooted"]), (6, True))
        self.assertTrue(first.sent[-1].startswith("DBG DEEPSLEEP 10 #"))
        self.assertEqual(link.connects, 1)

    def test_deep_sleep_refused_outside_the_lock_screen_does_not_wait(self):
        refused = [reply_line({"dbg": 1, "cmd": "DEEPSLEEP", "ok": False, "err": "not_lockscreen"})]
        badge, link, _ = self.make([ok("HELLO", boot=5, uptime_ms=9000), refused], [])
        with self.assertRaises(agent.AgentError) as ctx:
            badge.deep_sleep(10)
        self.assertEqual(ctx.exception.code, "not_lockscreen")
        self.assertEqual(link.connects, 0)

    def test_deep_sleep_without_timer_is_refused_before_sending(self):
        badge, _, first = self.make([], [])
        with self.assertRaises(agent.AgentError):
            badge.deep_sleep(0)
        self.assertFalse(first.sent)

    def test_foreign_device_never_receives_the_pin(self):
        for answer in ((), ("ERROR: unknown command",), ("Profile: default",)):
            foreign = FakeSerial([], version_reply=answer)
            badge, link, _ = self.make([], [foreign])
            with self.assertRaises(agent.AgentError) as ctx:
                badge.reconnect(timeout_s=0)
            self.assertIn("did not answer VERSION like a badge", str(ctx.exception))
            self.assertEqual(foreign.sent, ["VERSION"])

    def test_badge_without_pin_gets_no_auth(self):
        second = FakeSerial([ok("STATE", depth=1), ok("HELLO", boot=6, uptime_ms=800)],
                            logged_in=True)
        badge, _, _ = self.make([], [second])
        self.assertEqual(badge.reconnect()["boot"], 6)
        self.assertEqual([line.split(" #")[0] for line in second.sent],
                         ["VERSION", "DBG STATE", "DBG HELLO"])

    def test_reconnect_skips_a_foreign_device_until_the_badge_answers(self):
        foreign = FakeSerial([], version_reply=())
        second = FakeSerial([ok("HELLO", boot=6, uptime_ms=800)])
        badge, link, _ = self.make([], [foreign, second])
        self.assertEqual(badge.reconnect()["boot"], 6)
        self.assertEqual(foreign.sent, ["VERSION"])
        self.assertEqual(login_lines(second), LOGIN)

    SLEEP_EVENT = raw_event("SLEEP", 1, 60)
    WAKE_EVENT = raw_event("WAKE", 4, 60012)

    def sleep_script(self, ichg_after_wake):
        """First port: charger, sleep, wake after one poll, charger."""
        woke = [self.SLEEP_EVENT, self.WAKE_EVENT, charger_event(2, ichg_after_wake)]
        return [ok("CHARGER", ichg_ma=512),
                ok("EVENTS", boot=5, total=4, events=[raw_event("BOOT", 3)]),
                ok("SLEEP", sleep_s=60, forced=False),
                ok("EVENTS", boot=5, total=5, events=[raw_event("BOOT", 3), self.SLEEP_EVENT]),
                ok("EVENTS", boot=5, total=7, events=[raw_event("BOOT", 3)] + woke),
                ok("CHARGER", ichg_ma=ichg_after_wake),
                ok("HELLO", boot=5, uptime_ms=90000)]

    def test_sleep_reports_the_charger_and_reboots_by_default(self):
        fresh = FakeSerial([ok("HELLO", boot=6, uptime_ms=700, reset="SW"),
                            ok("CHARGER", ichg_ma=512)])
        badge, link, first = self.make(self.sleep_script(2048), [fresh])
        stderr = io.StringIO()
        with contextlib.redirect_stderr(stderr):
            result = badge.sleep(60)
        self.assertEqual([line.split(" #")[0] for line in first.sent],
                         ["DBG CHARGER", "DBG EVENTS", "DBG SLEEP 60", "DBG EVENTS", "DBG EVENTS",
                          "DBG CHARGER", "DBG HELLO", "REBOOT"])
        self.assertEqual(login_lines(fresh), LOGIN)
        self.assertEqual([e["type"] for e in result["events"]], ["SLEEP", "WAKE", "CHARGER"])
        self.assertEqual(result["events"][1]["cause"], "TIMER")
        self.assertEqual([result["charger"][key]["ichg_ma"]
                          for key in ("before", "after_wake", "after_reboot")], [512, 2048, 512])
        self.assertEqual((result["hello"]["boot"], result["hello"]["rebooted"]), (6, True))
        self.assertEqual(len(result["warnings"]), 2)
        self.assertEqual(stderr.getvalue().count("WARNING: charge current limit ICHG reads 2048"), 2)

    def test_sleep_without_expiry_gives_no_warning(self):
        fresh = FakeSerial([ok("HELLO", boot=6, uptime_ms=700), ok("CHARGER", ichg_ma=512)])
        badge, _, _ = self.make(self.sleep_script(512), [fresh])
        stderr = io.StringIO()
        with contextlib.redirect_stderr(stderr):
            result = badge.sleep(60)
        self.assertEqual((result["warnings"], stderr.getvalue()), ([], ""))

    def test_sleep_warns_when_the_reboot_did_not_restore_the_current(self):
        fresh = FakeSerial([ok("HELLO", boot=6, uptime_ms=700), ok("CHARGER", ichg_ma=2048)])
        badge, _, _ = self.make(self.sleep_script(512), [fresh])
        with contextlib.redirect_stderr(io.StringIO()):
            result = badge.sleep(60)
        self.assertEqual(len(result["warnings"]), 1)
        self.assertIn("after the reboot", result["warnings"][0])

    def test_sleep_no_reboot_and_force(self):
        badge, link, ser = self.make(self.sleep_script(2048), [])
        with contextlib.redirect_stderr(io.StringIO()):
            result = badge.sleep(60, force=True, reboot=False)
        self.assertNotIn("REBOOT", ser.sent)
        self.assertEqual(ser.sent[2].split(" #")[0], "DBG SLEEP 60 FORCE")
        self.assertEqual(link.connects, 0)
        self.assertNotIn("after_reboot", result["charger"])
        self.assertEqual(result["hello"]["boot"], 5)
        self.assertEqual(len(result["warnings"]), 2)

    def test_sleep_reconnects_when_the_port_vanishes(self):
        woke = [self.SLEEP_EVENT, raw_event("WAKE", 7, 40100)]
        second = FakeSerial([ok("HELLO", boot=5, uptime_ms=90000),
                             ok("EVENTS", boot=5, total=6, events=woke),
                             ok("CHARGER", ichg_ma=512),
                             ok("HELLO", boot=5, uptime_ms=90100)])
        badge, link, first = self.make([ok("CHARGER", ichg_ma=512),
                                        ok("EVENTS", boot=5, total=4, events=[]),
                                        ok("SLEEP", sleep_s=60)], [second], dies_after=3)
        result = badge.sleep(60, reboot=False)
        self.assertEqual(result["events"][1], {"t_ms": 0, "boot": 5, "type": "WAKE",
                                               "cause": "GPIO", "slept_ms": 40100})
        self.assertEqual(link.connects, 1)
        self.assertEqual(len([line for line in first.sent + second.sent if "SLEEP" in line]), 1)
        self.assertIs(badge.reconnects[0]["rebooted"], None)

    def test_sleep_logs_in_again_after_the_session_timed_out(self):
        woke = [self.SLEEP_EVENT, self.WAKE_EVENT]
        badge, _, ser = self.make([ok("CHARGER", ichg_ma=512),
                                   ok("EVENTS", boot=5, total=4, events=[]),
                                   ok("SLEEP", sleep_s=300),
                                   NOT_AUTHENTICATED,
                                   ok("EVENTS", boot=5, total=6, events=woke),
                                   ok("CHARGER", ichg_ma=512),
                                   ok("HELLO", boot=5, uptime_ms=400000)], [])
        result = badge.sleep(300, reboot=False)
        self.assertEqual([e["type"] for e in result["events"]], ["SLEEP", "WAKE"])
        self.assertEqual([line.split(" #")[0] for line in ser.sent[3:6]],
                         ["DBG EVENTS", "AUTH 1234", "DBG EVENTS"])

    def test_sleep_reboots_although_the_wake_failed(self):
        fresh = FakeSerial([ok("HELLO", boot=7, uptime_ms=700)])
        badge, _, first = self.make([
            ok("CHARGER", ichg_ma=512),
            ok("EVENTS", boot=5, total=4, events=[]),
            ok("SLEEP", sleep_s=60),
            ok("EVENTS", boot=6, total=6, events=[self.SLEEP_EVENT, raw_event("BOOT", 4, boot=6)]),
            ok("HELLO", boot=6, uptime_ms=900)], [fresh])
        with self.assertRaises(agent.AgentError) as ctx:
            badge.sleep(60)
        self.assertIn("rebooted during the debug sleep", str(ctx.exception))
        self.assertEqual(first.sent[-1], "REBOOT")
        self.assertEqual(badge.reconnects[-1]["boot"], 7)

    def test_sleep_reboots_when_the_sleep_reply_was_lost(self):
        fresh = FakeSerial([ok("HELLO", boot=6, uptime_ms=700)])
        badge, _, first = self.make([
            ok("CHARGER", ichg_ma=512),
            ok("EVENTS", boot=5, total=4, events=[]),
            ['{"dbg":1,"id":{id},"cmd":"SLEEP","ok":tr'],
            ok("HELLO", boot=5, uptime_ms=900)], [fresh])
        with self.assertRaises(agent.ReplyError):
            badge.sleep(60)
        self.assertEqual(len([line for line in first.sent if "SLEEP" in line]), 1)
        self.assertEqual(first.sent[-1], "REBOOT")

    def test_refused_sleep_is_not_followed_by_a_reboot(self):
        for code, hint in (("not_lockscreen", "lock screen"), ("input_not_limited", "configuration is lost")):
            badge, _, ser = self.make([
                ok("CHARGER", ichg_ma=512),
                ok("EVENTS", boot=5, total=4, events=[]),
                [reply_line({"dbg": 1, "cmd": "SLEEP", "ok": False, "err": code})]], [])
            with self.assertRaises(agent.AgentError) as ctx:
                badge.sleep(60)
            self.assertEqual(ctx.exception.code, code)
            self.assertIn(hint, str(ctx.exception))
            self.assertEqual(len(ser.sent), 3)


class DiagTest(unittest.TestCase):
    def test_decode_boot_sleep_wake_events(self):
        self.assertEqual(
            agent.decode_event(raw_event("BOOT", 4, 51234, 310, t=90, boot=13)),
            {"t_ms": 90, "boot": 13, "type": "BOOT", "reset": "PANIC",
             "prev_last_loop_ms": 51234, "prev_loop_max_ms": 310})
        self.assertEqual(agent.decode_event(raw_event("BOOT", 99))["reset"], "99")
        self.assertEqual(agent.decode_event(raw_event("SLEEP", 1, 60)),
                         {"t_ms": 0, "boot": 5, "type": "SLEEP", "requested": True, "timer_s": 60})
        self.assertEqual(agent.decode_event(raw_event("WAKE", 4, 60012))["cause"], "TIMER")
        self.assertEqual(agent.decode_event(raw_event("WAKE", 200, 1))["cause"], "200")

    def test_decode_charger_event_uses_the_firmware_fields(self):
        event = agent.decode_event(charger_event(2, 2048, en_ilim=True))
        self.assertEqual(event, {"t_ms": 0, "boot": 5, "type": "CHARGER", "phase": "after_wake",
                                 "a": 0x9D083C08, "b": 0x0A984B36,
                                 "ichg_ma": 2048, "iinlim_ma": 500, "en_ilim": True})

    def test_decode_unknown_event_keeps_raw_fields(self):
        self.assertEqual(agent.decode_event(raw_event("UNKNOWN", 1, 2, 3)),
                         {"t_ms": 0, "boot": 5, "type": "UNKNOWN", "a8": 1, "a": 2, "b": 3})

    def test_events_since(self):
        events = [raw_event("BOOT"), raw_event("SLEEP"), raw_event("WAKE")]
        reply = {"total": 40, "events": events}
        self.assertEqual(agent.events_since(reply, 40), [])
        self.assertEqual(agent.events_since(reply, 38), events[1:])
        self.assertEqual(agent.events_since(reply, 2), events)

    def test_format_crash_with_symbols(self):
        text = agent.format_crash(CRASH_REPLY, ["0x4200abcd: crash at a.cpp:1",
                                                "0x42001000: caller at b.cpp:2",
                                                "0x42002000: app_main at main.cpp:3"])
        self.assertIn("reset: PANIC (boot 13)", text)
        self.assertIn("task: main  pc: 0x4200abcd  cause: 28  vaddr: 0x00000004", text)
        self.assertIn("reason: LoadProhibited", text)
        self.assertIn("  0x42001000: caller at b.cpp:2", text)
        self.assertNotIn("MISMATCH", text)

    def test_format_crash_without_symbols_and_with_other_build(self):
        crash = dict(CRASH_REPLY, dump_elf_sha="fffffffff", bt_corrupted=True)
        text = agent.format_crash(crash)
        self.assertIn("MISMATCH", text)
        self.assertIn("backtrace (corrupted):", text)
        self.assertTrue(text.endswith("  0x4200abcd\n  0x42001000\n  0x42002000"))

    def test_format_crash_with_corrupt_dump(self):
        text = agent.format_crash({"reset": "SW", "boot": 2, "fw_elf_sha": "0123abcde",
                                   "present": True, "check": "ESP_ERR_INVALID_CRC",
                                   "summary": False})
        self.assertEqual(text, "reset: SW (boot 2)\ncore dump: corrupt, check ESP_ERR_INVALID_CRC")

    def test_format_crash_without_dump(self):
        text = agent.format_crash({"reset": "SW", "boot": 2, "fw_elf_sha": "0123abcde",
                                   "present": False, "check": "ESP_ERR_INVALID_SIZE",
                                   "summary": False})
        self.assertEqual(text, "reset: SW (boot 2)\ncore dump: none, check ESP_ERR_INVALID_SIZE")

    def test_resolve_addresses_without_tool_or_elf(self):
        self.assertIsNone(agent.resolve_addresses([0x42001000], "/nonexistent/firmware.elf"))
        self.assertIsNone(agent.resolve_addresses([0x42001000], __file__, "/nonexistent/addr2line"))

    def test_crash_report_falls_back_to_raw_addresses(self):
        badge, _ = make_agent([ok("CRASH", **CRASH_REPLY)])
        text = badge.crash_report(elf="/nonexistent/firmware.elf")
        self.assertIn("  0x42002000", text)

    def test_charger_requests(self):
        badge, ser = make_agent([ok("CHARGER", ichg_ma=512, regs=[8] * 21),
                                 ok("CHARGER", watch_s=10)])
        self.assertEqual(badge.charger()["ichg_ma"], 512)
        self.assertEqual(badge.charger_watch(10)["watch_s"], 10)
        self.assertEqual(ser.sent, ["DBG CHARGER #1", "DBG CHARGER WATCH 10 #2"])

    def test_charger_fault_read_is_never_repeated(self):
        badge, ser = make_agent([['{"dbg":1,"id":{id},"cmd":"CHARGER","ok":tr']])
        with self.assertRaises(agent.ReplyError):
            badge.charger(fault=True)
        self.assertEqual(ser.sent, ["DBG CHARGER FAULT #1"])

    def test_log_tasks_mem_requests(self):
        badge, ser = make_agent([ok("LOG", count=0, entries=[]), ok("LOG", count=0, entries=[]),
                                 ok("TASKS", tasks=[]), ok("MEM", regions=[])])
        badge.log()
        badge.log(5)
        badge.tasks()
        badge.mem()
        self.assertEqual(ser.sent, ["DBG LOG #1", "DBG LOG 5 #2", "DBG TASKS #3", "DBG MEM #4"])

    def test_record_writes_numbered_pairs_and_the_animation(self):
        data = sample_frame_bytes()
        shot = [reply_line(screen_reply(data))]
        settled = ok("SYNC", settled=True, frame=18)
        script = [shot, ok("VIEW", top={}), ok("STATE", depth=1),
                  *quiet_feedback(), ok("KEY", keys="8"), settled,
                  shot, ok("VIEW", top={}), ok("STATE", depth=1)]
        badge, ser = make_agent(script)
        with tempfile.TemporaryDirectory() as tmp:
            target = os.path.join(tmp, "run")
            badge.record(target, ["8"])
            self.assertEqual(sorted(os.listdir(target)),
                             ["0000.json", "0000.png", "0001.json", "0001.png", "animation.png"])
        self.assertEqual(ser.script, [])

    def test_watch_writes_only_new_frames(self):
        data = sample_frame_bytes()
        saved, agent.WATCH_POLL_S = agent.WATCH_POLL_S, 0
        try:
            badge, ser = make_agent([ok("SYNC", frame=0), ok("SYNC", frame=17),
                                     [reply_line(screen_reply(data, frame=17))],
                                     ok("SYNC", frame=17), ok("SYNC", frame=18),
                                     [reply_line(screen_reply(data, frame=18))]])
            with tempfile.TemporaryDirectory() as tmp:
                path = os.path.join(tmp, "live.png")
                self.assertEqual(badge.watch(path, frames=2), 2)
                self.assertEqual(os.listdir(tmp), ["live.png"])
        finally:
            agent.WATCH_POLL_S = saved
        self.assertEqual(len([line for line in ser.sent if "SCREEN" in line]), 2)


def top_view(name: str, **fields) -> list:
    return ok("VIEW", top=dict(name=name, **fields))


def quiet_feedback() -> list:
    """Script entries of a feedback check that finds nothing pending."""
    return [ok("VIEW", exclusive=False, top={"name": "ListView"}), ok("TOASTS", toasts=[])]


def expected_top(name: str, **fields) -> list:
    """Script entries of a top-view check: the feedback check, then VIEW."""
    return quiet_feedback() + [top_view(name, **fields)]


def keyed_tap(spec: str) -> list:
    """Script entries of one tap: the feedback check, the KEY reply and a settled SYNC."""
    return quiet_feedback() + [ok("KEY", keys=spec, hold_ms=100, release_ms=0),
                               ok("SYNC", settled=True, frame=1)]


class FeedbackWaitTest(unittest.TestCase):
    def setUp(self):
        self._saved = agent.FEEDBACK_POLL_S
        agent.FEEDBACK_POLL_S = 0

    def tearDown(self):
        agent.FEEDBACK_POLL_S = self._saved

    def test_tap_waits_until_no_report_is_pending_or_shown(self):
        toast = {"name": "ToastView", "dismissible": False}
        script = [ok("VIEW", exclusive=False, top=toast),
                  ok("VIEW", exclusive=False, top={"name": "LockScreenView"}),
                  ok("TOASTS", toasts=[{"state": "queued"}, {"state": "done"}]),
                  *quiet_feedback(), ok("KEY", keys="Y"), ok("SYNC", settled=True)]
        badge, ser = make_agent(script)
        badge.tap("Y")
        self.assertEqual(ser.script, [])
        self.assertEqual(len([line for line in ser.sent if line.startswith("DBG KEY")]), 1)

    def test_tap_does_not_wait_while_an_exclusive_prompt_holds_the_stack(self):
        script = [ok("VIEW", exclusive=True, top={"name": "InfoView"}),
                  ok("KEY", keys="Y"), ok("SYNC", settled=True)]
        badge, ser = make_agent(script)
        badge.tap("Y")
        self.assertEqual(ser.script, [])

    def test_first_key_after_auth_waits_for_its_report_once(self):
        toast = {"name": "ToastView", "dismissible": False}
        second = FakeSerial([ok("HELLO", boot=6, uptime_ms=800),
                             ok("VIEW", exclusive=False, top=toast), *quiet_feedback(),
                             ok("KEY", keys="5"), ok("KEY", keys="6")])
        badge = agent.Agent(link=FakeLink(FakeSerial([]), [second]), pin="1234")
        badge.reconnect()
        badge.press("5")
        badge.press("6")
        self.assertEqual([line.split(" #")[0] for line in second.sent[len(LOGIN):]],
                         ["DBG HELLO", "DBG VIEW", "DBG VIEW", "DBG TOASTS", "DBG KEY 5",
                          "DBG KEY 6"])

    def test_key_without_auth_does_not_wait(self):
        badge, ser = make_agent([ok("KEY", keys="5")])
        badge.press("5")
        self.assertEqual(ser.sent, ["DBG KEY 5 #1"])


class InjectBusyTest(unittest.TestCase):
    BUSY = [reply_line({"dbg": 1, "cmd": "KEY", "ok": False, "err": "busy"})]

    def setUp(self):
        self._saved = agent.KEY_BUSY_BACKOFF_S
        agent.KEY_BUSY_BACKOFF_S = 0

    def tearDown(self):
        agent.KEY_BUSY_BACKOFF_S = self._saved

    def test_busy_key_is_repeated(self):
        badge, ser = make_agent([self.BUSY, self.BUSY, ok("KEY", keys="5")])
        self.assertEqual(badge.press("5")["keys"], "5")
        self.assertEqual(len(ser.sent), 3)

    def test_busy_gives_up_after_the_retries(self):
        badge, ser = make_agent([self.BUSY] * (agent.KEY_BUSY_RETRIES + 1))
        with self.assertRaises(agent.AgentError) as ctx:
            badge.keys(["5", "6"])
        self.assertEqual(ctx.exception.code, "busy")
        self.assertEqual(len(ser.sent), agent.KEY_BUSY_RETRIES + 1)


class CanvasQuietTest(unittest.TestCase):
    def setUp(self):
        self._saved = agent.WATCH_POLL_S
        agent.WATCH_POLL_S = 0.01

    def tearDown(self):
        agent.WATCH_POLL_S = self._saved

    def test_tap_on_a_canvas_waits_for_the_late_frame(self):
        script = [ok("VIEW", exclusive=False, top={"name": "CanvasView"}), ok("TOASTS", toasts=[]),
                  ok("KEY", keys="Y"), ok("SYNC", settled=True, frame=5),
                  ok("SYNC", settled=True, frame=5), ok("SYNC", settled=False, frame=6),
                  *[ok("SYNC", settled=True, frame=6)] * 30]
        badge, _ = make_agent(script)
        badge.wait_quiet = lambda: agent.Agent.wait_quiet(badge, quiet_s=0.05)
        self.assertEqual(badge.tap("Y", 1)["frame"], 6)

    def test_quiet_wait_ends_at_its_timeout(self):
        badge, _ = make_agent([ok("SYNC", settled=True, frame=n) for n in range(100)])
        self.assertTrue(badge.wait_quiet(quiet_s=10, timeout_s=0.05)["settled"])


class UnlockAndBootFailTest(unittest.TestCase):
    def sent_keys(self, ser) -> list:
        return [line.split()[2] for line in ser.sent if line.startswith("DBG KEY")]

    def test_unlock_types_y_pin_y(self):
        script = (expected_top("LockScreenView") + keyed_tap("Y") + expected_top("PinEntryView")
                  + keyed_tap("1") + keyed_tap("2")
                  + expected_top("PinEntryView", digits=2) + keyed_tap("Y")
                  + expected_top("UnlockedView"))
        badge, ser = make_agent(script, pin="12")
        badge.unlock()
        self.assertEqual(self.sent_keys(ser), ["Y", "1", "2", "Y"])
        self.assertEqual(ser.script, [])

    def test_unlock_does_not_confirm_a_partial_pin(self):
        script = (expected_top("LockScreenView") + keyed_tap("Y") + expected_top("PinEntryView")
                  + keyed_tap("1") + keyed_tap("2") + expected_top("PinEntryView", digits=1))
        badge, ser = make_agent(script, pin="12")
        with self.assertRaises(agent.AgentError) as ctx:
            badge.unlock()
        self.assertIn("Y not pressed", str(ctx.exception))
        self.assertEqual(self.sent_keys(ser), ["Y", "1", "2"])

    def test_unlock_refuses_outside_the_lock_screen(self):
        badge, ser = make_agent(expected_top("ListView"), pin="12")
        with self.assertRaises(agent.AgentError):
            badge.unlock()
        self.assertEqual(self.sent_keys(ser), [])

    def test_boot_fail_arms_and_reboots(self):
        badge, ser = make_agent([ok("BOOTFAIL", armed="PANIC", max_failed_boots=3,
                                    deadline_ms=180000)])
        self.assertEqual(badge.boot_fail("panic")["armed"], "PANIC")
        self.assertEqual(ser.sent, ["DBG BOOTFAIL PANIC #1", "REBOOT"])

    def test_boot_fail_off_does_not_reboot(self):
        badge, ser = make_agent([ok("BOOTFAIL", armed="OFF", max_failed_boots=3,
                                    deadline_ms=180000)])
        badge.boot_fail("OFF")
        self.assertEqual(ser.sent, ["DBG BOOTFAIL OFF #1"])


REPO_ROOT = os.path.join(_HERE, "..", "..")


def c_string_literals(source: str, array: str) -> list:
    """String literals of a C array initializer `array[] = { ... };`."""
    body = re.search(re.escape(array) + r"\[\]\s*=\s*\{(.*?)\};", source, re.S).group(1)
    literals = re.findall(r'"((?:[^"\\]|\\.)*)"', re.sub(r"//[^\n]*", "", body))
    return [re.sub(r"\\(.)", r"\1", literal) for literal in literals]


class KeySequenceTest(unittest.TestCase):
    def setUp(self):
        self._saved = agent.REPLY_TIMEOUT_S
        agent.REPLY_TIMEOUT_S = 0.2

    def tearDown(self):
        agent.REPLY_TIMEOUT_S = self._saved

    def test_t9_table_and_timeout_match_the_firmware(self):
        views = os.path.join(REPO_ROOT, "components", "cdc_views")
        with open(os.path.join(views, "src", "T9InputView.cpp"), encoding="utf-8") as fh:
            self.assertEqual(tuple(c_string_literals(fh.read(), "t9_chars")), agent.T9_KEYS)
        with open(os.path.join(views, "include", "cdc_views", "T9InputView.h"),
                  encoding="utf-8") as fh:
            timeout = re.search(r"TIMEOUT_MS\s*=\s*(\d+)", fh.read()).group(1)
        self.assertEqual(int(timeout), agent.T9_COMMIT_MS)

    def test_t9_groups(self):
        wait = f"~{agent.T9_COMMIT_WAIT_MS}"
        self.assertEqual(agent.t9_groups("ab1 C!"),
                         [["2"], [wait, "2", "2"], ["1:L"], ["0"], ["2"] * 6,
                          ["1"] * 4])
        self.assertEqual(agent.t9_groups("ß2"), [["7"] * 10, ["2:L"]])
        with self.assertRaises(ValueError):
            agent.t9_groups("€")

    def test_key_chunks_keep_each_character_whole(self):
        groups = agent.t9_groups("ssss" * 20)
        chunks = agent.key_chunks(groups)
        self.assertGreater(len(chunks), 1)
        self.assertEqual(sum(chunks, []), sum(groups, []))
        for chunk in chunks:
            self.assertLessEqual(len(chunk), agent.KEYS_MAX_STEPS)
            self.assertLessEqual(len(" ".join(chunk)), agent.KEYS_MAX_CHARS)
            self.assertNotEqual(chunk[-1][0], "~")

    def test_type_text_plays_the_sequence_and_checks_the_entry(self):
        badge, ser = make_agent([top_view("T9InputView", len=1, value="x"),
                                 ok("KEYS", steps=6), ok("SYNC", settled=True, frame=3),
                                 top_view("T9InputView", len=3, value="xhi")])
        self.assertEqual(badge.type_text("hi")["value"], "xhi")
        self.assertEqual(ser.sent[1], f"DBG KEYS 4 4 ~{agent.T9_COMMIT_WAIT_MS} 4 4 4 #2")

    def test_type_text_reports_a_short_entry(self):
        badge, _ = make_agent([top_view("PasswordT9View", len=0, revealed=False),
                               ok("KEYS", steps=2), ok("SYNC", settled=True, frame=3),
                               top_view("PasswordT9View", len=1, revealed=False)])
        with self.assertRaises(agent.AgentError):
            badge.type_text("hi")

    def test_type_text_needs_a_t9_entry(self):
        badge, ser = make_agent([top_view("ListView")])
        with self.assertRaises(agent.AgentError):
            badge.type_text("hi")
        self.assertEqual(len(ser.sent), 1)

    def test_home_uses_the_rescue_chord_then_unlocks_and_opens_the_menu(self):
        script = (keyed_tap("N+Y") + expected_top("LockScreenView")
                  + expected_top("LockScreenView") + keyed_tap("Y") + expected_top("PinEntryView")
                  + keyed_tap("1") + keyed_tap("2")
                  + expected_top("PinEntryView", digits=2) + keyed_tap("Y")
                  + expected_top("UnlockedView") + keyed_tap("Y")
                  + expected_top("ListView") + [top_view("ListView")])
        badge, ser = make_agent(script, pin="12")
        self.assertEqual(badge.home()["name"], "ListView")
        keys = [line.split()[2] for line in ser.sent if line.startswith("DBG KEY")]
        self.assertEqual(keys, ["N+Y", "Y", "1", "2", "Y", "Y"])
        self.assertEqual(ser.script, [])

    def test_home_reports_a_missing_main_menu(self):
        script = (keyed_tap("N+Y") + expected_top("LockScreenView")
                  + expected_top("LockScreenView") + keyed_tap("Y") + expected_top("PinEntryView")
                  + keyed_tap("1") + keyed_tap("2")
                  + expected_top("PinEntryView", digits=2) + keyed_tap("Y")
                  + expected_top("UnlockedView") + keyed_tap("Y")
                  + expected_top("UnlockedView"))
        badge, _ = make_agent(script, pin="12")
        with self.assertRaises(agent.AgentError) as ctx:
            badge.home()
        self.assertIn("Y opens the main menu", str(ctx.exception))

    def test_home_without_unlock_stays_locked(self):
        badge, _ = make_agent(keyed_tap("N+Y") + expected_top("LockScreenView")
                              + [top_view("LockScreenView")])
        self.assertEqual(badge.home(unlock=False)["name"], "LockScreenView")

    def test_stall_event_is_kept_and_named_when_the_reply_is_missing(self):
        stall = json.dumps({"dbg": 1, "evt": "main_stall", "ms": 3010,
                            "holders": {"viewstack": "main", "plugin_call": None,
                                        "panel": None}}, separators=(",", ":"))
        badge, _ = make_agent([[stall]])
        with contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(agent.ReplyError) as ctx:
                badge.press("5")
        self.assertIn("main loop stalled", str(ctx.exception))
        self.assertEqual(badge.notices[0]["ms"], 3010)

    def test_decode_main_stall_event(self):
        event = agent.decode_event(raw_event("MAIN_STALL", a8=5, a=4200))
        self.assertEqual((event["stalled_ms"], event["holders"]), (4200, ["viewstack", "panel"]))

    def test_decode_main_watchdog_event(self):
        event = agent.decode_event(raw_event("MAIN_WATCHDOG", a=91000))
        self.assertEqual(event["stalled_ms"], 91000)

    def test_charger_hold_and_se_paging(self):
        badge, ser = make_agent([ok("CHARGER", hold_s=60)])
        self.assertEqual(badge.charger_hold(60)["hold_s"], 60)
        self.assertEqual(ser.sent, ["DBG CHARGER HOLDCFG 60 #1"])
        pages = agent.SE_RMEM_SLOTS // agent.SE_SLOTS_PER_REQUEST
        script = [ok("SE", slot_size=444, first=i * agent.SE_SLOTS_PER_REQUEST,
                     count=agent.SE_SLOTS_PER_REQUEST,
                     rmem=[{"slot": i * agent.SE_SLOTS_PER_REQUEST, "len": 10}], ecc=[0])
                  for i in range(pages)]
        badge, ser = make_agent(script)
        result = badge.se_all()
        self.assertEqual(len(result["rmem"]), pages)
        self.assertEqual(ser.sent[-1], f"DBG SE {agent.SE_RMEM_SLOTS - agent.SE_SLOTS_PER_REQUEST} "
                                       f"{agent.SE_SLOTS_PER_REQUEST} #{pages}")


class ApngTest(unittest.TestCase):
    def test_frames_become_an_animation(self):
        first = agent.decode_frame(screen_reply(sample_frame_bytes(), frame=1))
        second = agent.decode_frame(screen_reply(b"\xff" * (STRIDE * HEIGHT), frame=2))
        blob = agent.apng_bytes([first, second], scale=2, delay_ms=250)
        pos, chunks = 8, []
        while pos < len(blob):
            (length,) = struct.unpack(">I", blob[pos:pos + 4])
            tag, payload = blob[pos + 4:pos + 8], blob[pos + 8:pos + 8 + length]
            self.assertEqual(struct.unpack(">I", blob[pos + 8 + length:pos + 12 + length])[0],
                             zlib.crc32(tag + payload))
            chunks.append((tag, payload))
            pos += 12 + length
        self.assertEqual([tag for tag, _ in chunks],
                         [b"IHDR", b"acTL", b"fcTL", b"IDAT", b"fcTL", b"fdAT", b"IEND"])
        self.assertEqual(struct.unpack(">II", chunks[1][1]), (2, 0))
        sequences = [struct.unpack(">I", payload[:4])[0] for tag, payload in chunks
                     if tag in (b"fcTL", b"fdAT")]
        self.assertEqual(sequences, [0, 1, 2])
        self.assertEqual(struct.unpack(">IIIIIHHBB", chunks[2][1])[1:7],
                         (WIDTH * 2, HEIGHT * 2, 0, 0, 250, 1000))
        still = agent.png_bytes(second, scale=2)
        idat = still[still.index(b"IDAT") + 4:]
        self.assertTrue(idat.startswith(chunks[5][1][4:]))


class VersionTest(unittest.TestCase):
    def test_data_level_and_wipe_completion(self):
        cases = (("Data level: stored=1 min=1", {"stored": 1, "min": 1}, True),
                 ("Data level: stored=0 min=1", {"stored": 0, "min": 1}, False),
                 ("Data level: stored=none (ESP_ERR_NVS_NOT_FOUND) min=1",
                  {"stored": None, "min": 1}, False))
        for line, level, complete in cases:
            info = agent.parse_version(list(VERSION_REPLY) + [line])
            self.assertEqual((info["data_level"], info["wipe_complete"]), (level, complete), line)
            self.assertEqual(info["firmware"], "0.8.2")
            self.assertIn("secure_serial=1", info["profile"])

    def test_missing_data_level_is_unknown(self):
        info = agent.parse_version(list(VERSION_REPLY))
        self.assertIsNone(info["data_level"])
        self.assertIsNone(info["wipe_complete"])


if __name__ == "__main__":
    unittest.main()
