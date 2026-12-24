#include "html_blocks.h"
#include "../../text/utf8_util.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

typedef enum {
    DROP_NONE = 0,
    DROP_SCRIPT,
    DROP_STYLE,
    DROP_HEAD
} drop_kind_t;

typedef enum {
    BLOCK_NONE = 0,
    BLOCK_P,
    BLOCK_H
} cur_block_kind_t;

typedef struct {
    html_blocks * out;
    size_t capacity, total_text_bytes, scratch_len;
    char * scratch;
    cur_block_kind_t cur_kind;
    int cur_level;
    bool in_block;
} text_ctx;

const char * html_status_reason(html_status status) {
    switch (status) {
        case HTML_OK: return "ok";
        case HTML_ERR_ARGS: return "bad_args";
        case HTML_ERR_TOO_LARGE: return "input_too_large";
        case HTML_ERR_NOMEM: return "nomem";
        default: return "bad_args";
    }
}

void html_blocks_free(html_blocks * out) {
    if (!out) return;
    if (out->blocks) {
        for (size_t i = 0; i < out->count; i++) {
            free(out->blocks[i].text);
            free(out->blocks[i].alt);
        }
        free(out->blocks);
    }
    memset(out, 0, sizeof(*out));
}

static char * alloc_empty_string(void) {
    char * s = (char *) malloc(1);
    if (s) {
        s[0] = '\0';
    }
    return s;
}

/* Bounds check: total emitted + current scratch + needed <= HTML_MAX_TEXT_BYTES */
static inline bool check_text_cap(size_t total, size_t scratch, size_t add) {
    if (total > HTML_MAX_TEXT_BYTES) return false;
    size_t rem = HTML_MAX_TEXT_BYTES - total;
    if (scratch > rem) return false;
    rem -= scratch;
    return add <= rem;
}

/* Bounds check: attribute value copy <= 64 KiB */
static inline bool check_attr_cap(size_t cur, size_t add) {
    if (cur >= 65536u) return false;
    return add <= (65536u - cur);
}

static bool add_block(html_blocks * out, size_t * capacity, const char * kind, int level, char * text, char * alt) {
    /* Hard cap at HTML_MAX_BLOCKS blocks */
    if (out->count >= HTML_MAX_BLOCKS) {
        free(text);
        free(alt);
        out->truncated = true;
        return true;
    }
    if (out->count == *capacity) {
        size_t new_cap = (*capacity == 0) ? 16u : (*capacity * 2u);
        if (new_cap > HTML_MAX_BLOCKS) {
            new_cap = HTML_MAX_BLOCKS;
        }
        html_block * new_blocks = (html_block *) realloc(out->blocks, new_cap * sizeof(html_block));
        if (!new_blocks) {
            free(text);
            free(alt);
            return false;
        }
        out->blocks = new_blocks;
        *capacity = new_cap;
    }
    out->blocks[out->count].kind = kind;
    out->blocks[out->count].level = level;
    out->blocks[out->count].text = text;
    out->blocks[out->count].alt = alt;
    out->count++;
    return true;
}

static bool flush_text_block(html_blocks * out, size_t * capacity, size_t * total_text_bytes,
                             cur_block_kind_t cur_kind, int cur_level,
                             char * scratch, size_t * scratch_len, bool * in_block) {
    if (!*in_block) {
        return true;
    }
    /* Drop one trailing space if present */
    if (*scratch_len > 0 && scratch[*scratch_len - 1] == ' ') {
        (*scratch_len)--;
    }
    /* Empty text blocks are not emitted */
    if (*scratch_len == 0) {
        *in_block = false;
        return true;
    }
    if (out->count >= HTML_MAX_BLOCKS) {
        out->truncated = true;
        *scratch_len = 0;
        *in_block = false;
        return true;
    }

    char * text_copy = (char *) malloc(*scratch_len + 1);
    if (!text_copy) {
        return false;
    }
    memcpy(text_copy, scratch, *scratch_len);
    text_copy[*scratch_len] = '\0';
    utf8_sanitize(text_copy);

    const char * kind = (cur_kind == BLOCK_H) ? "h" : "p";
    int level = (cur_kind == BLOCK_H) ? cur_level : 0;

    if (!add_block(out, capacity, kind, level, text_copy, NULL)) {
        return false;
    }

    *total_text_bytes += *scratch_len;
    *scratch_len = 0;
    *in_block = false;
    return true;
}

