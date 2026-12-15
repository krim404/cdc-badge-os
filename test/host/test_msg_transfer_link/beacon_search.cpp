// Separate translation unit: BeaconSearch.cpp shares anonymous-namespace
// names with MessageTransfer.cpp.
#include "../../../components/cdc_msg/src/BeaconSearch.cpp"

// No sleep controller on the host: the search requests no periodic wakeup.
cdc::hal::ISleepController* cdc::hal::getSleepControllerInstance() { return nullptr; }
