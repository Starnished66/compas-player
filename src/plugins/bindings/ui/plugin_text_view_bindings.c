#include "plugin_text_view_bindings.h"

#include "../../../ui/text/rendering/gui_text_view.h"
#include "../../lua/plugin_lua_runtime.h"

#include "lauxlib.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* One context per shown view. The view's on_close is delivered later (after
 * the back transition), so a closing view and a new one can briefly coexist.
 * L is the plugin's main state: a coroutine that opened the view may be
 * collected before the callbacks run. */
#define TEXT_VIEW_CTX_MAX 4
typedef struct {
    bool live;
    lua_State * L;
    int turn_ref;
    int close_ref;
    int end_ref;
    plugin_text_view_guarded_call_fn guarded_call;
    plugin_text_view_owner_is_aborted_fn owner_is_aborted;
} text_view_ctx_t;

static text_view_ctx_t text_view_ctxs[TEXT_VIEW_CTX_MAX];

/* A hard-aborted state is frozen: its registry is never touched again. */
static void text_view_ctx_unref(text_view_ctx_t * ctx) {
    if (ctx->L && !ctx->owner_is_aborted(ctx->L)) {
        if (ctx->turn_ref != LUA_NOREF) luaL_unref(ctx->L, LUA_REGISTRYINDEX, ctx->turn_ref);
        if (ctx->close_ref != LUA_NOREF) luaL_unref(ctx->L, LUA_REGISTRYINDEX, ctx->close_ref);
        if (ctx->end_ref != LUA_NOREF) luaL_unref(ctx->L, LUA_REGISTRYINDEX, ctx->end_ref);
    }
    ctx->turn_ref = LUA_NOREF;
    ctx->close_ref = LUA_NOREF;
    ctx->end_ref = LUA_NOREF;
}

static void text_view_ctx_release(text_view_ctx_t * ctx) {
    text_view_ctx_unref(ctx);
    ctx->live = false;
    ctx->L = NULL;
    ctx->guarded_call = NULL;
    ctx->owner_is_aborted = NULL;
}

/* plugin_call()'s aborted-state return does not pop the function or its
 * arguments, and Lua pushes do not grow a frozen stack. Check before any
 * Lua API access. The slot stays live: the view and its queued close still
 * hold this pointer, and releasing it would let a new reader reuse the slot
 * before that close runs. */
static bool text_view_ctx_prepare(text_view_ctx_t * ctx) {
    if (!ctx || !ctx->live || !ctx->L) return false;
    return !ctx->owner_is_aborted(ctx->L);
}

static void text_view_turn_trampoline(int page, int pages, size_t byte_offset, void * user) {
    text_view_ctx_t * ctx = user;
    if (!text_view_ctx_prepare(ctx) || ctx->turn_ref == LUA_NOREF) return;

    lua_State * L = ctx->L;
    plugin_text_view_owner_is_aborted_fn owner_is_aborted = ctx->owner_is_aborted; /* the callback may release ctx */
    lua_rawgeti(L, LUA_REGISTRYINDEX, ctx->turn_ref);
    lua_pushinteger(L, page);
    lua_pushinteger(L, pages);
    lua_pushinteger(L, (lua_Integer) byte_offset);
    if (ctx->guarded_call(L, 3, 0, 0) != LUA_OK && !owner_is_aborted(L)) {
        const char * err = lua_tostring(L, -1);
        fprintf(stderr, "[plugins] show_text_view on_turn error: %s\n", err ? err : "unknown error");
        lua_pop(L, 1);
    }
}

static void text_view_end_trampoline(int direction, void * user) {
    text_view_ctx_t * ctx = user;
    if (!text_view_ctx_prepare(ctx) || ctx->end_ref == LUA_NOREF) return;

    /* The callback may replace the view, which swaps this context's refs;
     * the function being run stays alive on the Lua stack. Nothing here
     * touches the context after the call. */
    lua_State * L = ctx->L;
    plugin_text_view_guarded_call_fn guarded_call = ctx->guarded_call;
    plugin_text_view_owner_is_aborted_fn owner_is_aborted = ctx->owner_is_aborted;
    lua_rawgeti(L, LUA_REGISTRYINDEX, ctx->end_ref);
    lua_pushinteger(L, direction);
    if (guarded_call(L, 1, 0, 0) != LUA_OK && !owner_is_aborted(L)) {
        const char * err = lua_tostring(L, -1);
        fprintf(stderr, "[plugins] show_text_view on_end error: %s\n", err ? err : "unknown error");
        lua_pop(L, 1);
    }
}

