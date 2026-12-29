// The registrations whose responses attestation_0_9_4.inc records: CTAP2 and
// U2F, with the self-signed certificate and with an imported CA-signed one.
// Everything random comes from the counter of fakes.cpp, so the responses are
// the same byte for byte whenever the firmware does the same.
#pragma once

#include "fakes.h"
#include "mod_fido2/u2f.h"

#include <array>

/// Stands for a certificate of an own CA: a DER sequence with a name and the attestation key.
inline Bytes ca_certificate() {
    static const uint8_t spki[] = {0x30, 0x59, 0x30, 0x13, 0x06, 0x07, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x02, 0x01, 0x06,
                                   0x08, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x03, 0x01, 0x07, 0x03, 0x42, 0x00};
    static const char name[] = "Certificate of an own CA";
    uint8_t point[65];
    if (!u2f_get_attestation_pubkey(point)) return {};
    Bytes der = {0x30, 0x82, 0x00, static_cast<uint8_t>(2 + sizeof(name) + sizeof(spki) + sizeof(point)),
                 0x0C, sizeof(name)};
    der.insert(der.end(), name, name + sizeof(name));
    der.insert(der.end(), spki, spki + sizeof(spki));
    der.insert(der.end(), point, point + sizeof(point));
    return der;
}

/// `ctap` and `u2f` send one request to the firmware. Returns CTAP2 and U2F
/// with the self-signed certificate, then both with the imported one.
template <typename Ctap, typename U2f>
std::array<Bytes, 4> attestation_scenario(Ctap ctap, U2f u2f) {
    // {1: 32 x 11, 2: {"id": "example.com"}, 3: {"id": 01, "name": "alice"},
    //  4: [{"alg": -7, "type": "public-key"}], 6: {"credProtect": 2}, 7: {"rk": true}}
    Bytes make = {0x01, 0xA6, 0x01, 0x58, 0x20};
    make.insert(make.end(), 32, 0x11);
    const std::string rest = std::string("\x02\xA1\x62id\x6B") + "example.com" + "\x03\xA2\x62id\x41\x01\x64name\x65" +
                             "alice" + "\x04\x81\xA2\x63" "alg\x26\x64type\x6A" "public-key" + "\x06\xA1\x6B" +
                             "credProtect\x02" + "\x07\xA1\x62rk\xF5";
    make.insert(make.end(), rest.begin(), rest.end());
    Bytes reg = {0x00, 0x01, 0x03, 0x00, 0x40};
    reg.insert(reg.end(), 32, 0x22);
    reg.insert(reg.end(), 31, 0x33);
    reg.push_back(0x34);

    attestation_reset();
    const Bytes self_ctap = ctap(make), self_u2f = u2f(reg);
    const Bytes der = ca_certificate();
    if (!u2f_import_attestation_cert(der.data(), der.size())) return {};
    const Bytes ca_ctap = ctap(make), ca_u2f = u2f(reg);
    return {self_ctap, self_u2f, ca_ctap, ca_u2f};
}
