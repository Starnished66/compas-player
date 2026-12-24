#include "firmware_ota.h"
#include "../../ui/text/i18n/i18n.h"
#include "../../core/updates/firmware_update.h"
#include "../../core/updates/firmware_image.h"
#include "../http/client/http_client.h"
#include "../download/download.h"
#include "../../core/files/file_integrity.h"
#include "../../hardware/power/battery.h"
#include "../../core/system/runtime/app_version.h"
#include "../../core/persistence/storage_paths.h"
#include "cJSON.h"
#include "../../ui/library/browse/gui_library.h" /* sd_card_root_is_mounted() */

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef OTA_RELEASES_URL
#define OTA_RELEASES_URL "https://api.github.com/repos/Starnished66/compas-player/releases/latest"
#endif
#ifndef OTA_ALLOW_PRERELEASE
#define OTA_ALLOW_PRERELEASE 0
#endif
#define OTA_TAG_PREFIX "weekly-beta-"
#define OTA_VERSION_PREFIX "v"
#define OTA_SUMS_NAME "SHA256SUMS"

#ifdef HOST_BUILD
#define OTA_SD_ROOT "./music"
#else
#define OTA_SD_ROOT "/data/mnt/sd_0"
#endif
#define OTA_WORK_DIR SD_COMPAS_ROOT "/ota"

/* Current images are ~38 MiB and the repacker refuses anything over
 * 45 MiB; reject larger release assets before allocating SD space. */
#define OTA_MIN_IMAGE_BYTES (1u << 20)
#define OTA_MAX_IMAGE_BYTES (45u << 20)
#define OTA_MAX_SUMS_BYTES (64u << 10)
#define OTA_FREE_SPACE_MARGIN (8ull << 20)
#define OTA_MIN_BATTERY_PERCENT 30
#define OTA_CONNECT_TIMEOUT_MS 10000
#define OTA_READ_TIMEOUT_MS 20000

static pthread_mutex_t ota_mutex = PTHREAD_MUTEX_INITIALIZER;
static firmware_ota_status_t ota_status;
static bool ota_worker_running;

const char * firmware_ota_board_asset(void) {
#if defined(BOARD_R3PROII)
    return "r3proii.upt";
#elif defined(BOARD_R3II_2025)
    return "r3ii_2025.upt";
#elif defined(BOARD_TEMPOTEC_V1)
    return "v1.upt";
#else
    return "r1.upt";
#endif
}

/* ---- Pure helpers ---- */

static bool is_date(const char * s) {
    if (!s || strlen(s) < 10) return false;
    for (int i = 0; i < 10; i++) {
        bool dash = i == 4 || i == 7;
        if (dash ? s[i] != '-' : !isdigit((unsigned char) s[i])) return false;
    }
    int year = (s[0] - '0') * 1000 + (s[1] - '0') * 100 + (s[2] - '0') * 10 + (s[3] - '0');
    int month = (s[5] - '0') * 10 + (s[6] - '0');
    int day = (s[8] - '0') * 10 + (s[9] - '0');
    static const int month_days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12) return false;
    int max_day = month_days[month - 1];
    if (month == 2 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0)) max_day++;
    return day >= 1 && day <= max_day;
}

typedef enum { OTA_ID_UNKNOWN, OTA_ID_VERSION, OTA_ID_WEEKLY } ota_identity_kind_t;

typedef struct {
    ota_identity_kind_t kind;
    uint32_t major;
    uint32_t minor;
    uint32_t patch;
    bool has_patch;
    char date[11];
} ota_identity_t;

static bool parse_uint32_component(const char ** cursor, uint32_t * value, char terminator) {
    const char * p = *cursor;
    if (!isdigit((unsigned char) *p)) return false;
    if (*p == '0' && isdigit((unsigned char) p[1])) return false; /* canonical decimal */
    uint32_t n = 0;
    do {
        unsigned digit = (unsigned) (*p - '0');
        if (n > (UINT32_MAX - digit) / 10) return false;
        n = n * 10 + digit;
        p++;
    } while (isdigit((unsigned char) *p));
    if (*p != terminator) return false;
    *cursor = p + 1;
    *value = n;
    return true;
}

static bool parse_identity(const char * tag, ota_identity_t * identity) {
    memset(identity, 0, sizeof(*identity));
    if (!tag) return false;
    size_t prefix_len = sizeof(OTA_TAG_PREFIX) - 1;
    if (strncmp(tag, OTA_TAG_PREFIX, prefix_len) == 0) {
        const char * date = tag + prefix_len;
        if (strlen(date) != 10 || !is_date(date)) return false;
        identity->kind = OTA_ID_WEEKLY;
        memcpy(identity->date, date, 11);
        return true;
    }
    if (tag[0] != OTA_VERSION_PREFIX[0]) return false;
    const char * cursor = tag + 1;
    if (!parse_uint32_component(&cursor, &identity->major, '.')) return false;
    char minor_terminator = strchr(cursor, '.') ? '.' : '\0';
    if (!parse_uint32_component(&cursor, &identity->minor, minor_terminator)) return false;
    if (minor_terminator == '.') {
        if (!parse_uint32_component(&cursor, &identity->patch, '\0')) return false;
        identity->has_patch = true;
    }
    identity->kind = OTA_ID_VERSION;
    return true;
}

