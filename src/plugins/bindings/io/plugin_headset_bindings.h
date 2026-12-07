#ifndef PLUGIN_HEADSET_BINDINGS_H
#define PLUGIN_HEADSET_BINDINGS_H

#include "lua.h"
#include "lauxlib.h"

extern const luaL_Reg plugin_headset_funcs[];
void plugin_headset_clear_owner(lua_State * L);

#endif
