"""Secure channel (SCP03, SCP11a, b, c), Security Domain and YubiHSM Auth
against a host implementation, with the firmware's real crypto.

Compiles the smart card side of the firmware (card_host/main.cpp) and talks to
it as a host does:
  - an own client on pyca/cryptography opens every kind of channel and sends
    commands of all sizes, tampered, truncated, replayed and reordered
  - yubikit, the library of ykman, runs its own sessions when it is installed

Run:  pytest tools/tests/
"""

import datetime
import os
import subprocess
from pathlib import Path

import pytest

pytest.importorskip("cryptography")

from cryptography import x509
from cryptography.hazmat.primitives import cmac, hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
from cryptography.hazmat.primitives.kdf.x963kdf import X963KDF
from test_crypto_vectors import build_with_crypto, needs_crypto

pytestmark = needs_crypto

ECHO = bytes.fromhex("f00102030405")
SECURITY_DOMAIN = bytes.fromhex("a000000151000000")
HSMAUTH = bytes.fromhex("a000000527210701")
FACTORY_KEY = bytes(range(0x40, 0x50))
OK = 0x9000


@pytest.fixture(scope="session")
def program(tmp_path_factory):
    return build_with_crypto(
        tmp_path_factory.mktemp("card"), Path(__file__).parent / "card_host/main.cpp",
        ["components/cdc_core/src/X509.cpp", "components/mod_hsmauth/src/HsmAuthApplet.cpp",
         "components/mod_2fa/src/OathApplet.cpp",
         "components/mod_2fa/src/OtpApplet.cpp", "components/mod_2fa/src/OtpSlots.cpp",
         *(f"components/cdc_scard/src/{f}.cpp" for f in ("resp_chain", "scp", "scp_crypto", "scp_keys", "sd"))],
        ["components/cdc_scard/include", "components/cdc_scard/src", "components/mod_hsmauth/src",
         "components/mod_2fa/src", "tools/tests/card_host"])


class Card:
    def __init__(self, program):
        self.process = subprocess.Popen([str(program)], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)

    def ask(self, line):
        self.process.stdin.write(line + "\n")
        self.process.stdin.flush()
        return self.process.stdout.readline().strip()

    def transmit(self, apdu):
        """One APDU: (data, status word)."""
        reply = bytes.fromhex(self.ask(bytes(apdu).hex()))
        assert len(reply) >= 2
        return reply[:-2], int.from_bytes(reply[-2:], "big")

    def send(self, cla, ins, p1, p2, data=b""):
        """A command in short APDUs with command and response chaining."""
        while len(data) > 255:
            reply = self.transmit(bytes([cla | 0x10, ins, p1, p2, 255]) + data[:255])
            if reply[1] != OK:
                return reply
            data = data[255:]
        data, sw = self.transmit(bytes([cla, ins, p1, p2]) + (bytes([len(data)]) + data if data else b"\0"))
        while sw >> 8 == 0x61:
            more, sw = self.transmit(b"\0\xc0\0\0\0")
            data += more
        return data, sw

    def select(self, aid):
        data, sw = self.send(0, 0xA4, 4, 0, aid)
        assert sw == OK
        return data


@pytest.fixture
def card(program):
    card = Card(program)
    yield card
    card.process.stdin.close()
    assert card.process.wait(10) == 0


# Host side of the channel --------------------------------------------------------


def aes_cmac(key, data):
    c = cmac.CMAC(algorithms.AES(key))
    c.update(data)
    return c.finalize()


