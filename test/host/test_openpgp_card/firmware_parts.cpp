// Hardware-independent parts of the card, compiled as one translation unit for the host test.
#include "../../../components/cdc_core/src/NvsSpace.cpp"
#include "../../../components/cdc_scard/src/apdu.cpp"
#include "../../../components/cdc_scard/src/resp_chain.cpp"
#include "../../../components/cdc_views/src/TouchConfirm.cpp"
#include "../../../components/mod_gpg/src/openpgp/algo_attr.cpp"
#include "../../../components/mod_gpg/src/openpgp/cardholder.cpp"
#include "../../../components/mod_gpg/src/openpgp/kdf.cpp"
#include "../../../components/mod_gpg/src/openpgp/uif.cpp"