static bool release_label(const char * tag, char out[64], ota_identity_t * parsed) {
    ota_identity_t identity;
    if (!parse_identity(tag, &identity)) return false;
    int written = identity.kind == OTA_ID_VERSION
        ? (identity.has_patch
            ? snprintf(out, 64, "Compas v%" PRIu32 ".%" PRIu32 ".%" PRIu32,
                       identity.major, identity.minor, identity.patch)
            : snprintf(out, 64, "Compas v%" PRIu32 ".%" PRIu32,
                       identity.major, identity.minor))
        : snprintf(out, 64, "Weekly Beta %s", identity.date);
    if (written <= 0 || written >= 64) return false;
    if (parsed) *parsed = identity;
    return true;
}

static bool firmware_ota_label_date(const char * label, char out_date[11]);

/* -1 if installed is older, 0 if equal, 1 if newer, 2 if incomparable. */
static int compare_installed_identity(const char * installed_label, const ota_identity_t * latest) {
    ota_identity_t installed;
    char installed_date[11];
    if (parse_identity(installed_label, &installed)) {
        /* Labels may include a parenthesized build channel suffix. */
    } else if (firmware_ota_label_date(installed_label, installed_date)) {
        installed.kind = OTA_ID_WEEKLY;
        memcpy(installed.date, installed_date, sizeof(installed.date));
    } else if (installed_label && strncmp(installed_label, "Compas v", 8) == 0) {
        char canonical[64];
        const char * suffix = strstr(installed_label + 8, " (");
        size_t version_len = suffix ? (size_t) (suffix - (installed_label + 8)) : strlen(installed_label + 8);
        if (!version_len || version_len + 2 >= sizeof(canonical)) return 2;
        canonical[0] = 'v';
        memcpy(canonical + 1, installed_label + 8, version_len);
        canonical[version_len + 1] = '\0';
        if (!parse_identity(canonical, &installed)) return 2;
    } else {
        return 2;
    }
    if (installed.kind != latest->kind) return 2;
    if (installed.kind == OTA_ID_WEEKLY) return strcmp(installed.date, latest->date) < 0 ? -1 :
                                                    strcmp(installed.date, latest->date) > 0 ? 1 : 0;
    if (installed.major != latest->major) return installed.major < latest->major ? -1 : 1;
    if (installed.minor != latest->minor) return installed.minor < latest->minor ? -1 : 1;
    uint32_t installed_patch = installed.has_patch ? installed.patch : 0;
    uint32_t latest_patch = latest->has_patch ? latest->patch : 0;
    return installed_patch < latest_patch ? -1 : installed_patch > latest_patch ? 1 : 0;
}

/* Extracts YYYY-MM-DD from a "Weekly Beta YYYY-MM-DD..." label. */
static bool firmware_ota_label_date(const char * label, char out_date[11]) {
    static const char prefix[] = "Weekly Beta ";
    out_date[0] = '\0';
    if (!label || strncmp(label, prefix, sizeof(prefix) - 1) != 0) return false;
    const char * date = label + sizeof(prefix) - 1;
    if (strlen(date) < 10 || !is_date(date) || (date[10] != '\0' && date[10] != ' ')) return false;
    memcpy(out_date, date, 10);
    out_date[10] = '\0';
    return true;
}

static const char * json_string(const cJSON * object, const char * key) {
    const cJSON * item = cJSON_GetObjectItemCaseSensitive(object, key);
    return cJSON_IsString(item) && item->valuestring ? item->valuestring : NULL;
}

static bool copy_https_url(char * out, size_t size, const char * url) {
    return url && strncmp(url, "https://", 8) == 0 && strlen(url) < size &&
           snprintf(out, size, "%s", url) > 0;
}

/* Parses GitHub's /releases/latest object; it never searches older releases. */
static bool firmware_ota_parse_releases(const char * json, size_t length, const char * asset_name,
                                        firmware_ota_release_t * out, char * error, size_t error_size) {
    memset(out, 0, sizeof(*out));
    cJSON * release = cJSON_ParseWithLength(json, length);
    if (!cJSON_IsObject(release)) {
        snprintf(error, error_size, TR("Unexpected reply from GitHub"));
        cJSON_Delete(release);
        return false;
    }
    const char * tag = json_string(release, "tag_name");
    bool prerelease = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(release, "prerelease"));
    bool draft = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(release, "draft"));
    ota_identity_t identity;
    if (!tag || draft || (prerelease && OTA_ALLOW_PRERELEASE != 1) || !parse_identity(tag, &identity)) {
        snprintf(error, error_size, TR("GitHub's latest release is not a supported firmware release."));
        cJSON_Delete(release);
        return false;
    }

    firmware_ota_release_t candidate;
    memset(&candidate, 0, sizeof(candidate));
    bool have_asset = false, have_sums = false;
    const cJSON * asset;
    cJSON_ArrayForEach(asset, cJSON_GetObjectItemCaseSensitive(release, "assets")) {
        const char * name = json_string(asset, "name");
        const char * url = json_string(asset, "browser_download_url");
        if (!name) continue;
        if (strcmp(name, asset_name) == 0) {
            const cJSON * size = cJSON_GetObjectItemCaseSensitive(asset, "size");
            if (cJSON_IsNumber(size) && size->valuedouble >= OTA_MIN_IMAGE_BYTES &&
                size->valuedouble <= OTA_MAX_IMAGE_BYTES &&
                copy_https_url(candidate.asset_url, sizeof(candidate.asset_url), url)) {
                candidate.asset_size = (uint64_t) size->valuedouble;
                have_asset = true;
                const char * digest = json_string(asset, "digest");
                if (digest && strncmp(digest, "sha256:", 7) == 0 && strlen(digest + 7) == 64) {
                    bool hex = true;
                    for (int i = 0; i < 64 && hex; i++) hex = isxdigit((unsigned char) digest[7 + i]) != 0;
                    for (int i = 0; hex && i < 64; i++)
                        candidate.asset_digest[i] = (char) tolower((unsigned char) digest[7 + i]);
                    if (!hex) candidate.asset_digest[0] = '\0';
                }
            }
        } else if (strcmp(name, OTA_SUMS_NAME) == 0) {
            have_sums = copy_https_url(candidate.sums_url, sizeof(candidate.sums_url), url);
        }
    }
    if (!have_asset || !have_sums) {
        cJSON_Delete(release);
        snprintf(error, error_size, TR("GitHub's latest release has no valid %s image and checksum."), asset_name);
        return false;
    }
    snprintf(candidate.tag, sizeof(candidate.tag), "%s", tag);
    if (identity.kind == OTA_ID_WEEKLY) memcpy(candidate.date, identity.date, sizeof(candidate.date));
    if (!release_label(tag, candidate.label, NULL)) {
        cJSON_Delete(release);
        snprintf(error, error_size, TR("GitHub's latest release is not a supported firmware release."));
        return false;
    }
    snprintf(candidate.asset_name, sizeof(candidate.asset_name), "%s", asset_name);
    cJSON_Delete(release);
    *out = candidate;
    return true;
}

