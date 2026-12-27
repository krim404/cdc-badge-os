// The shared catalog parts (plugin_manager/ShopCatalog.h) the language
// catalog builds on, as their own translation unit.
#if __has_include("cJSON.h")
#include "../../../components/plugin_manager/src/ShopCatalog.cpp"
#include "../fakes/CryptoFake.h"
#endif