def derive(key, constant, context, bits=0x80):
    return aes_cmac(key, bytes(11) + bytes([constant, 0, 0, bits, 1]) + context)[: bits // 8]


def tlv(tag, value):
    head = tag.to_bytes(2 if tag > 0xFF else 1, "big")
    size = len(value)
    length = bytes([size]) if size < 0x80 else bytes([0x81, size]) if size < 0x100 else b"\x82" + size.to_bytes(2, "big")
    return head + length + value


class Channel:
    """Session of GlobalPlatform Amendment D, security level 33 unless told otherwise."""

    def __init__(self, card, enc, mac, rmac, chaining, level=0x33):
        self.card, self.enc, self.mac, self.rmac = card, enc, mac, rmac
        self.chaining, self.level, self.counter = chaining, level, 0

    def cipher(self, response=False):
        block = (b"\x80" if response else b"\0") + self.counter.to_bytes(15, "big")
        ecb = Cipher(algorithms.AES(self.enc), modes.ECB()).encryptor()
        return Cipher(algorithms.AES(self.enc), modes.CBC(ecb.update(block)))

    def protect(self, cla, ins, p1, p2, data=b""):
        """Data field of the secured command."""
        self.counter += 1
        if self.level & 2:
            padded = data + b"\x80" + bytes(15 - len(data) % 16)
            data = self.cipher().encryptor().update(padded)
        size = len(data) + 8
        lc = bytes([size]) if size < 0x100 else b"\0" + size.to_bytes(2, "big")
        self.chaining = aes_cmac(self.mac, self.chaining + bytes([cla | 4, ins, p1, p2]) + lc + data)
        return data + self.chaining[:8]

    def reveal(self, data, sw):
        if self.level & 0x10 and (data or sw == OK or sw >> 8 in (0x62, 0x63)):
            assert aes_cmac(self.rmac, self.chaining + data[:-8] + sw.to_bytes(2, "big"))[:8] == data[-8:]
            data = data[:-8]
        if self.level & 0x20 and data:
            data = self.cipher(True).decryptor().update(data).rstrip(b"\0")
            assert data[-1] == 0x80
            data = data[:-1]
        return data, sw

    def send(self, cla, ins, p1, p2, data=b""):
        return self.reveal(*self.card.send(cla | 4, ins, p1, p2, self.protect(cla, ins, p1, p2, data)))


def open_scp03(card, keys=(FACTORY_KEY,) * 3, kvn=0, level=0x33):
    host = os.urandom(8)
    data, sw = card.send(0x80, 0x50, kvn, 0, host)
    assert sw == OK and len(data) == 29
    context = host + data[13:21]
    enc, mac, rmac = derive(keys[0], 4, context), derive(keys[1], 6, context), derive(keys[1], 7, context)
    assert derive(mac, 0, context, 0x40) == data[21:]
    channel = Channel(card, enc, mac, rmac, bytes(16), level)
    cryptogram = derive(mac, 1, context, 0x40)
    channel.chaining = aes_cmac(mac, bytes(16) + bytes([0x84, 0x82, level, 0, 16]) + cryptogram)
    assert card.send(0x84, 0x82, level, 0, cryptogram + channel.chaining[:8]) == (b"", OK)
    channel.dek = keys[2]
    return channel


def point(key):
    return key.public_bytes(serialization.Encoding.X962, serialization.PublicFormat.UncompressedPoint)


def agree(card, kid, kvn, badge_key, host_key=None):
    """SCP11 key agreement; returns (channel or None, status word)."""
    parameter = {0x11: 1, 0x13: 0, 0x15: 3}[kid]
    ephemeral = ec.generate_private_key(ec.SECP256R1())
    request = tlv(0xA6, tlv(0x90, bytes([0x11, parameter])) + b"\x95\1\x3c\x80\1\x88\x81\1\x10")
    request += tlv(0x5F49, point(ephemeral.public_key()))
    data, sw = card.send(0x80, 0x88 if kid == 0x13 else 0x82, kvn, kid, request)
    if sw != OK:
        return None, sw
    assert data[:3] == b"\x5f\x49\x41" and data[68:70] == b"\x86\x10"
    badge_ephemeral = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), data[3:68])
    secret = ephemeral.exchange(ec.ECDH(), badge_ephemeral) + (host_key or ephemeral).exchange(ec.ECDH(), badge_key)
    material = X963KDF(hashes.SHA256(), 80, b"\x3c\x88\x10").derive(secret)
    receipt_key, enc, mac, rmac, dek = (material[i : i + 16] for i in range(0, 80, 16))
    assert aes_cmac(receipt_key, request + data[:68]) == data[70:]
    channel = Channel(card, enc, mac, rmac, data[70:])
    channel.dek = dek
    return channel, sw


def factory_scp11b_key(card):
    card.select(SECURITY_DOMAIN)
    chain, sw = card.send(0, 0xCA, 0xBF, 0x21, tlv(0xA6, tlv(0x83, b"\x13\1")))
    assert sw == OK
    cert = x509.load_der_x509_certificate(chain)
    cert.verify_directly_issued_by(cert)
    return cert.public_key()


def open_channel(card, kind, aid=ECHO, level=0x33):
    if kind == "scp03":
        card.select(aid)
        return open_scp03(card, level=level)
    key = factory_scp11b_key(card)
    card.select(aid)
    channel, sw = agree(card, 0x13, 1, key)
    assert sw == OK
    return channel