bool firmware_ota_parse_sums(const char * text, size_t length, const char * asset_name, char out_hex[65]) {
    size_t name_len = strlen(asset_name);
    const char * end = text + length;
    for (const char * line = text; line < end;) {
        const char * eol = memchr(line, '\n', (size_t) (end - line));
        if (!eol) eol = end;
        /* sha256sum format: 64 hex digits, two separators ("  " or " *"),
         * then the file, which older releases wrote with a directory
         * ("release/r1.upt"): match on the name after the last '/'. */
        size_t line_len = (size_t) (eol - line);
        if (line_len && line[line_len - 1] == '\r') line_len--;
        const char * file = line + 66;
        size_t file_len = line_len > 66 ? line_len - 66 : 0;
        bool name_matches = file_len >= name_len && memcmp(file + file_len - name_len, asset_name, name_len) == 0 &&
                            (file_len == name_len || file[file_len - name_len - 1] == '/');
        if (line_len > 66 && line[64] == ' ' && (line[65] == ' ' || line[65] == '*') && name_matches) {
            bool hex = true;
            for (int i = 0; i < 64 && hex; i++) hex = isxdigit((unsigned char) line[i]) != 0;
            if (hex) {
                for (int i = 0; i < 64; i++) out_hex[i] = (char) tolower((unsigned char) line[i]);
                out_hex[64] = '\0';
                return true;
            }
        }
        line = eol + 1;
    }
    return false;
}

/* ---- Worker ---- */

static void set_failed(const char * message) {
    pthread_mutex_lock(&ota_mutex);
    ota_status.state = FIRMWARE_OTA_FAILED;
    snprintf(ota_status.error, sizeof(ota_status.error), "%s", message);
    ota_worker_running = false;
    pthread_mutex_unlock(&ota_mutex);
    firmware_update_release_ota();
}

static const char * describe_http_error(const char * code) {
    if (code && strcmp(code, HTTP_ERR_TLS) == 0) return TR("Secure connection failed. Check Wi-Fi and the date and time.");
    if (code && (strcmp(code, HTTP_ERR_DNS) == 0 || strcmp(code, HTTP_ERR_CONNECT) == 0 ||
                 strcmp(code, HTTP_ERR_CONNECT_TIMEOUT) == 0))
        return TR("Cannot reach GitHub. Check the Wi-Fi connection.");
    if (code && strcmp(code, HTTP_ERR_TIMEOUT) == 0) return TR("GitHub did not respond in time. Try again.");
    return TR("Could not read the release list from GitHub.");
}

bool firmware_ota_fetch_release_for_asset(const char * asset_name, firmware_ota_release_t * release,
                                          char * error, size_t error_size) {
    if (!asset_name || !release || !error || error_size == 0) return false;
    http_request_t request;
    memset(&request, 0, sizeof(request));
    snprintf(request.url, sizeof(request.url), "%s", OTA_RELEASES_URL);
    request.method = HTTP_METHOD_GET;
    request.verify_tls = true;
    request.connect_timeout_ms = OTA_CONNECT_TIMEOUT_MS;
    request.read_timeout_ms = OTA_READ_TIMEOUT_MS;
    request.total_timeout_ms = 45000;
    request.max_response_bytes = 2u << 20;
    request.redirect_limit = 3;
    snprintf(request.headers[0].name, sizeof(request.headers[0].name), "Accept");
    snprintf(request.headers[0].value, sizeof(request.headers[0].value), "application/vnd.github+json");
    snprintf(request.headers[1].name, sizeof(request.headers[1].name), "X-GitHub-Api-Version");
    snprintf(request.headers[1].value, sizeof(request.headers[1].value), "2022-11-28");
    request.header_count = 2;

    http_response_t response;
    bool ok = http_request_ex(&request, NULL, &response);
    if (!ok || !response.body) {
        snprintf(error, error_size, "%s", describe_http_error(ok ? NULL : response.error));
        http_response_free(&response);
        return false;
    }
    if (response.status != 200) {
        if (response.status == 403 || response.status == 429)
            snprintf(error, error_size, "%s", TR("GitHub is limiting requests. Try again later."));
        else
            snprintf(error, error_size, TR("GitHub returned HTTP %d."), response.status);
        http_response_free(&response);
        return false;
    }
    bool parsed = firmware_ota_parse_releases((const char *) response.body, response.body_len,
                                              asset_name, release, error, error_size);
    http_response_free(&response);
    return parsed;
}

