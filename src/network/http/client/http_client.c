#include "../../../core/time/monotonic.h"
#include "http_client.h"
#include "http_conn.h"
#include "../../../core/system/logging/debug_log.h"

#include <stdio.h>
#include <errno.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

/* The response body of a buffered request, growing up to max_size. */
typedef struct {
    uint8_t * data;
    size_t size;
    size_t capacity;
    size_t max_size;
    uint64_t deadline_ms; /* 0 = none; checked after each chunk, never in the middle of one */
    /* Set when the body passed max_size, so a chunked body without a
     * Content-Length still reports too large rather than an I/O error. */
    bool over_limit;
} body_buffer_t;

static bool body_append(body_buffer_t * body, const uint8_t * data, size_t len) {
    if (len > body->max_size || body->size > body->max_size - len) {
        body->over_limit = true;
        return false;
    }
    size_t needed = body->size + len;
    if (needed > body->capacity) {
        size_t capacity = body->capacity ? body->capacity : 4096;
        while (capacity < needed) {
            size_t next = capacity <= body->max_size / 2 ? capacity * 2 : body->max_size;
            if (next <= capacity) return false;
            capacity = next;
        }
        uint8_t * grown = realloc(body->data, capacity);
        if (!grown) return false;
        body->data = grown;
        body->capacity = capacity;
    }
    memcpy(body->data + body->size, data, len);
    body->size = needed;
    return body->deadline_ms == 0 || monotonic_ms() < body->deadline_ms;
}

/* Reads the response body per RFC 7230 -- either exactly content_length
 * bytes, or (if is_chunked) a chunked-encoding stream, terminated by a
 * zero-size chunk. Any trailing headers after the last chunk are read and
 * discarded (rarely used in practice, but must not be left on the wire /
 * misparsed as a new response). */
static bool read_body(http_conn_reader_t * r, bool is_chunked, bool has_length, uint64_t content_length, body_buffer_t * body) {
    uint8_t chunk[HTTP_CONN_READ_CHUNK];

    if (is_chunked) {
        for (;;) {
            char size_line[64];
            if (!http_conn_reader_line(r, size_line, sizeof(size_line))) return false;
            char * semi = strchr(size_line, ';');
            if (semi) *semi = '\0';
            uint64_t chunk_size = strtoull(size_line, NULL, 16);
            if (chunk_size == 0) break;

            uint64_t remaining = chunk_size;
            while (remaining > 0) {
                size_t take = remaining < sizeof(chunk) ? (size_t) remaining : sizeof(chunk);
                if (!http_conn_reader_read_exact(r, chunk, take)) return false;
                if (!body_append(body, chunk, take)) return false;
                remaining -= take;
            }

            char crlf[4];
            if (!http_conn_reader_line(r, crlf, sizeof(crlf))) return false; /* trailing CRLF after each chunk's data */
        }
        /* Trailing headers (if any) up to the final blank line. */
        char trailer[512];
        while (http_conn_reader_line(r, trailer, sizeof(trailer)) && trailer[0] != '\0') { }
        return true;
    }

    uint64_t remaining = content_length;
    while (!has_length || remaining > 0) {
        size_t take = has_length && remaining < sizeof(chunk) ? (size_t)remaining : sizeof(chunk);
        int n = http_conn_reader_read_some(r, chunk, take);
        if (n <= 0) return n == 0 && !has_length;
        if (!body_append(body, chunk, (size_t)n)) return false;
        if (has_length) remaining -= (size_t)n;
    }
    return true;
}

/* Writes exactly len bytes of data (headers or a POST body -- either way,
 * just a byte buffer to the wire), retrying short writes. */
static bool write_all(http_conn_t * conn, const uint8_t * data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int n = http_conn_write(conn, data + sent, len - sent);
        if (n <= 0) {
            DBG_LOG("http_client: conn_write failed (n=%d) after %zu/%zu bytes\n", n, sent, len);
            return false;
        }
        sent += (size_t) n;
    }
    return true;
}

static bool read_content_type(void * ctx, const char * name, char * value) {
    http_file_result_t * result = ctx;
    if (strcasecmp(name, "Content-Type") == 0) {
        /* Callers only need the bare MIME type to pick a decoder/extension. */
        char * semi = strchr(value, ';');
        if (semi) *semi = '\0';
        snprintf(result->content_type, sizeof(result->content_type), "%s", value);
    }
    return true;
}