KINDS = pytest.mark.parametrize("kind", ["scp03", "scp11b"])


@KINDS
@pytest.mark.parametrize("size", [0, 1, 15, 16, 230, 231, 232, 239, 247, 248, 255, 256, 257, 1024, 4080, 4096])
def test_echo(card, kind, size):
    channel = open_channel(card, kind)
    for _ in range(3):
        payload = os.urandom(size)
        assert channel.send(0, 1, 0, 0, payload) == (payload, OK)


@pytest.mark.parametrize("level", [0x01, 0x03, 0x11, 0x13, 0x33])
def test_security_levels(card, level):
    channel = open_channel(card, "scp03", level=level)
    for size in (0, 5, 300):
        payload = os.urandom(size)
        assert channel.send(0, 1, 0, 0, payload) == (payload, OK)


def test_unknown_level_is_refused(card):
    card.select(ECHO)
    with pytest.raises(AssertionError):
        open_scp03(card, level=0x31)
    assert card.send(4, 1, 0, 0, bytes(24))[1] == 0x6982


@KINDS
def test_every_changed_byte_ends_the_channel(card, kind):
    size = 5 + 16 + 8
    for index in range(size):
        channel = open_channel(card, kind)
        body = channel.protect(0, 1, 0, 0, b"payload")
        apdu = bytearray(bytes([4, 1, 0, 0, len(body)]) + body)
        apdu[index] ^= 0x40 if index == 0 else 0x01
        assert card.transmit(apdu)[1] != OK, index
        if index not in (0, 4):  # a changed class or length is no secured command at all
            assert channel.send(0, 1, 0, 0, b"next")[1] == 0x6982


@KINDS
def test_truncated_replayed_and_reordered(card, kind):
    channel = open_channel(card, kind)
    body = channel.protect(0, 1, 0, 0, b"payload")
    for length in range(1, len(body)):
        channel = open_channel(card, kind)
        body = channel.protect(0, 1, 0, 0, b"payload")
        assert card.transmit(bytes([4, 1, 0, 0, length]) + body[:length]) == (b"", 0x6982)

    channel = open_channel(card, kind)
    first = channel.protect(0, 1, 0, 0, b"first")
    apdu = bytes([4, 1, 0, 0, len(first)]) + first
    assert card.transmit(apdu)[1] == OK
    assert card.transmit(apdu) == (b"", 0x6982)

    channel = open_channel(card, kind)
    channel.protect(0, 1, 0, 0, b"first")
    second = channel.protect(0, 1, 0, 0, b"second")
    assert card.transmit(bytes([4, 1, 0, 0, len(second)]) + second) == (b"", 0x6982)

    # Blocks of one chain in the wrong order.
    channel = open_channel(card, kind)
    body = channel.protect(0, 1, 0, 0, os.urandom(600))
    blocks = [body[i : i + 255] for i in range(0, len(body), 255)]
    for cla, block in zip((0x14, 0x14, 0x04), (blocks[1], blocks[0], blocks[2])):
        reply = card.transmit(bytes([cla, 1, 0, 0, len(block)]) + block)
    assert reply == (b"", 0x6982)


def test_commands_of_an_earlier_session_do_not_work(card):
    channel = open_channel(card, "scp03")
    body = channel.protect(0, 1, 0, 0, b"payload")
    assert card.transmit(bytes([4, 1, 0, 0, len(body)]) + body)[1] == OK
    open_channel(card, "scp03")
    assert card.transmit(bytes([4, 1, 0, 0, len(body)]) + body) == (b"", 0x6982)


def test_unprotected_command_is_refused_and_the_channel_goes_on(card):
    channel = open_channel(card, "scp03")
    assert card.send(0, 1, 0, 0, b"plain") == (b"", 0x6982)
    assert card.transmit(b"\0\xc0\0\0\0") == (b"", 0x6982)
    assert channel.send(0, 1, 0, 0, b"secured") == (b"secured", OK)


@pytest.mark.parametrize("ending", ["reset", "lock", "select"])
def test_channel_ends(card, ending):
    channel = open_channel(card, "scp03")
    card.select(ECHO) if ending == "select" else card.ask(ending)
    # Without a selection nothing takes the command after a reset or a lock.
    assert channel.send(0, 1, 0, 0, b"x") == (b"", 0x6982 if ending == "select" else 0x6A82)
    card.select(ECHO)
    assert channel.send(0, 1, 0, 0, b"x") == (b"", 0x6982)