/* Always installed for a view with a context, so the context is released
 * even when the plugin passed no on_close. */
static void text_view_close_trampoline(int page, size_t byte_offset, void * user) {
    text_view_ctx_t * ctx = user;
    if (!ctx || !ctx->live) return;

    /* Retire the slot after this delivery even when the plugin was aborted.
     * The callback is skipped; the slot is not reusable until then. */
    if (text_view_ctx_prepare(ctx) && ctx->close_ref != LUA_NOREF) {
        lua_State * L = ctx->L;
        lua_rawgeti(L, LUA_REGISTRYINDEX, ctx->close_ref);
        lua_pushinteger(L, page);
        lua_pushinteger(L, (lua_Integer) byte_offset);
        if (ctx->guarded_call(L, 2, 0, 0) != LUA_OK && !ctx->owner_is_aborted(L)) {
            const char * err = lua_tostring(L, -1);
            fprintf(stderr, "[plugins] show_text_view on_close error: %s\n", err ? err : "unknown error");
            lua_pop(L, 1);
        }
    }
    text_view_ctx_release(ctx);
}

typedef struct {
    bool has_turn;
    bool has_close;
    bool has_end;
    int turn_ref;
    int close_ref;
    int end_ref;
} text_view_refs_t;

/* Stack: lightuserdata, on_turn, on_close and on_end, each a function or
 * nil. Refs the functions already validated above; a later __index on the
 * options table is not read. */
static int text_view_store_refs(lua_State * L) {
    text_view_refs_t * refs = lua_touserdata(L, 1);
    if (refs->has_turn) {
        lua_pushvalue(L, 2);
        refs->turn_ref = luaL_ref(L, LUA_REGISTRYINDEX);
    }
    if (refs->has_close) {
        lua_pushvalue(L, 3);
        refs->close_ref = luaL_ref(L, LUA_REGISTRYINDEX);
    }
    if (refs->has_end) {
        lua_pushvalue(L, 4);
        refs->end_ref = luaL_ref(L, LUA_REGISTRYINDEX);
    }
    return 0;
}

static void text_view_refs_unref(lua_State * L, const text_view_refs_t * refs) {
    if (refs->turn_ref != LUA_NOREF) luaL_unref(L, LUA_REGISTRYINDEX, refs->turn_ref);
    if (refs->close_ref != LUA_NOREF) luaL_unref(L, LUA_REGISTRYINDEX, refs->close_ref);
    if (refs->end_ref != LUA_NOREF) luaL_unref(L, LUA_REGISTRYINDEX, refs->end_ref);
}

/* The context of the open view when main_L opened it, else NULL. A view
 * always carries a context; anything else (the file manager's) is foreign. */
static text_view_ctx_t * text_view_ctx_owned_by(lua_State * main_L) {
    void * user = gui_text_view_user();
    for (int i = 0; i < TEXT_VIEW_CTX_MAX; i++) {
        if (user == &text_view_ctxs[i] && text_view_ctxs[i].live && text_view_ctxs[i].L == main_L)
            return &text_view_ctxs[i];
    }
    return NULL;
}

/* Reads options.<field> as a 0xRRGGBB integer. */
static uint32_t text_view_color_field(lua_State * L, const char * field) {
    lua_Integer value = luaL_checkinteger(L, -1);
    if (value < 0 || value > 0xFFFFFF)
        luaL_error(L, "plugin.show_text_view: colors.%s must be 0xRRGGBB", field);
    return (uint32_t) value;
}

/* The options table of show_text_view. The strings and callbacks stay on the
 * Lua stack until the view has copied them; the *_index fields say where the
 * callbacks are, 0 when absent. */
typedef struct {
    gui_text_view_opts view;
    const char * image_paths[GUI_TEXT_VIEW_MAX_IMAGES];
    bool replace;
    int turn_index;
    int close_index;
    int end_index;
} text_view_options_t;