#define HTTP_REQUEST_DEFAULT_MAX_RESPONSE (2U * 1024U * 1024U)

void http_cancel_token_init(http_cancel_token_t * tok) {
    pthread_mutex_init(&tok->mutex, NULL);
    tok->fd = -1;
    tok->secondary_fd = -1;
    tok->cancel_requested = false;
}

void http_cancel_token_destroy(http_cancel_token_t * tok) {
    pthread_mutex_destroy(&tok->mutex);
}

void http_cancel_token_cancel(http_cancel_token_t * tok) {
    if (!tok) return;
    /* Record cancellation and shutdown socket under mutex to unblock pending I/O. */
    pthread_mutex_lock(&tok->mutex);
    tok->cancel_requested = true;
    if (tok->fd >= 0) shutdown(tok->fd, SHUT_RDWR);
    if (tok->secondary_fd >= 0) shutdown(tok->secondary_fd, SHUT_RDWR);
    pthread_mutex_unlock(&tok->mutex);
}

bool http_cancel_token_is_cancelled(http_cancel_token_t * tok) {
    if (!tok) return false;
    pthread_mutex_lock(&tok->mutex);
    bool cancelled = tok->cancel_requested;
    pthread_mutex_unlock(&tok->mutex);
    return cancelled;
}

const char * http_headers_get(const http_header_t * headers, int count, const char * name) {
    for (int i = 0; i < count; i++) {
        if (strcasecmp(headers[i].name, name) == 0) return headers[i].value;
    }
    return NULL;
}

/* Validates header names to prevent header injection (RFC 7230 token grammar). */
static bool http_header_name_is_valid(const char * name) {
    if (!name || !name[0]) return false;
    for (const unsigned char * p = (const unsigned char *) name; *p; p++) {
        if (*p < 0x21 || *p == 0x7F || *p == ':') return false;
    }
    return true;
}

static bool http_header_value_is_valid(const char * value) {
    if (!value) return false;
    for (const char * p = value; *p; p++) {
        if (*p == '\r' || *p == '\n' || *p == '\0') return false;
    }
    return true;
}

/* Same CR/LF check for the URL itself -- http_conn_parse_url() copies its
 * path component verbatim into the request line with no filtering, so a
 * URL containing a raw (not percent-encoded) CR/LF could inject headers
 * the exact same way a malicious header value could. Only ever needs
 * checking against plugin-supplied input (the top-level http_request_ex()
 * entry, once) -- a redirect hop's URL comes from a server's Location
 * header, which http_conn_reader_line() already cannot return containing
 * an embedded '\n' by construction (it's the line terminator), so
 * re-validating it on every hop would be redundant. */
static bool http_url_is_valid(const char * url) {
    if (!url || !url[0]) return false;
    for (const char * p = url; *p; p++) {
        if (*p == '\r' || *p == '\n') return false;
    }
    return true;
}

/* Origin comparison for redirect handling below -- scheme + host + port,
 * matching the browser/curl notion of "same origin" closely enough for
 * deciding whether it's safe to carry Authorization/Cookie across a
 * redirect hop. Host compared case-insensitively (DNS names aren't
 * case-sensitive); port as an exact string match (both already normalized
 * to a concrete port number by http_conn_parse_url(), never empty). */
static bool http_same_origin(bool https_a, const char * host_a, const char * port_a,
                              bool https_b, const char * host_b, const char * port_b) {
    return https_a == https_b && strcasecmp(host_a, host_b) == 0 && strcmp(port_a, port_b) == 0;
}

static bool http_header_name_is_sensitive(const char * name) {
    return strcasecmp(name, "Authorization") == 0 || strcasecmp(name, "Cookie") == 0 ||
           strcasecmp(name, "Cookie2") == 0 || strcasecmp(name, "Proxy-Authorization") == 0;
}

/* The long header carries credentials, not framing: names the request
 * builder sets itself are refused, and so is a name already in headers[],
 * so no field is ever sent twice. */
static bool http_long_header_is_valid(const http_request_t * req) {
    static const char * const reserved[] = { "Host", "User-Agent", "Content-Type", "Content-Length", "Connection" };
    if (!http_header_name_is_valid(req->long_header_name) ||
        strnlen(req->long_header_value, HTTP_LONG_HEADER_VALUE_MAX) >= HTTP_LONG_HEADER_VALUE_MAX ||
        !http_header_value_is_valid(req->long_header_value))
        return false;
    for (size_t i = 0; i < sizeof(reserved) / sizeof(reserved[0]); i++) {
        if (strcasecmp(req->long_header_name, reserved[i]) == 0) return false;
    }
    return http_headers_get(req->headers, req->header_count, req->long_header_name) == NULL;
}