static bool fetch_latest_release(firmware_ota_release_t * release, char * error, size_t error_size) {
    return firmware_ota_fetch_release_for_asset(firmware_ota_board_asset(), release, error, error_size);
}

static void * check_worker(void * unused) {
    (void) unused;
    firmware_ota_release_t release;
    char error[128];
    if (!fetch_latest_release(&release, error, sizeof(error))) {
        set_failed(error);
        return NULL;
    }

    ota_identity_t latest_identity;
    (void) parse_identity(release.tag, &latest_identity);
    int comparison = compare_installed_identity(app_version_label(), &latest_identity);
    pthread_mutex_lock(&ota_mutex);
    ota_status.release = release;
    ota_status.newer = comparison < 0 || comparison == 2;
    ota_status.state = FIRMWARE_OTA_CHECKED;
    ota_worker_running = false;
    pthread_mutex_unlock(&ota_mutex);
    firmware_update_release_ota();
    return NULL;
}

static bool progress_cb(uint64_t downloaded, uint64_t total, void * user) {
    uint64_t expected = *(const uint64_t *) user;
    if (!total) total = expected;
    int percent = total ? (int) (downloaded * 100 / total) : 0;
    if (percent > 100) percent = 100;
    pthread_mutex_lock(&ota_mutex);
    ota_status.percent = percent;
    pthread_mutex_unlock(&ota_mutex);
    return true;
}

/* Publication stays in the caller: the downloader only commits caller-owned
 * staging files, never the recovery-visible image or its pending record. */
static download_error_t download_staged(const char * url, const char * path, uint64_t limit,
                                        const uint64_t * size, const char * sha256,
                                        download_progress_fn progress) {
    download_request_t request = {
        .url = url, .dest_path = path, .max_bytes = limit,
        .has_expected_size = size != NULL, .expected_size = size ? *size : 0,
        .expected_sha256 = sha256, .verify_tls = true, .max_redirects = 5,
        .connect_timeout_ms = OTA_CONNECT_TIMEOUT_MS, .read_timeout_ms = OTA_READ_TIMEOUT_MS,
    };
    download_result_t result;
    return download_to_file(&request, NULL, progress, (void *) size, &result);
}

/* Moves another .upt aside as <path>.parked (or .parked.1 ... .parked.9
 * when taken), never deleting or replacing a parked file. True when the
 * path is free afterwards. */
static bool is_upt_name(const char * name);

static bool park_file(const char * path) {
    struct stat st;
    if (lstat(path, &st) != 0) return errno == ENOENT;
    char parked[PATH_MAX];
    for (int n = 0; n < 10; n++) {
        int written = n == 0 ? snprintf(parked, sizeof(parked), "%s.parked", path)
                             : snprintf(parked, sizeof(parked), "%s.parked.%d", path, n);
        if (written < 0 || (size_t) written >= sizeof(parked)) return false;
        if (lstat(parked, &st) == 0) continue;
        if (errno != ENOENT) return false;
        return rename(path, parked) == 0;
    }
    return false;
}

bool firmware_ota_park_other_upts(const char * selected_path, char * error, size_t error_size) {
    const char * selected_name = selected_path ? strrchr(selected_path, '/') : NULL;
    selected_name = selected_name ? selected_name + 1 : selected_path;
    struct stat selected_st;
    bool have_selected_stat = selected_path && lstat(selected_path, &selected_st) == 0 && S_ISREG(selected_st.st_mode);
    DIR * dir = opendir(OTA_SD_ROOT);
    if (!dir) {
        snprintf(error, error_size, TR("Cannot read the SD card."));
        return false;
    }
    bool ok = true;
    struct dirent * entry;
    for (;;) {
        errno = 0;
        entry = readdir(dir);
        if (!entry) {
            if (errno) ok = false;
            break;
        }
        /* Recovery may match dot-hidden entries too. Skip only the exact
         * selected filename, plus aliases resolving to the same inode (as
         * happens on FAT's case-insensitive namespace). */
        if (!is_upt_name(entry->d_name)) continue;
        char from[sizeof(OTA_SD_ROOT) + 1 + NAME_MAX + 1];
        int written = snprintf(from, sizeof(from), "%s/%.*s", OTA_SD_ROOT, NAME_MAX, entry->d_name);
        if (written < 0 || (size_t) written >= sizeof(from)) { ok = false; continue; }
        if (selected_name && strcmp(entry->d_name, selected_name) == 0) continue;
        struct stat candidate_st;
        if (have_selected_stat && lstat(from, &candidate_st) == 0 &&
            candidate_st.st_dev == selected_st.st_dev && candidate_st.st_ino == selected_st.st_ino)
            continue;
        if (!park_file(from)) ok = false;
    }
    closedir(dir);
    if (!ok) snprintf(error, error_size, TR("Could not move other .upt files aside on the SD card."));
    return ok;
}

/* The verification record lives on the card beside the image, so it
 * survives a reboot and never vouches for an image on a different card.
 * One line: "<asset> <size> <sha256> <release-tag>". */
#define OTA_PENDING_PATH OTA_WORK_DIR "/pending"
/* Record content once an image failed verification but could not be moved
 * out of the root. */
#define OTA_PENDING_REJECTED "rejected"

