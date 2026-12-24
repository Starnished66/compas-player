#include "plugin_json.h"
#include "../../core/text/utf8_util.h"

#include "lauxlib.h"
#include "../lua/plugin_lua_runtime.h"
#include "cJSON.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define JSON_MAX_INPUT_BYTES  (512U * 1024U)
#define JSON_MAX_OUTPUT_BYTES (512U * 1024U)
#define JSON_NESTING_DEFAULT  32
#define JSON_NESTING_CEILING  64
#define JSON_ENTRIES_MAX      10000

typedef struct {
    size_t max_input_bytes;
    size_t max_output_bytes;
    int max_nesting;
    int max_entries;
} json_limits_t;

static size_t clamp_size(lua_Integer v, size_t ceiling) {
    if (v <= 0) return ceiling;
    if ((uint64_t) v > (uint64_t) ceiling) return ceiling;
    return (size_t) v;
}

static int clamp_int(lua_Integer v, int fallback, int ceiling) {
    if (v <= 0) return fallback;
    if (v > ceiling) return ceiling;
    return (int) v;
}

static void parse_limits(lua_State * L, int index, json_limits_t * lim) {
    lim->max_input_bytes = JSON_MAX_INPUT_BYTES;
    lim->max_output_bytes = JSON_MAX_OUTPUT_BYTES;
    lim->max_nesting = JSON_NESTING_DEFAULT;
    lim->max_entries = JSON_ENTRIES_MAX;
    if (lua_isnoneornil(L, index)) return;
    luaL_checktype(L, index, LUA_TTABLE);

    lua_getfield(L, index, "max_input_bytes");
    if (lua_isnumber(L, -1)) lim->max_input_bytes = clamp_size(lua_tointeger(L, -1), JSON_MAX_INPUT_BYTES);
    lua_pop(L, 1);

    lua_getfield(L, index, "max_output_bytes");
    if (lua_isnumber(L, -1)) lim->max_output_bytes = clamp_size(lua_tointeger(L, -1), JSON_MAX_OUTPUT_BYTES);
    lua_pop(L, 1);

    lua_getfield(L, index, "max_nesting");
    if (lua_isnumber(L, -1)) lim->max_nesting = clamp_int(lua_tointeger(L, -1), JSON_NESTING_DEFAULT, JSON_NESTING_CEILING);
    lua_pop(L, 1);

    lua_getfield(L, index, "max_entries");
    if (lua_isnumber(L, -1)) lim->max_entries = clamp_int(lua_tointeger(L, -1), JSON_ENTRIES_MAX, JSON_ENTRIES_MAX);
    lua_pop(L, 1);
}

static bool json_nesting_ok(const char * s, size_t n, int max_nest) {
    int depth = 0;
    bool in_string = false, escape = false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char) s[i];
        if (in_string) {
            if (escape) escape = false;
            else if (c == '\\') escape = true;
            else if (c == '"') in_string = false;
            continue;
        }
        if (c == '"') in_string = true;
        else if (c == '{' || c == '[') {
            depth++;
            if (depth > max_nest) return false;
        } else if (c == '}' || c == ']') {
            if (depth > 0) depth--;
        }
    }
    return true;
}

static int fail(lua_State * L, const char * msg) {
    lua_pushnil(L);
    lua_pushstring(L, msg);
    return 2;
}

static bool json_level_ok(lua_State *L, int depth, const json_limits_t *lim, const char **err) {
    if (!lua_checkstack(L, 4)) *err = "json nesting exceeds Lua stack capacity";
    else if (depth > lim->max_nesting) *err = "json too deeply nested";
    else return true;
    return false;
}