/* Strips sensitive credential headers (Authorization, Cookie, etc.) on
 * cross-origin redirects. */
static void http_strip_sensitive_headers(http_header_t * headers, int * header_count) {
    int out = 0;
    for (int i = 0; i < *header_count; i++) {
        if (http_header_name_is_sensitive(headers[i].name)) continue;
        if (out != i) headers[out] = headers[i];
        out++;
    }
    *header_count = out;
}

/* Applies standard redirect method/body semantics (303 -> GET, 301/302 POST -> GET). */
static void http_apply_redirect_method_semantics(http_request_t * req, int status) {
    if (status == 303 || ((status == 301 || status == 302) && req->method == HTTP_METHOD_POST)) {
        req->method = HTTP_METHOD_GET;
        req->body = NULL;
        req->body_len = 0;
    }
}

/* Clamps per-stage timeout to remaining total_timeout_ms deadline. */
static uint32_t http_effective_timeout_ms(uint32_t requested_ms, uint64_t absolute_deadline_ms) {
    if (absolute_deadline_ms == 0) return requested_ms;
    uint64_t now = monotonic_ms();
    if (now >= absolute_deadline_ms) return 1;
    uint64_t remaining = absolute_deadline_ms - now;
    if (requested_ms == 0 || (uint64_t) requested_ms > remaining) {
        return remaining > 0xFFFFFFFFULL ? 0xFFFFFFFFU : (uint32_t) remaining;
    }
    return requested_ms;
}

/* Maps http_conn_error_t codes to public HTTP_ERR_* strings. */
static const char * http_conn_error_to_str(http_conn_error_t e) {
    switch (e) {
        case HTTP_CONN_OK: return HTTP_ERR_NONE;
        case HTTP_CONN_ERR_CANCELLED: return HTTP_ERR_CANCELLED;
        case HTTP_CONN_ERR_DNS: return HTTP_ERR_DNS;
        case HTTP_CONN_ERR_DNS_TIMEOUT: return HTTP_ERR_CONNECT_TIMEOUT;
        case HTTP_CONN_ERR_SOCKET: return HTTP_ERR_CONNECT;
        case HTTP_CONN_ERR_CONNECT: return HTTP_ERR_CONNECT;
        case HTTP_CONN_ERR_CONNECT_TIMEOUT: return HTTP_ERR_CONNECT_TIMEOUT;
        case HTTP_CONN_ERR_TLS_SETUP: return HTTP_ERR_TLS;
        case HTTP_CONN_ERR_TLS_HANDSHAKE: return HTTP_ERR_TLS;
        case HTTP_CONN_ERR_TLS_HANDSHAKE_TIMEOUT: return HTTP_ERR_TIMEOUT;
        case HTTP_CONN_ERR_TLS_VERIFY: return HTTP_ERR_TLS;
    }
    return HTTP_ERR_CONNECT;
}

static const char * http_method_to_string(http_method_t m) {
    switch (m) {
        case HTTP_METHOD_GET: return "GET";
        case HTTP_METHOD_POST: return "POST";
        case HTTP_METHOD_PUT: return "PUT";
        case HTTP_METHOD_PATCH: return "PATCH";
        case HTTP_METHOD_DELETE: return "DELETE";
        case HTTP_METHOD_HEAD: return "HEAD";
    }
    return "GET";
}

/* Builds and sends the request line + headers (+ body, if any) on an
 * already-open connection. Caller-supplied headers (req->headers[]) take
 * precedence for Host/User-Agent/Content-Type/Content-Length/Connection
 * over this function's own defaults for each -- checked case-
 * insensitively via http_headers_get() -- so a plugin that wants a custom
 * User-Agent isn't silently overridden. */