def test_wrong_scp03_keys(card):
    card.select(ECHO)
    with pytest.raises(AssertionError):
        open_scp03(card, (bytes(16),) * 3)
    # The card answers the host cryptogram of someone who ignores the wrong one of the card.
    assert card.send(0x80, 0x50, 0, 0, bytes(8))[1] == OK
    assert card.send(0x84, 0x82, 0x33, 0, bytes(16)) == (b"", 0x6300)
    assert card.send(4, 1, 0, 0, bytes(24))[1] == 0x6982
    assert card.send(0x80, 0x50, 0x55, 0, bytes(8))[1] == 0x6A88


# Security Domain ------------------------------------------------------------------


def certificate(subject, key, issuer, issuer_key, authority=None, usage="agreement", serial=None):
    now = datetime.datetime(2020, 1, 1)
    name = [x509.Name([x509.NameAttribute(x509.NameOID.COMMON_NAME, n)]) for n in (subject, issuer)]
    builder = (x509.CertificateBuilder().subject_name(name[0]).issuer_name(name[1]).public_key(key.public_key())
               .serial_number(serial or x509.random_serial_number())
               .not_valid_before(now).not_valid_after(now + datetime.timedelta(days=30))
               .add_extension(x509.SubjectKeyIdentifier.from_public_key(key.public_key()), False)
               .add_extension(x509.KeyUsage(False, False, False, False, usage == "agreement", usage == "sign",
                                            False, False, False), True))
    if authority is not None:
        builder = builder.add_extension(x509.BasicConstraints(True, authority), True)
    return builder.sign(issuer_key, hashes.SHA256())


class Host:
    """A host with a CA, an intermediate CA and a certified key for SCP11a and c."""

    def __init__(self):
        self.ca, self.inter, self.key = (ec.generate_private_key(ec.SECP256R1()) for _ in range(3))
        self.chain = [certificate("inter", self.inter, "ca", self.ca, 0, "sign"),
                      certificate("host", self.key, "inter", self.inter)]


def encrypt_key(channel, key):
    return Cipher(algorithms.AES(channel.dek), modes.CBC(bytes(16))).encryptor().update(key)


def provision(card, host, kid, kvn=3):
    """Generates the badge key and stores the CA of the host; returns the badge's public key."""
    card.select(SECURITY_DOMAIN)
    channel = open_scp03(card)
    data, sw = channel.send(0x80, 0xF1, 0, kid, bytes([kvn]) + b"\xf0\1\0")
    assert sw == OK and data[:2] == b"\xb0\x41"
    put = bytes([kvn]) + tlv(0xB0, point(host.ca.public_key())) + b"\xf0\1\0\0"
    assert channel.send(0x80, 0xD8, 0, 0x10, put) == (bytes([kvn]), OK)
    return ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), data[2:])


def send_chain(card, chain, ref=(0x10, 3)):
    for i, cert in enumerate(chain):
        p2 = ref[0] | (0x80 if i < len(chain) - 1 else 0)
        sw = card.send(0x80, 0x2A, ref[1], p2, cert.public_bytes(serialization.Encoding.DER))[1]
        if sw != OK:
            return sw
    return OK


@pytest.mark.parametrize("kid", [0x11, 0x15])
@pytest.mark.parametrize("ref", [(0x10, 3), (0, 0)])
def test_scp11_with_host_certificate(card, kid, ref):
    host = Host()
    badge = provision(card, host, kid)
    card.select(ECHO)
    assert send_chain(card, host.chain, ref) == OK
    channel, _ = agree(card, kid, 3, badge, host.key)
    payload = os.urandom(500)
    assert channel.send(0, 1, 0, 0, payload) == (payload, OK)
    # Only SCP11a authorizes changes of the Security Domain.
    card.select(SECURITY_DOMAIN)
    assert send_chain(card, host.chain, ref) == OK
    channel, _ = agree(card, kid, 3, badge, host.key)
    assert channel.send(0x80, 0xE4, 0, 0, b"\xd2\1\3")[1] == (OK if kid == 0x11 else 0x6982)