static bool write_pending(const firmware_ota_release_t * release, const char * sha256_hex) {
    char temp[sizeof(OTA_PENDING_PATH) + 8];
    snprintf(temp, sizeof(temp), "%s.tmp", OTA_PENDING_PATH);
    FILE * f = fopen(temp, "w");
    if (!f) return false;
    bool ok = fprintf(f, "%s %llu %s %s\n", release->asset_name, (unsigned long long) release->asset_size,
                      sha256_hex, release->tag) > 0;
    ok = fflush(f) == 0 && ok;
    ok = fsync(fileno(f)) == 0 && ok;
    ok = fclose(f) == 0 && ok;
    if (!ok || rename(temp, OTA_PENDING_PATH) != 0) {
        unlink(temp);
        return false;
    }
    /* Make the record durable before the image can enter recovery's reach.
     * On a real sync failure the committed record stays and blocks installs
     * unless it matches the image already at the root. */
    return filesystem_sync_parent(OTA_PENDING_PATH);
}

typedef struct {
    firmware_ota_release_t release;
    char sha256[65];
} ota_pending_t;

/* Reads the record and checks the named image is at the root with the
 * recorded size. The content is re-hashed at install time. False both
 * when there is no record and when it no longer matches; *present tells
 * them apart, and *unreadable flags a record that exists but could not be
 * opened (an SD error is not proof of absence). */
static bool read_pending(ota_pending_t * out, bool * present, bool * unreadable) {
    memset(out, 0, sizeof(*out));
    FILE * f = fopen(OTA_PENDING_PATH, "r");
    *unreadable = !f && errno != ENOENT;
    *present = f != NULL || *unreadable;
    if (!f) return false;
    char line[256], size_token[32], digest[66], release_token[64], extra;
    bool got_line = fgets(line, sizeof(line), f) != NULL;
    bool truncated = got_line && !strchr(line, '\n') && !feof(f);
    bool trailing_content = false;
    size_t trailing_scanned = 0;
    int trailing;
    while (trailing_scanned < 513 && (trailing = fgetc(f)) != EOF) {
        trailing_scanned++;
        if (!isspace((unsigned char) trailing)) {
            trailing_content = true;
            break;
        }
    }
    if (trailing_scanned > 512) trailing_content = true;
    /* A read error is not a mismatch: report it so nothing is quarantined. */
    if (ferror(f)) *unreadable = true;
    fclose(f);
    if (*unreadable) return false;
    if (!got_line || truncated || trailing_content || sscanf(line, "%31s %31s %65s %63s %c", out->release.asset_name,
                                         size_token, digest, release_token, &extra) != 4 ||
        strcmp(out->release.asset_name, OTA_PENDING_REJECTED) == 0 ||
        strcmp(out->release.asset_name, firmware_ota_board_asset()) != 0 || strlen(digest) != 64)
        return false;
    for (int i = 0; i < 64; i++) {
        if (!isxdigit((unsigned char) digest[i])) return false;
        out->sha256[i] = (char) tolower((unsigned char) digest[i]);
    }
    out->sha256[64] = '\0';
    if (!size_token[0] || size_token[0] == '-' || size_token[0] == '+') return false;
    errno = 0;
    char * size_end = NULL;
    unsigned long long size = strtoull(size_token, &size_end, 10);
    if (errno == ERANGE || !size_end || *size_end || size < OTA_MIN_IMAGE_BYTES || size > OTA_MAX_IMAGE_BYTES)
        return false;
    ota_identity_t identity;
    char canonical_tag[64];
    if (parse_identity(release_token, &identity)) {
        snprintf(canonical_tag, sizeof(canonical_tag), "%s", release_token);
    } else if (strlen(release_token) == 10 && is_date(release_token)) {
        snprintf(canonical_tag, sizeof(canonical_tag), "%s%s", OTA_TAG_PREFIX, release_token);
        if (!parse_identity(canonical_tag, &identity)) return false;
    } else {
        return false;
    }
    snprintf(out->release.tag, sizeof(out->release.tag), "%s", canonical_tag);
    out->release.asset_size = (uint64_t) size;
    if (identity.kind == OTA_ID_WEEKLY) memcpy(out->release.date, identity.date, sizeof(identity.date));
    if (!release_label(canonical_tag, out->release.label, NULL)) return false;
    char path[256];
    struct stat st;
    snprintf(path, sizeof(path), "%s/%s", OTA_SD_ROOT, out->release.asset_name);
    if (stat(path, &st) != 0) {
        /* Only a missing image is a mismatch; other errors may be transient. */
        if (errno != ENOENT) *unreadable = true;
        return false;
    }
    return S_ISREG(st.st_mode) && (uint64_t) st.st_size == size;
}

/* The mount point exists without a card, so writing there would land on
 * internal storage. Also returns the card's device for later checks. */
static bool sd_mounted(dev_t * out_device) {
    struct stat st;
    if (!sd_card_root_is_mounted() || stat(OTA_SD_ROOT, &st) != 0) return false;
    if (out_device) *out_device = st.st_dev;
    return true;
}

/* These return what went wrong, for the user, or NULL. */
static const char * fetch_expected_checksum(const firmware_ota_release_t * release, const char * sums_path,
                                            char expected[65]) {
    /* Checksums first: a release without a usable entry fails before the
     * large download. */
    if (download_staged(release->sums_url, sums_path, OTA_MAX_SUMS_BYTES, NULL, NULL, NULL) != DOWNLOAD_OK) {
        return TR("Could not download the release checksums.");
    }
    char sums[OTA_MAX_SUMS_BYTES + 1];
    FILE * f = fopen(sums_path, "rb");
    size_t sums_len = f ? fread(sums, 1, OTA_MAX_SUMS_BYTES, f) : 0;
    if (f) fclose(f);
    unlink(sums_path);
    if (!firmware_ota_parse_sums(sums, sums_len, release->asset_name, expected)) {
        return TR("The release has no checksum for this device's image.");
    }
    /* GitHub's digest of the file actually attached must match the build's
     * checksum; a replaced asset is refused before the large download. */
    if (release->asset_digest[0] && strcmp(release->asset_digest, expected) != 0) {
        return TR("This release's image does not match its checksums. Try again after the next weekly release.");
    }
    return NULL;
}

