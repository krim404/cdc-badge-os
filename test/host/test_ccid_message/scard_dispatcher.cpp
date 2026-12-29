// The firmware applet dispatcher, compiled as its own translation unit for the host test.
#include "../../../components/cdc_scard/src/apdu.cpp"
#include "../../../components/cdc_scard/src/scard.cpp"
#include "../fakes/NoSecureChannel.h"

// The registry pauses the main-task watchdog while it waits; not watched here.
namespace cdc::core {
void mainWatchdogPause() {}
void mainWatchdogResume() {}
}  // namespace cdc::core
