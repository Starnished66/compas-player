/* Seekable derived orders and memberships use generation-local files. */
static int32_t legacy_find_path(const char *path);
static int32_t legacy_rank_of(int32_t slot, bool recency);
static bool legacy_group_at(int kind, int index, tagcache_group_t *out);
static int legacy_group_index(int kind, const char *name, const char *aa);
static int legacy_group_ids(int kind, int gi, int offset, int32_t *ids, int max);

#define TC_INDEX_MAGIC 0x54434931u
#define TC_ALBUM_ORDER_MAGIC 0x5443414fu
#define TC_ALBUM_ORDER_VERSION 4u
static bool reader_join_restore(void);
static void tc_index_name(char *out, size_t out_size, int32_t gen, const char *suffix);
static bool tc_index_copy_fd(int from, int to, uint64_t *size_out);

typedef struct { int32_t canonical_rank, value, album_artist_rank; } reader_album_order_key_t;

static int reader_compare_album_order(const void *a, const void *b, void *context) {
    int sort = *(const int *)context;
    const reader_album_order_key_t *ka = a, *kb = b;
    if (sort == 2 && ka->album_artist_rank != kb->album_artist_rank)
        return ka->album_artist_rank < kb->album_artist_rank ? -1 : 1;
    if (ka->value != kb->value) {
        if (sort == 0) return ka->value > kb->value ? -1 : 1;
        return ka->value < kb->value ? -1 : 1;
    }
    return (ka->canonical_rank > kb->canonical_rank) - (ka->canonical_rank < kb->canonical_rank);
}

static bool reader_build_album_order(int sort, int scratch);

typedef struct {
    uint32_t magic, version;
    int32_t generation, serial, commitid, count;
} tc_album_order_meta_t;

static void reader_album_order_name(char *out, size_t size, int32_t gen, int sort, bool inverse,
                                    uint32_t version) {
    const char *name = sort == 0 ? (inverse ? ".album_recent_inverse" : ".album_recent")
                    : sort == 1 ? (inverse ? ".album_year_inverse" : ".album_year")
                                : (inverse ? ".album_artist_year_inverse" : ".album_artist_year");
    char versioned[64];
    if (version >= 3u) {
        snprintf(versioned, sizeof(versioned), "%s.v%u", name, version);
        name = versioned;
    }
    tc_index_name(out, size, gen, name);
}

static void reader_close_album_orders(void) {
    READER->album_year_known_count = -1;
    for (int i = 0; i < 3; i++) {
        if (reader_album_order_fd[i] >= 0) close(reader_album_order_fd[i]);
        if (reader_album_inverse_fd[i] >= 0) close(reader_album_inverse_fd[i]);
        reader_album_order_fd[i] = reader_album_inverse_fd[i] = -1;
    }
}

static void reader_open_album_orders(int32_t gen, uint32_t index_version) {
    char path[640];
    tc_album_order_meta_t meta;
    reader_close_album_orders();
    const char *meta_suffix = index_version >= 7u ? ".album_meta.v4"
                              : index_version >= 6u ? ".album_meta.v3" : ".album_meta";
    tc_index_name(path, sizeof(path), gen, meta_suffix);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return; /* Older valid generations retain alphabetical browsing. */
    struct stat st;
    bool valid = fstat(fd, &st) == 0 && st.st_size == (off_t)sizeof(meta) &&
                 tc_read_full(fd, &meta, sizeof(meta), 0) && meta.magic == TC_ALBUM_ORDER_MAGIC &&
                 (index_version >= 6u ?
                  meta.version == (index_version >= 7u ? TC_ALBUM_ORDER_VERSION : 3u) :
                  meta.version == 1u || meta.version == 2u) &&
                 meta.generation == gen &&
                 meta.serial == master_serial && meta.commitid == master_commitid &&
                 meta.count == reader_group_n[TAGCACHE_GROUP_ALBUM];
    close(fd);
    if (!valid) return;
    int order_count = meta.version == 1u ? 2 : 3;
    for (int i = 0; i < order_count; i++) {
        reader_album_order_name(path, sizeof(path), gen, i, false, meta.version);
        reader_album_order_fd[i] = open(path, O_RDONLY);
        reader_album_order_name(path, sizeof(path), gen, i, true, meta.version);
        reader_album_inverse_fd[i] = open(path, O_RDONLY);
        struct stat order_stat, inverse_stat;
        off_t expected = (off_t)meta.count * (off_t)sizeof(int32_t);
        if (reader_album_order_fd[i] < 0 || reader_album_inverse_fd[i] < 0 ||
            fstat(reader_album_order_fd[i], &order_stat) != 0 || order_stat.st_size != expected ||
            fstat(reader_album_inverse_fd[i], &inverse_stat) != 0 || inverse_stat.st_size != expected) {
            reader_close_album_orders();
            return;
        }
        for (int32_t rank = 0; rank < meta.count; rank++) {
            int32_t canonical, inverse_rank;
            bool row_ok = tc_read_full(reader_album_order_fd[i], &canonical, sizeof(canonical),
                                         (off_t)rank * sizeof(canonical)) && canonical >= 0 &&
                          canonical < meta.count;
            if (row_ok) {
                row_ok = tc_read_full(reader_album_inverse_fd[i], &inverse_rank, sizeof(inverse_rank),
                                        (off_t)canonical * sizeof(inverse_rank)) && inverse_rank == rank;
            }
            if (!row_ok) {
                reader_close_album_orders();
                return;
            }
        }
    }
}

static bool reader_write_album_orders(int32_t gen) {
    char path[640], tmp[680];
    for (int i = 0; i < 3; i++) for (int inverse = 0; inverse < 2; inverse++) {
        reader_album_order_name(path, sizeof(path), gen, i, inverse != 0, TC_ALBUM_ORDER_VERSION);
        snprintf(tmp, sizeof(tmp), "%s.tmp", path);
        int out = open(tmp, O_CREAT | O_TRUNC | O_WRONLY, 0644);
        int src = inverse ? reader_album_inverse_fd[i] : reader_album_order_fd[i];
        bool ok = out >= 0 && src >= 0;
        if (out >= 0) {
            if (ok) ok = tc_index_copy_fd(src, out, NULL);
            bool synced = close_synced(out);
            out = -1;
            if (!synced) ok = false;
        }
        if (!ok) { if (out >= 0) close(out); unlink(tmp); return false; }
        if (rename(tmp, path) != 0) { unlink(tmp); return false; }
    }
    tc_album_order_meta_t meta = { TC_ALBUM_ORDER_MAGIC, TC_ALBUM_ORDER_VERSION,
        gen, master_serial, master_commitid, reader_group_n[TAGCACHE_GROUP_ALBUM] };
    tc_index_name(path, sizeof(path), gen, ".album_meta.v4");
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int fd = open(tmp, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    bool ok = fd >= 0;
    if (fd >= 0) {
        if (ok) ok = write_fully(fd, &meta, sizeof(meta));
        bool synced = close_synced(fd);
        fd = -1;
        if (!synced) ok = false;
    }
    if (!ok) { if (fd >= 0) close(fd); unlink(tmp); return false; }
    if (rename(tmp, path) != 0) { unlink(tmp); return false; }
    return true;
}

static size_t mem_available_bytes(void) {
    FILE * f = fopen("/proc/meminfo", "r");
    if (f) {
        char line[160];
        size_t avail = 0, memfree = 0, cached = 0;
        while (fgets(line, sizeof(line), f)) {
            unsigned long v = 0;
            if (sscanf(line, "MemAvailable: %lu", &v) == 1) avail = (size_t) v * 1024u;
            else if (sscanf(line, "MemFree: %lu", &v) == 1) memfree = (size_t) v * 1024u;
            else if (sscanf(line, "Cached: %lu", &v) == 1) cached = (size_t) v * 1024u;
        }
        fclose(f);
        if (avail) return avail;
        return memfree + cached;
    }
#ifdef _SC_AVPHYS_PAGES
    {
        long pages = sysconf(_SC_AVPHYS_PAGES);
        long sz = sysconf(_SC_PAGESIZE);
        if (pages > 0 && sz > 0) return (size_t) pages * (size_t) sz;
    }
#endif
    return 256ull * 1024ull * 1024ull;
}

bool choose_intern_strings(int32_t n) {
    const char * env = getenv("TAGCACHE_FORCE_COMPACT");
    if (env && env[0] && env[0] != '0') return false;
    env = getenv("TAGCACHE_FORCE_INTERN");
    if (env && env[0] && env[0] != '0') return true;
    if (n < 0) n = 0;
    size_t avail = mem_available_bytes();
    size_t full = (size_t) n * 200ull + 3ull * 1024ull * 1024ull;
    return full + (16ull * 1024ull * 1024ull) <= avail;
}

enum tc_index_component {
    TC_IX_TITLE, TC_IX_RECENCY, TC_IX_PATH, TC_IX_RANK0, TC_IX_RANK1,
    TC_IX_GROUP0, TC_IX_GROUP1, TC_IX_GROUP2,
    TC_IX_MEMBER0, TC_IX_MEMBER1, TC_IX_MEMBER2,
    TC_IX_COMPACT_RECENCY, TC_IX_COMPACT_RANK,
    TC_IX_COMPACT_MEMBER0, TC_IX_COMPACT_MEMBER1, TC_IX_COMPACT_MEMBER2,
    TC_IX_ARTIST_NAMES, TC_IX_COMPACT_ARTIST_NAMES, TC_IX_COUNT
};

static const uint8_t tc_ix_compact_of[11] = {
    TC_IX_TITLE, TC_IX_COMPACT_RECENCY, TC_IX_PATH, TC_IX_RANK0, TC_IX_COMPACT_RANK,
    TC_IX_GROUP0, TC_IX_GROUP1, TC_IX_GROUP2,
    TC_IX_COMPACT_MEMBER0, TC_IX_COMPACT_MEMBER1, TC_IX_COMPACT_MEMBER2
};

static const char *tc_index_suffixes[TC_IX_COUNT] = {
    ".title", ".recency", ".path", ".rank0", ".rank1",
    ".group0", ".group1", ".group2", ".member0", ".member1", ".member2",
    ".compact_recency", ".compact_rank", ".compact_member0", ".compact_member1", ".compact_member2", ".artist_names", ".compact_artist_names"
};

static const char *tc_index_version_ending(uint32_t version, bool v5) {
    return version >= 10u ? ".v10" : version >= 9u ? ".v9" : version >= 7u ? ".v7" : version >= 6u ? ".v6" :
           version >= 5u && v5 ? ".v5" : "";
}

static void tc_index_component_name(char *out, size_t n, int32_t gen, int component,
                                    uint32_t version) {
    char suffix[64];
    snprintf(suffix, sizeof(suffix), "%s%s", tc_index_suffixes[component],
             tc_index_version_ending(version, component == TC_IX_TITLE || component == TC_IX_RANK0));
    tc_index_name(out, n, gen, suffix);
}

static void reader_query_index_name(char *out, size_t size, int32_t gen, uint32_t version) {
    char suffix[64];
    snprintf(suffix, sizeof(suffix), ".query%s", tc_index_version_ending(version, true));
    tc_index_name(out, size, gen, suffix);
}

static void tc_index_name(char *out, size_t out_size, int32_t gen, const char *suffix) {
    snprintf(out, out_size, "%s/database_idx.tcd.g%d.i%s", db_dir, gen, suffix + 1);
}

static bool tc_index_copy_fd(int from, int to, uint64_t *size_out) {
    unsigned char buf[32768];
    off_t off = 0;
    uint64_t total = 0;
    for (;;) {
        ssize_t n = pread(from, buf, sizeof(buf), off);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return false;
        if (n == 0) break;
        size_t done = 0;
        while (done < (size_t)n) {
            ssize_t w = write(to, buf + done, (size_t)n - done);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) return false;
            done += (size_t)w;
        }
        off += n;
        total += (uint64_t)n;
    }
    if (size_out) *size_out = total;
    return true;
}