static const char * publish_image(const firmware_ota_release_t * release, const char * expected,
                                  const char * part_path, const char * final_path, dev_t card) {
    /* Same card, so the verified image appears at the root in one step,
     * replacing an older copy of the same name. */
    dev_t card_now;
    if (!sd_mounted(&card_now) || card_now != card) {
        unlink(part_path);
        return TR("The SD card changed during the download.");
    }
    /* Record first, then publish: an image never reaches the root without
     * a record. If the rename then fails, the new record does not match
     * whatever is at the root, so installs stay blocked. */
    if (!write_pending(release, expected)) {
        unlink(part_path);
        return TR("Could not record the verified update on the SD card.");
    }
    if (rename(part_path, final_path) != 0) {
        unlink(part_path);
        return TR("Could not place the update on the SD card.");
    }
    /* Cross-directory rename changes both directories. A failure here is
     * post-commit: retain the root image and pending record for a retry. */
    bool root_synced = filesystem_sync_parent(final_path);
    bool staging_synced = filesystem_sync_parent(part_path);
    if (!root_synced || !staging_synced) {
        return TR("Could not place the update on the SD card.");
    }
    sync();
    return NULL;
}

static const char * download_release(const firmware_ota_release_t * release) {
    dev_t card;
    if (!sd_mounted(&card)) {
        return TR("Insert an SD card to download the update.");
    }
    mkdir(SD_COMPAS_ROOT, 0755);
    mkdir(OTA_WORK_DIR, 0755);
    /* The previous record stays until the new one replaces it just before
     * the new image is published: if this download fails, the old image
     * keeps its verified path. */

    char sums_path[256], part_path[256], final_path[256];
    snprintf(sums_path, sizeof(sums_path), "%s/%s.part", OTA_WORK_DIR, OTA_SUMS_NAME);
    snprintf(part_path, sizeof(part_path), "%s/%s.part", OTA_WORK_DIR, release->asset_name);
    snprintf(final_path, sizeof(final_path), "%s/%s", OTA_SD_ROOT, release->asset_name);

    char expected[65];
    const char * problem = fetch_expected_checksum(release, sums_path, expected);
    if (problem) return problem;

    uint64_t available;
    if (!filesystem_available_bytes(OTA_SD_ROOT, &available) ||
        available < release->asset_size + OTA_FREE_SPACE_MARGIN) {
        return TR("Not enough free space on the SD card for the update.");
    }

    uint64_t expected_size = release->asset_size;
    download_error_t download_error = download_staged(release->asset_url, part_path, OTA_MAX_IMAGE_BYTES,
                                                       &expected_size, expected, progress_cb);
    if (download_error != DOWNLOAD_OK) {
        /* Failed verification never publishes over an existing staged image. */
        return download_error == DOWNLOAD_ERR_SIZE || download_error == DOWNLOAD_ERR_SHA256
            ? TR("The downloaded image failed verification and was deleted.")
            : TR("The download did not complete. Check Wi-Fi and try again.");
    }

    char image_error[160] = "";
    if (!firmware_image_validate(part_path, image_error, sizeof(image_error))) {
        if (image_error[0]) fprintf(stderr, "firmware_ota: invalid downloaded image: %s\n", image_error);
        unlink(part_path);
        return TR("The downloaded image failed verification and was deleted.");
    }
    return publish_image(release, expected, part_path, final_path, card);
}

static void * download_worker(void * arg) {
    firmware_ota_release_t release = *(firmware_ota_release_t *) arg;
    free(arg);
    firmware_ota_release_t latest;
    char latest_error[160];
    if (!fetch_latest_release(&latest, latest_error, sizeof(latest_error))) {
        set_failed(latest_error);
        return NULL;
    }
    if (strcmp(latest.tag, release.tag) != 0 || strcmp(latest.asset_name, release.asset_name) != 0 ||
        latest.asset_size != release.asset_size || strcmp(latest.asset_digest, release.asset_digest) != 0) {
        set_failed(TR("A newer or changed release is available. Check for updates again before downloading."));
        return NULL;
    }
    const char * problem = download_release(&latest);
    if (problem) {
        set_failed(problem);
        return NULL;
    }

    pthread_mutex_lock(&ota_mutex);
    ota_status.percent = 100;
    ota_status.state = FIRMWARE_OTA_READY;
    ota_worker_running = false;
    pthread_mutex_unlock(&ota_mutex);
    firmware_update_release_ota();
    return NULL;
}

static bool start_worker(void * (*fn)(void *), void * arg) {
    pthread_t thread;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 256 * 1024); /* sums buffer + TLS handshake */
    bool ok = pthread_create(&thread, &attr, fn, arg) == 0;
    pthread_attr_destroy(&attr);
    return ok;
}

bool firmware_ota_start_check(void) {
    if (!firmware_update_claim_ota()) return false;
    pthread_mutex_lock(&ota_mutex);
    if (ota_worker_running) {
        pthread_mutex_unlock(&ota_mutex);
        firmware_update_release_ota();
        return false;
    }
    memset(&ota_status, 0, sizeof(ota_status));
    snprintf(ota_status.installed, sizeof(ota_status.installed), "%s", app_version_label());
    ota_status.state = FIRMWARE_OTA_CHECKING;
    ota_worker_running = true;
    pthread_mutex_unlock(&ota_mutex);
    if (!start_worker(check_worker, NULL)) {
        set_failed(TR("Could not start the update check."));
        return false;
    }
    return true;
}

