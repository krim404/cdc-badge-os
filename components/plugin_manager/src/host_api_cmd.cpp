/**
 * \file host_api_cmd.cpp
 * \brief Plugin command channel - the plugin pulls a host-pushed command
 *        string buffered by PluginManager during a plugin_on_cmd dispatch
 *        and appends its reply to the reply buffer of that dispatch.
 */

#include "plugin_manager/host_api.h"
#include "plugin_manager/PluginManager.h"

extern "C" void* plg_get_active_plugin(void);

extern "C" {

int host_cmd_consume(char* out, size_t out_size)
{
    return cdc::plugin_manager::PluginManager::instance().consumeCmd(plg_get_active_plugin(),
                                                                     out, out_size);
}

int host_cmd_reply(const char* data, size_t len)
{
    return cdc::plugin_manager::PluginManager::instance().replyCmd(plg_get_active_plugin(),
                                                                   data, len);
}

}  // extern "C"