static bool send_request(http_conn_t * conn, const http_request_t * req, const char * host, const char * port, const char * path) {
    /* Defense in depth -- http_request_ex() already validates every
     * plugin-supplied header once at the top level (see its own comment),
     * so this should never actually trigger; kept here anyway as the
     * authoritative point where headers actually reach the wire, in case
     * some future caller reaches this function a different way. */
    for (int i = 0; i < req->header_count; i++) {
        if (!http_header_name_is_valid(req->headers[i].name) || !http_header_value_is_valid(req->headers[i].value)) {
            return false;
        }
    }
    if (req->long_header_value && !http_long_header_is_valid(req)) return false;

    char header_block[8192];
    size_t pos = 0;
    int n = snprintf(header_block, sizeof(header_block), "%s %s HTTP/1.1\r\n", http_method_to_string(req->method), path);
    if (n <= 0 || (size_t) n >= sizeof(header_block)) return false;
    pos = (size_t) n;

    bool has_host = http_headers_get(req->headers, req->header_count, "Host") != NULL;
    bool has_ua = http_headers_get(req->headers, req->header_count, "User-Agent") != NULL;
    bool has_ct = http_headers_get(req->headers, req->header_count, "Content-Type") != NULL;
    bool has_cl = http_headers_get(req->headers, req->header_count, "Content-Length") != NULL;
    bool has_conn = http_headers_get(req->headers, req->header_count, "Connection") != NULL;

#define APPEND_HDR(...) do { \
        n = snprintf(header_block + pos, sizeof(header_block) - pos, __VA_ARGS__); \
        if (n <= 0 || (size_t) n >= sizeof(header_block) - pos) return false; \
        pos += (size_t) n; \
    } while (0)

    if (!has_host) {
        char authority[280];
        if (!http_format_host(authority, sizeof(authority), host, port, conn->is_https)) return false;
        APPEND_HDR("Host: %s\r\n", authority);
    }
    if (!has_ua) APPEND_HDR("User-Agent: Compas/compas_player\r\n");
    if (!has_conn) APPEND_HDR("Connection: close\r\n");
    if (!has_ct && req->content_type && req->content_type[0]) APPEND_HDR("Content-Type: %s\r\n", req->content_type);
    if (!has_cl && req->body && req->body_len > 0) APPEND_HDR("Content-Length: %zu\r\n", req->body_len);

    for (int i = 0; i < req->header_count; i++) {
        APPEND_HDR("%s: %s\r\n", req->headers[i].name, req->headers[i].value);
    }
    if (req->long_header_value) APPEND_HDR("%s: %s\r\n", req->long_header_name, req->long_header_value);
    APPEND_HDR("\r\n");
#undef APPEND_HDR

    if (!write_all(conn, (const uint8_t *) header_block, pos)) return false;
    if (req->body && req->body_len > 0 && !write_all(conn, req->body, req->body_len)) return false;
    return true;
}

static bool store_response_header(void * ctx, const char * name, char * value) {
    http_response_t * resp = ctx;
    /* Skip headers that would need truncation. */
    if (resp->header_count < HTTP_MAX_HEADERS) {
        size_t name_len = strlen(name);
        size_t value_len = strlen(value);
        if (name_len < sizeof(resp->headers[0].name) && value_len < sizeof(resp->headers[0].value)) {
            memcpy(resp->headers[resp->header_count].name, name, name_len + 1);
            memcpy(resp->headers[resp->header_count].value, value, value_len + 1);
            resp->header_count++;
        }
    }
    return true;
}

/* Reads the whole response: its headers (up to HTTP_MAX_HEADERS) into resp and
 * a 3xx's Location, for following it, into out_location. */
static bool read_response(http_conn_t * conn, http_response_t * resp, body_buffer_t * body,
                          char * out_location, size_t out_location_size, bool head_only) {
    http_conn_reader_t reader;
    memset(&reader, 0, sizeof(reader));
    reader.conn = conn;

    http_head_t head = { .location = out_location, .location_size = out_location_size };
    http_head_result_t result = http_conn_read_head(&reader, &head, store_response_header, resp);
    resp->status = head.status;
    if (result != HTTP_HEAD_OK) {
        resp->error = result == HTTP_HEAD_IO && conn->last_read_timed_out ? HTTP_ERR_TIMEOUT : HTTP_ERR_MALFORMED;
        return false;
    }
    bool is_chunked = head.chunked;
    uint64_t content_length = head.content_length;

    if (head_only || head.status == 204 || head.status == 304) return true; /* no body to read for HEAD, regardless of what headers claim */

    if (!is_chunked && content_length > body->max_size) {
        resp->error = HTTP_ERR_RESPONSE_TOO_LARGE;
        return false;
    }

    if (!read_body(&reader, is_chunked, head.has_length, content_length, body)) {
        if (body->over_limit) resp->error = HTTP_ERR_RESPONSE_TOO_LARGE;
        else resp->error = conn->last_read_timed_out ? HTTP_ERR_TIMEOUT : HTTP_ERR_IO;
        return false;
    }
    return true;
}

