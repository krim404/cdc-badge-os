"""Known-answer test of cdc_core/Crypto.h and cdc_core/Rsa.h on the host.

Compiles the firmware's Crypto.cpp and Rsa.cpp with the crypto library sources
of the installed ESP-IDF package and libsodium of managed_components, and runs
the checks of components/agent_debug/src/CryptoChecks.h, which DBG CRYPTO runs
on the badge. The library is built with its default configuration, without the
accelerators of the ESP32-S3.

Both source trees come with a firmware build; without one the test is skipped.

Run:  pytest tools/tests/
"""

import os
import shutil
import subprocess
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import pytest

_REPO = Path(__file__).resolve().parents[2]
_CORE = Path(os.environ.get("PLATFORMIO_CORE_DIR", Path.home() / ".platformio"))
_PSA = _CORE / "packages/framework-espidf/components/mbedtls/mbedtls/tf-psa-crypto"
_SODIUM = _REPO / "managed_components/espressif__libsodium"
_CC, _CXX = shutil.which("cc"), shutil.which("c++")

needs_crypto = pytest.mark.skipif(
    not (_PSA.is_dir() and _SODIUM.is_dir() and _CC and _CXX),
    reason="needs a host compiler and the libraries of a firmware build")
pytestmark = needs_crypto

_SODIUM_SOURCES = [
    "crypto_core/ed25519/ref10/ed25519_ref10.c",
    "crypto_hash/sha512/cp/hash_sha512_cp.c",
    "crypto_hash/sha512/hash_sha512.c",
    "crypto_sign/ed25519/ref10/keypair.c",
    "crypto_sign/ed25519/ref10/open.c",
    "crypto_sign/ed25519/ref10/sign.c",
    "crypto_sign/ed25519/sign_ed25519.c",
    "crypto_verify/verify.c",
    "sodium/utils.c",
]


def build_with_crypto(tmp_path, main, sources=(), include_dirs=()):
    r"""Compiles the program \p main with the firmware's crypto and its libraries; further firmware
    \p sources and \p include_dirs are relative to the repository."""
    drivers = _PSA / "drivers"
    includes = [_PSA / d for d in ("include", "core", "platform", "utilities", "dispatch", "extras")]
    includes += [d for d in (*drivers.glob("*/"), *drivers.glob("*/*/")) if d.is_dir()]
    includes.append(drivers / "everest/include/tf-psa-crypto/private/everest")
    host = Path(__file__).parent / "crypto_host"
    psa = [f"-I{d}" for d in (host, *includes)]
    sodium_dir = _SODIUM / "libsodium/src/libsodium"
    sodium = ["-DCONFIGURED", "-DNATIVE_LITTLE_ENDIAN", f"-I{sodium_dir}/include", f"-I{sodium_dir}/include/sodium",
              f"-I{_SODIUM}/port_include", f"-I{_SODIUM}/port_include/sodium"]
    firmware = [f"-I{_REPO}/{d}" for d in ("components/agent_debug/src", *include_dirs)]
    firmware += [*(f"-I{_REPO}/components/{c}/include" for c in ("cdc_core", "cdc_hal", "cdc_log")), *psa, *sodium,
                 "-idirafter", str(_REPO / "test/host/fakes/shims")]

    jobs = [(_CC, src, psa) for d in ("core", "platform", "utilities", "extras", "dispatch", "drivers/builtin/src")
            for src in (_PSA / d).glob("*.c")]
    jobs += [(_CC, sodium_dir / src, sodium) for src in _SODIUM_SOURCES if (sodium_dir / src).is_file()]
    jobs += [(_CXX, src, ["-std=gnu++17", *firmware]) for src in (
        _REPO / "components/cdc_core/src/Crypto.cpp", main, *(_REPO / src for src in sources))]

    def compile_one(job):
        index, (compiler, src, flags) = job
        obj = tmp_path / f"{index}.o"
        result = subprocess.run([compiler, "-O1", "-w", *flags, "-c", str(src), "-o", str(obj)],
                                capture_output=True, text=True)
        assert result.returncode == 0, f"{src}\n{result.stderr}"
        return str(obj)

    with ThreadPoolExecutor(os.cpu_count()) as pool:
        objects = list(pool.map(compile_one, enumerate(jobs)))
    binary = tmp_path / "program"
    result = subprocess.run([_CXX, *objects, "-o", str(binary)], capture_output=True, text=True)
    assert result.returncode == 0, result.stderr
    return binary


def test_known_answers(tmp_path):
    binary = build_with_crypto(tmp_path, Path(__file__).parent / "crypto_host/main.cpp",
                               ["components/cdc_core/src/Rsa.cpp"])
    result = subprocess.run([str(binary)], capture_output=True, text=True)
    assert result.returncode == 0, result.stdout