def test_scp11a_needs_the_certified_key(card):
    host = Host()
    badge = provision(card, host, 0x11)
    card.select(ECHO)
    assert agree(card, 0x11, 3, badge, host.key)[1] == 0x6985  # no certificate
    assert send_chain(card, host.chain[:1]) == 0x6A80  # a CA certificate is not for key agreement
    assert send_chain(card, host.chain[1:]) == 0x6A80  # not signed by the CA
    assert agree(card, 0x11, 3, badge, host.key)[1] == 0x6985
    # A certificate serves one key agreement.
    assert send_chain(card, host.chain) == OK
    assert agree(card, 0x11, 3, badge, host.key)[1] == OK
    card.select(ECHO)
    assert agree(card, 0x11, 3, badge, host.key)[1] == 0x6985
    # Someone else with the certificate gets a receipt that does not fit.
    assert send_chain(card, host.chain) == OK
    with pytest.raises(AssertionError):
        agree(card, 0x11, 3, badge, ec.generate_private_key(ec.SECP256R1()))
    assert card.send(4, 1, 0, 0, bytes(24)) == (b"", 0x6982)


def test_scp11a_refuses_bad_chains(card):
    host = Host()
    provision(card, host, 0x11)
    other = ec.generate_private_key(ec.SECP256R1())
    card.select(ECHO)
    # The holder of a certified key is no CA.
    below = certificate("other", other, "host", host.key)
    assert send_chain(card, [*host.chain, below]) == 0x6A80
    # The intermediate CA may not make another CA (pathLenConstraint 0).
    sub = certificate("sub", other, "inter", host.inter, 0, "sign")
    leaf = certificate("leaf", host.key, "sub", other)
    assert send_chain(card, [host.chain[0], sub, leaf]) == 0x6A80
    # CA:TRUE without the right to sign, a wrong curve and a changed signature.
    no_sign = certificate("inter", host.inter, "ca", host.ca, 0, "agreement")
    assert send_chain(card, [no_sign, host.chain[1]]) == 0x6A80
    assert send_chain(card, [certificate("p384", ec.generate_private_key(ec.SECP384R1()), "ca", host.ca)]) == 0x6A80
    der = bytearray(host.chain[0].public_bytes(serialization.Encoding.DER))
    der[-1] ^= 1
    assert card.send(0x80, 0x2A, 3, 0x90, bytes(der))[1] == 0x6A80
    for cut in (0, 1, 50, len(der) - 1):
        assert card.send(0x80, 0x2A, 3, 0x90, bytes(der[:cut]))[1] == 0x6A80
    assert send_chain(card, host.chain, (0x20, 3)) == 0x6A88
    assert send_chain(card, host.chain) == OK