/* Checks where a redirect leads and adapts the request to it. */
static bool prepare_redirect(http_request_t * req, http_response_t * resp, const char * location,
                             bool is_https, const char * host, const char * port) {
    bool new_is_https;
    char new_host[256], new_port[16], new_path[2048];
    if (!http_conn_parse_url(location, &new_is_https, new_host, sizeof(new_host), new_port, sizeof(new_port),
                              new_path, sizeof(new_path))) {
        /* Shouldn't happen -- is_redirect already confirmed an
         * http(s):// prefix -- but never follow a Location this
         * function can't itself parse safely. */
        resp->error = HTTP_ERR_INVALID_URL;
        return false;
    }

    /* Refuse HTTPS -> HTTP downgrade redirect when verify_tls is active. */
    if (is_https && !new_is_https && req->verify_tls) {
        DBG_LOG("http_client: http_request_ex refusing https->http downgrade redirect to '%s'\n", location);
        resp->error = HTTP_ERR_INSECURE_REDIRECT;
        return false;
    }

    /* Strip sensitive credential headers on cross-origin redirect. */
    if (!http_same_origin(is_https, host, port, new_is_https, new_host, new_port)) {
        DBG_LOG("http_client: http_request_ex cross-origin redirect (%s:%s -> %s:%s) -- stripping credential headers\n",
                host, port, new_host, new_port);
        http_strip_sensitive_headers(req->headers, &req->header_count);
        if (req->long_header_value && http_header_name_is_sensitive(req->long_header_name))
            req->long_header_value = NULL;
    }

    http_apply_redirect_method_semantics(req, resp->status);
    return true;
}

/* NOTE: req is intentionally non-const here (unlike the public
 * http_request_ex() entry point) -- redirect handling below needs to
 * mutate method/body/headers across hops (stripped credentials, rewritten
 * method per standard redirect semantics). http_request_ex() itself makes
 * a local, mutable copy of the caller's request precisely so the caller's
 * own struct is never touched. */
static bool http_request_ex_internal(http_request_t * req, http_cancel_token_t * cancel, http_response_t * resp,
                                      const char * url, int redirects_left, uint64_t absolute_deadline_ms) {
    if (http_cancel_token_is_cancelled(cancel)) {
        resp->error = HTTP_ERR_CANCELLED;
        return false;
    }
    if (absolute_deadline_ms != 0 && monotonic_ms() >= absolute_deadline_ms) {
        resp->error = HTTP_ERR_TIMEOUT;
        return false;
    }

    bool is_https;
    char host[256], port[16], path[2048];
    if (!http_conn_parse_url(url, &is_https, host, sizeof(host), port, sizeof(port), path, sizeof(path))) {
        DBG_LOG("http_client: http_request_ex parse_url failed for '%s'\n", url);
        resp->error = HTTP_ERR_INVALID_URL;
        return false;
    }
    memcpy(resp->host, host, sizeof(host));

    http_conn_t conn;
    http_conn_error_t conn_error = HTTP_CONN_OK;
    uint32_t eff_connect_timeout = http_effective_timeout_ms(req->connect_timeout_ms, absolute_deadline_ms);
    uint32_t eff_read_timeout = http_effective_timeout_ms(req->read_timeout_ms, absolute_deadline_ms);
    if (!http_conn_open_deadline_ex(&conn, host, port, is_https, req->verify_tls,
                            eff_connect_timeout, eff_read_timeout, cancel, &conn_error, absolute_deadline_ms)) {
        DBG_LOG("http_client: http_request_ex conn_open failed for host='%s' port='%s' https=%d (conn_error=%d)\n",
                host, port, is_https, (int) conn_error);
        http_conn_close(&conn);
        resp->error = http_conn_error_to_str(conn_error);
        return false;
    }

    if (!send_request(&conn, req, host, port, path)) {
        http_conn_close(&conn);
        resp->error = http_cancel_token_is_cancelled(cancel) ? HTTP_ERR_CANCELLED : HTTP_ERR_IO;
        return false;
    }

    size_t max_bytes = req->max_response_bytes > 0 ? req->max_response_bytes : HTTP_REQUEST_DEFAULT_MAX_RESPONSE;
    body_buffer_t body = { .max_size = max_bytes, .deadline_ms = absolute_deadline_ms };

    char location[2048];
    bool head_only = req->method == HTTP_METHOD_HEAD;
    bool ok = read_response(&conn, resp, &body, location, sizeof(location), head_only);
    http_conn_close(&conn);

    if (!ok) {
        free(body.data);
        /* A body read stopped at the deadline leaves
         * conn.last_read_timed_out false because the socket read succeeded, so
         * check cancel and absolute_deadline_ms directly to classify the error. */
        if (http_cancel_token_is_cancelled(cancel)) resp->error = HTTP_ERR_CANCELLED;
        else if (absolute_deadline_ms != 0 && monotonic_ms() >= absolute_deadline_ms) resp->error = HTTP_ERR_TIMEOUT;
        return false;
    }

    bool is_redirect = resp->status >= 300 && resp->status < 400 && location[0] != '\0' &&
                        (strncasecmp(location, "http://", 7) == 0 || strncasecmp(location, "https://", 8) == 0);

    if (is_redirect && redirects_left > 0) {
        if (!prepare_redirect(req, resp, location, is_https, host, port)) {
            free(body.data);
            return false;
        }
        free(body.data);
        DBG_LOG("http_client: http_request_ex following redirect status=%d to '%s'\n", resp->status, location);
        memset(resp, 0, sizeof(*resp)); /* each hop gets its own fresh header list, not an accumulation across redirects */
        return http_request_ex_internal(req, cancel, resp, location, redirects_left - 1, absolute_deadline_ms);
    }

    /* redirects_left != req->redirect_limit means at least one hop has
     * already happened in this call chain and the budget genuinely ran
     * out mid-chain -- a real error (also what protects against a
     * malicious/broken server's redirect loop). But if this is still the
     * very FIRST call and the caller's redirect_limit was simply 0 from
     * the start, that is a deliberate "don't follow, let me see it"
     * request -- return the 3xx itself as an ordinary successful
     * transport result instead (matching curl's own --max-redirs 0
     * convention), not an error. */
    if (is_redirect && redirects_left != req->redirect_limit) {
        free(body.data);
        resp->error = HTTP_ERR_TOO_MANY_REDIRECTS;
        return false;
    }

    resp->body = body.data;
    resp->body_len = body.size;
    resp->error = HTTP_ERR_NONE;
    return true;
}

