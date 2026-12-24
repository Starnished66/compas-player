#ifndef HTTP_CLIENT_H
#define HTTP_CLIENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <pthread.h>
#include <stdio.h>

#define HTTP_MAX_HEADERS 32
#define HTTP_HEADER_NAME_MAX 64
#define HTTP_HEADER_VALUE_MAX 768
/* A long bearer token (an OAuth JWT can reach about 2 KiB) does not fit a
 * header slot. Raising HTTP_HEADER_VALUE_MAX instead would grow every
 * request and response (32 slots each) to about 84 KB, and a worker holds
 * two requests and a response on a thread stack that is 128 KiB by default
 * on musl. One request can carry a single longer value instead; see
 * http_request_t.long_header_value. */
#define HTTP_LONG_HEADER_VALUE_MAX 4096

#define HTTP_ERR_NONE ""
#define HTTP_ERR_CANCELLED "cancelled"
#define HTTP_ERR_DNS "dns"
#define HTTP_ERR_CONNECT "connect"
#define HTTP_ERR_CONNECT_TIMEOUT "connect_timeout"
#define HTTP_ERR_TLS "tls"
#define HTTP_ERR_TIMEOUT "timeout"
#define HTTP_ERR_MALFORMED "malformed"
#define HTTP_ERR_IO "io"
#define HTTP_ERR_WRITE "write"
#define HTTP_ERR_RESPONSE_TOO_LARGE "response_too_large"
#define HTTP_ERR_INVALID_URL "invalid_url"
#define HTTP_ERR_INVALID_REQUEST "invalid_request"
#define HTTP_ERR_TOO_MANY_REDIRECTS "too_many_redirects"
#define HTTP_ERR_INVALID_REDIRECT "invalid_redirect"
#define HTTP_ERR_INSECURE_REDIRECT "insecure_redirect"

typedef struct http_cancel_token {
    pthread_mutex_t mutex;
    int fd;
    int secondary_fd; /* active stream plus a range-seek candidate; never overwrite */
    bool cancel_requested;
} http_cancel_token_t;

void http_cancel_token_init(http_cancel_token_t * tok);
void http_cancel_token_destroy(http_cancel_token_t * tok);
void http_cancel_token_cancel(http_cancel_token_t * tok);
bool http_cancel_token_is_cancelled(http_cancel_token_t * tok);

typedef enum {
    HTTP_METHOD_GET = 0,
    HTTP_METHOD_POST,
    HTTP_METHOD_PUT,
    HTTP_METHOD_PATCH,
    HTTP_METHOD_DELETE,
    HTTP_METHOD_HEAD
} http_method_t;

typedef struct {
    char name[HTTP_HEADER_NAME_MAX];
    char value[HTTP_HEADER_VALUE_MAX];
} http_header_t;

const char * http_headers_get(const http_header_t * headers, int count, const char * name);

typedef struct {
    char url[2048];
    http_method_t method;
    http_header_t headers[HTTP_MAX_HEADERS];
    int header_count;
    const uint8_t * body;
    size_t body_len;
    const char * content_type;
    bool verify_tls;
    uint32_t connect_timeout_ms;
    uint32_t read_timeout_ms;
    uint32_t total_timeout_ms;
    size_t max_response_bytes;
    int redirect_limit;
    /* One header whose value does not fit a slot (see
     * HTTP_LONG_HEADER_VALUE_MAX): borrowed, NUL-terminated, shorter than
     * that bound; NULL when unused. It follows the same validation and
     * cross-origin redirect stripping as headers[]. */
    char long_header_name[HTTP_HEADER_NAME_MAX];
    const char * long_header_value;
} http_request_t;

typedef struct {
    int status;
    http_header_t headers[HTTP_MAX_HEADERS];
    int header_count;
    uint8_t * body;
    size_t body_len;
    const char * error;
    char host[256]; /* of the last hop reached, for diagnostics */
} http_response_t;

bool http_request_ex(const http_request_t * req_in, http_cancel_token_t * cancel, http_response_t * resp);
void http_response_free(http_response_t * resp);

/* Progress callback for downloads: bytes received so far, and total bytes
 * from Content-Length (0 if unknown). Returning false cancels the download. */
typedef bool (*http_progress_cb_t)(uint64_t bytes_downloaded, uint64_t total_bytes, void * user_data);

/* Borrowed open stream: never flushed, closed, or reopened by HTTP. */
typedef struct {
    const char *url;
    bool verify_tls;
    uint64_t max_bytes;
    unsigned max_redirects;
    uint32_t connect_timeout_ms, read_timeout_ms, total_timeout_ms;
} http_file_request_t;

typedef struct {
    int status;
    const char *error;
    int system_errno;
    uint64_t bytes_written;
    char content_type[128];
    char host[256]; /* of the last hop reached, for diagnostics */
} http_file_result_t;

bool http_get_to_open_file(const http_file_request_t *request, FILE *file,
                           http_cancel_token_t *cancel, http_progress_cb_t progress,
                           void *user, http_file_result_t *result);

#endif /* HTTP_CLIENT_H */