static void tc_unlink_with_tmp(int32_t gen, const char *suffix) {
    char path[640], tmp[680];
    tc_index_name(path, sizeof(path), gen, suffix);
    unlink(path);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    unlink(tmp);
}

static void reader_unlink_version_set(int32_t gen, uint32_t version) {
    char suffix[64];
    for (int i = 0; i < TC_IX_COUNT; i++) {
        bool v5 = i == TC_IX_TITLE || i == TC_IX_RANK0;
        if (version == 5u && !v5) continue;
        snprintf(suffix, sizeof(suffix), "%s%s", tc_index_suffixes[i],
                 tc_index_version_ending(version, v5));
        tc_unlink_with_tmp(gen, suffix);
    }
    snprintf(suffix, sizeof(suffix), ".query%s", tc_index_version_ending(version, true));
    tc_unlink_with_tmp(gen, suffix);
    /* v7 and later share the .v4 album files; the v7 pass removes them. */
    if (version == 5u || version >= 9u) return;
    const char *extra[] = {".album_recent", ".album_recent_inverse", ".album_year",
                           ".album_year_inverse", ".album_artist_year",
                           ".album_artist_year_inverse", ".album_meta"};
    for (size_t i = 0; i < sizeof(extra) / sizeof(extra[0]); i++) {
        snprintf(suffix, sizeof(suffix), "%s%s", extra[i],
                 version >= 7u ? ".v4" : version >= 6u ? ".v3" : "");
        tc_unlink_with_tmp(gen, suffix);
    }
}

/* Writes the derived reader files for a generation.  The caller must invoke
 * this before publishing the generation pointer. */