bool firmware_ota_start_download(void) {
    if (!firmware_update_claim_ota()) return false;
    pthread_mutex_lock(&ota_mutex);
    if (ota_worker_running || ota_status.state != FIRMWARE_OTA_CHECKED) {
        pthread_mutex_unlock(&ota_mutex);
        firmware_update_release_ota();
        return false;
    }
    firmware_ota_release_t * release = malloc(sizeof(*release));
    if (!release) {
        pthread_mutex_unlock(&ota_mutex);
        firmware_update_release_ota();
        return false;
    }
    *release = ota_status.release;
    ota_status.state = FIRMWARE_OTA_DOWNLOADING;
    ota_status.percent = 0;
    ota_worker_running = true;
    pthread_mutex_unlock(&ota_mutex);
    if (!start_worker(download_worker, release)) {
        free(release);
        set_failed(TR("Could not start the download."));
        return false;
    }
    return true;
}

void firmware_ota_get_status(firmware_ota_status_t * out) {
    pthread_mutex_lock(&ota_mutex);
    *out = ota_status;
    pthread_mutex_unlock(&ota_mutex);
}

bool firmware_ota_busy(void) {
    pthread_mutex_lock(&ota_mutex);
    bool busy = ota_worker_running;
    pthread_mutex_unlock(&ota_mutex);
    return busy || firmware_update_busy();
}

void firmware_ota_reset(void) {
    pthread_mutex_lock(&ota_mutex);
    if (!ota_worker_running) memset(&ota_status, 0, sizeof(ota_status));
    pthread_mutex_unlock(&ota_mutex);
}

static bool is_upt_name(const char * name) {
    size_t len = strlen(name);
    return len > 4 && strcasecmp(name + len - 4, ".upt") == 0;
}

/* Takes a rejected image out of recovery's reach (renamed *.rejected, or
 * numbered). The record is removed only once the image is gone from the
 * root; otherwise it stays and keeps every install path refusing. */
static void reject_pending(const char * asset_name) {
    char path[256], rejected[280];
    struct stat st;
    snprintf(path, sizeof(path), "%s/%s", OTA_SD_ROOT, asset_name);
    for (int n = 0; n < 10 && lstat(path, &st) == 0; n++) {
        if (n == 0) snprintf(rejected, sizeof(rejected), "%s.rejected", path);
        else snprintf(rejected, sizeof(rejected), "%s.rejected.%d", path, n);
        if (lstat(rejected, &st) == 0) continue;
        if (rename(path, rejected) != 0) break;
    }
    if (lstat(path, &st) != 0 && errno == ENOENT) {
        unlink(OTA_PENDING_PATH);
    } else {
        /* Still at the root: mark the record rejected so every query says
         * so. If even that write fails, the old record stays and the
         * install-time re-hash keeps refusing. */
        char temp[sizeof(OTA_PENDING_PATH) + 8];
        snprintf(temp, sizeof(temp), "%s.tmp", OTA_PENDING_PATH);
        FILE * f = fopen(temp, "w");
        bool ok = f && fputs(OTA_PENDING_REJECTED "\n", f) >= 0;
        if (f) {
            ok = fflush(f) == 0 && ok;
            ok = fsync(fileno(f)) == 0 && ok;
            ok = fclose(f) == 0 && ok; /* always closed */
        }
        if (!ok || rename(temp, OTA_PENDING_PATH) != 0) unlink(temp);
    }
    sync();
}

firmware_ota_pending_t firmware_ota_pending(firmware_ota_release_t * out) {
    ota_pending_t pending;
    bool present = false, unreadable = false;
    if (!sd_mounted(NULL)) return FIRMWARE_OTA_PENDING_NONE;
    bool valid = read_pending(&pending, &present, &unreadable);
    if (unreadable) return FIRMWARE_OTA_PENDING_UNREADABLE;
    if (valid) {
        if (out) *out = pending.release;
        return FIRMWARE_OTA_PENDING_VALID;
    }
    if (!present) return FIRMWARE_OTA_PENDING_NONE;
    /* UI queries are read-only. Only the install worker, holding the shared
     * update claim, may rename a rejected image or flush the card. */
    return FIRMWARE_OTA_PENDING_REJECTED;
}

firmware_ota_discard_t firmware_ota_discard_stale_pending(void) {
    ota_pending_t pending;
    bool present = false, unreadable = false;
    if (!firmware_update_claim_ota()) return FIRMWARE_OTA_DISCARD_BUSY;
    pthread_mutex_lock(&ota_mutex);
    bool worker = ota_worker_running;
    pthread_mutex_unlock(&ota_mutex);
    firmware_ota_discard_t result = FIRMWARE_OTA_DISCARD_BUSY;
    if (worker) goto out;
    result = FIRMWARE_OTA_DISCARD_IO_ERROR;
    if (!sd_mounted(NULL)) goto out;
    bool valid = read_pending(&pending, &present, &unreadable);
    if (unreadable) goto out;
    result = FIRMWARE_OTA_DISCARD_NOT_STALE;
    if (valid || !present) goto out;
    if (strcmp(pending.release.asset_name, OTA_PENDING_REJECTED) == 0) {
        /* The marker keeps every install path refusing while the failed
         * image is at the root; once it is gone (same rule as
         * reject_pending) the marker has nothing left to guard. */
        char image[256];
        struct stat st;
        snprintf(image, sizeof(image), "%s/%s", OTA_SD_ROOT, firmware_ota_board_asset());
        if (lstat(image, &st) == 0 || errno != ENOENT) {
            result = FIRMWARE_OTA_DISCARD_MARKER_KEPT;
            goto out;
        }
    }
    result = FIRMWARE_OTA_DISCARD_IO_ERROR;
    if (unlink(OTA_PENDING_PATH) != 0) goto out;
    int dir_fd = open(OTA_WORK_DIR, O_RDONLY);
    if (dir_fd >= 0) {
        (void) fsync(dir_fd);
        close(dir_fd);
    }
    fprintf(stderr, "[ota] discarded stale pending record %s (does not describe an image on this card)\n",
            OTA_PENDING_PATH);
    result = FIRMWARE_OTA_DISCARD_REMOVED;
out:
    firmware_update_release_ota();
    return result;
}

