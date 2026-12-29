"""Host-side tests for the input and target checks of the serial, BLE and
flash tools and the on-device harness (no hardware).

Covers:
  - upload.py sends no command line for a plugin id outside the firmware rule
    and refuses file and directory names that would split the command line
  - flash_firmware.py --erase-nvs overwrites the whole NVS partition of
    partitions.csv in the one esptool write session
  - ble_serial.py connects to the remembered badge without asking and never
    picks a device on its own otherwise; on a first connection it sends nothing
    without a confirmed pairing and remembers the address only after AUTH
  - advertised names and shell output reach the terminal without control
    sequences, except the line controls and the speech output mark of the shell
  - a PIN goes only to a port that answers VERSION like a badge
  - flash_firmware.py refuses a release file that differs from SHA256SUMS
  - start_webflasher.py serves only requests for a loopback name
  - gpg_selftest.py accepts AUTH only on "OK: Authenticated"
  - the on-device harness: the default run skips every test that writes user
    data, and the vCard restore writes back only the card itself

Run:  pytest tools/tests/
"""

import hashlib
import http.client
import http.server
import importlib.util
import json
import os
import re
import sys
import threading
import types

import pytest

_HERE = os.path.dirname(os.path.abspath(__file__))
_TOOLS = os.path.join(_HERE, "..")