bool reader_write_indexes(int32_t gen) {
    int src[TC_IX_COMPACT_RECENCY] = { reader_title_fd, reader_recency_fd, reader_path_fd,
                    reader_rank_fd[0], reader_rank_fd[1],
                    reader_group_fd[0], reader_group_fd[1], reader_group_fd[2],
                    reader_members_fd[0], reader_members_fd[1], reader_members_fd[2] };
    struct tc_index_meta meta;
    memset(&meta, 0, sizeof(meta));
    meta.magic = TC_INDEX_MAGIC;
    meta.version = tagcache_write_index_version();
    meta.generation = gen;
    meta.serial = master_serial;
    meta.commitid = master_commitid;
    meta.entry_count = ent_count;
    meta.live_entries = live_count;
    for (int k = 0; k < 3; k++) meta.group_count[k] = reader_group_n[k];
    char path[640], tmp[680];
    snprintf(path, sizeof(path), "%s/database_idx.tcd.g%d.imeta", db_dir, gen);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int mfd = open(tmp, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (mfd < 0) return false;
    bool ok = true;
    for (int i = 0; i < TC_IX_COMPACT_RECENCY && ok; i++) {
        if (src[i] < 0) { ok = false; break; }
        char name[640], name_tmp[680];
        tc_index_component_name(name, sizeof(name), gen, i, meta.version);
        snprintf(name_tmp, sizeof(name_tmp), "%s.tmp", name);
        int out = open(name_tmp, O_CREAT | O_TRUNC | O_WRONLY, 0644);
        if (out < 0) { ok = false; break; }
        ok = tc_index_copy_fd(src[i], out, &meta.size[i]);
        if (ok && fsync(out) != 0) ok = false;
        if (close(out) != 0) ok = false;
        if (ok && rename(name_tmp, name) != 0) ok = false;
        if (!ok) unlink(name_tmp);
    }
    if (ok) {
        char name[640];
        tc_index_component_name(name, sizeof(name), gen, TC_IX_ARTIST_NAMES, meta.version);
        int out = open(name, O_CREAT | O_TRUNC | O_WRONLY, 0644);
        ok = out >= 0 && tc_index_copy_fd(reader_artist_names_fd, out, &meta.size[TC_IX_ARTIST_NAMES]);
        if (out >= 0 && !close_synced(out)) ok = false;
    }
    if (ok) {
        char name[640];
        reader_query_index_name(name, sizeof(name), gen, meta.version);
        int out = open(name, O_CREAT | O_TRUNC | O_RDWR, 0644);
        ok = out >= 0 && query_build(out);
        if (out >= 0 && !close_synced(out)) ok = false;
    }
    if (ok) {
        reader_compact_sort = true;
        ok = reader_build_indexes();
        reader_compact_sort = false;
    }
    const struct { enum tc_index_component component; int fd; } compact_src[] = {
        { TC_IX_COMPACT_RECENCY, reader_recency_fd }, { TC_IX_COMPACT_RANK, reader_rank_fd[1] },
        { TC_IX_COMPACT_MEMBER0, reader_members_fd[0] }, { TC_IX_COMPACT_MEMBER1, reader_members_fd[1] },
        { TC_IX_COMPACT_MEMBER2, reader_members_fd[2] }
    };
    for (size_t i = 0; ok && i < sizeof(compact_src) / sizeof(compact_src[0]); i++) {
        int component = compact_src[i].component;
        char name[640];
        tc_index_component_name(name, sizeof(name), gen, component, meta.version);
        int out = open(name, O_CREAT | O_TRUNC | O_WRONLY, 0644);
        if (out < 0) { ok = false; break; }
        ok = tc_index_copy_fd(compact_src[i].fd, out, &meta.size[component]);
        if (!close_synced(out)) ok = false;
    }
    if (ok) {
        char name[640];
        tc_index_component_name(name, sizeof(name), gen, TC_IX_COMPACT_ARTIST_NAMES, meta.version);
        int out = open(name, O_CREAT | O_TRUNC | O_WRONLY, 0644);
        ok = out >= 0 && tc_index_copy_fd(reader_artist_names_fd, out, &meta.size[TC_IX_COMPACT_ARTIST_NAMES]);
        if (out >= 0 && !close_synced(out)) ok = false;
    }
    if (ok) ok = reader_write_album_orders(gen);
    /* Make every newly written v7 component durable before publishing v7. */
    if (ok) ok = library_fsync_dir(db_dir);
    if (ok) ok = write_fully(mfd, &meta, sizeof(meta));
    if (ok) ok = fsync(mfd) == 0;
    if (close(mfd) != 0) ok = false;
    if (ok) ok = rename(tmp, path) == 0;
    /* Once the atomic pointer is renamed, keep its component set intact even
     * if the directory fsync reports an error. */
    if (ok) (void)library_fsync_dir(db_dir);
    if (!ok) {
        unlink(tmp);
        reader_unlink_version_set(gen, meta.version);
    }
    return ok;
}

static bool reader_index_meta_valid(const struct tc_index_meta *m, int32_t gen) {
    if (m->magic != TC_INDEX_MAGIC ||
        (m->version != 3u && m->version != 4u && m->version != 5u && m->version != 6u &&
         m->version != 7u && m->version != 8u && m->version != 9u && m->version != TC_INDEX_VERSION) ||
        m->generation != gen || m->serial != master_serial || m->commitid != master_commitid ||
        m->entry_count != ent_count || m->live_entries < 0 || m->live_entries > ent_count)
        return false;
    if (m->size[TC_IX_TITLE] != (uint64_t)m->live_entries * 4 || m->size[TC_IX_RECENCY] != m->size[TC_IX_TITLE] ||
        m->size[TC_IX_PATH] != (uint64_t)m->live_entries * 8 ||
        m->size[TC_IX_RANK0] != (uint64_t)ent_count * 4 || m->size[TC_IX_RANK1] != m->size[TC_IX_RANK0]) return false;
    for (int k = 0; k < 3; k++) {
        uint64_t member_max = (uint64_t)m->live_entries * (k == TAGCACHE_GROUP_ARTIST ? TAGCACHE_ARTIST_SPLIT_MAX : 1);
        if (m->group_count[k] < 0 || (uint64_t)m->group_count[k] > member_max ||
            m->size[TC_IX_GROUP0 + k] != (uint64_t)m->group_count[k] * 20 ||
            m->size[TC_IX_MEMBER0 + k] % 4 || m->size[TC_IX_MEMBER0 + k] < (uint64_t)m->live_entries * 4 ||
            m->size[TC_IX_MEMBER0 + k] > member_max * 4) return false;
    }
    for (int i = 0; i < TC_IX_COMPACT_RECENCY; i++)
        if (m->size[tc_ix_compact_of[i]] != m->size[i]) return false;
    for (int i = TC_IX_ARTIST_NAMES; i < TC_IX_COUNT; i++)
        if (m->size[i] < (uint64_t)m->group_count[0] * 5 ||
            m->size[i] > (uint64_t)m->group_count[0] * (TAGCACHE_PATH_MAX + 4)) return false;
    return true;
}

/* Returns 1 for a valid persisted index, 0 when it is absent (legacy
 * generation), and -1 when the index is present but malformed. */
int reader_open_indexes(int32_t gen) {
    struct tc_index_meta meta;
    char path[640];
    snprintf(path, sizeof(path), "%s/database_idx.tcd.g%d.imeta", db_dir, gen);
    int mfd = open(path, O_RDONLY);
    if (mfd < 0) return errno == ENOENT ? 0 : -1;
    struct stat metadata_stat;
    if (fstat(mfd, &metadata_stat) != 0 || metadata_stat.st_size != (off_t)sizeof(meta) ||
        !tc_read_full(mfd, &meta, sizeof(meta), 0)) {
        close(mfd);
        return -1;
    }
    close(mfd);
    if (!reader_index_meta_valid(&meta, gen)) return -1;
    reader_compact_order = !choose_intern_strings(ent_count);
    for (int i = 0; i < TC_IX_COUNT; i++) {
        struct stat component_stat;
        tc_index_component_name(path, sizeof(path), gen, i, meta.version);
        if (stat(path, &component_stat) != 0 || (uint64_t)component_stat.st_size != meta.size[i]) return -1;
    }
    int *dst[TC_IX_COMPACT_RECENCY] = { &reader_title_fd, &reader_recency_fd, &reader_path_fd,
                     &reader_rank_fd[0], &reader_rank_fd[1],
                     &reader_group_fd[0], &reader_group_fd[1], &reader_group_fd[2],
                     &reader_members_fd[0], &reader_members_fd[1], &reader_members_fd[2] };
    for (int i = 0; i < TC_IX_COMPACT_RECENCY; i++) {
        int component = reader_compact_order ? tc_ix_compact_of[i] : i;
        tc_index_component_name(path, sizeof(path), gen, component, meta.version);
        int fd = open(path, O_RDONLY);
        struct stat st;
        if (fd < 0 || fstat(fd, &st) != 0 || (uint64_t)st.st_size != meta.size[i]) {
            if (fd >= 0) close(fd);
            reader_close_indexes();
            return -1;
        }
        *dst[i] = fd;
    }
    tc_index_component_name(path, sizeof(path), gen,
                            reader_compact_order ? TC_IX_COMPACT_ARTIST_NAMES : TC_IX_ARTIST_NAMES, meta.version);
    reader_artist_names_fd = open(path, O_RDONLY);
    if (reader_artist_names_fd < 0) { reader_close_indexes(); return -1; }
    live_count = meta.live_entries;
    for (int k = 0; k < 3; k++) reader_group_n[k] = meta.group_count[k];
    if (meta.version >= 8u && !reader_join_restore()) { reader_close_indexes(); return -1; }
    if (meta.version >= 4u) {
        struct stat st;
        reader_query_index_name(path, sizeof(path), gen, meta.version);
        reader_query_fd = open(path, O_RDONLY);
        if (reader_query_fd < 0 || fstat(reader_query_fd, &st) != 0 ||
            !query_validate(reader_query_fd, (uint64_t)st.st_size)) {
            reader_close_indexes();
            return -1;
        }
    }
    reader_open_album_orders(gen, meta.version);
    reader_loaded_index_version = meta.version;
    reader_title_order_version = meta.version >= 7u ? 4u : meta.version >= 6u ? 3u :
                                 meta.version >= 5u ? 2u : 1u;
    return 1;
}

void reader_unlink_indexes(int32_t gen) {
    tc_unlink_with_tmp(gen, ".meta");
    reader_unlink_version_set(gen, 3u);
    reader_unlink_version_set(gen, 5u);
    reader_unlink_version_set(gen, 6u);
    reader_unlink_version_set(gen, 7u);
    reader_unlink_version_set(gen, 9u);
    reader_unlink_version_set(gen, 10u);
}

int reader_create_temp(void) {
    char path[640];
    int n = snprintf(path, sizeof(path), "%s/.tagcache-work-XXXXXX", db_dir);
    if (n < 0 || (size_t) n >= sizeof(path)) return -1;
    int fd = mkstemp(path);
    if (fd >= 0 && unlink(path) != 0) { close(fd); return -1; }
    return fd;
}

void reader_close_indexes(void) {
    reader_close_album_orders();
    int *single[] = {&reader_query_fd, &reader_title_fd, &reader_recency_fd, &reader_path_fd, &reader_artist_names_fd};
    for (size_t i = 0; i < sizeof(single) / sizeof(single[0]); i++) {
        if (*single[i] >= 0) close(*single[i]);
        *single[i] = -1;
    }
    for (int k = 0; k < 3; k++) {
        if (reader_group_fd[k] >= 0) close(reader_group_fd[k]);
        if (reader_members_fd[k] >= 0) close(reader_members_fd[k]);
        reader_group_fd[k] = reader_members_fd[k] = -1;
        reader_group_n[k] = 0;
    }
    for (int k = 0; k < 2; k++) {
        if (reader_rank_fd[k] >= 0) close(reader_rank_fd[k]);
        reader_rank_fd[k] = -1;
    }
    reader_query_cache_valid = false;
    reader_query_cache_block = 0;
}

/* A '/' in seps always separates; one not in seps separates only between whitespace ("A / B"),
 * so "AC/DC" stays whole. */
static bool split_is_sep(const char *seps, const char *raw, const char *p) {
    if (*p == '/' && !strchr(seps, '/'))
        return p > raw && (unsigned char) p[-1] <= ' ' && p[1] && (unsigned char) p[1] <= ' ';
    return strchr(seps, *p) != NULL;
}

/* Artist separators. An index set from before v9 split at every slash, so lookups on one keep
 * that rule; a build marks its reader v9 first. */
static const char *artist_seps(void) {
    uint32_t v = reader_loaded_index_version;
    return v && v < 9u ? ";/" : ";";
}

/* Next trimmed, non-empty part of a raw tag split at seps, clipped to max_len (0 = no clip). */
static bool span_next(const char *raw, const char **cursor, const char *seps, size_t max_len,
                      const char **start, size_t *len) {
    const char *p = *cursor;
    while (*p) {
        while (*p && split_is_sep(seps, raw, p)) p++;
        const char *s = p;
        while (*p && !split_is_sep(seps, raw, p)) p++;
        const char *e = p;
        while (e > s && (unsigned char) e[-1] <= ' ') e--;
        while (s < e && (unsigned char) *s <= ' ') s++;
        if (e > s) {
            *start = s; *len = (size_t) (e - s); *cursor = p;
            if (max_len && *len > max_len) *len = max_len;
            return true;
        }
    }
    *cursor = p;
    return false;
}

/* Locale-independent ASCII case-insensitive equality of a part and a name. */
static bool span_equals(const char *a, size_t alen, const char *b, size_t blen) {
    if (alen != blen) return false;
    for (size_t i = 0; i < alen; i++)
        if (ascii_fold((unsigned char) a[i]) != ascii_fold((unsigned char) b[i])) return false;
    return true;
}

/* True when an earlier part of raw (before before_start) equals this one, ignoring case. */
static bool span_seen(const char *raw, const char *seps, size_t max_len, const char *before_start, const char *s, size_t len) {
    const char *p = raw, *start;
    size_t n;
    while (span_next(raw, &p, seps, max_len, &start, &n) && start < before_start)
        if (span_equals(start, n, s, len)) return true;
    return false;
}

/* The one splitting loop. Calls fn on each distinct part (no copies, no heap) until fn returns
 * false or limit parts were seen (0 = no limit). Parts are clipped to max_len (0 = no clip)
 * before they are compared or counted. Falls back to the whole string when nothing
 * is left. Returns the number of parts visited. */
static int split_walk(const char *raw, const char *seps, int limit, size_t max_len,
                      bool (*fn)(const char *start, size_t len, void *user), void *user) {
    if (!raw) raw = "";
    const char *p = raw, *s;
    size_t len;
    int n = 0;
    while ((!limit || n < limit) && span_next(raw, &p, seps, max_len, &s, &len)) {
        if (span_seen(raw, seps, max_len, s, s, len)) continue;
        n++;
        if (!fn(s, len, user)) return n;
    }
    if (!n) { fn(raw, strlen(raw), user); n = 1; }
    return n;
}

typedef struct { char (*names)[TAGCACHE_PATH_MAX]; int n; } name_fill_t;

static bool fill_name(const char *start, size_t len, void *user) {
    name_fill_t *fill = user;
    if (len >= TAGCACHE_PATH_MAX) len = TAGCACHE_PATH_MAX - 1;
    memcpy(fill->names[fill->n], start, len);
    fill->names[fill->n++][len] = '\0';
    return true;
}

/* Artists: at most TAGCACHE_ARTIST_SPLIT_MAX names, each bounded to a tag. */
static int split_artist(const char *raw, char names[TAGCACHE_ARTIST_SPLIT_MAX][TAGCACHE_PATH_MAX]) {
    name_fill_t fill = { names, 0 };
    split_walk(raw, artist_seps(), TAGCACHE_ARTIST_SPLIT_MAX, TAGCACHE_TAG_MAX - 1, fill_name, &fill);
    return fill.n;
}

typedef struct { const char *name; size_t len; bool hit; } name_probe_t;

static bool probe_name(const char *start, size_t len, void *user) {
    name_probe_t *probe = user;
    probe->hit = span_equals(start, len, probe->name, probe->len);
    return !probe->hit;
}

static bool names_match(const char *raw, const char *seps, int limit, size_t max_len, const char *name) {
    if (!name) name = "";
    name_probe_t probe = { name, strlen(name), false };
    split_walk(raw, seps, limit, max_len, probe_name, &probe);
    return probe.hit;
}

static bool tagcache_artist_matches(const char *raw, const char *name) {
    return names_match(raw, artist_seps(), TAGCACHE_ARTIST_SPLIT_MAX, TAGCACHE_TAG_MAX - 1, name);
}

int tagcache_artist_names(const char *raw, char out[][TAGCACHE_TAG_MAX], int max_names) {
    if (!out || max_names <= 0 || !raw || !raw[0]) return 0;
    char names[TAGCACHE_ARTIST_SPLIT_MAX][TAGCACHE_PATH_MAX];
    int count = split_artist(raw, names);
    if (count > max_names) count = max_names;
    for (int i = 0; i < count; i++) {
        size_t len = strnlen(names[i], TAGCACHE_TAG_MAX - 1);
        memcpy(out[i], names[i], len);
        out[i][len] = '\0';
    }
    return count;
}

/* Genres: every part of the tag, full length. */
bool tagcache_genre_matches(const char *raw, const char *name) { return names_match(raw, ";,/", 0, 0, name); }

int tagcache_genre_each(const char *raw, bool (*fn)(const char *start, size_t len, void *user), void *user) {
    if (!raw || !raw[0]) return 0;
    return split_walk(raw, ";,/", 0, 0, fn, user);
}

void tagcache_artist_primary(const char *raw, char *out, size_t size) {
    if (!out || !size) return;
    char names[TAGCACHE_ARTIST_SPLIT_MAX][TAGCACHE_PATH_MAX];
    split_artist(raw, names);
    snprintf(out, size, "%s", names[0]);
}

void reader_reset_cache(void) {
    for (int i = 0; i < READER_SORT_CACHE_ROWS; i++)
        reader_sort_cache_valid[i] = false;
}

static void reader_song_rebase(tagcache_song_t *s) {
    s->path = s->path_storage; s->title = s->title_storage;
    s->artist = s->artist_storage; s->album = s->album_storage;
    s->album_artist = s->album_artist_storage; s->genre = s->genre_storage;
}

static bool reader_sort_song_fields(int32_t slot, unsigned fields, tagcache_song_t *out) {
    unsigned bucket = (unsigned) slot % READER_SORT_CACHE_ROWS;
    const char *disabled = getenv("TAGCACHE_TEST_DISABLE_READER_CACHE");
    if (disabled && atoi(disabled)) {
        if (!reader_song_fields(slot, fields, out)) {
            reader_sort_failed = true;
            return false;
        }
        return true;
    }
    bool hit = reader_sort_cache_valid[bucket] && reader_sort_cache[bucket].slot == slot;
    unsigned loaded = hit ? reader_sort_cache[bucket].loaded : 0;
    if (!hit || (loaded & fields) != fields) {
        unsigned requested = loaded | fields;
        tagcache_song_t song;
        if (!reader_song_fields(slot, requested, &song)) {
            reader_sort_failed = true;
            return false;
        }
        if (requested & TAGCACHE_FIELD_ALBUM_ARTIST) requested |= TAGCACHE_FIELD_ARTIST;
        reader_sort_cache[bucket].song = song;
        reader_song_rebase(&reader_sort_cache[bucket].song);
        reader_sort_cache[bucket].slot = slot;
        reader_sort_cache[bucket].loaded = requested;
        reader_sort_cache_valid[bucket] = true;
    }
    *out = reader_sort_cache[bucket].song;
    reader_song_rebase(out);
    return true;
}

const char *tagcache_song_display_title(const tagcache_song_t *song) {
    if (song->title[0]) return song->title;
    const char *slash = strrchr(song->path, '/');
    return slash ? slash + 1 : song->path;
}

typedef struct { uint32_t hash; int32_t slot; } reader_path_key_t;
typedef struct { int32_t slot, ordinal; } reader_member_t;
typedef struct { reader_member_t representative; int32_t first_id, count, start; } reader_group_record_t;
typedef struct { int32_t slot; unsigned char title[TAGCACHE_SORT_TEXT_PREFIX]; } reader_title_sort_t;
typedef struct {
    int32_t slot, first_seen;
    unsigned char path[TAGCACHE_SORT_PATH_PREFIX];
} reader_recency_sort_t;
typedef struct {
    reader_member_t member;
    unsigned char name[TAGCACHE_SORT_TEXT_PREFIX], aa[TAGCACHE_SORT_TEXT_PREFIX];
    union {
        unsigned char album[TAGCACHE_SORT_TEXT_PREFIX];
        struct { int32_t disc, track; } album_order;
    } secondary;
    unsigned char path[TAGCACHE_SORT_PATH_PREFIX];
} reader_member_sort_t;

_Static_assert(offsetof(reader_recency_sort_t, path) == 8, "recency path offset changed");
_Static_assert(sizeof(reader_recency_sort_t) == 72, "recency sort layout changed");
_Static_assert(offsetof(reader_member_sort_t, path) == 128, "member path offset changed");
_Static_assert(sizeof(reader_member_sort_t) == 192, "member sort layout changed");

#define READER_TEMP_BATCH_BYTES (64u * 1024u)

static int reader_compare_path(const void *a, const void *b, void *context) {
    (void) context;
    const reader_path_key_t *ka = a, *kb = b;
    if (ka->hash != kb->hash) return ka->hash < kb->hash ? -1 : 1;
    return (ka->slot > kb->slot) - (ka->slot < kb->slot);
}

static int reader_compare_title_sort(const void *a, const void *b, void *context) {
    (void) context;
    const reader_title_sort_t *ka = a, *kb = b;
    bool full_compare;
    int c = tagcache_sort_prefix_compare(ka->title, kb->title, sizeof(ka->title), &full_compare);
    if (!c && full_compare) {
        tagcache_song_t sa, sb;
        if (!reader_sort_song_fields(ka->slot, TAGCACHE_FIELD_TITLE | TAGCACHE_FIELD_PATH, &sa) ||
            !reader_sort_song_fields(kb->slot, TAGCACHE_FIELD_TITLE | TAGCACHE_FIELD_PATH, &sb)) {
            reader_sort_failed = true;
            return (ka->slot > kb->slot) - (ka->slot < kb->slot);
        }
        c = utf8_collate_compare(tagcache_song_display_title(&sa), tagcache_song_display_title(&sb));
    }
    return c ? c : (ka->slot > kb->slot) - (ka->slot < kb->slot);
}

static int reader_compare_recency_sort(const void *a, const void *b, void *context) {
    (void) context;
    const reader_recency_sort_t *ka = a, *kb = b;
    if (ka->first_seen != kb->first_seen) return ka->first_seen > kb->first_seen ? -1 : 1;
    if (!reader_compact_sort) {
        bool full_compare;
        int c = tagcache_sort_prefix_compare(ka->path, kb->path, sizeof(ka->path), &full_compare);
        if (!c && full_compare) {
            tagcache_song_t sa, sb;
            if (!reader_sort_song_fields(ka->slot, TAGCACHE_FIELD_PATH, &sa) ||
                !reader_sort_song_fields(kb->slot, TAGCACHE_FIELD_PATH, &sb)) {
                reader_sort_failed = true;
                return (ka->slot > kb->slot) - (ka->slot < kb->slot);
            }
            c = ascii_casecmp(sa.path, sb.path);
        }
        if (c) return c;
    }
    return (ka->slot > kb->slot) - (ka->slot < kb->slot);
}

static int reader_compare_order(const void *a, const void *b, void *context) {
    bool recency = *(bool *) context;
    int32_t ia = *(const int32_t *) a, ib = *(const int32_t *) b;
    tagcache_song_t sa, sb;
    unsigned fields = recency ? 0 : TAGCACHE_FIELD_TITLE | TAGCACHE_FIELD_PATH;
    if (!reader_sort_song_fields(ia, fields, &sa) || !reader_sort_song_fields(ib, fields, &sb)) {
        reader_sort_failed = true;
        return (ia > ib) - (ia < ib);
    }
    int c;
    if (recency && sa.first_seen != sb.first_seen) return sa.first_seen > sb.first_seen ? -1 : 1;
    if (recency) {
        if (reader_compact_sort) c = 0;
        else {
            /* Paths are needed only when first_seen ties. */
            if (!reader_sort_song_fields(ia, TAGCACHE_FIELD_PATH, &sa) ||
                !reader_sort_song_fields(ib, TAGCACHE_FIELD_PATH, &sb)) {
                reader_sort_failed = true;
                return (ia > ib) - (ia < ib);
            }
            c = ascii_casecmp(sa.path, sb.path);
        }
    } else c = utf8_collate_compare(tagcache_song_display_title(&sa), tagcache_song_display_title(&sb));
    return c ? c : (ia > ib) - (ia < ib);
}

static void reader_member_names(int kind, const reader_member_t *member, const tagcache_song_t *song,
                                char *name, char *aa) {
    aa[0] = '\0';
    if (kind == TAGCACHE_GROUP_ARTIST) {
        char names[TAGCACHE_ARTIST_SPLIT_MAX][TAGCACHE_PATH_MAX];
        int n = split_artist(song->artist, names);
        const char *picked = "";
        if (member->ordinal >= 0 && member->ordinal < n && member->ordinal < TAGCACHE_ARTIST_SPLIT_MAX)
            picked = names[member->ordinal];
        snprintf(name, TAGCACHE_PATH_MAX, "%.*s", TAGCACHE_PATH_MAX - 1, picked); /* rows are PATH_MAX-sized */
    } else if (kind == TAGCACHE_GROUP_ALBUM_ARTIST) {
        snprintf(name, TAGCACHE_PATH_MAX, "%s", song->album_artist);
    } else {
        snprintf(name, TAGCACHE_PATH_MAX, "%s", song->album);
        snprintf(aa, TAGCACHE_PATH_MAX, "%s", song->album_artist);
    }
}

static unsigned reader_member_name_field(int kind) {
    return kind == TAGCACHE_GROUP_ARTIST ? TAGCACHE_FIELD_ARTIST :
        kind == TAGCACHE_GROUP_ALBUM_ARTIST ? TAGCACHE_FIELD_ALBUM_ARTIST : TAGCACHE_FIELD_ALBUM;
}

static bool reader_member_sort_string(int kind, const reader_member_t *member, unsigned field,
                                      bool album_artist, char *out) {
    tagcache_song_t song;
    if (!reader_sort_song_fields(member->slot, field, &song)) {
        reader_sort_failed = true;
        return false;
    }
    char name[TAGCACHE_PATH_MAX], aa[TAGCACHE_PATH_MAX];
    reader_member_names(kind, member, &song, name, aa);
    snprintf(out, TAGCACHE_PATH_MAX, "%s", album_artist ? aa : name);
    return true;
}

static bool reader_make_member_sort(int kind, const reader_member_t *member,
                                    const tagcache_song_t *song, reader_member_sort_t *key) {
    char name[TAGCACHE_PATH_MAX], aa[TAGCACHE_PATH_MAX];
    memset(key, 0, sizeof(*key));
    key->member = *member;
    reader_member_names(kind, member, song, name, aa);
    utf8_collate_identity_prefix(name, key->name, sizeof(key->name));
    utf8_collate_identity_prefix(aa, key->aa, sizeof(key->aa));
    if (kind == TAGCACHE_GROUP_ALBUM) {
        key->secondary.album_order.disc = song->disc_number > 0 ? song->disc_number : 1;
        key->secondary.album_order.track = song->track_number;
    } else {
        utf8_collate_identity_prefix(song->album, key->secondary.album, sizeof(key->secondary.album));
    }
    if (!reader_compact_sort && !tagcache_sort_prefix(song->path, key->path, sizeof(key->path))) {
        reader_sort_failed = true;
        return false;
    }
    return true;
}

static int reader_compare_member_sort(const void *a, const void *b, void *context) {
    int kind = *(const int *)context;
    const reader_member_sort_t *ka = a, *kb = b;
    bool full_compare;
    int c = tagcache_sort_prefix_compare(ka->name, kb->name, sizeof(ka->name), &full_compare);
    if (!c && full_compare) {
        char na[TAGCACHE_PATH_MAX], nb[TAGCACHE_PATH_MAX];
        if (!reader_member_sort_string(kind, &ka->member, reader_member_name_field(kind), false, na) ||
            !reader_member_sort_string(kind, &kb->member, reader_member_name_field(kind), false, nb)) {
            reader_sort_failed = true;
            return (ka->member.slot > kb->member.slot) - (ka->member.slot < kb->member.slot);
        }
        c = utf8_collate_identity_compare(na, nb);
    }
    if (c) return c;

    c = tagcache_sort_prefix_compare(ka->aa, kb->aa, sizeof(ka->aa), &full_compare);
    if (!c && full_compare) {
        char aa[TAGCACHE_PATH_MAX], ab[TAGCACHE_PATH_MAX];
        if (!reader_member_sort_string(kind, &ka->member, TAGCACHE_FIELD_ALBUM_ARTIST, true, aa) ||
            !reader_member_sort_string(kind, &kb->member, TAGCACHE_FIELD_ALBUM_ARTIST, true, ab)) {
            reader_sort_failed = true;
            return (ka->member.slot > kb->member.slot) - (ka->member.slot < kb->member.slot);
        }
        c = utf8_collate_identity_compare(aa, ab);
    }
    if (c) return c;

    if (kind == TAGCACHE_GROUP_ALBUM) {
        int32_t da = ka->secondary.album_order.disc, db = kb->secondary.album_order.disc;
        if (da != db) return da < db ? -1 : 1;
        int32_t ta = ka->secondary.album_order.track, tb = kb->secondary.album_order.track;
        if (ta > 0 || tb > 0) {
            if (ta <= 0) return 1;
            if (tb <= 0) return -1;
            if (ta != tb) return ta < tb ? -1 : 1;
        }
    } else {
        c = tagcache_sort_prefix_compare(ka->secondary.album, kb->secondary.album,
                                         sizeof(ka->secondary.album), &full_compare);
        if (!c && full_compare) {
            tagcache_song_t sa, sb;
            if (!reader_sort_song_fields(ka->member.slot, TAGCACHE_FIELD_ALBUM, &sa) ||
                !reader_sort_song_fields(kb->member.slot, TAGCACHE_FIELD_ALBUM, &sb)) {
                reader_sort_failed = true;
                return (ka->member.slot > kb->member.slot) - (ka->member.slot < kb->member.slot);
            }
            c = utf8_collate_identity_compare(sa.album, sb.album);
        }
        if (c) return c;
    }

    if (!reader_compact_sort) {
        c = tagcache_sort_prefix_compare(ka->path, kb->path, sizeof(ka->path), &full_compare);
        if (!c && full_compare) {
            tagcache_song_t sa, sb;
            if (!reader_sort_song_fields(ka->member.slot, TAGCACHE_FIELD_PATH, &sa) ||
                !reader_sort_song_fields(kb->member.slot, TAGCACHE_FIELD_PATH, &sb)) {
                reader_sort_failed = true;
                return (ka->member.slot > kb->member.slot) - (ka->member.slot < kb->member.slot);
            }
            c = ascii_casecmp(sa.path, sb.path);
        }
        if (c) return c;
    }
    return (ka->member.slot > kb->member.slot) - (ka->member.slot < kb->member.slot);
}

static int reader_compare_member(const void *a, const void *b, void *context) {
    (void) context;
    const reader_member_t *ma = a, *mb = b;
    tagcache_song_t sa, sb;
    unsigned fields = TAGCACHE_FIELD_ALBUM;
    if (reader_sort_kind == TAGCACHE_GROUP_ARTIST) fields |= TAGCACHE_FIELD_ARTIST;
    else fields |= TAGCACHE_FIELD_ALBUM_ARTIST;
    if (!reader_sort_song_fields(ma->slot, fields, &sa) ||
        !reader_sort_song_fields(mb->slot, fields, &sb)) {
        reader_sort_failed = true;
        return (ma->slot > mb->slot) - (ma->slot < mb->slot);
    }
    char na[TAGCACHE_PATH_MAX], aa[TAGCACHE_PATH_MAX], nb[TAGCACHE_PATH_MAX], ab[TAGCACHE_PATH_MAX];
    reader_member_names(reader_sort_kind, ma, &sa, na, aa);
    reader_member_names(reader_sort_kind, mb, &sb, nb, ab);
    int c = utf8_collate_identity_compare(na, nb);
    if (!c) c = utf8_collate_identity_compare(aa, ab);
    if (c) return c;
    if (reader_sort_kind == TAGCACHE_GROUP_ALBUM) {
        int da = sa.disc_number > 0 ? sa.disc_number : 1, db = sb.disc_number > 0 ? sb.disc_number : 1;
        if (da != db) return da < db ? -1 : 1;
        int ta = sa.track_number, tb = sb.track_number;
        if (ta > 0 || tb > 0) {
            if (ta <= 0) return 1;
            if (tb <= 0) return -1;
            if (ta != tb) return ta < tb ? -1 : 1;
        }
    } else {
        c = utf8_collate_identity_compare(sa.album, sb.album);
        if (c) return c;
    }
    if (!reader_compact_sort) {
        /* Path is only needed after every earlier member key ties. */
        if (!reader_sort_song_fields(ma->slot, TAGCACHE_FIELD_PATH, &sa) ||
            !reader_sort_song_fields(mb->slot, TAGCACHE_FIELD_PATH, &sb)) {
            reader_sort_failed = true;
            return (ma->slot > mb->slot) - (ma->slot < mb->slot);
        }
        c = ascii_casecmp(sa.path, sb.path);
    } else c = 0;
    return c ? c : (ma->slot > mb->slot) - (ma->slot < mb->slot);
}

static bool reader_write_group(int kind, const reader_group_record_t *record, bool joined) {
    reader_group_record_t group = *record;
    if (kind == TAGCACHE_GROUP_ALBUM_ARTIST) group.representative.ordinal = joined; /* join mark, see tagcache_reader_join.h */
    if (kind == TAGCACHE_GROUP_ARTIST) {
        tagcache_song_t song;
        char name[TAGCACHE_PATH_MAX], aa[TAGCACHE_PATH_MAX], canonical[TAGCACHE_PATH_MAX];
        unsigned fields = TAGCACHE_FIELD_ALBUM_ARTIST;
        if (kind == TAGCACHE_GROUP_ALBUM) fields |= TAGCACHE_FIELD_ALBUM;
        if (!reader_song_fields(group.representative.slot, fields, &song)) return false;
        reader_member_names(kind, &group.representative, &song, name, aa);
        const char *value = scan_intern_find(name, canonical, sizeof(canonical)) ? canonical : name;
        if (update_failed) return false;
        int32_t length = (int32_t)strlen(value) + 1;
        off_t position = lseek(reader_artist_names_fd, 0, SEEK_END);
        if (position < 0 || position > INT32_MAX - length - (int32_t)sizeof(length) ||
            !write_fully(reader_artist_names_fd, &length, sizeof(length)) ||
            !write_fully(reader_artist_names_fd, value, (size_t)length)) return false;
        group.representative = (reader_member_t){ (int32_t)position, -1 };
    }
    if (!write_at(reader_group_fd[kind], &group, sizeof(group),
                          (off_t)reader_group_n[kind] * sizeof(group))) return false;
    reader_group_n[kind]++;
    return true;
}

static bool reader_build_groups(int kind, int scratch) {
    int keys = reader_create_temp();
    int sort_keys = reader_create_temp();
    reader_group_fd[kind] = reader_create_temp();
    reader_members_fd[kind] = reader_create_temp();
    bool ok = keys >= 0 && sort_keys >= 0 && reader_group_fd[kind] >= 0 && reader_members_fd[kind] >= 0;
    size_t sort_record_size = reader_compact_sort ? offsetof(reader_member_sort_t, path) : sizeof(reader_member_sort_t);
    size_t sort_batch_capacity = READER_TEMP_BATCH_BYTES / sort_record_size;
    unsigned char *batch = NULL;
    if (ok && sort_batch_capacity == 0) ok = false;
    size_t batch_used = 0;
    int64_t count = 0;
    unsigned fields = kind == TAGCACHE_GROUP_ARTIST ? TAGCACHE_FIELD_ARTIST | TAGCACHE_FIELD_ALBUM :
        kind == TAGCACHE_GROUP_ALBUM_ARTIST ? TAGCACHE_FIELD_ALBUM_ARTIST | TAGCACHE_FIELD_ALBUM :
        TAGCACHE_FIELD_ALBUM | TAGCACHE_FIELD_ALBUM_ARTIST;
    if (!reader_compact_sort) fields |= TAGCACHE_FIELD_PATH;
    reader_sort_kind = kind;
    reader_sort_failed = false;
    for (int32_t slot = 0; ok && slot < ent_count; slot++) {
        struct index_entry idx;
        ok = reader_index(slot, &idx);
        if (!ok || (idx.flag & FLAG_DELETED)) continue;
        tagcache_song_t song;
        ok = reader_sort_song_fields(slot, fields, &song);
        if (!ok) break;
        int n = 1;
        if (kind == TAGCACHE_GROUP_ARTIST) {
            char names[TAGCACHE_ARTIST_SPLIT_MAX][TAGCACHE_PATH_MAX];
            n = split_artist(song.artist, names);
        }
        for (int j = 0; ok && j < n; j++) {
            reader_member_t member = {slot, j};
            reader_member_sort_t key;
            ok = reader_make_member_sort(kind, &member, &song, &key);
            if (ok && batch == NULL) {
                batch = (unsigned char *)malloc(READER_TEMP_BATCH_BYTES);
                if (batch == NULL) ok = false;
            }
            if (ok) {
                memcpy(batch + batch_used * sort_record_size, &key, sort_record_size);
                batch_used++;
                count++;
                if (batch_used == sort_batch_capacity) {
                    ok = write_at(sort_keys, batch, batch_used * sort_record_size,
                                          (off_t)(count - (int64_t)batch_used) * (off_t)sort_record_size);
                    if (ok) batch_used = 0;
                }
            }
        }
    }
    if (ok && batch_used != 0)
        ok = write_at(sort_keys, batch, batch_used * sort_record_size,
                              (off_t)(count - (int64_t)batch_used) * (off_t)sort_record_size);
    free(batch);
    batch = NULL;
    if (ok) ok = tc_sort_fd(sort_keys, sort_record_size, count,
                            reader_compare_member_sort, &kind, scratch) && !reader_sort_failed;
    if (ok && count != 0) {
        batch = (unsigned char *)malloc(READER_TEMP_BATCH_BYTES);
        if (batch == NULL) ok = false;
    }
    for (int64_t at = 0; ok && at < count;) {
        size_t n = (size_t)(count - at);
        size_t capacity = READER_TEMP_BATCH_BYTES / sort_record_size;
        if (n > capacity) n = capacity;
        ok = tc_read_full(sort_keys, batch, n * sort_record_size, (off_t)at * (off_t)sort_record_size);
        if (ok) {
            for (size_t j = 0; j < n; j++) {
                reader_member_t member;
                memcpy(&member, batch + j * sort_record_size, sizeof(member));
                memcpy(batch + j * sizeof(member), &member, sizeof(member));
            }
            ok = write_at(keys, batch, n * sizeof(reader_member_t),
                                  (off_t)at * (off_t)sizeof(reader_member_t));
        }
        at += (int64_t)n;
    }
    reader_group_record_t group = {0};
    bool joined = false;
    char previous[TAGCACHE_PATH_MAX] = "", previous_aa[TAGCACHE_PATH_MAX] = "";
    unsigned name_fields = kind == TAGCACHE_GROUP_ARTIST ? TAGCACHE_FIELD_ARTIST :
        kind == TAGCACHE_GROUP_ALBUM_ARTIST ? TAGCACHE_FIELD_ALBUM_ARTIST :
        TAGCACHE_FIELD_ALBUM | TAGCACHE_FIELD_ALBUM_ARTIST;
    size_t member_batch_capacity = READER_TEMP_BATCH_BYTES / sizeof(reader_member_t);
    for (int64_t at = 0; ok && at < count;) {
        size_t n = (size_t)(count - at);
        if (n > member_batch_capacity) n = member_batch_capacity;
        ok = tc_read_full(keys, batch, n * sizeof(reader_member_t),
                           (off_t)at * (off_t)sizeof(reader_member_t));
        for (size_t j = 0; ok && j < n; j++) {
            reader_member_t member;
            tagcache_song_t song;
            char name[TAGCACHE_PATH_MAX], aa[TAGCACHE_PATH_MAX];
            memcpy(&member, batch + j * sizeof(member), sizeof(member));
            ok = reader_sort_song_fields(member.slot, name_fields, &song);
            if (!ok) break;
            reader_member_names(kind, &member, &song, name, aa);
            if (!group.count || ascii_casecmp(previous, name) || ascii_casecmp(previous_aa, aa)) {
                if (group.count) ok = reader_write_group(kind, &group, joined);
                group = (reader_group_record_t) {member, member.slot + 1, 0, (int32_t)(at + (int64_t)j)};
                joined = false;
                snprintf(previous, sizeof(previous), "%s", name);
                snprintf(previous_aa, sizeof(previous_aa), "%s", aa);
            }
            group.count++;
            joined |= reader_join_marked(member.slot);
            if (member.slot + 1 < group.first_id) {
                group.first_id = member.slot + 1;
                group.representative = member;
            }
            int32_t id = member.slot + 1;
            memcpy(batch + j * sizeof(id), &id, sizeof(id));
        }
        if (ok) ok = write_at(reader_members_fd[kind], batch, n * sizeof(int32_t),
                                      (off_t)at * (off_t)sizeof(int32_t));
        at += (int64_t)n;
    }
    if (ok && group.count) ok = reader_write_group(kind, &group, joined);
    free(batch);
    if (keys >= 0) close(keys);
    if (sort_keys >= 0) close(sort_keys);
    return ok;
}

static bool reader_build_album_order(int sort, int scratch) {
    READER->album_year_known_count = -1;
    int count = reader_group_n[TAGCACHE_GROUP_ALBUM];
    int keys = reader_create_temp();
    reader_album_order_fd[sort] = reader_create_temp();
    reader_album_inverse_fd[sort] = reader_create_temp();
    bool ok = keys >= 0 && reader_album_order_fd[sort] >= 0 &&
              reader_album_inverse_fd[sort] >= 0 &&
              ftruncate(reader_album_inverse_fd[sort], (off_t)count * sizeof(int32_t)) == 0;
    size_t capacity = READER_TEMP_BATCH_BYTES / sizeof(reader_album_order_key_t);
    reader_album_order_key_t *batch = ok ? malloc(READER_TEMP_BATCH_BYTES) : NULL;
    if (ok && !batch) ok = false;
    size_t used = 0;
    for (int rank = 0; ok && rank < count; rank++) {
        reader_group_record_t group;
        if (!tc_read_full(reader_group_fd[TAGCACHE_GROUP_ALBUM], &group, sizeof(group),
                          (off_t)rank * sizeof(group))) { ok = false; break; }
        int32_t value = sort == 0 ? INT32_MIN : INT32_MAX;
        int32_t album_artist_rank = 0;
        if (sort == 2) {
            tagcache_group_t album;
            if (!reader_group_at(TAGCACHE_GROUP_ALBUM, rank, &album)) { ok = false; break; }
            album_artist_rank = reader_group_index(TAGCACHE_GROUP_ALBUM_ARTIST, album.album_artist, "");
            if (album_artist_rank < 0) { ok = false; break; }
        }
        for (int member = 0; member < group.count; member++) {
            int32_t id;
            struct index_entry idx;
            off_t member_off = (off_t)(group.start + member) * sizeof(id);
            if (!tc_read_full(reader_members_fd[TAGCACHE_GROUP_ALBUM], &id, sizeof(id), member_off) ||
                id <= 0 || !reader_index(id - 1, &idx)) { ok = false; break; }
            if (sort == 0) {
                if (idx.tag_seek[tag_commitid] > value) value = idx.tag_seek[tag_commitid];
            } else {
                int32_t year = idx.tag_seek[tag_year];
                if (year > 0 && year < value) value = year;
            }
        }
        if (!ok) break;
        batch[used++] = (reader_album_order_key_t){rank, value, album_artist_rank};
        if (used == capacity || rank + 1 == count) {
            off_t off = (off_t)(rank + 1 - (int)used) * sizeof(*batch);
            ok = write_at(keys, batch, used * sizeof(*batch), off);
            used = 0;
        }
    }
    if (ok) ok = tc_sort_fd(keys, sizeof(reader_album_order_key_t), count,
                            reader_compare_album_order, &sort, scratch);
    free(batch);
    batch = NULL;
    if (ok && count > 0) {
        batch = malloc(READER_TEMP_BATCH_BYTES);
        if (!batch) ok = false;
    }
    size_t read_capacity = READER_TEMP_BATCH_BYTES / sizeof(reader_album_order_key_t);
    for (int rank = 0; ok && rank < count;) {
        size_t n = (size_t)(count - rank);
        if (n > read_capacity) n = read_capacity;
        ok = tc_read_full(keys, batch, n * sizeof(*batch), (off_t)rank * sizeof(*batch));
        for (size_t i = 0; ok && i < n; i++) {
            reader_album_order_key_t *key = &batch[i];
            int32_t sorted_rank = rank + (int32_t)i;
            ok = write_at(reader_album_order_fd[sort], &key->canonical_rank,
                                  sizeof(key->canonical_rank), (off_t)sorted_rank * sizeof(int32_t)) &&
                 write_at(reader_album_inverse_fd[sort], &sorted_rank, sizeof(sorted_rank),
                                  (off_t)key->canonical_rank * sizeof(int32_t));
        }
        rank += (int)n;
    }
    free(batch);
    if (keys >= 0) close(keys);
    return ok;
}

bool reader_build_indexes(void) {
    reader_close_indexes();
    /* Album-order construction already looks up the newly sorted groups. */
    reader_loaded_index_version = tagcache_write_index_version();
    reader_reset_cache();
    if (!scan_intern_init()) return false;
    reader_artist_names_fd = reader_create_temp();
    reader_title_fd = reader_create_temp();
    reader_recency_fd = reader_create_temp();
    reader_path_fd = reader_create_temp();
    int title_keys = reader_create_temp();
    int recency_keys = reader_create_temp();
    int scratch = reader_create_temp();
    bool ok = reader_artist_names_fd >= 0 && reader_title_fd >= 0 && reader_recency_fd >= 0 && reader_path_fd >= 0 &&
              title_keys >= 0 && recency_keys >= 0 && scratch >= 0;
    size_t title_record_size = sizeof(reader_title_sort_t);
    size_t recency_record_size = reader_compact_sort ? offsetof(reader_recency_sort_t, path) : sizeof(reader_recency_sort_t);
    size_t path_record_size = sizeof(reader_path_key_t);
    size_t decorate_capacity = READER_TEMP_BATCH_BYTES / (title_record_size + recency_record_size + path_record_size);
    unsigned char *batch = NULL;
    if (ok && decorate_capacity == 0) ok = false;
    size_t batch_used = 0;
    live_count = 0;
    reader_sort_failed = false;
    for (int32_t slot = 0; ok && slot < ent_count; slot++) {
        struct index_entry idx;
        ok = reader_index(slot, &idx);
        if (!ok || (idx.flag & FLAG_DELETED)) continue;
        tagcache_song_t song;
        ok = reader_sort_song_fields(slot, TAGCACHE_FIELD_TITLE | TAGCACHE_FIELD_PATH, &song);
        if (!ok || !song.path[0]) { reader_sort_failed = true; ok = false; break; }
        reader_title_sort_t title = {0};
        reader_recency_sort_t recency = {0};
        title.slot = slot;
        recency.slot = slot;
        recency.first_seen = idx.tag_seek[tag_commitid];
        const char *display_title = tagcache_song_display_title(&song);
        utf8_collate_prefix(display_title, title.title, sizeof(title.title));
        if (!reader_compact_sort && !tagcache_sort_prefix(song.path, recency.path, sizeof(recency.path))) {
            reader_sort_failed = true;
            ok = false;
            break;
        }
        reader_path_key_t path = {fnv1a(song.path, strlen(song.path)), slot};
        if (batch == NULL) {
            batch = (unsigned char *)malloc(READER_TEMP_BATCH_BYTES);
            if (batch == NULL) { ok = false; break; }
        }
        memcpy(batch + batch_used * title_record_size, &title, title_record_size);
        unsigned char *recency_batch = batch + decorate_capacity * title_record_size;
        unsigned char *path_batch = recency_batch + decorate_capacity * recency_record_size;
        memcpy(recency_batch + batch_used * recency_record_size, &recency, recency_record_size);
        memcpy(path_batch + batch_used * path_record_size, &path, path_record_size);
        batch_used++;
        live_count++;
        if (batch_used == decorate_capacity) {
            off_t first = (off_t)(live_count - (int32_t)batch_used);
            ok = write_at(title_keys, batch, batch_used * title_record_size,
                                  first * (off_t)title_record_size) &&
                 write_at(recency_keys, recency_batch, batch_used * recency_record_size,
                                  first * (off_t)recency_record_size) &&
                 write_at(reader_path_fd, path_batch, batch_used * path_record_size,
                                  first * (off_t)path_record_size);
            if (ok) batch_used = 0;
        }
    }
    if (ok && batch_used != 0) {
        unsigned char *recency_batch = batch + decorate_capacity * title_record_size;
        unsigned char *path_batch = recency_batch + decorate_capacity * recency_record_size;
        off_t first = (off_t)(live_count - (int32_t)batch_used);
        ok = write_at(title_keys, batch, batch_used * title_record_size,
                              first * (off_t)title_record_size) &&
             write_at(recency_keys, recency_batch, batch_used * recency_record_size,
                              first * (off_t)recency_record_size) &&
             write_at(reader_path_fd, path_batch, batch_used * path_record_size,
                              first * (off_t)path_record_size);
    }
    free(batch);
    batch = NULL;
    if (ok) ok = tc_sort_fd(title_keys, title_record_size, live_count,
                            reader_compare_title_sort, NULL, scratch) && !reader_sort_failed;
    if (ok) ok = tc_sort_fd(recency_keys, recency_record_size, live_count,
                            reader_compare_recency_sort, NULL, scratch) && !reader_sort_failed;
    if (ok) ok = tc_sort_fd(reader_path_fd, sizeof(reader_path_key_t), live_count, reader_compare_path, NULL, scratch);
    if (ok && live_count != 0) {
        batch = (unsigned char *)malloc(READER_TEMP_BATCH_BYTES);
        if (batch == NULL) ok = false;
    }
    size_t writeback_capacity = READER_TEMP_BATCH_BYTES / (title_record_size + recency_record_size);
    unsigned char *title_batch = batch;
    unsigned char *recency_batch = batch ? batch + writeback_capacity * title_record_size : NULL;
    for (int32_t rank = 0; ok && rank < live_count;) {
        size_t n = (size_t)(live_count - rank);
        if (n > writeback_capacity) n = writeback_capacity;
        ok = tc_read_full(title_keys, title_batch, n * title_record_size,
                           (off_t)rank * (off_t)title_record_size) &&
             tc_read_full(recency_keys, recency_batch, n * recency_record_size,
                           (off_t)rank * (off_t)recency_record_size);
        if (ok) {
            for (size_t j = 0; j < n; j++) {
                int32_t slot;
                memcpy(&slot, title_batch + j * title_record_size, sizeof(slot));
                memcpy(title_batch + j * sizeof(slot), &slot, sizeof(slot));
                memcpy(&slot, recency_batch + j * recency_record_size, sizeof(slot));
                memcpy(recency_batch + j * sizeof(slot), &slot, sizeof(slot));
            }
            ok = write_at(reader_title_fd, title_batch, n * sizeof(int32_t),
                                  (off_t)rank * (off_t)sizeof(int32_t)) &&
                 write_at(reader_recency_fd, recency_batch, n * sizeof(int32_t),
                                  (off_t)rank * (off_t)sizeof(int32_t));
        }
        rank += (int32_t)n;
    }
    for (int kind = 0; ok && kind < 2; kind++) {
        reader_rank_fd[kind] = reader_create_temp();
        ok = reader_rank_fd[kind] >= 0 && ftruncate(reader_rank_fd[kind], (off_t) ent_count * sizeof(int32_t)) == 0;
        for (int32_t rank = 0; ok && rank < live_count; rank++) {
            int32_t slot, stored = rank + 1;
            ok = tc_read_full(kind ? reader_recency_fd : reader_title_fd, &slot, sizeof(slot),
                               (off_t) rank * sizeof(slot)) &&
                 write_at(reader_rank_fd[kind], &stored, sizeof(stored), (off_t) slot * sizeof(stored));
        }
    }
    for (int kind = 0; ok && kind < 3; kind++) ok = reader_build_groups(kind, scratch);
    for (int sort = 0; ok && sort < 3; sort++) ok = reader_build_album_order(sort, scratch);
    if (scratch >= 0) close(scratch);
    if (title_keys >= 0) close(title_keys);
    if (recency_keys >= 0) close(recency_keys);
    free(batch);
    reader_reset_cache();
    if (!ok) reader_close_indexes();
    else {
        reader_loaded_index_version = tagcache_write_index_version();
        reader_title_order_version = 4u;
    }
    return ok;
}

/* Rebuild every derived component into the isolated current-version filename set. The
 * writer publishes the new metadata only after syncing the complete set, so
 * any failure leaves the prior metadata and files usable. */
bool reader_migrate_indexes(int32_t gen, bool join) {
    if (reader_loaded_index_version >= TC_INDEX_MIGRATE_BELOW) return true;
    struct tc_index_meta old_meta;
    char meta_path[640], meta_tmp[680];
    int n = snprintf(meta_path, sizeof(meta_path), "%s/database_idx.tcd.g%d.imeta", db_dir, gen);
    if (n < 0 || (size_t)n >= sizeof(meta_path)) return false;
    int old_fd = open(meta_path, O_RDONLY);
    bool have_old_meta = old_fd >= 0 && tc_read_full(old_fd, &old_meta, sizeof(old_meta), 0);
    if (old_fd >= 0) close(old_fd);
    if (!have_old_meta || old_meta.version >= TC_INDEX_MIGRATE_BELOW) return false;
    reader_compact_sort = false;
    if (!reader_join_build(join) || !reader_build_indexes()) {
        reader_close_indexes();
        return false;
    }
    if (!reader_write_indexes(gen)) {
        reader_close_indexes();
        return false;
    }
    reader_close_indexes();
    if (reader_open_indexes(gen) == 1 && reader_loaded_index_version == TC_INDEX_VERSION) return true;

    /* Defensive rollback if the just-published set fails validation when
     * reopened. The prior-version files remain untouched. */
    n = snprintf(meta_tmp, sizeof(meta_tmp), "%s.tmp", meta_path);
    bool restored = n >= 0 && (size_t)n < sizeof(meta_tmp);
    int restore_fd = restored ? open(meta_tmp, O_CREAT | O_TRUNC | O_WRONLY, 0644) : -1;
    restored = restored && restore_fd >= 0 && write_fully(restore_fd, &old_meta, sizeof(old_meta)) &&
               fsync(restore_fd) == 0;
    if (restore_fd >= 0 && close(restore_fd) != 0) restored = false;
    if (restored) restored = rename(meta_tmp, meta_path) == 0;
    if (restored) (void)library_fsync_dir(db_dir);
    else unlink(meta_tmp);
    reader_close_indexes();
    (void)reader_open_indexes(gen);
    return false;
}

int32_t reader_find_path(const char *path) {
    if (reader_legacy_active) return legacy_find_path(path);
    uint32_t hash = fnv1a(path, strlen(path));
    int32_t lo = 0, hi = live_count;
    reader_path_key_t key;
    while (lo < hi) {
        int32_t mid = lo + (hi - lo) / 2;
        if (!tc_read_full(reader_path_fd, &key, sizeof(key), (off_t) mid * sizeof(key))) return -1;
        if (key.hash < hash) lo = mid + 1; else hi = mid;
    }
    for (; lo < live_count; lo++) {
        if (!tc_read_full(reader_path_fd, &key, sizeof(key), (off_t) lo * sizeof(key)) || key.hash != hash)
            break;
        struct index_entry idx;
        char value[TAGCACHE_PATH_MAX];
        if (!reader_index(key.slot, &idx) ||
            !reader_string(tag_filename, idx.tag_seek[tag_filename], key.slot, value, sizeof(value))) return -1;
        if (!strcmp(value, path)) return key.slot;
    }
    return -1;
}

bool reader_order_song(int fd, bool recency, int32_t rank, tagcache_song_t *out) {
    if (reader_legacy_active) return legacy_order_song(recency, rank, out);
    int32_t slot;
    return rank >= 0 && rank < live_count &&
           tc_read_full(fd, &slot, sizeof(slot), (off_t) rank * sizeof(slot)) &&
           (out ? reader_song(slot, out) : true);
}

bool reader_group_at(int kind, int index, tagcache_group_t *out) {
    if (reader_legacy_active) return legacy_group_at(kind, index, out);
    if (kind < 0 || kind > 2 || index < 0 || index >= reader_group_n[kind]) return false;
    reader_group_record_t group;
    if (!tc_read_full(reader_group_fd[kind], &group, sizeof(group), (off_t) index * sizeof(group)))
        return false;
    if (!out) return true;
    if (kind == TAGCACHE_GROUP_ARTIST) {
        int32_t length;
        if (group.representative.ordinal != -1 || group.representative.slot < 0 ||
            !tc_read_full(reader_artist_names_fd, &length, sizeof(length), group.representative.slot) ||
            length <= 0 || (size_t)length > sizeof(out->name_storage) ||
            !tc_read_full(reader_artist_names_fd, out->name_storage, (size_t)length,
                            (off_t)group.representative.slot + sizeof(length)) ||
            out->name_storage[length - 1] != '\0' || memchr(out->name_storage, '\0', (size_t)length - 1)) return false;
        out->album_artist_storage[0] = '\0';
    } else {
        tagcache_song_t song;
        unsigned fields = TAGCACHE_FIELD_ALBUM_ARTIST;
        if (kind == TAGCACHE_GROUP_ALBUM) fields |= TAGCACHE_FIELD_ALBUM;
        if (!reader_song_fields(group.representative.slot, fields, &song)) return false;
        reader_member_names(kind, &group.representative, &song, out->name_storage, out->album_artist_storage);
    }
    out->name = out->name_storage;
    out->album_artist = out->album_artist_storage;
    out->song_count = group.count;
    out->first_song_id = group.first_id;
    return true;
}

int reader_group_index(int kind, const char *name, const char *aa) {
    if (reader_legacy_active) return legacy_group_index(kind, name, aa);
    if (kind < 0 || kind > 2) return -1;
    int lo = 0, hi = reader_group_n[kind];
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        tagcache_group_t group;
        if (!reader_group_at(kind, mid, &group)) return -1;
        int c = reader_group_name_compare(group.name, name ? name : "");
        if (!c && kind == TAGCACHE_GROUP_ALBUM) c = reader_group_name_compare(group.album_artist, aa ? aa : "");
        if (!c) return mid;
        if (c < 0) lo = mid + 1; else hi = mid;
    }
    return -1;
}

int reader_group_ids(int kind, int group_index, int offset, int32_t *ids, int max) {
    if (reader_legacy_active) return legacy_group_ids(kind, group_index, offset, ids, max);
    if (kind < 0 || kind > 2 || group_index < 0 || group_index >= reader_group_n[kind] || !ids || max <= 0) return 0;
    if (offset < 0) offset = 0;
    reader_group_record_t group;
    if (!tc_read_full(reader_group_fd[kind], &group, sizeof(group), (off_t) group_index * sizeof(group)))
        return 0;
    if (offset >= group.count) return 0;
    int n = group.count - offset;
    if (n > max) n = max;
    if (!tc_read_full(reader_members_fd[kind], ids, (size_t) n * sizeof(*ids),
                      ((off_t) group.start + offset) * sizeof(*ids))) return 0;
    return n;
}

int32_t reader_rank_of(int32_t slot, bool recency) {
    if (reader_legacy_active) return legacy_rank_of(slot, recency);
    int32_t rank;
    if (slot < 0 || slot >= ent_count || !tc_read_full(reader_rank_fd[recency ? 1 : 0], &rank, sizeof(rank),
                                                    (off_t) slot * sizeof(rank))) return -1;
    return rank - 1;
}