def test_allowlist(card):
    host = Host()
    badge = provision(card, host, 0x11)
    serials = [c.serial_number for c in host.chain]

    def store(values):
        card.select(SECURITY_DOMAIN)
        entries = b"".join(tlv(0x93, v.to_bytes(v.bit_length() // 8 + 1, "big")) for v in values)
        return open_scp03(card).send(0, 0xE2, 0x90, 0, tlv(0xA6, tlv(0x83, b"\x10\3")) + tlv(0x70, entries))[1]

    for allowed, expected in ((serials, OK), (serials[:1], 0x6A80), (serials[1:], 0x6A80), ([1, 2], 0x6A80), ([], OK)):
        assert store(allowed) == OK
        card.select(ECHO)
        assert send_chain(card, host.chain) == expected
    assert agree(card, 0x11, 3, badge, host.key)[1] == OK


def test_scp03_key_change(card):
    new = [os.urandom(16) for _ in range(3)]
    card.select(SECURITY_DOMAIN)
    channel = open_scp03(card)
    check = [Cipher(algorithms.AES(k), modes.ECB()).encryptor().update(b"\1" * 16)[:3] for k in new]
    put = b"\2" + b"".join(tlv(0x88, encrypt_key(channel, k)) + b"\3" + c for k, c in zip(new, check))
    broken = bytearray(put)
    broken[-1] ^= 1
    assert channel.send(0x80, 0xD8, 0, 0x81, bytes(broken))[1] == 0x6A80
    assert channel.send(0x80, 0xD8, 0, 0x81, put) == (b"\2" + b"".join(check), OK)
    # The public keys are gone.
    card.select(SECURITY_DOMAIN)
    assert card.send(0x80, 0x50, 0xFF, 0, bytes(8))[1] == 0x6A88
    with pytest.raises(AssertionError):
        open_scp03(card)
    card.select(ECHO)
    assert open_scp03(card, new).send(0, 1, 0, 0, b"new") == (b"new", OK)


def reset_as_ykman(card):
    """The reset loop of yubikit; returns the status word it stops at, or OK."""
    card.select(SECURITY_DOMAIN)
    data, sw = card.send(0, 0xCA, 0, 0xE0)
    assert sw == OK
    while data:
        kid, kvn = data[2:4]
        data = data[2 + data[1] :]
        if kid in (2, 3):
            continue
        ins = {1: 0x50, 0x11: 0x82, 0x15: 0x82, 0x13: 0x88}.get(kid, 0x2A)
        kid, kvn = (0, 0) if kid == 1 else (kid, kvn)
        for _ in range(65):
            sw = card.send(0x80, ins, kvn, kid, bytes(8))[1]
            if sw in (0x6982, 0x6983):
                break
            if sw not in (OK, 0x6A80):
                return sw
        else:
            pytest.fail("a key was never blocked")
    return OK


def test_reset(card):
    host = Host()
    provision(card, host, 0x11)
    old = point(factory_scp11b_key(card))
    before = card.send(0, 0xCA, 0, 0xE0)[0]
    prompts = int(card.ask("prompts"))

    card.ask("no")
    assert reset_as_ykman(card) == 0x6985
    card.ask("yes")
    card.ask("lock")
    assert reset_as_ykman(card) == 0x6985
    card.ask("unlock")
    # Nothing is erased or blocked, and only the unlocked badge asked.
    assert card.send(0, 0xCA, 0, 0xE0)[0] == before
    assert int(card.ask("prompts")) == prompts + 1
    open_channel(card, "scp03")

    assert reset_as_ykman(card) == OK
    assert int(card.ask("prompts")) == prompts + 2
    assert card.send(0, 0xCA, 0, 0xE0)[0] == bytes.fromhex("c00401ff8810c00402ff8810c00403ff8810c0041301b120")
    assert point(factory_scp11b_key(card)) != old
    open_channel(card, "scp03")


def test_changes_need_a_host_key_and_the_user(card):
    generate = b"\5\xf0\1\0"
    key = factory_scp11b_key(card)
    assert card.send(0x80, 0xF1, 0, 0x13, generate)[1] == 0x6982
    channel, _ = agree(card, 0x13, 1, key)
    assert channel.send(0x80, 0xF1, 0, 0x13, generate)[1] == 0x6982
    card.ask("no")
    card.select(SECURITY_DOMAIN)
    assert open_scp03(card).send(0x80, 0xF1, 0, 0x13, generate)[1] == 0x6985
    card.ask("yes")
    card.select(SECURITY_DOMAIN)
    channel = open_scp03(card)
    prompts = int(card.ask("prompts"))
    assert channel.send(0x80, 0xF1, 0, 0x13, generate)[1] == OK
    assert channel.send(0x80, 0xE4, 0, 0, b"\xd0\1\x13\xd2\1\5")[1] == OK
    assert int(card.ask("prompts")) == prompts + 1
    # The last key stays, also with the flag that would delete it.
    assert channel.send(0x80, 0xE4, 0, 0, b"\xd0\1\x13")[1] == OK
    assert channel.send(0x80, 0xE4, 0, 1, b"\xd2\1\xff")[1] == 0x6985


# yubikit --------------------------------------------------------------------------


@pytest.fixture
def connection(card):
    yubikit = pytest.importorskip("yubikit.core.smartcard")
    core = pytest.importorskip("yubikit.core")

    class Connection(yubikit.SmartCardConnection):
        transport = core.TRANSPORT.NFC

        def close(self):
            pass

        def send_and_receive(self, apdu):
            return card.transmit(apdu)

    return Connection()


def test_yubikit_security_domain(card, connection):
    from yubikit.core.smartcard import ApduError
    from yubikit.core.smartcard.scp import KeyRef, Scp03KeyParams, Scp11KeyParams, StaticKeys
    from yubikit.securitydomain import SecurityDomainSession

    host = Host()
    session = SecurityDomainSession(connection)
    assert [t for t in session.get_card_recognition_data()[:1]] == [0x06]
    assert KeyRef(1, 0xFF) in session.get_key_information()
    assert session.get_supported_ca_identifiers() == {}
    session.authenticate(Scp03KeyParams())
    ref, ca_ref = KeyRef(0x11, 3), KeyRef(0x10, 3)
    badge = session.generate_ec_key(ref)
    session.put_key(ca_ref, host.ca.public_key())
    session.store_ca_issuer(ca_ref, b"s" * 20)
    session.store_ca_issuer(ref, b"b" * 20)
    session.store_certificate_bundle(ref, host.chain)
    session.store_allowlist(ca_ref, [c.serial_number for c in host.chain])
    assert session.get_supported_ca_identifiers() == {ca_ref: b"s" * 20, ref: b"b" * 20}
    assert session.get_certificate_bundle(ref) == host.chain
    imported = ec.generate_private_key(ec.SECP256R1())
    session.put_key(KeyRef(0x13, 1), imported, 1)
    keys = StaticKeys(*(os.urandom(16) for _ in range(3)))
    session.put_key(KeyRef(1, 2), keys)

    session = SecurityDomainSession(connection)
    with pytest.raises(ValueError):
        session.authenticate(Scp03KeyParams())
    session = SecurityDomainSession(connection)
    session.authenticate(Scp03KeyParams(keys=keys))
    session = SecurityDomainSession(connection)
    session.authenticate(Scp11KeyParams(KeyRef(0x13, 1), imported.public_key()))
    with pytest.raises(ApduError):
        session.delete_key(kvn=3)
    session = SecurityDomainSession(connection)
    session.authenticate(Scp11KeyParams(ref, badge, ca_ref, host.key, host.chain))
    session.delete_key(kvn=3)
    assert ref not in session.get_key_information() and ca_ref not in session.get_key_information()

    session = SecurityDomainSession(connection)
    session.reset()
    assert set(session.get_key_information()) == {KeyRef(k, 0xFF) for k in (1, 2, 3)} | {KeyRef(0x13, 1)}
    session.authenticate(Scp03KeyParams())


@pytest.mark.parametrize("secured", [False, True])
def test_yubikit_hsmauth(card, connection, secured):
    from yubikit.core import InvalidPinError
    from yubikit.core.smartcard import ApduError
    from yubikit.core.smartcard.scp import Scp03KeyParams
    from yubikit.hsmauth import HsmAuthSession

    def open_session():
        return HsmAuthSession(connection, Scp03KeyParams() if secured else None)

    session = open_session()
    factory, password = bytes(16), "a password"
    session.put_credential_derived(factory, "derived", "pwd", password)
    # Vector of the device tests of yubikit.
    context = bytes.fromhex("67fcf1feb5f1d883ed763dbf493090bb")
    keys = session.calculate_session_keys_symmetric("derived", context, password)
    assert keys.key_senc.hex() == "b06f1ac987912ebedc1bf0e02a6b5d85"
    assert keys.key_smac.hex() == "ead6c3a596ea8675bf31d349abb52c74"
    assert keys.key_srmac.hex() == "c2c61e96ab2c58e9837ad0e7d06ee90c"
    with pytest.raises(InvalidPinError) as wrong:
        session.calculate_session_keys_symmetric("derived", context, "wrong")
    assert wrong.value.attempts_remaining == 7

    private = ec.generate_private_key(ec.SECP256R1())
    session.put_credential_asymmetric(factory, "imported", private, password, True)
    session.generate_credential_asymmetric(factory, "generated", password)
    assert session.get_public_key("imported") == private.public_key()
    with pytest.raises(ApduError):
        session.get_public_key("derived")
    listed = {c.label: (c.algorithm, c.touch_required, c.counter) for c in session.list_credentials()}
    assert listed == {"derived": (38, False, 7), "imported": (39, True, 8), "generated": (39, False, 8)}

    # The other side is a YubiHSM 2 as python-yubihsm models it.
    hsm, ephemeral = (ec.generate_private_key(ec.SECP256R1()) for _ in range(2))
    challenge = session.get_challenge("imported", password)
    host_ephemeral = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), challenge)
    secret = ephemeral.exchange(ec.ECDH(), host_ephemeral) + hsm.exchange(ec.ECDH(), private.public_key())
    material = X963KDF(hashes.SHA256(), 64, b"\x3c\x88\x10").derive(secret)
    receipt = aes_cmac(material[:16], point(ephemeral.public_key()) + challenge)
    keys = session.calculate_session_keys_asymmetric(
        "imported", challenge + point(ephemeral.public_key()), hsm.public_key(), password, receipt)
    assert keys.key_senc + keys.key_smac + keys.key_srmac == material[16:]

    new = bytes(range(16))
    session.put_management_key(factory, new)
    with pytest.raises(InvalidPinError):
        session.delete_credential(factory, "derived")
    assert session.get_management_key_retries() == 7
    session.delete_credential(new, "derived")
    session.reset()
    assert open_session().list_credentials() == []


@pytest.mark.parametrize("secured", [False, True])
def test_yubikit_oath(card, connection, secured):
    """An application with an access key, a touch prompt and an own command for chained responses."""
    from yubikit.core.smartcard import ApduError
    from yubikit.core.smartcard.scp import Scp03KeyParams
    from yubikit.oath import HASH_ALGORITHM, OATH_TYPE, CredentialData, OathSession

    def open_session():
        return OathSession(connection, Scp03KeyParams() if secured else None)

    session = open_session()
    names = [f"account number {i} with a long name" for i in range(60)]
    for name in names:
        session.put_credential(CredentialData(name, OATH_TYPE.TOTP, HASH_ALGORITHM.SHA1, name.encode()[:20].ljust(20)))
    assert sorted(c.name for c in session.list_credentials()) == sorted(names)
    codes = {c.name: code.value for c, code in session.calculate_all(1_000_000).items()}
    assert len(codes) == 60 and len(set(codes.values())) > 50

    session.put_credential(CredentialData("touch", OATH_TYPE.TOTP, HASH_ALGORITHM.SHA1, b"s" * 20), touch_required=True)
    credential = next(c for c in session.list_credentials() if c.name == "touch")
    prompts = int(card.ask("prompts"))
    session.calculate_code(credential, 1_000_000)
    assert int(card.ask("prompts")) == prompts + 1
    card.ask("no")
    with pytest.raises(ApduError):
        session.calculate_code(credential, 1_000_000)
    card.ask("yes")

    key = session.derive_key("password")
    session.set_key(key)
    session = open_session()
    assert session.locked
    with pytest.raises(ApduError):
        session.list_credentials()
    session.validate(key)
    assert len(session.list_credentials()) == 61
    if secured:
        # What the access key opened in the channel is closed outside of it.
        assert card.transmit(b"\0\xa1\0\0\0") == (b"", 0x6982)
        body = os.urandom(24)
        assert card.transmit(bytes([4, 0xA1, 0, 0, len(body)]) + body) == (b"", 0x6982)
        assert card.transmit(b"\0\xa1\0\0\0") == (b"", 0x6982)
    # The lock rule of the application applies in the channel too.
    session = open_session()
    session.validate(key)
    card.ask("lock")
    session = open_session()
    with pytest.raises(ApduError) as refused:
        session.reset()
    assert refused.value.sw == 0x6985


@pytest.mark.parametrize("secured", [False, True])
def test_yubikit_otp(card, connection, secured):
    """Slot commands, whose success the host reads from the programming sequence."""
    from yubikit.core import CommandError
    from yubikit.core.smartcard.scp import Scp03KeyParams
    from yubikit.yubiotp import SLOT, HmacSha1SlotConfiguration, YubiOtpSession

    def open_session():
        return YubiOtpSession(connection, Scp03KeyParams() if secured else None)

    # RFC 2202, test case 2.
    key, challenge = b"Jefe", b"what do ya want for nothing?"
    expected = "effcdf6ae5eb2fa2d27416d5f184df9c259a7c79"
    session = open_session()
    assert session.get_serial() == 0x01123456
    session.put_configuration(SLOT.TWO, HmacSha1SlotConfiguration(key))
    session.put_configuration(SLOT.ONE, HmacSha1SlotConfiguration(key).require_touch(True))
    assert session.get_config_state().is_configured(SLOT.TWO)
    prompts = int(card.ask("prompts"))
    assert session.calculate_hmac_sha1(SLOT.TWO, challenge).hex() == expected
    assert int(card.ask("prompts")) == prompts
    assert session.calculate_hmac_sha1(SLOT.ONE, challenge).hex() == expected
    assert int(card.ask("prompts")) == prompts + 1
    card.ask("no")
    with pytest.raises(CommandError):
        session.calculate_hmac_sha1(SLOT.ONE, challenge)
    card.ask("yes")
    session.swap_slots()
    session.delete_slot(SLOT.ONE)
    session.delete_slot(SLOT.TWO)
    assert not session.get_config_state().is_configured(SLOT.TWO)
    session.put_configuration(SLOT.TWO, HmacSha1SlotConfiguration(key))
    card.ask("lock")
    with pytest.raises(CommandError):
        open_session().calculate_hmac_sha1(SLOT.TWO, challenge)