static bool text_flush(text_ctx * t) {
    return flush_text_block(t->out, &t->capacity, &t->total_text_bytes, t->cur_kind,
                            t->cur_level, t->scratch, &t->scratch_len, &t->in_block);
}

static void text_open_p(text_ctx * t) {
    if (!t->in_block) {
        t->cur_kind = BLOCK_P;
        t->cur_level = 0;
        t->in_block = true;
        t->scratch_len = 0;
    }
}

static bool text_emit_bytes(text_ctx * t, const void * b, size_t n) {
    text_open_p(t);
    if (!check_text_cap(t->total_text_bytes, t->scratch_len, n)) return false;
    memcpy(t->scratch + t->scratch_len, b, n);
    t->scratch_len += n;
    return true;
}

static bool text_emit_space(text_ctx * t) {
    if (t->in_block && t->scratch_len > 0 && t->scratch[t->scratch_len - 1] != ' ' &&
        t->scratch[t->scratch_len - 1] != '\n') {
        return text_emit_bytes(t, " ", 1);
    }
    return true;
}

static bool text_emit_byte(text_ctx * t, unsigned char c) {
    if (c == 0) c = '?';
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f') {
        return text_emit_space(t);
    }
    return text_emit_bytes(t, &c, 1);
}

/* Skip until unquoted '>' or EOF */
/* Returns true when the tag ended with "/>". */
static bool skip_to_unquoted_gt(const unsigned char ** pptr, size_t * prem) {
    const unsigned char * p = *pptr;
    size_t r = *prem;
    char quote = 0;
    char prev = 0;
    bool self_closing = false;
    while (r > 0) {
        char c = (char)*p++;
        r--;
        if (quote != 0) {
            if (c == quote) {
                quote = 0;
            }
        } else {
            if (c == '"' || c == '\'') {
                quote = c;
            } else if (c == '>') {
                self_closing = (prev == '/');
                break;
            }
        }
        prev = c;
    }
    *pptr = p;
    *prem = r;
    return self_closing;
}

/* Caller has consumed "<!--". Stops after "-->" or at EOF. */
static void skip_comment_end(const unsigned char ** pptr, size_t * prem) {
    const unsigned char * ptr = *pptr;
    size_t rem = *prem;
    while (rem > 0) {
        if (rem >= 3 && ptr[0] == '-' && ptr[1] == '-' && ptr[2] == '>') {
            ptr += 3;
            rem -= 3;
            break;
        }
        ptr++;
        rem--;
    }
    *pptr = ptr;
    *prem = rem;
}

/* Caller has consumed "<?". Stops after "?>" or at EOF. */
static void skip_pi_end(const unsigned char ** pptr, size_t * prem) {
    const unsigned char * ptr = *pptr;
    size_t rem = *prem;
    while (rem > 0) {
        if (rem >= 2 && ptr[0] == '?' && ptr[1] == '>') {
            ptr += 2;
            rem -= 2;
            break;
        }
        ptr++;
        rem--;
    }
    *pptr = ptr;
    *prem = rem;
}

/* Reads a tag name into name (max 16 chars + NUL).
 * Preserves whole overlong consumption, ASCII lowercase, all delimiters and NUL termination.
 * Returns true if the tag name was truncated / overflowed 16 chars. */
static bool read_tag_name(const unsigned char ** pptr, size_t * prem, char name[17]) {
    const unsigned char * ptr = *pptr;
    size_t rem = *prem;
    size_t name_len = 0;
    bool name_overflow = false;
    while (rem > 0) {
        unsigned char c = *ptr;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '/' || c == '>') {
            break;
        }
        if (name_len < 16) {
            name[name_len++] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : (char)c;
        } else {
            name_overflow = true;
        }
        ptr++;
        rem--;
    }
    name[name_len] = '\0';
    *pptr = ptr;
    *prem = rem;
    return name_overflow;
}

/* Caller has consumed "<![CDATA[". Stops after "]]>" or at EOF. */
static void skip_until_cdata_end(const unsigned char ** pptr, size_t * prem) {
    const unsigned char * ptr = *pptr;
    size_t rem = *prem;
    while (rem > 0) {
        if (rem >= 3 && ptr[0] == ']' && ptr[1] == ']' && ptr[2] == '>') {
            ptr += 3;
            rem -= 3;
            break;
        }
        ptr++;
        rem--;
    }
    *pptr = ptr;
    *prem = rem;
}

