/* Plugin-owned headset control, with a backend selected per Lua owner. */
#include "plugin_headset_bindings.h"
#include "../../lua/plugin_lua_runtime.h"
#include "../../manager/plugin_manager_internal.h"
#include "../../../network/bluetooth/headset/headset.h"

#include <string.h>
#include <limits.h>

static plugin_instance_t *owner(lua_State *L) {
    plugin_instance_t *inst = plugin_instance_for_state(plugin_lua_main_state(L));
    if (!inst || inst->disposing)
        luaL_error(L, "headset requires a live plugin");
    return inst;
}
static headset_backend_id_t acquire(lua_State *L) {
    plugin_instance_t *inst = owner(L);
    if (!inst->headset_active) {
        if (!headset_acquire(inst->headset_backend))
            luaL_error(L, "could not start headset service");
        inst->headset_active = true;
    }
    return inst->headset_backend;
}
static int l_plugin_headset_open(lua_State *L) {
    size_t length;
    const char *name = luaL_checklstring(L, 1, &length);
    int backend = length == 3 && !memcmp(name, "aap", 3)      ? HEADSET_AAP
                  : length == 6 && !memcmp(name, "galaxy", 6) ? HEADSET_GALAXY
                                                              : -1;
    luaL_argcheck(L, backend >= 0, 1, "unknown headset backend");
    plugin_instance_t *inst = owner(L);
    if (inst->headset_active && inst->headset_backend != backend) {
        headset_release(inst->headset_backend);
        inst->headset_active = false;
    }
    inst->headset_backend = backend;
    acquire(L);
    return 0;
}
void plugin_headset_clear_owner(lua_State *L) {
    plugin_instance_t *inst = plugin_instance_for_state(L);
    if (!inst || !inst->headset_active)
        return;
    inst->headset_active = false;
    headset_release(inst->headset_backend);
}

static void integer(lua_State *L, const char *key, lua_Integer value) {
    lua_pushinteger(L, value);
    lua_setfield(L, -2, key);
}

static void boolean(lua_State *L, const char *key, bool value) {
    lua_pushboolean(L, value);
    lua_setfield(L, -2, key);
}

static void level(lua_State *L, const char *key, const headset_level_t *value) {
    lua_createtable(L, 0, 3);
    boolean(L, "known", value->known);
    integer(L, "percent", value->percent);
    integer(L, "charge", value->charge);
    lua_setfield(L, -2, key);
}

static int l_plugin_headset_get_state(lua_State *L) {
    headset_backend_id_t backend = acquire(L);
    headset_state_t state;
    headset_get(backend, &state);
    lua_createtable(L, 0, 14);
    boolean(L, "connected", state.connected);
    boolean(L, "have_battery", state.have_battery);
    integer(L, "model", state.model);
    lua_pushstring(L, state.model_number);
    lua_setfield(L, -2, "model_number");
    lua_pushstring(L, state.name);
    lua_setfield(L, -2, "name");
    integer(L, "noise", state.noise);
    integer(L, "cycle", state.noise_cycle);
    boolean(L, "cycle_known", state.cycle_known);
    integer(L, "serial", state.serial);
    level(L, "left", &state.left);
    level(L, "right", &state.right);
    level(L, "single", &state.single);
    level(L, "case", &state.charging_case);
    lua_createtable(L, 0, 3);
    boolean(L, "noise", state.has_noise_control);
    boolean(L, "adaptive", state.has_adaptive);
    boolean(L, "cycle", state.has_press_hold);
    lua_setfield(L, -2, "capabilities");
    lua_createtable(L, 4, 0);
    for (int mode = 1; mode <= 4; mode++) {
        lua_createtable(L, 0, 2);
        integer(L, "id", mode);
        boolean(L, "supported", (state.noise_modes & (1 << mode)) != 0);
        lua_rawseti(L, -2, mode);
    }
    lua_setfield(L, -2, "noise_modes");
    lua_createtable(L, 0, 4);
    for (unsigned i = 0; i < 4; i++)
        if (state.settings[i].key[0] && state.settings[i].known)
            integer(L, state.settings[i].key, state.settings[i].value);
    lua_setfield(L, -2, "settings");
    return 1;
}

static int l_plugin_headset_set_noise(lua_State *L) {
    lua_Integer mode = luaL_checkinteger(L, 1);
    luaL_argcheck(L, mode >= HEADSET_NOISE_OFF && mode <= HEADSET_NOISE_ADAPTIVE, 1, "invalid noise mode");
    lua_pushboolean(L, headset_set_noise(acquire(L), (headset_noise_t)mode));
    return 1;
}

static int l_plugin_headset_set_cycle(lua_State *L) {
    lua_Integer mask = luaL_checkinteger(L, 1);
    luaL_argcheck(L, mask >= 0 && (mask & ~HEADSET_CYCLE_ALL) == 0, 1, "invalid cycle mask");
    lua_pushboolean(L, headset_set_setting(acquire(L), "cycle", (int)mask));
    return 1;
}

static int l_plugin_headset_set_setting(lua_State *L) {
    size_t n;
    const char *key = luaL_checklstring(L, 1, &n);
    luaL_argcheck(L, n > 0 && n < 24 && !memchr(key, 0, n), 1, "invalid headset setting");
    lua_Integer value = luaL_checkinteger(L, 2);
    luaL_argcheck(L, value >= INT_MIN && value <= INT_MAX, 2, "setting value out of range");
    lua_pushboolean(L, headset_set_setting(acquire(L), key, (int)value));
    return 1;
}

static int l_plugin_headset_page(lua_State *L) {
    static const char source[] =
#include "plugin_headset_page.inc"
        ;
    owner(L);
    luaL_checktype(L, 1, LUA_TTABLE);
    if (luaL_loadbuffer(L, source, sizeof(source) - 1, "headset_page") != LUA_OK)
        return lua_error(L);
    lua_pushvalue(L, 1);
    lua_call(L, 1, 0);
    return 0;
}

const luaL_Reg plugin_headset_funcs[] = {
    {"headset_page", l_plugin_headset_page},
    {"headset_open", l_plugin_headset_open},           {"headset_set_setting", l_plugin_headset_set_setting},
    {"headset_get_state", l_plugin_headset_get_state}, {"headset_set_noise", l_plugin_headset_set_noise},
    {"headset_set_cycle", l_plugin_headset_set_cycle}, {NULL, NULL}};