static void * install_worker(void * unused) {
    (void) unused;
    ota_pending_t pending;
    bool present = false, unreadable = false;
    if (!sd_mounted(NULL) || !read_pending(&pending, &present, &unreadable)) {
        if (present && !unreadable) reject_pending(firmware_ota_board_asset());
        set_failed(TR("No verified update is on this SD card. Download it again."));
        return NULL;
    }
    /* Re-hash what is actually at the root now: the card or the file may
     * have changed since the download. */
    char path[256], actual[65];
    uint64_t actual_size = 0;
    snprintf(path, sizeof(path), "%s/%s", OTA_SD_ROOT, pending.release.asset_name);
    if (!file_sha256(path, &actual_size, actual)) {
        /* An I/O error proves nothing about the image: keep it and its
         * record so the install can be retried. */
        set_failed(TR("Cannot read the update file on the SD card. Check the card and try again."));
        return NULL;
    }
    if (actual_size != pending.release.asset_size || strcmp(actual, pending.sha256) != 0) {
        reject_pending(pending.release.asset_name);
        set_failed(TR("The update file on the SD card changed. Download it again."));
        return NULL;
    }

    /* A pending download may have sat on the card while a newer release
     * became latest. Re-check GitHub immediately before making recovery
     * able to see this image. */
    firmware_ota_release_t latest;
    char latest_error[160];
    if (!fetch_latest_release(&latest, latest_error, sizeof(latest_error))) {
        set_failed(latest_error);
        return NULL;
    }
    if (strcmp(latest.tag, pending.release.tag) != 0 ||
        strcmp(latest.asset_name, pending.release.asset_name) != 0 ||
        latest.asset_size != pending.release.asset_size) {
        set_failed(TR("This update is no longer the latest release. Check for updates and download the latest image."));
        return NULL;
    }
    char sums_path[256];
    snprintf(sums_path, sizeof(sums_path), "%s/%s.install.part", OTA_WORK_DIR, OTA_SUMS_NAME);
    if (download_staged(latest.sums_url, sums_path, OTA_MAX_SUMS_BYTES, NULL, NULL, NULL) != DOWNLOAD_OK) {
        set_failed(TR("Could not verify the latest release checksums."));
        return NULL;
    }
    char sums[OTA_MAX_SUMS_BYTES + 1];
    FILE * sums_file = fopen(sums_path, "rb");
    size_t sums_len = sums_file ? fread(sums, 1, OTA_MAX_SUMS_BYTES, sums_file) : 0;
    bool sums_read_ok = sums_file && !ferror(sums_file);
    if (sums_file) fclose(sums_file);
    unlink(sums_path);
    char latest_digest[65];
    if (!sums_read_ok || !firmware_ota_parse_sums(sums, sums_len, latest.asset_name, latest_digest) ||
        strcmp(latest_digest, pending.sha256) != 0 ||
        (latest.asset_digest[0] && strcmp(latest.asset_digest, pending.sha256) != 0)) {
        set_failed(TR("This update no longer matches the latest release. Download the latest image again."));
        return NULL;
    }

    if (!firmware_update_enter_ota_recovery_for_path(path)) {
        firmware_update_status_t update_status;
        firmware_update_get_status(&update_status);
        set_failed(update_status.error[0] ? update_status.error : TR("Could not enter recovery mode."));
        return NULL;
    }
    /* HOST_BUILD reports accepted without reboot; leave the verified image
     * ready so the caller can inspect the result without a false failure. */
    pthread_mutex_lock(&ota_mutex);
    ota_status.state = FIRMWARE_OTA_READY;
    ota_worker_running = false;
    pthread_mutex_unlock(&ota_mutex);
    firmware_update_release_ota();
    return NULL;
}

bool firmware_ota_start_install(char * error, size_t error_size) {
    int battery = battery_get_percent();
#ifdef HOST_BUILD
    if (battery < 0) battery = 100; /* the host has no battery */
#endif
    if (battery < OTA_MIN_BATTERY_PERCENT && !battery_is_charging()) {
        snprintf(error, error_size, TR("Charge to at least %d%% or connect power before updating."),
                 OTA_MIN_BATTERY_PERCENT);
        return false;
    }
    if (!firmware_update_claim_ota()) {
        snprintf(error, error_size, "%s", TR("A firmware update is already in progress."));
        return false;
    }
    pthread_mutex_lock(&ota_mutex);
    if (ota_worker_running) {
        pthread_mutex_unlock(&ota_mutex);
        firmware_update_release_ota();
        snprintf(error, error_size, TR("An update is already in progress."));
        return false;
    }
    ota_status.state = FIRMWARE_OTA_INSTALLING;
    ota_worker_running = true;
    pthread_mutex_unlock(&ota_mutex);
    if (!start_worker(install_worker, NULL)) {
        set_failed(TR("Could not start the installation."));
        snprintf(error, error_size, TR("Could not start the installation."));
        return false;
    }
    return true;
}