/* Upper bounds for request timeouts and redirect limits. */
#define HTTP_REQUEST_MAX_TIMEOUT_MS (5U * 60U * 1000U) /* 5 minutes */
#define HTTP_REQUEST_MAX_REDIRECTS 10

bool http_request_ex(const http_request_t * req_in, http_cancel_token_t * cancel, http_response_t * resp) {
    memset(resp, 0, sizeof(*resp));
    resp->error = HTTP_ERR_NONE;
    if (!http_url_is_valid(req_in->url)) {
        resp->error = req_in->url[0] ? HTTP_ERR_INVALID_REQUEST : HTTP_ERR_INVALID_URL;
        return false;
    }
    for (int i = 0; i < req_in->header_count; i++) {
        if (!http_header_name_is_valid(req_in->headers[i].name) || !http_header_value_is_valid(req_in->headers[i].value)) {
            resp->error = HTTP_ERR_INVALID_REQUEST;
            return false;
        }
    }
    if (req_in->long_header_value && !http_long_header_is_valid(req_in)) {
        resp->error = HTTP_ERR_INVALID_REQUEST;
        return false;
    }

    /* Local, mutable copy -- http_request_ex_internal() strips headers /
     * rewrites method/body across redirect hops, and must never do so on
     * the caller's own struct. */
    http_request_t req = *req_in;
    if (req.connect_timeout_ms > HTTP_REQUEST_MAX_TIMEOUT_MS) req.connect_timeout_ms = HTTP_REQUEST_MAX_TIMEOUT_MS;
    if (req.read_timeout_ms > HTTP_REQUEST_MAX_TIMEOUT_MS) req.read_timeout_ms = HTTP_REQUEST_MAX_TIMEOUT_MS;
    if (req.total_timeout_ms > HTTP_REQUEST_MAX_TIMEOUT_MS) req.total_timeout_ms = HTTP_REQUEST_MAX_TIMEOUT_MS;
    if (req.redirect_limit > HTTP_REQUEST_MAX_REDIRECTS) req.redirect_limit = HTTP_REQUEST_MAX_REDIRECTS;
    if (req.redirect_limit < 0) req.redirect_limit = 0;

    uint64_t deadline = req.total_timeout_ms > 0 ? monotonic_ms() + req.total_timeout_ms : 0;
    return http_request_ex_internal(&req, cancel, resp, req.url, req.redirect_limit, deadline);
}