/* script and style bodies are raw text. The matching end tag ends the body;
 * other '<' bytes, including comparisons, are not markup. A CDATA section
 * is markup, so an end tag inside it does not end the body. */
static void skip_rawtext_until_end(const unsigned char ** pptr, size_t * prem, const char * name) {
    const unsigned char * ptr = *pptr;
    size_t rem = *prem;
    size_t name_len = strlen(name);
    while (rem > 0) {
        if (rem >= 9 && strncasecmp((const char *)ptr, "<![CDATA[", 9) == 0) {
            ptr += 9;
            rem -= 9;
            skip_until_cdata_end(&ptr, &rem);
            continue;
        }
        if (rem >= name_len + 3 && ptr[0] == '<' && ptr[1] == '/') {
            if (strncasecmp((const char *)(ptr + 2), name, name_len) == 0) {
                unsigned char end = ptr[2 + name_len];
                if (end == ' ' || end == '\t' || end == '\n' || end == '\r' ||
                    end == '\f' || end == '/' || end == '>') {
                    ptr += 2 + name_len;
                    rem -= 2 + name_len;
                    *pptr = ptr;
                    *prem = rem;
                    skip_to_unquoted_gt(pptr, prem);
                    return;
                }
            }
        }
        ptr++;
        rem--;
    }
    *pptr = ptr;
    *prem = rem;
}