def load_tool(name):
    spec = importlib.util.spec_from_file_location(name, os.path.join(_TOOLS, f"{name}.py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class FakePort:
    """Replays scripted device lines and records every byte the tool writes."""

    def __init__(self, replies=()):
        self.replies = list(replies)
        self.written = b""
        self.timeout = 1
        self.port = "FAKE"

    def write(self, data):
        self.written += data

    def flush(self):
        pass

    def reset_input_buffer(self):
        pass

    def readline(self):
        return self.replies.pop(0) if self.replies else b""

    def read(self, _size):
        return self.replies.pop(0) if self.replies else b""


# --- upload.py -------------------------------------------------------------------

@pytest.fixture
def upload(monkeypatch):
    mod = load_tool("upload")
    port = FakePort([b"READY\n", b"OK 1\n"] * 3)
    monkeypatch.setattr(mod, "open_port", lambda _p: port)
    monkeypatch.setattr(mod, "require_port", lambda _a: "FAKE")
    monkeypatch.setattr(mod, "authenticate", lambda _p, _pin: None)
    mod.fake_port = port
    return mod


@pytest.mark.parametrize("plugin_id", ["snake", "ok_1", "ab", "a" * 32])
def test_plugin_id_accepted(upload, plugin_id):
    assert upload.check_plugin_id(plugin_id) == plugin_id


@pytest.mark.parametrize("plugin_id", [
    "x\nBACKUP EXPORT hunter2\nPLUGIN UPLOAD_META x", "snake\n", "Snake", "1abc", "a",
    "a" * 33, "a b", "", None, 7])
def test_plugin_id_refused(upload, plugin_id):
    with pytest.raises(SystemExit):
        upload.check_plugin_id(plugin_id)


def test_injected_manifest_id_sends_nothing(upload, tmp_path):
    meta = tmp_path / "meta.json"
    meta.write_text(json.dumps({"id": "x\nBACKUP EXPORT hunter2\nPLUGIN UPLOAD_META x"}))
    wasm = tmp_path / "x.wasm"
    wasm.write_bytes(b"\0asm")
    args = types.SimpleNamespace(port=None, pin=None, id=None, meta=str(meta), wasm=str(wasm), lang=None)
    with pytest.raises(SystemExit):
        upload.cmd_plugin(args)
    assert upload.fake_port.written == b""


class AnsweringPort(FakePort):
    """Holds old output, and answers a command only after it was sent."""

    def __init__(self, answer):
        super().__init__([b"OK: Authenticated\n"])
        self.answer = answer

    def write(self, data):
        super().write(data)
        self.replies += self.answer


def start(upload, monkeypatch, *answer):
    port = AnsweringPort([b"[D][SERIAL] Executing: PLUGIN\n", *answer])
    monkeypatch.setattr(upload, "open_port", lambda _p: port)
    upload.cmd_start(types.SimpleNamespace(port=None, pin=None, start="snake"))


def test_start_shows_the_reply_to_this_command(upload, monkeypatch, capsys):
    start(upload, monkeypatch, b"OK started snake\n")
    assert capsys.readouterr().out == "OK started snake\n"


def test_a_refused_start_is_an_error_with_the_next_step(upload, monkeypatch):
    with pytest.raises(RuntimeError, match="ERR start 13 snake .unlock the badge first"):
        start(upload, monkeypatch, b"ERR start 13 snake\n")


@pytest.mark.parametrize("dir_, name", [("data\nPIN DURESS 1", None), ("my dir", None),
                                        (None, "a\rb.txt"), (None, "a\tb"), ("", None)])
def test_put_refuses_names_that_split_the_line(upload, tmp_path, dir_, name):
    src = tmp_path / "notes.txt"
    src.write_bytes(b"x")
    args = types.SimpleNamespace(port=None, pin=None, put=str(src), dir=dir_, name=name)
    with pytest.raises(SystemExit):
        upload.cmd_put(args)
    assert upload.fake_port.written == b""


def test_put_sends_one_receive_line(upload, monkeypatch, tmp_path):
    monkeypatch.setattr(upload, "drain", lambda _p: None)
    src = tmp_path / "notes.txt"
    src.write_bytes(b"x")
    upload.cmd_put(types.SimpleNamespace(port=None, pin=None, put=str(src), dir="data", name=None))
    lines = upload.fake_port.written.split(b"\n")
    assert lines[:3] == [b"VFAT CD /", b"VFAT MKDIR data", b"VFAT RECEIVE data/notes.txt 1 8cdc1683"]


def test_lang_overlay_sends_the_keyboard_map_beside_it(upload, monkeypatch, tmp_path):
    monkeypatch.setattr(upload, "drain", lambda _p: None)
    monkeypatch.setattr(upload, "wait_for", lambda *_a, **_k: "OK")
    (tmp_path / "lang_xx.json").write_bytes(b"x")
    (tmp_path / "kbd_xx.json").write_bytes(b"x")
    upload.cmd_lang(types.SimpleNamespace(port=None, pin=None, lang_overlay=str(tmp_path / "lang_xx.json")))
    lines = re.findall(rb"VFAT RECEIVE [^\n]*|LANG RELOAD", upload.fake_port.written)
    assert lines == [b"VFAT RECEIVE system/i18n/lang_xx.json 1 8cdc1683",
                     b"VFAT RECEIVE system/i18n/kbd_xx.json 1 8cdc1683", b"LANG RELOAD"]


# --- flash_firmware.py --------------------------------------------------------------

def test_erase_nvs_overwrites_whole_partition_in_one_session(monkeypatch, tmp_path):
    ff = load_tool("flash_firmware")
    nvs_offset, nvs_size = ff.partition_region("nvs")
    calls = []

    def fake_main(cmd):
        # Snapshot the image contents while the temporary files exist.
        pairs = dict(zip(cmd[cmd.index("--flash_size") + 2::2], cmd[cmd.index("--flash_size") + 3::2]))
        calls.append({addr: open(path, "rb").read() for addr, path in pairs.items()})

    monkeypatch.setitem(sys.modules, "esptool", types.SimpleNamespace(main=fake_main))
    bins = {}
    for addr in ff.FLASH_MAP:
        f = tmp_path / f"{addr:x}.bin"
        f.write_bytes(b"\x00")
        bins[addr] = str(f)
    ff.flash("FAKE", bins, erase_nvs=True)

    assert len(calls) == 1
    image = calls[0][hex(nvs_offset)]
    assert len(image) == nvs_size and set(image) == {0xFF}
    app_offset = min(a for a in ff.FLASH_MAP if a > nvs_offset)
    assert nvs_offset + nvs_size <= app_offset


def test_release_files_must_match_the_checksums(tmp_path):
    ff = load_tool("flash_firmware")
    (tmp_path / "firmware.bin").write_bytes(b"x")
    good = hashlib.sha256(b"x").hexdigest() + "  firmware.bin\n"
    ff.check_sums(tmp_path, ["firmware.bin"], good)
    for sums in ("", "0" * 64 + "  firmware.bin\n"):
        with pytest.raises(SystemExit):
            ff.check_sums(tmp_path, ["firmware.bin"], sums)


def test_partition_region_reads_partitions_csv(tmp_path):
    ff = load_tool("flash_firmware")
    csv = tmp_path / "partitions.csv"
    csv.write_text("# Name, Type, SubType, Offset, Size\n"
                   "nvs,      data, nvs,     0x9000,   0x47000,\n"
                   "app0,     app,  factory, 0x50000,  0xDA0000,\n")
    assert ff.partition_region("nvs", csv) == (0x9000, 0x47000)
    with pytest.raises(ValueError):
        ff.partition_region("otadata", csv)


# --- PIN target -------------------------------------------------------------------------

@pytest.mark.parametrize("name", ["2fa", "backup", "upload"])
def test_pin_goes_only_to_a_badge(monkeypatch, name):
    tool = load_tool(name)
    monkeypatch.setattr(sys.modules["badge_check"].require_badge, "__defaults__", (0.2,))
    other = FakePort([b"ERROR\r\n"])
    with pytest.raises(SystemExit):
        tool.authenticate(other, "123456")
    assert other.written == b"VERSION\n"
    badge = FakePort([b"Profile: 0x02 debug=0 secure_serial=1\r\n", b"", b"OK: Authenticated\r\n"])
    tool.authenticate(badge, "123456")
    assert badge.written == b"VERSION\nAUTH 123456\n"


# --- start_webflasher.py ----------------------------------------------------------------

def test_webflasher_refuses_a_foreign_host_name(monkeypatch, tmp_path):
    monkeypatch.syspath_prepend(_TOOLS)
    monkeypatch.chdir(tmp_path)
    (tmp_path / "firmware.bin").write_bytes(b"x")
    handler = load_tool("start_webflasher").QuietHandler
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        port = server.server_address[1]
        for host, status in ((f"127.0.0.1:{port}", 200), (f"localhost:{port}", 200), (f"evil.example:{port}", 403)):
            conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
            conn.request("GET", "/firmware.bin", headers={"Host": host})
            assert conn.getresponse().status == status
            conn.close()
    finally:
        server.shutdown()
        server.server_close()


# --- ble_serial.py -------------------------------------------------------------------

@pytest.fixture
def ble():
    pytest.importorskip("bleak")
    return load_tool("ble_serial")


def dev(address, name="CDC Badge"):
    return types.SimpleNamespace(address=address, name=name, rssi=-50)


def never_asked(_prompt):
    raise AssertionError("the user was asked")


def test_remembered_badge_needs_no_question(ble):
    devices = [dev("AA:00"), dev("BB:00")]
    assert ble.choose_device(devices, "bb:00", ask=never_asked) == "BB:00"


@pytest.mark.parametrize("known", [None, "CC:00"])
def test_single_unknown_device_is_not_picked_alone(ble, known):
    asked = []
    assert ble.choose_device([dev("AA:00")], known, ask=lambda p: asked.append(p) or "") is None
    assert asked


def test_advertised_name_cannot_hide_the_address(ble, capsys):
    device = types.SimpleNamespace(name="CDC Badge AA:BB\r\x1b[8m", address="11:22")
    ble.choose_device([device], None, ask=lambda _prompt: "")
    out = capsys.readouterr().out
    assert "11:22" in out and "\x1b" not in out and "\r" not in out


def test_console_filter_passes_only_shell_controls(ble):
    console = ble.ConsoleFilter()
    out = "".join(console.feed(part) for part in ("a\x1b]52;c;x\x07\r\n", "\r\x1b", "[Kspoken\b"))
    assert out == "a?]52;c;x?\r\n\r\x1b[Kspoken\b"


def test_user_pick_is_taken(ble):
    assert ble.choose_device([dev("AA:00"), dev("BB:00")], None, ask=lambda _p: "1") == "BB:00"


@pytest.mark.parametrize("answer, ok", [("yes", True), (" YES ", True), ("y", False), ("", False), ("no", False)])
def test_pairing_needs_a_full_yes(ble, answer, ok):
    assert ble.pairing_confirmed(ask=lambda _p: answer) is ok


def test_auth_reply_is_found_across_pieces(ble):
    watch = ble.AuthWatch()
    assert not any(watch.feed(part) for part in ("ERROR: Wrong PIN. 2 retries remaining.\r\n", "OK: Auth", "entic"))
    assert watch.feed("ated\r\n")


@pytest.fixture
def ble_session(ble, monkeypatch, tmp_path):
    """Runs one console session against a fake badge that accepts every line as AUTH."""
    import asyncio
    known = tmp_path / "ble_badge"
    monkeypatch.setattr(ble, "remember_address", lambda address: known.write_text(address))
    written = []

    class FakeClient:
        is_connected = True
        mtu_size = 23

        def __init__(self, *_a, **_k):
            pass

        async def __aenter__(self):
            return self

        async def __aexit__(self, *_exc):
            return False

        async def start_notify(self, _uuid, callback):
            self.notify = callback

        async def write_gatt_char(self, _uuid, data, response):
            written.append(bytes(data))
            self.notify(None, bytearray(b"OK: Authenticated\r\n"))

    def run(confirmed, first_connection=True, lines=("AUTH 1\n",)):
        feed = iter([*lines, ""])
        monkeypatch.setattr(ble, "BleakClient", FakeClient)
        monkeypatch.setattr(ble, "pairing_confirmed", lambda: confirmed)
        monkeypatch.setattr(ble.sys, "stdin", types.SimpleNamespace(readline=lambda: next(feed)))
        asyncio.run(ble.run_console("AA:00", first_connection))
        return written, known.exists()

    return run


def test_unconfirmed_pairing_sends_nothing(ble_session):
    assert ble_session(confirmed=False) == ([], False)


def test_address_is_remembered_only_after_auth(ble_session):
    assert ble_session(confirmed=True, lines=()) == ([], False)
    assert ble_session(confirmed=True) == ([b"AUTH 1\r\n"], True)


def test_remembered_badge_is_not_confirmed_again(ble_session):
    assert ble_session(confirmed=False, first_connection=False) == ([b"AUTH 1\r\n"], False)


def test_remembered_address_round_trip(ble, tmp_path):
    path = tmp_path / "cfg" / "ble_badge"
    assert ble.load_known_address(path) is None
    ble.remember_address("AA:00", path)
    assert ble.load_known_address(path) == "AA:00"


# --- gpg_selftest.py -----------------------------------------------------------------

@pytest.fixture
def gpg_selftest():
    pytest.importorskip("serial")
    return load_tool("gpg_selftest")


@pytest.mark.parametrize("reply, ok", [
    (b"OK: Authenticated\r\n", True),
    (b"ERROR: Unknown command 'AUTH'\r\n", True),
    (b"ERROR: Wrong PIN. 2 retries remaining.\r\n", False),
    (b"", False),
])
def test_gpg_selftest_auth_result(gpg_selftest, monkeypatch, reply, ok):
    monkeypatch.setattr(gpg_selftest, "AUTH_TIMEOUT_S", 0.2)
    port = FakePort([reply])
    assert gpg_selftest.authenticate(port, "test-pin") is ok


# --- ondevice harness ----------------------------------------------------------------

@pytest.fixture
def harness(monkeypatch):
    monkeypatch.syspath_prepend(_TOOLS)
    from ondevice import catalog_auto, run
    return catalog_auto, run


def test_received_vcards_and_setting_choice(harness):
    catalog_auto, _ = harness
    listing = ["[D][SERIAL] Executing: VCARD LIST", "3  HRNS Added", "12  Jane Doe"]
    assert catalog_auto.received_vcards(listing) == {"3": "HRNS Added", "12": "Jane Doe"}
    assert catalog_auto.received_vcards(["No received vCards"]) == {}
    tz = catalog_auto.SETTING_CHECKS[0]
    assert catalog_auto.other_choice(tz, tz.choices[0]) == tz.choices[1]
    assert catalog_auto.other_choice(tz, "+0") == tz.choices[0]


def test_vcard_restore_takes_only_the_card(harness):
    catalog_auto, _ = harness
    reply = ["> VCARD GET", "[D][SERIAL] Executing: VCARD GET", "BEGIN:VCARD", "VERSION:4.0",
             "FN:Owner", "END:VCARD", "OK"]
    assert catalog_auto.vcard_block(reply) == ["BEGIN:VCARD", "VERSION:4.0", "FN:Owner", "END:VCARD"]
    assert catalog_auto.vcard_block(["ERROR: no vCard stored"]) == []
    assert catalog_auto.vcard_block(["BEGIN:VCARD", "FN:cut"]) == []


@pytest.mark.parametrize("test_id", ["A-PIN", "A-2FA", "A-PWD", "A-VCARD", "A-SET", "A-GPG",
                                     "A-BACKUP", "A-ATTEST", "A-GPG-XSIGN", "S-DURESS",
                                     "L-FIDO2", "L-GPG-CARD", "L-YK-OATH", "L-YK-OTP", "L-YK-PIV",
                                     "L-WIFI",
                                     "A-VCARD-ADD", "A-SETCMD", "A-BLE", "L-WIFI-CFG", "L-FAV",
                                     "L-SHOP", "L-LANG"])
def test_default_run_leaves_user_data_alone(harness, test_id):
    _, run = harness
    args = types.SimpleNamespace(only=None, semi=True, clients=True, mutating=False, slow=True)
    assert test_id in {t.id for t in run.ALL_TESTS}
    assert test_id not in {t.id for t in run.select_tests(args)}