void http_response_free(http_response_t * resp) {
    if (!resp) return;
    free(resp->body);
    memset(resp, 0, sizeof(*resp));
}

/* Strict framing is used for transactional file downloads. */
typedef struct {
    FILE *file;
    const http_file_request_t *request;
    http_file_result_t *result;
    http_cancel_token_t *cancel;
    http_progress_cb_t progress;
    void *user;
    uint64_t deadline;
} file_transfer_t;

static bool file_transfer_active(file_transfer_t *t) {
    if (http_cancel_token_is_cancelled(t->cancel)) t->result->error = HTTP_ERR_CANCELLED;
    else if (t->deadline && monotonic_ms() >= t->deadline) t->result->error = HTTP_ERR_TIMEOUT;
    else return true;
    return false;
}

static bool file_transfer_write(file_transfer_t *t, const uint8_t *data, size_t len, uint64_t total) {
    if (!file_transfer_active(t)) return false;
    if (len > t->request->max_bytes - t->result->bytes_written) {
        t->result->error = HTTP_ERR_RESPONSE_TOO_LARGE;
        return false;
    }
    size_t written = fwrite(data, 1, len, t->file);
    t->result->bytes_written += written;
    if (written != len) {
        t->result->error = HTTP_ERR_WRITE;
        t->result->system_errno = errno;
        return false;
    }
    if (t->progress && !t->progress(t->result->bytes_written, total, t->user)) {
        t->result->error = HTTP_ERR_CANCELLED;
        return false;
    }
    return true;
}

static bool file_read_count(http_conn_reader_t *r, file_transfer_t *t, uint64_t count, uint64_t total) {
    uint8_t data[HTTP_CONN_READ_CHUNK];
    while (count) {
        size_t take = count < sizeof(data) ? (size_t)count : sizeof(data);
        if (!file_transfer_active(t) || !http_conn_reader_read_exact(r, data, take)) return false;
        if (!file_transfer_write(t, data, take, total)) return false;
        count -= take;
    }
    return true;
}

static bool file_chunk_size(http_conn_reader_t *r, uint64_t *size) {
    char line[128];
    if (!http_conn_reader_line_strict(r, line, sizeof(line)) || !isxdigit((unsigned char)line[0])) return false;
    errno = 0;
    char *end;
    *size = strtoull(line, &end, 16);
    return errno != ERANGE && (*end == '\0' || *end == ';');
}

static bool file_read_chunked(http_conn_reader_t *r, file_transfer_t *t) {
    for (;;) {
        uint64_t count;
        if (!file_transfer_active(t) || !file_chunk_size(r, &count)) return false;
        if (!count) break;
        if (count > t->request->max_bytes - t->result->bytes_written) {
            t->result->error = HTTP_ERR_RESPONSE_TOO_LARGE;
            return false;
        }
        if (!file_read_count(r, t, count, 0)) return false;
        char line[4];
        if (!http_conn_reader_line_strict(r, line, sizeof(line)) || line[0]) return false;
    }
    char trailer[2048];
    for (unsigned n = 0; n < 128; n++) {
        if (!file_transfer_active(t) || !http_conn_reader_line_strict(r, trailer, sizeof(trailer))) return false;
        if (!trailer[0]) return true;
        if (!strchr(trailer, ':')) return false;
    }
    return false;
}

static bool file_read_body(http_conn_reader_t *r, file_transfer_t *t, const http_head_t *head) {
    if (head->chunked) return file_read_chunked(r, t);
    if (head->has_length) {
        if (head->content_length > t->request->max_bytes) {
            t->result->error = HTTP_ERR_RESPONSE_TOO_LARGE;
            return false;
        }
        return file_read_count(r, t, head->content_length, head->content_length);
    }
    uint8_t data[HTTP_CONN_READ_CHUNK];
    for (;;) {
        if (!file_transfer_active(t)) return false;
        int n = http_conn_reader_read_some(r, data, sizeof(data));
        if (n == 0) return true;
        if (n < 0 || !file_transfer_write(t, data, (size_t)n, 0)) return false;
    }
}

