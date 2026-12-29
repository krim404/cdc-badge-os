// Key storage and attestation of the card, compiled as one translation unit for the host test.
#include "../../../components/cdc_core/src/X509.cpp"
#include "../../../components/mod_gpg/src/GpgStorage.cpp"
#include "../../../components/mod_gpg/src/openpgp/attestation.cpp"
#include "../../../components/mod_gpg/src/openpgp/ecdh.cpp"
#include "../../../components/mod_gpg/src/openpgp/soft_key.cpp"