static bool push_cjson(lua_State * L, const cJSON * node, int depth, const json_limits_t * lim, int * entries,
                       const char ** err) {
    if (!json_level_ok(L, depth, lim, err)) return false;
    if (!node || cJSON_IsNull(node)) {
        lua_pushnil(L);
        return true;
    }
    if (cJSON_IsBool(node)) {
        lua_pushboolean(L, cJSON_IsTrue(node));
        return true;
    }
    if (cJSON_IsNumber(node)) {
        lua_pushnumber(L, node->valuedouble);
        return true;
    }
    if (cJSON_IsString(node)) {
        const char * s = node->valuestring ? node->valuestring : "";
        size_t n = strlen(s);
        if (!utf8_is_valid(s, n)) {
            *err = "invalid utf-8";
            return false;
        }
        lua_pushlstring(L, s, n);
        return true;
    }
    if (cJSON_IsArray(node) || cJSON_IsObject(node)) {
        lua_newtable(L);
        int i = 1;
        const cJSON * child;
        cJSON_ArrayForEach(child, node) {
            if (*entries >= lim->max_entries) {
                lua_pop(L, 1);
                *err = "too many entries";
                return false;
            }
            (*entries)++;
            if (cJSON_IsObject(node)) {
                if (!child->string || !utf8_is_valid(child->string, strlen(child->string))) {
                    lua_pop(L, 1);
                    *err = "invalid utf-8";
                    return false;
                }
            }
            if (!push_cjson(L, child, depth + 1, lim, entries, err)) {
                lua_pop(L, 1);
                return false;
            }
            if (cJSON_IsArray(node)) lua_rawseti(L, -2, i++);
            else lua_setfield(L, -2, child->string);
        }
        return true;
    }
    lua_pushnil(L);
    return true;
}

static cJSON * lua_to_cjson(lua_State * L, int index, int depth, const json_limits_t * lim, int * entries,
                            const char ** err);

static cJSON * encode_failed(cJSON * partial, const char ** err, const char * why) {
    cJSON_Delete(partial);
    *err = why;
    return NULL;
}

/* A table is an array when it has a length and only number keys. index must be absolute. */
static bool lua_table_is_array(lua_State * L, int index) {
    if (lua_rawlen(L, index) == 0) return false;
    lua_pushnil(L);
    while (lua_next(L, index) != 0) {
        bool number_key = lua_type(L, -2) == LUA_TNUMBER;
        lua_pop(L, 1);
        if (!number_key) {
            lua_pop(L, 1);
            return false;
        }
    }
    return true;
}

static cJSON * lua_array_to_cjson(lua_State * L, int index, int depth, const json_limits_t * lim, int * entries,
                                  const char ** err) {
    lua_Integer len = lua_rawlen(L, index);
    cJSON * arr = cJSON_CreateArray();
    if (!arr) {
        *err = "encode failed";
        return NULL;
    }
    for (lua_Integer i = 1; i <= len; i++) {
        if (*entries >= lim->max_entries) return encode_failed(arr, err, "too many entries");
        (*entries)++;
        lua_rawgeti(L, index, (int) i);
        cJSON * child = lua_to_cjson(L, -1, depth + 1, lim, entries, err);
        lua_pop(L, 1);
        if (!child) {
            cJSON_Delete(arr);
            return NULL;
        }
        cJSON_AddItemToArray(arr, child);
    }
    return arr;
}

static cJSON * lua_object_to_cjson(lua_State * L, int index, int depth, const json_limits_t * lim, int * entries,
                                   const char ** err) {
    cJSON * obj = cJSON_CreateObject();
    if (!obj) {
        *err = "encode failed";
        return NULL;
    }
    lua_pushnil(L);
    while (lua_next(L, index) != 0) {
        if (lua_type(L, -2) != LUA_TSTRING) {
            lua_pop(L, 2);
            return encode_failed(obj, err, "object keys must be strings");
        }
        size_t kn = 0;
        const char * key = lua_tolstring(L, -2, &kn);
        if (!utf8_is_valid(key, kn)) {
            lua_pop(L, 2);
            return encode_failed(obj, err, "invalid utf-8");
        }
        if (*entries >= lim->max_entries) {
            lua_pop(L, 2);
            return encode_failed(obj, err, "too many entries");
        }
        (*entries)++;
        cJSON * child = lua_to_cjson(L, -1, depth + 1, lim, entries, err);
        if (!child) {
            lua_pop(L, 2);
            cJSON_Delete(obj);
            return NULL;
        }
        cJSON_AddItemToObject(obj, key, child);
        lua_pop(L, 1);
    }
    return obj;
}