static void encode_codepoint(uint32_t cp, uint8_t out_buf[4], size_t * out_len, bool * is_space) {
    *is_space = false;
    if (cp == 0 || (cp >= 0xD800u && cp <= 0xDFFFu) || cp > 0x10FFFFu) {
        out_buf[0] = '?';
        *out_len = 1;
        return;
    }
    if (cp == 0x20u || cp == 0x09u || cp == 0x0Au || cp == 0x0Du || cp == 0x0Cu) {
        out_buf[0] = ' ';
        *out_len = 1;
        *is_space = true;
        return;
    }
    if (cp <= 0x7Fu) {
        out_buf[0] = (uint8_t)cp;
        *out_len = 1;
        return;
    }
    if (cp <= 0x7FFu) {
        out_buf[0] = (uint8_t)(0xC0u | (cp >> 6));
        out_buf[1] = (uint8_t)(0x80u | (cp & 0x3Fu));
        *out_len = 2;
        return;
    }
    if (cp <= 0xFFFFu) {
        out_buf[0] = (uint8_t)(0xE0u | (cp >> 12));
        out_buf[1] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        out_buf[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
        *out_len = 3;
        return;
    }
    out_buf[0] = (uint8_t)(0xF0u | (cp >> 18));
    out_buf[1] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
    out_buf[2] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
    out_buf[3] = (uint8_t)(0x80u | (cp & 0x3Fu));
    *out_len = 4;
}

static size_t decode_entity(const unsigned char * ptr, size_t rem,
                            uint8_t out_buf[4], size_t * out_len, bool * is_space) {
    *is_space = false;
    if (rem < 2 || ptr[0] != '&') return 0;

    if (rem >= 5 && memcmp(ptr, "&amp;", 5) == 0) {
        out_buf[0] = '&'; *out_len = 1; return 5;
    }
    if (rem >= 4 && memcmp(ptr, "&lt;", 4) == 0) {
        out_buf[0] = '<'; *out_len = 1; return 4;
    }
    if (rem >= 4 && memcmp(ptr, "&gt;", 4) == 0) {
        out_buf[0] = '>'; *out_len = 1; return 4;
    }
    if (rem >= 6 && memcmp(ptr, "&quot;", 6) == 0) {
        out_buf[0] = '"'; *out_len = 1; return 6;
    }
    if (rem >= 6 && memcmp(ptr, "&apos;", 6) == 0) {
        out_buf[0] = '\''; *out_len = 1; return 6;
    }
    if (rem >= 6 && memcmp(ptr, "&nbsp;", 6) == 0) {
        out_buf[0] = ' '; *out_len = 1; *is_space = true; return 6;
    }
    if (rem >= 7 && memcmp(ptr, "&mdash;", 7) == 0) {
        out_buf[0] = 0xE2; out_buf[1] = 0x80; out_buf[2] = 0x94; *out_len = 3; return 7;
    }
    if (rem >= 7 && memcmp(ptr, "&ndash;", 7) == 0) {
        out_buf[0] = 0xE2; out_buf[1] = 0x80; out_buf[2] = 0x93; *out_len = 3; return 7;
    }
    if (rem >= 8 && memcmp(ptr, "&hellip;", 8) == 0) {
        out_buf[0] = 0xE2; out_buf[1] = 0x80; out_buf[2] = 0xA6; *out_len = 3; return 8;
    }
    if (rem >= 7 && memcmp(ptr, "&lsquo;", 7) == 0) {
        out_buf[0] = 0xE2; out_buf[1] = 0x80; out_buf[2] = 0x98; *out_len = 3; return 7;
    }
    if (rem >= 7 && memcmp(ptr, "&rsquo;", 7) == 0) {
        out_buf[0] = 0xE2; out_buf[1] = 0x80; out_buf[2] = 0x99; *out_len = 3; return 7;
    }
    if (rem >= 7 && memcmp(ptr, "&ldquo;", 7) == 0) {
        out_buf[0] = 0xE2; out_buf[1] = 0x80; out_buf[2] = 0x9C; *out_len = 3; return 7;
    }
    if (rem >= 7 && memcmp(ptr, "&rdquo;", 7) == 0) {
        out_buf[0] = 0xE2; out_buf[1] = 0x80; out_buf[2] = 0x9D; *out_len = 3; return 7;
    }

    if (ptr[1] == '#') {
        if (rem >= 4 && (ptr[2] == 'x' || ptr[2] == 'X')) {
            size_t k = 3;
            while (k < rem && k <= 12 && ptr[k] != ';') {
                k++;
            }
            if (k < rem && ptr[k] == ';' && k > 3) {
                uint32_t cp = 0;
                bool ok = true;
                for (size_t i = 3; i < k; i++) {
                    unsigned char hc = ptr[i];
                    uint32_t v;
                    if (hc >= '0' && hc <= '9') v = (uint32_t)(hc - '0');
                    else if (hc >= 'a' && hc <= 'f') v = (uint32_t)(hc - 'a' + 10);
                    else if (hc >= 'A' && hc <= 'F') v = (uint32_t)(hc - 'A' + 10);
                    else { ok = false; break; }
                    if (cp > (UINT32_MAX - v) / 16u) {
                        cp = UINT32_MAX;
                    } else {
                        cp = (cp * 16u) + v;
                    }
                }
                if (ok) {
                    encode_codepoint(cp, out_buf, out_len, is_space);
                    return k + 1;
                }
            }
        } else if (rem >= 3) {
            size_t k = 2;
            while (k < rem && k <= 12 && ptr[k] != ';') {
                k++;
            }
            if (k < rem && ptr[k] == ';' && k > 2) {
                uint32_t cp = 0;
                bool ok = true;
                for (size_t i = 2; i < k; i++) {
                    unsigned char dc = ptr[i];
                    if (dc < '0' || dc > '9') { ok = false; break; }
                    uint32_t v = (uint32_t)(dc - '0');
                    if (cp > (UINT32_MAX - v) / 10u) {
                        cp = UINT32_MAX;
                    } else {
                        cp = (cp * 10u) + v;
                    }
                }
                if (ok) {
                    encode_codepoint(cp, out_buf, out_len, is_space);
                    return k + 1;
                }
            }
        }
    }

    return 0;
}

static bool is_html_space(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

static void skip_spaces(const unsigned char ** pptr, size_t * prem) {
    while (*prem > 0 && is_html_space(**pptr)) {
        (*pptr)++; (*prem)--;
    }
}

/* Keeps the first 16 characters, in lower case. */
static void read_attr_name(const unsigned char ** pptr, size_t * prem, char attr_name[17]) {
    const unsigned char * ptr = *pptr;
    size_t rem = *prem;
    size_t attr_len = 0;
    while (rem > 0) {
        unsigned char c = *ptr;
        if (c == '=' || c == '>' || c == '/' || is_html_space(c)) {
            break;
        }
        if (attr_len < 16) {
            attr_name[attr_len++] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : (char)c;
        }
        ptr++; rem--;
    }
    attr_name[attr_len] = '\0';
    *pptr = ptr;
    *prem = rem;
}

/* Reads a value, quoted or not, into scratch and returns its length.
 * Without `truncated` the value is only skipped. */
static size_t read_attr_value(const unsigned char ** pptr, size_t * prem, size_t total_text_bytes,
                              char * scratch, bool * truncated) {
    const unsigned char * ptr = *pptr;
    size_t rem = *prem;
    size_t val_len = 0;
    char quote = 0;
    if (rem > 0 && (*ptr == '"' || *ptr == '\'')) {
        quote = (char)*ptr;
        ptr++; rem--;
    }
    while (rem > 0) {
        if (quote != 0) {
            if ((char)*ptr == quote) {
                ptr++; rem--;
                break;
            }
        } else {
            if (*ptr == '>' || is_html_space(*ptr)) {
                break;
            }
        }

        if (truncated) {
            if (*ptr == '&') {
                uint8_t ebuf[4];
                size_t elen = 0;
                bool is_sp = false;
                size_t cons = decode_entity(ptr, rem, ebuf, &elen, &is_sp);
                if (cons > 0) {
                    if (check_attr_cap(val_len, elen) && check_text_cap(total_text_bytes, val_len, elen)) {
                        memcpy(scratch + val_len, ebuf, elen);
                        val_len += elen;
                    } else {
                        *truncated = true;
                    }
                    ptr += cons; rem -= cons;
                    continue;
                }
            }
            unsigned char rc = *ptr++; rem--;
            if (rc == 0) rc = '?';
            if (check_attr_cap(val_len, 1) && check_text_cap(total_text_bytes, val_len, 1)) {
                scratch[val_len++] = (char)rc;
            } else {
                *truncated = true;
            }
        } else {
            ptr++; rem--;
        }
    }
    *pptr = ptr;
    *prem = rem;
    return val_len;
}

static bool parse_img_tag(const unsigned char ** pptr, size_t * prem,
                          html_blocks * out, size_t * capacity, size_t * total_text_bytes,
                          char * scratch) {
    const unsigned char * ptr = *pptr;
    size_t rem = *prem;

    char * img_src = NULL;
    char * img_alt = NULL;
    bool src_truncated = false;
    bool alt_truncated = false;

    while (rem > 0) {
        skip_spaces(&ptr, &rem);
        if (rem == 0) break;
        if (*ptr == '>') {
            ptr++; rem--;
            break;
        }
        if (*ptr == '/') {
            ptr++; rem--;
            continue;
        }

        char attr_name[17];
        read_attr_name(&ptr, &rem, attr_name);
        skip_spaces(&ptr, &rem);

        bool has_val = false;
        if (rem > 0 && *ptr == '=') {
            ptr++; rem--;
            has_val = true;
            skip_spaces(&ptr, &rem);
        }

        /* SVG <image> (EPUB cover pages) names its picture with href or xlink:href. */
        bool store_src = img_src == NULL && (strcmp(attr_name, "src") == 0 || strcmp(attr_name, "href") == 0 ||
                                             strcmp(attr_name, "xlink:href") == 0);
        bool store_alt = (strcmp(attr_name, "alt") == 0 && img_alt == NULL);

        if (has_val) {
            bool * truncated = !(store_src || store_alt) ? NULL : store_src ? &src_truncated : &alt_truncated;
            size_t val_len = read_attr_value(&ptr, &rem, *total_text_bytes, scratch, truncated);

            if (store_src || store_alt) {
                char * value = (char *) malloc(val_len + 1);
                if (!value) goto nomem;
                memcpy(value, scratch, val_len);
                value[val_len] = '\0';
                utf8_sanitize(value);
                *total_text_bytes += val_len;
                if (store_src) img_src = value;
                else img_alt = value;
            }
        }
    }

    if (!img_src) {
        img_src = alloc_empty_string();
        if (!img_src) goto nomem;
    }
    if (!img_alt) {
        img_alt = alloc_empty_string();
        if (!img_alt) {
            free(img_src);
            img_src = NULL;
            goto nomem;
        }
    }

    if (src_truncated || alt_truncated) {
        out->truncated = true;
    }

    if (!add_block(out, capacity, "img", 0, img_src, img_alt)) {
        img_src = NULL;
        img_alt = NULL;
        goto nomem;
    }

    *pptr = ptr;
    *prem = rem;
    return true;

nomem:
    free(img_src);
    free(img_alt);
    *pptr = ptr;
    *prem = rem;
    return false;
}

/* What the parser is reading and where it is. */
typedef struct {
    text_ctx t;
    const unsigned char * ptr;
    size_t rem;
    drop_kind_t drop_kind; /* region whose text is not shown */
    uint32_t drop_depth;   /* 0 outside such a region */
} html_parser;

static void advance(html_parser * p, size_t n) {
    p->ptr += n;
    p->rem -= n;
}

/* The text limit was reached: keep what there is and stop reading. */
static void stop_truncated(html_parser * p) {
    p->t.out->truncated = true;
    advance(p, p->rem);
}

static bool starts_with(const html_parser * p, const char * text) {
    size_t len = strlen(text);
    return p->rem >= len && strncasecmp((const char *) p->ptr, text, len) == 0;
}

static bool is_ascii_letter(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static bool is_heading(const char * name) {
    return name[0] == 'h' && name[1] >= '1' && name[1] <= '6' && name[2] == '\0';
}

static bool is_text_block(const char * name) {
    return strcmp(name, "p") == 0 || strcmp(name, "div") == 0 ||
           strcmp(name, "li") == 0 || strcmp(name, "blockquote") == 0;
}

/* Skips a comment, processing instruction or declaration. CDATA is not one of them. */
static bool skip_markup_declaration(html_parser * p) {
    if (starts_with(p, "<!--")) {
        advance(p, 4);
        skip_comment_end(&p->ptr, &p->rem);
    } else if (starts_with(p, "<?")) {
        advance(p, 2);
        skip_pi_end(&p->ptr, &p->rem);
    } else if (starts_with(p, "<!") && !starts_with(p, "<![CDATA[")) {
        advance(p, 2);
        skip_to_unquoted_gt(&p->ptr, &p->rem);
    } else {
        return false;
    }
    return true;
}

/* A tag inside <head>: only nested heads and raw text matter. */
static void parse_dropped_tag(html_parser * p) {
    char name[17];
    if (p->ptr[1] == '/') {
        advance(p, 2);
        bool overflow = read_tag_name(&p->ptr, &p->rem, name);
        if (!overflow && strcmp(name, "head") == 0 && --p->drop_depth == 0) p->drop_kind = DROP_NONE;
        skip_to_unquoted_gt(&p->ptr, &p->rem);
        return;
    }
    advance(p, 1);
    bool overflow = read_tag_name(&p->ptr, &p->rem, name);
    bool self_closing = skip_to_unquoted_gt(&p->ptr, &p->rem);
    if (overflow || self_closing) return;
    if (strcmp(name, "script") == 0 || strcmp(name, "style") == 0) {
        skip_rawtext_until_end(&p->ptr, &p->rem, name);
    } else if (strcmp(name, "head") == 0) {
        if (p->drop_depth >= 64u) stop_truncated(p);
        else p->drop_depth++;
    }
}

/* One step inside a region that is not shown. */
static void parse_dropped(html_parser * p) {
    if (p->drop_kind == DROP_SCRIPT || p->drop_kind == DROP_STYLE) {
        /* Raw text: a '<' in it is not markup. */
        skip_rawtext_until_end(&p->ptr, &p->rem, p->drop_kind == DROP_SCRIPT ? "script" : "style");
        p->drop_depth = 0;
        p->drop_kind = DROP_NONE;
        return;
    }
    if (skip_markup_declaration(p)) return;
    if (starts_with(p, "<![CDATA[")) {
        advance(p, 9);
        skip_until_cdata_end(&p->ptr, &p->rem);
        return;
    }
    if (p->rem >= 2 && p->ptr[0] == '<' && (p->ptr[1] == '/' || is_ascii_letter(p->ptr[1])))
        parse_dropped_tag(p);
    else
        advance(p, 1);
}

static void parse_cdata(html_parser * p) {
    advance(p, 9);
    while (p->rem > 0) {
        if (starts_with(p, "]]>")) {
            advance(p, 3);
            return;
        }
        unsigned char c = *p->ptr;
        advance(p, 1);
        if (!text_emit_byte(&p->t, c)) stop_truncated(p);
    }
}

static bool parse_end_tag(html_parser * p) {
    char name[17];
    advance(p, 2);
    bool overflow = read_tag_name(&p->ptr, &p->rem, name);
    if (!overflow && (is_text_block(name) || is_heading(name)) && !text_flush(&p->t)) return false;
    skip_to_unquoted_gt(&p->ptr, &p->rem);
    return true;
}

static drop_kind_t drop_kind_of(const char * name) {
    if (strcmp(name, "script") == 0) return DROP_SCRIPT;
    if (strcmp(name, "style") == 0) return DROP_STYLE;
    if (strcmp(name, "head") == 0) return DROP_HEAD;
    return DROP_NONE;
}

static bool parse_start_tag(html_parser * p) {
    text_ctx * t = &p->t;
    char name[17];
    advance(p, 1);
    if (read_tag_name(&p->ptr, &p->rem, name)) name[0] = '\0'; /* too long to be a known tag */

    drop_kind_t drop = drop_kind_of(name);
    if (drop != DROP_NONE) {
        if (!text_flush(t)) return false;
        if (!skip_to_unquoted_gt(&p->ptr, &p->rem)) {
            p->drop_kind = drop;
            p->drop_depth = 1;
        }
        return true;
    }
    if (strcmp(name, "img") == 0 || strcmp(name, "image") == 0)
        return text_flush(t) &&
               parse_img_tag(&p->ptr, &p->rem, t->out, &t->capacity, &t->total_text_bytes, t->scratch);

    if (is_heading(name)) {
        if (!text_flush(t)) return false;
        t->cur_kind = BLOCK_H;
        t->cur_level = name[1] - '0';
        t->in_block = true;
        t->scratch_len = 0;
    } else if (is_text_block(name)) {
        if (!text_flush(t)) return false;
        text_open_p(t);
    } else if (strcmp(name, "br") == 0) {
        text_open_p(t);
        if (t->scratch_len > 0 && t->scratch[t->scratch_len - 1] == ' ') t->scratch_len--;
        if (!text_emit_bytes(t, "\n", 1)) {
            stop_truncated(p);
            return true;
        }
    } else if (strcmp(name, "hr") == 0) {
        if (!text_flush(t)) return false;
        char * text = alloc_empty_string();
        if (!text || !add_block(t->out, &t->capacity, "hr", 0, text, NULL)) return false;
    }
    skip_to_unquoted_gt(&p->ptr, &p->rem);
    return true;
}

/* One character of text, or one entity. */
static void parse_text(html_parser * p) {
    text_ctx * t = &p->t;
    size_t used = 0;
    bool fits;
    if (*p->ptr == '&') {
        uint8_t bytes[4];
        size_t count = 0;
        bool is_space = false;
        used = decode_entity(p->ptr, p->rem, bytes, &count, &is_space);
        if (used > 0) fits = is_space ? text_emit_space(t) : text_emit_bytes(t, bytes, count);
    }
    if (used == 0) {
        used = 1;
        /* A '<' that opens no tag, as in "<3", is text. */
        fits = *p->ptr == '<' ? text_emit_bytes(t, "<", 1) : text_emit_byte(t, *p->ptr);
    }
    if (fits) advance(p, used);
    else stop_truncated(p);
}

/* One step of shown content. False only when memory runs out. */
static bool parse_shown(html_parser * p) {
    if (skip_markup_declaration(p)) return true;
    if (starts_with(p, "<![CDATA[")) {
        parse_cdata(p);
        return true;
    }
    if (p->rem >= 2 && p->ptr[0] == '<') {
        if (p->ptr[1] == '/') return parse_end_tag(p);
        if (is_ascii_letter(p->ptr[1])) return parse_start_tag(p);
    }
    parse_text(p);
    return true;
}

html_status html_to_blocks(const void * data, size_t len, html_blocks * out) {
    if (!out) return HTML_ERR_ARGS;
    memset(out, 0, sizeof(*out));
    if (len > HTML_MAX_INPUT_BYTES) return HTML_ERR_TOO_LARGE;
    if (!data && len > 0) return HTML_ERR_ARGS;
    if (len == 0) return HTML_OK;

    html_parser p = { .t = { .out = out, .cur_kind = BLOCK_NONE }, .ptr = data, .rem = len };
    p.t.scratch = (char *) malloc(HTML_MAX_TEXT_BYTES);
    if (!p.t.scratch) return HTML_ERR_NOMEM;
    if (starts_with(&p, "\xEF\xBB\xBF")) advance(&p, 3); /* UTF-8 BOM */

    bool ok = true;
    while (ok && p.rem > 0) {
        if (p.drop_depth > 0) parse_dropped(&p);
        else ok = parse_shown(&p);
    }
    ok = ok && text_flush(&p.t);
    free(p.t.scratch);
    if (!ok) {
        html_blocks_free(out);
        return HTML_ERR_NOMEM;
    }
    if (out->count == 0 && out->blocks) {
        free(out->blocks);
        out->blocks = NULL;
    }
    return HTML_OK;
}