static void read_position_options(lua_State * L, gui_text_view_opts * view) {
    lua_getfield(L, 3, "page");
    if (lua_isnumber(L, -1)) {
        view->has_page = true;
        view->page = (int) lua_tointeger(L, -1);
    }
    lua_pop(L, 1);

    lua_getfield(L, 3, "offset");
    if (lua_isnumber(L, -1)) {
        lua_Integer offset = lua_tointeger(L, -1);
        view->has_offset = true;
        view->offset = offset < 0 ? 0 : (size_t) offset;
    }
    lua_pop(L, 1);
}

static void read_text_size_option(lua_State * L, gui_text_view_opts * view) {
    lua_getfield(L, 3, "text_size");
    if (lua_isnil(L, -1)) {
        lua_pop(L, 1);
        return;
    }
    const char * size = lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : NULL;
    if (!size || (strcmp(size, "small") != 0 && strcmp(size, "medium") != 0 && strcmp(size, "large") != 0))
        luaL_error(L, "plugin.show_text_view: text_size must be \"small\", \"medium\" or \"large\"");
    view->text_size = size;
}

static void read_color_options(lua_State * L, gui_text_view_opts * view) {
    lua_getfield(L, 3, "colors");
    if (!lua_isnil(L, -1)) {
        if (!lua_istable(L, -1)) luaL_error(L, "plugin.show_text_view: colors must be a table");
        lua_getfield(L, -1, "background");
        if (!lua_isnil(L, -1)) {
            view->has_background = true;
            view->background = text_view_color_field(L, "background");
        }
        lua_pop(L, 1);
        lua_getfield(L, -1, "text");
        if (!lua_isnil(L, -1)) {
            view->has_text_color = true;
            view->text_color = text_view_color_field(L, "text");
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
}

/* Picture files for the "<ESC>n<ESC>" markers, see gui_text_view.h. */
static void read_image_options(lua_State * L, text_view_options_t * options) {
    lua_getfield(L, 3, "images");
    if (lua_isnil(L, -1)) {
        lua_pop(L, 1);
        return;
    }
    if (!lua_istable(L, -1)) luaL_error(L, "plugin.show_text_view: images must be a list of paths");
    lua_Integer count = luaL_len(L, -1);
    if (count < 0 || count > GUI_TEXT_VIEW_MAX_IMAGES)
        luaL_error(L, "plugin.show_text_view: at most %d images", GUI_TEXT_VIEW_MAX_IMAGES);
    for (lua_Integer i = 1; i <= count; i++) {
        lua_rawgeti(L, -1, i);
        size_t len = 0;
        const char * path = lua_type(L, -1) == LUA_TSTRING ? lua_tolstring(L, -1, &len) : NULL;
        if (!path || len == 0 || len >= 512 || strlen(path) != len)
            luaL_error(L, "plugin.show_text_view: images[%d] must be a path", (int) i);
        options->image_paths[i - 1] = path;
        lua_pop(L, 1);
    }
    options->view.images = options->image_paths;
    options->view.image_count = (int) count;
}

/* Leaves the callback on the stack and returns its index, or 0 when absent. */
static int read_callback_option(lua_State * L, const char * field) {
    lua_getfield(L, 3, field);
    if (lua_isnil(L, -1)) {
        lua_pop(L, 1);
        return 0;
    }
    if (!lua_isfunction(L, -1)) luaL_error(L, "plugin.show_text_view: %s must be a function", field);
    return lua_gettop(L);
}

static void read_text_view_options(lua_State * L, text_view_options_t * options) {
    memset(options, 0, sizeof(*options));
    if (lua_isnoneornil(L, 3)) return;
    if (!lua_istable(L, 3)) luaL_error(L, "plugin.show_text_view: options must be a table");
    read_position_options(L, &options->view);
    read_text_size_option(L, &options->view);
    read_color_options(L, &options->view);
    lua_getfield(L, 3, "replace");
    options->replace = lua_toboolean(L, -1);
    lua_pop(L, 1);
    read_image_options(L, options);
    options->turn_index = read_callback_option(L, "on_turn");
    options->close_index = read_callback_option(L, "on_close");
    options->end_index = read_callback_option(L, "on_end");
    if (options->end_index) options->view.on_end = text_view_end_trampoline;
}

static text_view_ctx_t * free_text_view_ctx(void) {
    for (int i = 0; i < TEXT_VIEW_CTX_MAX; i++)
        if (!text_view_ctxs[i].live) return &text_view_ctxs[i];
    return NULL;
}

static int text_view_refused(lua_State * L, const char * reason) {
    lua_pushboolean(L, false);
    lua_pushstring(L, reason);
    return 2;
}

static void push_callback_or_nil(lua_State * L, int index) {
    if (index) lua_pushvalue(L, index);
    else lua_pushnil(L);
}

int plugin_text_view_bindings_show(lua_State * L,
                                   plugin_text_view_guarded_call_fn guarded_call,
                                   plugin_text_view_owner_is_aborted_fn owner_is_aborted) {
    const char * title = luaL_checkstring(L, 1);
    size_t text_len = 0;
    const char * text = luaL_checklstring(L, 2, &text_len);
    text_view_options_t options;
    read_text_view_options(L, &options);

    lua_State * main_L = plugin_lua_main_state(L);
    text_view_ctx_t * ctx;
    if (options.replace) {
        ctx = text_view_ctx_owned_by(main_L);
        if (!ctx) return text_view_refused(L, "not open");
    } else {
        ctx = gui_text_view_is_open() ? NULL : free_text_view_ctx();
        if (!ctx) return text_view_refused(L, "busy");
    }

    /* Slot stays free until the refs exist. A Lua error while storing
     * them must not consume a context. */
    if (!lua_checkstack(L, 5)) return luaL_error(L, "stack overflow");
    text_view_refs_t refs = { options.turn_index != 0, options.close_index != 0, options.end_index != 0,
                              LUA_NOREF, LUA_NOREF, LUA_NOREF };
    lua_pushcfunction(L, text_view_store_refs);
    lua_pushlightuserdata(L, &refs);
    push_callback_or_nil(L, options.turn_index);
    push_callback_or_nil(L, options.close_index);
    push_callback_or_nil(L, options.end_index);
    if (lua_pcall(L, 4, 0, 0) != LUA_OK) {
        text_view_refs_unref(L, &refs);
        return lua_error(L);
    }

    bool ok;
    if (options.replace) {
        /* The old content's callbacks are dropped, not called. */
        ok = gui_text_view_replace(title, text, text_len, &options.view,
                                   options.turn_index ? text_view_turn_trampoline : NULL,
                                   text_view_close_trampoline, ctx);
        if (ok) text_view_ctx_unref(ctx);
    } else {
        ctx->L = main_L;
        ctx->guarded_call = guarded_call;
        ctx->owner_is_aborted = owner_is_aborted;
        ctx->turn_ref = ctx->close_ref = ctx->end_ref = LUA_NOREF;
        ctx->live = true;
        ok = gui_text_view_show(title, text, text_len, &options.view,
                                options.turn_index ? text_view_turn_trampoline : NULL,
                                text_view_close_trampoline, ctx);
    }
    if (!ok) {
        text_view_refs_unref(L, &refs);
        if (!options.replace) text_view_ctx_release(ctx);
        return text_view_refused(L, "unavailable");
    }
    ctx->turn_ref = refs.turn_ref;
    ctx->close_ref = refs.close_ref;
    ctx->end_ref = refs.end_ref;

    lua_pushboolean(L, true);
    return 1;
}

void plugin_text_view_bindings_clear_owner(lua_State * main_owner, bool aborted) {
    for (int i = 0; i < TEXT_VIEW_CTX_MAX; i++) {
        text_view_ctx_t * ctx = &text_view_ctxs[i];
        if (!ctx->live || !ctx->L || ctx->L != main_owner) continue;
        if (!aborted) {
            if (ctx->turn_ref != LUA_NOREF) luaL_unref(ctx->L, LUA_REGISTRYINDEX, ctx->turn_ref);
            if (ctx->close_ref != LUA_NOREF) luaL_unref(ctx->L, LUA_REGISTRYINDEX, ctx->close_ref);
            if (ctx->end_ref != LUA_NOREF) luaL_unref(ctx->L, LUA_REGISTRYINDEX, ctx->end_ref);
        }
        /* The GUI still owns user until its queued close trampoline runs. */
        ctx->L = NULL;
        ctx->turn_ref = LUA_NOREF;
        ctx->close_ref = LUA_NOREF;
        ctx->end_ref = LUA_NOREF;
    }
}

void plugin_text_view_bindings_clear_all(void) {
    for (int i = 0; i < TEXT_VIEW_CTX_MAX; i++) {
        if (text_view_ctxs[i].live) text_view_ctx_release(&text_view_ctxs[i]);
    }
}