static cJSON * lua_to_cjson(lua_State * L, int index, int depth, const json_limits_t * lim, int * entries,
                            const char ** err) {
    if (!json_level_ok(L, depth, lim, err)) return NULL;
    int type = lua_type(L, index);
    switch (type) {
        case LUA_TNIL:
            return cJSON_CreateNull();
        case LUA_TBOOLEAN:
            return cJSON_CreateBool(lua_toboolean(L, index));
        case LUA_TNUMBER:
            return cJSON_CreateNumber(lua_tonumber(L, index));
        case LUA_TSTRING: {
            size_t n = 0;
            const char * s = lua_tolstring(L, index, &n);
            if (!utf8_is_valid(s, n)) {
                *err = "invalid utf-8";
                return NULL;
            }
            return cJSON_CreateString(s);
        }
        case LUA_TTABLE: {
            if (index < 0) index = lua_gettop(L) + index + 1;
            return lua_table_is_array(L, index) ? lua_array_to_cjson(L, index, depth, lim, entries, err)
                                                : lua_object_to_cjson(L, index, depth, lim, entries, err);
        }
        default:
            *err = "cannot encode value";
            return NULL;
    }
}

typedef struct {
    cJSON * json;
    const json_limits_t * lim;
    int entries;
    const char * err;
} json_decode_ctx;

static void json_delete_cleanup(void * mem) { cJSON_Delete(mem); }

/* Runs protected: a refused Lua allocation must not skip the cJSON cleanup. */
static int json_decode_push_lua(lua_State * L) {
    json_decode_ctx * ctx = lua_touserdata(L, 1);
    if (!push_cjson(L, ctx->json, 0, ctx->lim, &ctx->entries, &ctx->err)) return fail(L, ctx->err);
    lua_pushnil(L);
    return 2;
}

int l_plugin_json_decode(lua_State * L) {
    size_t len = 0;
    const char * s = luaL_checklstring(L, 1, &len);
    json_limits_t lim;
    parse_limits(L, 2, &lim);
    if (len > lim.max_input_bytes) return fail(L, "input too large");
    if (!utf8_is_valid(s, len)) return fail(L, "invalid utf-8");
    if (!json_nesting_ok(s, len, lim.max_nesting)) return fail(L, "json too deeply nested");

    cJSON * json = cJSON_ParseWithLength(s, len);
    if (!json) return fail(L, "invalid json");

    json_decode_ctx ctx = { json, &lim, 0, "invalid json" };
    return plugin_lua_push_then_cleanup(L, json_decode_push_lua, &ctx, 2, json_delete_cleanup, json);
}

static void json_free_cleanup(void * mem) { cJSON_free(mem); }

static int json_encode_push_lua(lua_State * L) {
    const char * printed = lua_touserdata(L, 1);
    lua_pushstring(L, printed);
    lua_pushnil(L);
    return 2;
}

int l_plugin_json_encode(lua_State * L) {
    luaL_checkany(L, 1);
    json_limits_t lim;
    parse_limits(L, 2, &lim);
    const char * err = "cannot encode value";
    int entries = 0;
    cJSON * json = lua_to_cjson(L, 1, 0, &lim, &entries, &err);
    if (!json) return fail(L, err);
    char * printed = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    if (!printed) return fail(L, "encode failed");
    size_t n = strlen(printed);
    if (n > lim.max_output_bytes) {
        cJSON_free(printed);
        return fail(L, "output too large");
    }
    if (!utf8_is_valid(printed, n)) {
        cJSON_free(printed);
        return fail(L, "invalid utf-8");
    }
    return plugin_lua_push_then_cleanup(L, json_encode_push_lua, printed, 2, json_free_cleanup, printed);
}