static bool file_read_response(http_conn_t *conn, file_transfer_t *t, char *location, size_t location_size) {
    http_conn_reader_t reader = { .conn = conn };
    http_head_t head = { .location = location, .location_size = location_size, .strict = true };
    http_head_result_t parsed = http_conn_read_head(&reader, &head, read_content_type, t->result);
    t->result->status = head.status;
    if (parsed != HTTP_HEAD_OK) return false;
    if (head.status >= 300 && head.status < 400) return true;
    if (head.status == 204 || head.status == 205 || head.status == 304) return true;
    return file_read_body(&reader, t, &head);
}

static bool file_get_hop(file_transfer_t *t, const char *url, char *location, size_t location_size) {
    bool https;
    char host[256], port[16], path[2048];
    if (!http_url_is_valid(url) || !http_conn_parse_url(url, &https, host, sizeof(host), port, sizeof(port), path, sizeof(path))) {
        t->result->error = HTTP_ERR_INVALID_URL;
        return false;
    }
    memcpy(t->result->host, host, sizeof(host));
    http_conn_t conn;
    http_conn_error_t error;
    uint32_t connect_ms = http_effective_timeout_ms(t->request->connect_timeout_ms, t->deadline);
    uint32_t read_ms = http_effective_timeout_ms(t->request->read_timeout_ms, t->deadline);
    if (!http_conn_open_deadline_ex(&conn, host, port, https, t->request->verify_tls, connect_ms, read_ms, t->cancel, &error, t->deadline)) {
        t->result->error = http_conn_error_to_str(error);
        http_conn_close(&conn);
        return false;
    }
    conn.deadline_ms = t->deadline;
    char authority[280];
    if (!http_format_host(authority, sizeof(authority), host, port, https)) {
        t->result->error = HTTP_ERR_INVALID_URL;
        http_conn_close(&conn);
        return false;
    }
    char request[2560];
    int n = snprintf(request, sizeof(request), "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: Compas/compas_player\r\nConnection: close\r\n\r\n", path, authority);
    bool ok = n > 0 && (size_t)n < sizeof(request) && write_all(&conn, (const uint8_t *)request, (size_t)n);
    if (ok) ok = file_read_response(&conn, t, location, location_size);
    if (!ok && !t->result->error[0])
        t->result->error = conn.last_read_timed_out ? HTTP_ERR_TIMEOUT : HTTP_ERR_MALFORMED;
    http_conn_close(&conn);
    if (!file_transfer_active(t)) return false;
    return ok;
}

static bool file_redirect(file_transfer_t *t, char *current, const char *location, unsigned hop) {
    bool to_http = strncasecmp(location, "http://", 7) == 0;
    bool to_https = strncasecmp(location, "https://", 8) == 0;
    if (to_http && strncasecmp(current, "https://", 8) == 0) {
        t->result->error = HTTP_ERR_INSECURE_REDIRECT;
        return false;
    }
    if (!location[0] || (!to_http && !to_https) || !http_url_is_valid(location)) {
        t->result->error = HTTP_ERR_INVALID_REDIRECT;
        return false;
    }
    if (hop >= t->request->max_redirects) {
        t->result->error = HTTP_ERR_TOO_MANY_REDIRECTS;
        return false;
    }
    /* Location replaces the URL in full; never inherit query credentials. */
    memcpy(current, location, strlen(location) + 1);
    return true;
}

bool http_get_to_open_file(const http_file_request_t *request, FILE *file,
                           http_cancel_token_t *cancel, http_progress_cb_t progress,
                           void *user, http_file_result_t *result) {
    if (!result) return false;
    memset(result, 0, sizeof(*result));
    result->error = HTTP_ERR_NONE;
    if (!request || !file || !request->url || !request->max_bytes || strlen(request->url) >= 2048) {
        result->error = HTTP_ERR_INVALID_REQUEST;
        return false;
    }
    file_transfer_t transfer = { .file = file, .request = request, .result = result,
        .cancel = cancel, .progress = progress, .user = user,
        .deadline = request->total_timeout_ms ? monotonic_ms() + request->total_timeout_ms : 0 };
    char current[2048], location[2048];
    memcpy(current, request->url, strlen(request->url) + 1);
    for (unsigned hop = 0;; hop++) {
        if (!file_transfer_active(&transfer)) return false;
        result->content_type[0] = '\0';
        if (!file_get_hop(&transfer, current, location, sizeof(location))) return false;
        if (result->status < 300 || result->status >= 400) return true;
        if (!file_redirect(&transfer, current, location, hop)) return false;
    }
}
