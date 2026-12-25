/* Hatsune Miku: Project DIVA Future Tone (CUSA05030) — DivaModLoader-parity runtime hooks:
 *   1. 300-song SaveData limit bypass (+4096 overflow PvRecord slots, persisted to
 *      <savedata_root>/ftml_ext_savedata.bin) + 4 trophy-loop crash fixes.
 *   2. Unlimited 32-bit PV ID bypass (up to 10 digits: 0 .. 2,147,483,646, matching
 *      MegaMix+ DivaModLoader 0.0.11+):
 *      - Relaxes 0x5305bf PVID upper bound from 0x3e8 (1000) to 0x7fffffff.
 *      - Hooks the pv_db loader loop at 0x51aa15 so instead of linearly iterating
 *        0..MAX_PVID (which would stall at >10000), it visits 0..999 plus ONLY the
 *        actual custom PVIDs (>= 1000) present in /app0/rom/ftml_extra_pvids.txt,
 *        /app0/rom/pv_db.txt, and /app0/rom/mod_pv_db.txt.
 *
 * Both patches auto-enable when FT (CUSA05030) code signatures match.
 * Opt-out env vars: BB_SONG_LIMIT_PATCH=0, BB_PVID_LIMIT_PATCH=0. */
#define _GNU_SOURCE
#include "runtime.h"
#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <direct.h>
#define songlimit_mkdir(p) _mkdir(p)
#else
#define songlimit_mkdir(p) mkdir((p), 0755)
#endif

#define FT_PV_RECORD_SIZE      0xc1cu
#define FT_NATIVE_SLOTS        300u
#define FT_MAX_OVERFLOW_SLOTS  4096u
#define FT_MAX_EXTRA_PVIDS     16384u
#define FT_MAX_PVID            2147483646u /* 0x7ffffffe (< 0x7fffffff) */

/* SaveData / PvRecord offsets (FT CUSA05030) */
#define FT_OFF_FLAG_OVERRIDE   0xb37800u
#define FT_OFF_CUSTOMIZE_OVR   0x0e0c30u
#define FT_OFF_PV_RECORD_INIT  0x0e2010u
#define FT_OFF_FIND_OR_ALLOC   0x0e2570u
#define FT_OFF_GET_CUSTOMIZE   0x0e42c0u
#define FT_OFF_GET_CUSTOM_RO   0x0e4380u
#define FT_OFF_GET_SOUND_CUST  0x0e4420u
#define FT_OFF_TROPHY_LOOP_1   0x0e7507u
#define FT_OFF_TROPHY_LOOP_2   0x0e76b7u
#define FT_OFF_TROPHY_LOOP_3   0x0e78b7u
#define FT_OFF_TROPHY_LOOP_4   0x0e7a56u

/* pv_db / PVID loader offsets (FT CUSA05030) */
#define FT_OFF_PVDB_RESERVE_C  0x51a620u
#define FT_OFF_PVDB_RESERVE_M  0x51a629u
#define FT_OFF_PVDB_RESERVE_E  0x51a668u
#define FT_OFF_PVDB_LOOP_TOP   0x51a8c0u
#define FT_OFF_PVDB_LOOP_INC   0x51aa15u
#define FT_OFF_PVDB_LOOP_EXIT  0x51aa25u
#define FT_OFF_PVID_CMP        0x5305bfu
#define FT_OFF_PVDB_DATE_CMP   0x520c2du
#define FT_OFF_GET_LANG_DIR    0x204d80u

#define FT_EXT_SAVE_MAGIC      "FTEXTSV1"
#define FT_EXT_SAVE_VERSION    1u

typedef struct {
    char     magic[8];
    uint32_t version;
    uint32_t record_size;
    uint32_t count;
    uint32_t reserved;
} ExtSaveHeader;

static uint8_t        *g_image = NULL;
static int             g_songlimit_active = 0;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t        *g_overflow = NULL;
static uint32_t        g_overflow_count = 0;
static int             g_loaded = 0;

/* Extra PVIDs (>= 1000, sorted ascending, deduplicated) */
static pthread_mutex_t g_pvid_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t       *g_extra_pvids = NULL;
static uint32_t        g_extra_pvid_count = 0;
static int             g_extra_pvids_loaded = 0;

static void make_parent_dirs(const char *file_path) {
    char buf[4096];
    snprintf(buf, sizeof(buf), "%s", file_path);
    for (char *p = buf + 1; *p; ++p) {
        if (*p == '/' || *p == '\\') {
            char saved = *p;
            *p = '\0';
            if (!(p - buf == 2 && buf[1] == ':')) {
                (void)songlimit_mkdir(buf);
            }
            *p = saved;
        }
    }
}

static void ext_save_path(char *out, size_t size) {
    const char *env = getenv("BB_SAVEDATA_DIR");
    if (env && *env) {
        snprintf(out, size, "%s/ftml_ext_savedata.bin", env);
        return;
    }
    const char *user_dir = runtime_file_user_dir();
    if (user_dir && *user_dir) {
        snprintf(out, size, "%s/savedata/ftml_ext_savedata.bin", user_dir);
    } else {
        snprintf(out, size, "ftml_ext_savedata.bin");
    }
}

static void load_overflow_locked(void) {
    if (g_loaded) return;
    g_loaded = 1;
    if (!g_overflow) {
        g_overflow = (uint8_t *)calloc(FT_MAX_OVERFLOW_SLOTS, FT_PV_RECORD_SIZE);
        if (!g_overflow) return;
    }
    char path[4096];
    ext_save_path(path, sizeof(path));
    FILE *f = fopen(path, "rb");
    if (!f) return;

    ExtSaveHeader hdr;
    if (fread(&hdr, sizeof(hdr), 1, f) != 1 ||
        memcmp(hdr.magic, FT_EXT_SAVE_MAGIC, 8) != 0 ||
        hdr.version != FT_EXT_SAVE_VERSION ||
        hdr.record_size != FT_PV_RECORD_SIZE) {
        fclose(f);
        return;
    }

    uint32_t to_read = hdr.count;
    if (to_read > FT_MAX_OVERFLOW_SLOTS) to_read = FT_MAX_OVERFLOW_SLOTS;
    if (to_read > 0) {
        size_t got = fread(g_overflow, FT_PV_RECORD_SIZE, to_read, f);
        g_overflow_count = (uint32_t)got;
        printf("PATCH: SongLimit loaded %u overflow PvRecord(s) from %s\n",
               g_overflow_count, path);
    }
    fclose(f);
}

static void flush_ext_modules(void);

void runtime_songlimit_flush(void) {
    flush_ext_modules();
    if (!g_songlimit_active) return;
    pthread_mutex_lock(&g_lock);
    if (!g_overflow || g_overflow_count == 0) {
        pthread_mutex_unlock(&g_lock);
        return;
    }
    char path[4096], tmp[4112];
    ext_save_path(path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    make_parent_dirs(path);

    FILE *f = fopen(tmp, "wb");
    if (!f) {
        pthread_mutex_unlock(&g_lock);
        return;
    }

    ExtSaveHeader hdr;
    memcpy(hdr.magic, FT_EXT_SAVE_MAGIC, 8);
    hdr.version = FT_EXT_SAVE_VERSION;
    hdr.record_size = FT_PV_RECORD_SIZE;
    hdr.count = g_overflow_count;
    hdr.reserved = 0;

    int ok = (fwrite(&hdr, sizeof(hdr), 1, f) == 1) &&
             (fwrite(g_overflow, FT_PV_RECORD_SIZE, g_overflow_count, f) == g_overflow_count);
    if (fclose(f) != 0) ok = 0;
    if (ok) {
#ifdef _WIN32
        (void)remove(path);
#endif
        if (rename(tmp, path) != 0) {
            (void)remove(tmp);
        }
    } else {
        (void)remove(tmp);
    }
    pthread_mutex_unlock(&g_lock);
}

#if defined(__x86_64__) || defined(_M_X64)

/* -------------------- Part A: Unlimited 32-bit PVID Loader -------------------- */

static int cmp_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a;
    uint32_t y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

static void add_extra_pvid_raw(uint32_t id) {
    if (id < 1000u || id > FT_MAX_PVID) return;
    if (g_extra_pvid_count >= FT_MAX_EXTRA_PVIDS) return;
    if (!g_extra_pvids) {
        g_extra_pvids = (uint32_t *)malloc(FT_MAX_EXTRA_PVIDS * sizeof(uint32_t));
        if (!g_extra_pvids) return;
    }
    g_extra_pvids[g_extra_pvid_count++] = id;
}

static void scan_pvid_list_file(const char *host_path) {
    FILE *f = fopen(host_path, "rb");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        const char *p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == '#' || *p == '\0' || *p == '\r' || *p == '\n') continue;
        if (p[0] == 'p' && p[1] == 'v' && p[2] == '_') p += 3;
        if (!isdigit((unsigned char)*p)) continue;
        char *end = NULL;
        unsigned long long val = strtoull(p, &end, 10);
        if (end > p && val >= 1000ULL && val <= (unsigned long long)FT_MAX_PVID) {
            add_extra_pvid_raw((uint32_t)val);
        }
    }
    fclose(f);
}

static void scan_pv_db_file(const char *host_path) {
    FILE *f = fopen(host_path, "rb");
    if (!f) return;
    char line[2048];
    uint32_t last_seen = 0;
    while (fgets(line, sizeof(line), f)) {
        const char *p = line;
        if ((unsigned char)p[0] == 0xef && (unsigned char)p[1] == 0xbb && (unsigned char)p[2] == 0xbf) {
            p += 3; /* UTF-8 BOM */
        }
        if (p[0] != 'p' || p[1] != 'v' || p[2] != '_') continue;
        p += 3;
        if (!isdigit((unsigned char)*p)) continue;
        char *end = NULL;
        unsigned long long val = strtoull(p, &end, 10);
        if (end > p && *end == '.' && val >= 1000ULL && val <= (unsigned long long)FT_MAX_PVID) {
            uint32_t id = (uint32_t)val;
            if (id != last_seen) {
                add_extra_pvid_raw(id);
                last_seen = id;
            }
        }
    }
    fclose(f);
}

static void ensure_extra_pvids_loaded(void) {
    pthread_mutex_lock(&g_pvid_lock);
    if (g_extra_pvids_loaded) {
        pthread_mutex_unlock(&g_pvid_lock);
        return;
    }
    g_extra_pvids_loaded = 1;

    char host_path[4096];
    const char *env_list = getenv("BB_EXTRA_PVIDS_FILE");
    if (env_list && *env_list) {
        scan_pvid_list_file(env_list);
    }
    if (runtime_file_translate("/app0/rom/ftml_extra_pvids.txt", host_path, sizeof(host_path)) == 0) {
        scan_pvid_list_file(host_path);
    }
    if (runtime_file_translate("/app0/rom/pv_db.txt", host_path, sizeof(host_path)) == 0) {
        scan_pv_db_file(host_path);
    }
    if (runtime_file_translate("/app0/rom/mod_pv_db.txt", host_path, sizeof(host_path)) == 0) {
        scan_pv_db_file(host_path);
    }

    if (g_extra_pvid_count > 1) {
        qsort(g_extra_pvids, g_extra_pvid_count, sizeof(uint32_t), cmp_u32);
        uint32_t w = 1;
        for (uint32_t r = 1; r < g_extra_pvid_count; ++r) {
            if (g_extra_pvids[r] != g_extra_pvids[w - 1]) {
                g_extra_pvids[w++] = g_extra_pvids[r];
            }
        }
        g_extra_pvid_count = w;
    }
    if (g_extra_pvid_count > 0) {
        printf("PATCH: PVID loader discovered %u custom PVID(s) >= 1000 (max=%u)\n",
               g_extra_pvid_count, g_extra_pvids[g_extra_pvid_count - 1]);
    }
    pthread_mutex_unlock(&g_pvid_lock);
}

static ABI int64_t ft_next_pvid(uint64_t cur_pvid) {
    if (cur_pvid < 999u) return (int64_t)(cur_pvid + 1u);
    ensure_extra_pvids_loaded();
    if (!g_extra_pvids || g_extra_pvid_count == 0) return -1;
    /* Binary search for first extra PVID strictly greater than cur_pvid. */
    uint32_t lo = 0, hi = g_extra_pvid_count;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        if ((uint64_t)g_extra_pvids[mid] <= cur_pvid) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return (lo < g_extra_pvid_count) ? (int64_t)g_extra_pvids[lo] : -1;
}

static __attribute__((used)) int64_t (ABI *g_next_pvid_fn)(uint64_t) = ft_next_pvid;
static __attribute__((used)) uintptr_t g_pvdb_loop_continue = 0;
static __attribute__((used)) uintptr_t g_pvdb_loop_exit     = 0;

/* Naked trampoline reached from 0x51aa15 (16-byte aligned RSP, no live caller-saved regs). */
static __attribute__((naked)) void ft_pvdb_loop_trampoline(void) {
    __asm__ volatile (
        "mov %rbx, %rdi\n\t"
        "call *g_next_pvid_fn(%rip)\n\t"
        "test %rax, %rax\n\t"
        "js 1f\n\t"
        "mov %rax, %rbx\n\t"
        "jmp *g_pvdb_loop_continue(%rip)\n\t"
        "1:\n\t"
        "jmp *g_pvdb_loop_exit(%rip)\n\t"
    );
}

/* -------------------- Part B: 300-Song SaveData Overflow -------------------- */

static uint8_t *find_native_slot(uint8_t *sd, int32_t pvid) {
    for (uint32_t i = 0; i < FT_NATIVE_SLOTS; ++i) {
        uint8_t *slot = sd + (size_t)i * FT_PV_RECORD_SIZE;
        int32_t id;
        memcpy(&id, slot, sizeof(id));
        if (id == pvid) return slot;
    }
    return NULL;
}

static uint8_t *alloc_native_slot(uint8_t *sd, int32_t pvid) {
    for (uint32_t i = 0; i < FT_NATIVE_SLOTS; ++i) {
        uint8_t *slot = sd + (size_t)i * FT_PV_RECORD_SIZE;
        int32_t id;
        memcpy(&id, slot, sizeof(id));
        if (id == -1) {
            memcpy(slot, &pvid, sizeof(pvid));
            return slot;
        }
    }
    return NULL;
}

static uint8_t *find_or_alloc_overflow(int32_t pvid) {
    pthread_mutex_lock(&g_lock);
    load_overflow_locked();
    if (!g_overflow) {
        pthread_mutex_unlock(&g_lock);
        return NULL;
    }
    for (uint32_t i = 0; i < g_overflow_count; ++i) {
        uint8_t *slot = g_overflow + (size_t)i * FT_PV_RECORD_SIZE;
        int32_t id;
        memcpy(&id, slot, sizeof(id));
        if (id == pvid) {
            pthread_mutex_unlock(&g_lock);
            return slot;
        }
    }
    if (g_overflow_count >= FT_MAX_OVERFLOW_SLOTS) {
        pthread_mutex_unlock(&g_lock);
        return NULL;
    }
    uint8_t *slot = g_overflow + (size_t)g_overflow_count * FT_PV_RECORD_SIZE;
    ++g_overflow_count;
    memset(slot, 0, FT_PV_RECORD_SIZE);
    void (ABI *pv_init)(void *) = (void (ABI *)(void *))(g_image + FT_OFF_PV_RECORD_INIT);
    pv_init(slot);
    memcpy(slot, &pvid, sizeof(pvid));
    pthread_mutex_unlock(&g_lock);
    return slot;
}

static ABI void *ft_find_or_alloc_pv_record(void *sd_ptr, int32_t pvid) {
    if (!sd_ptr || pvid < 0) return NULL;
    uint8_t *sd = (uint8_t *)sd_ptr;
    uint8_t *rec = find_native_slot(sd, pvid);
    if (rec) return rec;
    rec = alloc_native_slot(sd, pvid);
    if (rec) return rec;
    return find_or_alloc_overflow(pvid);
}

static ABI void *ft_get_pv_customize(void *sd_ptr, int32_t pvid, int32_t chara) {
    if (*(uint8_t *)(g_image + FT_OFF_FLAG_OVERRIDE) != 0) {
        void *(ABI *ovr)(int32_t, int32_t) =
            (void *(ABI *)(int32_t, int32_t))(g_image + FT_OFF_CUSTOMIZE_OVR);
        return ovr(pvid, chara);
    }
    uint8_t *sd = (uint8_t *)sd_ptr;
    if (pvid != 0x2bc) {
        int32_t mode;
        memcpy(&mode, sd + 0xe44d0u, sizeof(mode));
        if (mode <= 2) {
            return sd + 0xe41f4u + (int64_t)mode * 0xf4 + (int64_t)chara * 0x1c;
        }
    }
    uint8_t *rec = (pvid >= 0) ? (uint8_t *)ft_find_or_alloc_pv_record(sd, pvid) : NULL;
    if (!rec || (uint32_t)chara > 5u) return NULL;
    return rec + 0xb1cu + (int64_t)chara * 0x1c;
}

static ABI void *ft_get_pv_customize_const(void *sd_ptr, int32_t pvid, int32_t chara) {
    if (*(uint8_t *)(g_image + FT_OFF_FLAG_OVERRIDE) != 0) {
        void *(ABI *ovr)(int32_t, int32_t) =
            (void *(ABI *)(int32_t, int32_t))(g_image + FT_OFF_CUSTOMIZE_OVR);
        return ovr(pvid, chara);
    }
    uint8_t *sd = (uint8_t *)sd_ptr;
    if (pvid != 0x2bc) {
        int32_t mode;
        memcpy(&mode, sd + 0xe44d0u, sizeof(mode));
        if (mode <= 2) {
            return sd + 0xe41f4u + (int64_t)mode * 0xf4 + (int64_t)chara * 0x1c;
        }
    }
    uint8_t *rec = NULL;
    if (pvid >= 0) {
        rec = find_native_slot(sd, pvid);
        if (!rec) rec = find_or_alloc_overflow(pvid);
    }
    if (!rec || (uint32_t)chara > 5u) return NULL;
    return rec + 0xb1cu + (int64_t)chara * 0x1c;
}

static ABI void *ft_get_pv_sound_customize(void *sd_ptr, int32_t pvid, uint8_t flag) {
    uint8_t *sd = (uint8_t *)sd_ptr;
    if (pvid != 0x2bc) {
        if (flag != 0) return sd + 0xe44dcu;
        int32_t mode;
        memcpy(&mode, sd + 0xe44d0u, sizeof(mode));
        if (mode <= 2) {
            return sd + 0xe42a4u + (int64_t)mode * 0xf4;
        }
    }
    uint8_t *rec = (pvid >= 0) ? (uint8_t *)ft_find_or_alloc_pv_record(sd, pvid) : NULL;
    if (!rec) return NULL;
    return rec + 0xbd8u;
}

static void write_abs_jump(uint8_t *image, uint64_t off, void *target) {
    uint8_t jmp[12];
    uint64_t addr = (uint64_t)(uintptr_t)target;
    jmp[0] = 0x48;
    jmp[1] = 0xb8;
    memcpy(jmp + 2, &addr, 8);
    jmp[10] = 0xff;
    jmp[11] = 0xe0;
    memcpy(image + off, jmp, sizeof(jmp));
    runtime_code_patch_note((uintptr_t)(image + off), sizeof(jmp), "songlimit");
}

static void write_patch_bytes(uint8_t *image, uint64_t off, const uint8_t *bytes, size_t len) {
    memcpy(image + off, bytes, len);
    runtime_code_patch_note((uintptr_t)(image + off), len, "songlimit");
}

static void patch_pvid_limit(uint8_t *image, uint64_t size) {
    const char *env = getenv("BB_PVID_LIMIT_PATCH");
    if (env && env[0] == '0') {
        puts("PATCH: Unlimited 32-bit PVID hook disabled (BB_PVID_LIMIT_PATCH=0)");
        return;
    }
    if (size <= FT_OFF_PVID_CMP + 16u) return;

    /* Match opcode structure around immediates so even an older BBPATCH2 image upgrades cleanly. */
    static const uint8_t loop_head[] = {0x48, 0xff, 0xc3, 0x48, 0x81, 0xfb};
    static const uint8_t loop_tail[] = {0x0f, 0x82, 0x9b, 0xfe, 0xff, 0xff};
    static const uint8_t cmp_tail[]  = {0x89, 0x81, 0x9c, 0x04, 0x00, 0x00, 0x0f, 0x82};

    if (memcmp(image + FT_OFF_PVDB_LOOP_INC, loop_head, sizeof(loop_head)) != 0 ||
        memcmp(image + FT_OFF_PVDB_LOOP_INC + 10u, loop_tail, sizeof(loop_tail)) != 0 ||
        image[FT_OFF_PVID_CMP] != 0x3du ||
        memcmp(image + FT_OFF_PVID_CMP + 5u, cmp_tail, sizeof(cmp_tail)) != 0) {
        if (env && env[0] == '1') {
            puts("PATCH: Unlimited PVID hook skipped (image is not FT CUSA05030)");
        }
        return;
    }

    /* 1. Relax PVID upper bound at 0x5305bf from 1000 to 0x7fffffff (10 digits). */
    static const uint8_t max_pvid_imm[] = {0xff, 0xff, 0xff, 0x7f};
    write_patch_bytes(image, FT_OFF_PVID_CMP + 1u, max_pvid_imm, sizeof(max_pvid_imm));

    /* 2. Raise initial pv_db vector::reserve from 1000 to 4096 (32 KB) if untouched. */
    if (image[FT_OFF_PVDB_RESERVE_C] == 0x48u && image[FT_OFF_PVDB_RESERVE_C + 1u] == 0x81u &&
        image[FT_OFF_PVDB_RESERVE_C + 2u] == 0xf9u && image[FT_OFF_PVDB_RESERVE_M] == 0xbfu) {
        static const uint8_t res_cmp[] = {0xff, 0x0f, 0x00, 0x00}; /* 4095 */
        static const uint8_t res_sz[]  = {0x00, 0x80, 0x00, 0x00}; /* 4096 * 8 = 0x8000 */
        write_patch_bytes(image, FT_OFF_PVDB_RESERVE_C + 3u, res_cmp, sizeof(res_cmp));
        write_patch_bytes(image, FT_OFF_PVDB_RESERVE_M + 1u, res_sz,  sizeof(res_sz));
        if (image[FT_OFF_PVDB_RESERVE_E] == 0x49u && image[FT_OFF_PVDB_RESERVE_E + 1u] == 0x8du &&
            image[FT_OFF_PVDB_RESERVE_E + 2u] == 0x86u) {
            write_patch_bytes(image, FT_OFF_PVDB_RESERVE_E + 3u, res_sz, sizeof(res_sz));
        }
    }

    /* 3. Replace the 0..999 linear loop step at 0x51aa15 with our sparse PVID iterator. */
    g_pvdb_loop_continue = (uintptr_t)(image + FT_OFF_PVDB_LOOP_TOP);
    g_pvdb_loop_exit     = (uintptr_t)(image + FT_OFF_PVDB_LOOP_EXIT);
    write_abs_jump(image, FT_OFF_PVDB_LOOP_INC, (void *)ft_pvdb_loop_trampoline);
    /* NOP out remaining 4 bytes (0x51aa21..0x51aa24) of the replaced 16-byte sequence. */
    static const uint8_t nops4[] = {0x90, 0x90, 0x90, 0x90};
    write_patch_bytes(image, FT_OFF_PVDB_LOOP_INC + 12u, nops4, sizeof(nops4));

    /* Also remove pv_db .date check (0x520c30: jge -> NOPs) so Mod priority always wins (DML 0.0.12 parity). */
    static const uint8_t sig_date[] = {0x39, 0x58, 0x04, 0x0f, 0x8d, 0x89, 0x04, 0x00, 0x00};
    static const uint8_t nop6[6]    = {0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
    if (memcmp(image + FT_OFF_PVDB_DATE_CMP, sig_date, sizeof(sig_date)) == 0) {
        write_patch_bytes(image, FT_OFF_PVDB_DATE_CMP + 3u, nop6, sizeof(nop6));
    }
    puts("PATCH: FT CUSA05030 unlimited 32-bit PVID + pv_db date-bypass hook installed (0 .. 2,147,483,646)");
}


/* -------------------- Part C: Sprite Set 4096 -> 32768 Limit -------------------- */
#define FT_OFF_SPR_DB_PARSE        0x691d10u
#define FT_OFF_SPR_DB_PARSE_RESUME 0x691d1cu

static __attribute__((used)) uintptr_t g_spr_db_parse_resume = 0;

static __attribute__((naked)) void ft_spr_db_parse_orig(void *self, uint8_t *buf, int32_t flag) {
    (void)self; (void)buf; (void)flag;
    __asm__ volatile (
        "push %rbp\n\t"
        "mov %rsp, %rbp\n\t"
        "push %r15\n\t"
        "push %r14\n\t"
        "push %r13\n\t"
        "push %r12\n\t"
        "jmp *g_spr_db_parse_resume(%rip)\n\t"
    );
}

static ABI void ft_spr_db_parse_hook(void *self, uint8_t *buf, int32_t flag) {
    if (buf) {
        uint32_t set_cnt = 0, spr_cnt = 0, spr_off = 0;
        memcpy(&set_cnt, buf + 0, 4);
        memcpy(&spr_cnt, buf + 8, 4);
        memcpy(&spr_off, buf + 12, 4);
        /* Classic spr_db.bin (<= 4096 sets) stores is_texture in bit 28 (0x10000000).
         * Promote bit 28 -> bit 31 (0x80000000) so bits [30:16] hold 15-bit set_index (0..32767). */
        if (set_cnt <= 4096u && spr_cnt > 0 && spr_cnt <= 1000000u && spr_off >= 16u) {
            for (uint32_t i = 0; i < spr_cnt; ++i) {
                uint8_t *pinfo = buf + spr_off + (size_t)i * 12u + 8u;
                uint32_t info = 0;
                memcpy(&info, pinfo, 4);
                if ((info & 0x80000000u) == 0 && (info & 0x10000000u) != 0) {
                    info = (info & ~0x10000000u) | 0x80000000u;
                    memcpy(pinfo, &info, 4);
                }
            }
        }
    }
    ((void (ABI *)(void *, uint8_t *, int32_t))ft_spr_db_parse_orig)(self, buf, flag);
}

static void patch_sprite_limit(uint8_t *image, uint64_t size) {
    const char *env = getenv("BB_SPRITE_LIMIT_PATCH");
    if (env && env[0] == '0') {
        puts("PATCH: Sprite Set 4096->32768 hook disabled (BB_SPRITE_LIMIT_PATCH=0)");
        return;
    }
    if (size <= 0x694000u) return;

    static const uint8_t sig_parse[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54};
    static const uint32_t mask_f0_offs[] = {
        0x68a779u, 0x68a7a5u, 0x68a826u, 0x68a859u, 0x68a889u,
        0x68e1a4u, 0x691690u, 0x69173fu, 0x691854u, 0x691903u, 0x6919a5u
    };
    static const uint32_t bit_10_offs[] = {
        0x68a54bu, 0x68a77fu, 0x68a7abu, 0x68a82cu, 0x68a85fu,
        0x68a897u, 0x68e1aau, 0x68e37au, 0x69169eu, 0x691745u,
        0x69185au, 0x691909u, 0x6919abu, 0x6935c1u
    };
    static const uint8_t val_f0[] = {0x00, 0x00, 0x00, 0xf0};
    static const uint8_t val_10[] = {0x00, 0x00, 0x00, 0x10};
    static const uint8_t val_80[] = {0x00, 0x00, 0x00, 0x80};

    if (memcmp(image + FT_OFF_SPR_DB_PARSE, sig_parse, sizeof(sig_parse)) != 0) return;
    for (size_t i = 0; i < sizeof(mask_f0_offs) / sizeof(mask_f0_offs[0]); ++i) {
        if (memcmp(image + mask_f0_offs[i], val_f0, 4) != 0) return;
    }
    for (size_t i = 0; i < sizeof(bit_10_offs) / sizeof(bit_10_offs[0]); ++i) {
        if (memcmp(image + bit_10_offs[i], val_10, 4) != 0) return;
    }

    for (size_t i = 0; i < sizeof(mask_f0_offs) / sizeof(mask_f0_offs[0]); ++i) {
        write_patch_bytes(image, mask_f0_offs[i], val_80, 4);
    }
    for (size_t i = 0; i < sizeof(bit_10_offs) / sizeof(bit_10_offs[0]); ++i) {
        write_patch_bytes(image, bit_10_offs[i], val_80, 4);
    }
    g_spr_db_parse_resume = (uintptr_t)(image + FT_OFF_SPR_DB_PARSE_RESUME);
    write_abs_jump(image, FT_OFF_SPR_DB_PARSE, (void *)ft_spr_db_parse_hook);

    puts("PATCH: FT CUSA05030 Sprite Set limit expanded (4096 -> 32768)");
}


/* ============================================================================
 * 4. Module ID (>1023 / >1999) + Customize Item (>1535) + str_array Hook
 *    (FT CUSA05030, DivaModLoader 0.0.11+ parity)
 * ============================================================================ */
#define FT_OFF_MOD_DATA_ARRAY     0x0e30d0u
#define FT_OFF_CSTM_DATA_ARRAY    0x0e38d0u
#define FT_OFF_GET_MOD_DATA       0x0e3cb0u
#define FT_OFF_GET_MOD_DATA_RO    0x0e40f0u
#define FT_OFF_GET_CSTM_DATA      0x0e3cd0u
#define FT_OFF_GET_CSTM_DATA_RO   0x0e4110u
#define FT_OFF_FREE_MOD_INIT      0x0e1cdbu
#define FT_OFF_FREE_CSTM_INIT     0x0e1dcbu
#define FT_OFF_STR_ARRAY_GET      0x1a1440u
#define FT_OFF_STR_ARY_PTR        0xc51da0u
#define FT_OFF_STR_BIN_PTR        0xc51da8u

#define FT_MAX_EXT_MODULES        16384u
#define FT_MAX_EXT_CSTM_ITEMS     16384u
#define FT_EXT_MOD_MAGIC          "FTEXTMD1"

typedef struct {
    int32_t  id;
    uint16_t flags;
    uint16_t pad;
} ExtModEntry;

typedef struct {
    int32_t id;
    uint8_t flags;
    uint8_t pad[3];
} ExtCstmEntry;

typedef struct {
    char     magic[8];
    uint32_t version;
    uint32_t mod_count;
    uint32_t cstm_count;
} ExtModHeader;

typedef struct {
    int32_t id;
    char   *text;
} ExtraStrEntry;

static int             g_modlimit_active = 0;
static pthread_mutex_t g_mod_lock = PTHREAD_MUTEX_INITIALIZER;
static ExtModEntry    *g_ext_mods = NULL;
static uint32_t        g_ext_mod_count = 0;
static ExtCstmEntry   *g_ext_cstm = NULL;
static uint32_t        g_ext_cstm_count = 0;
static int             g_ext_mods_loaded = 0;

static pthread_mutex_t g_str_lock = PTHREAD_MUTEX_INITIALIZER;
static ExtraStrEntry  *g_extra_strs = NULL;
static uint32_t        g_extra_str_count = 0;
static int             g_extra_strs_loaded = 0;
static const uint32_t *g_cached_str_bin = NULL;
static uint32_t        g_cached_str_count = 0;

static void ext_mod_save_path(char *out, size_t size) {
    const char *env = getenv("BB_SAVEDATA_DIR");
    if (env && *env) {
        snprintf(out, size, "%s/ftml_ext_modules.bin", env);
        return;
    }
    const char *user_dir = runtime_file_user_dir();
    if (user_dir && *user_dir) {
        snprintf(out, size, "%s/savedata/ftml_ext_modules.bin", user_dir);
    } else {
        snprintf(out, size, "ftml_ext_modules.bin");
    }
}

static void load_ext_modules_locked(void) {
    if (g_ext_mods_loaded) return;
    g_ext_mods_loaded = 1;
    if (!g_ext_mods) {
        g_ext_mods = (ExtModEntry *)calloc(FT_MAX_EXT_MODULES, sizeof(ExtModEntry));
    }
    if (!g_ext_cstm) {
        g_ext_cstm = (ExtCstmEntry *)calloc(FT_MAX_EXT_CSTM_ITEMS, sizeof(ExtCstmEntry));
    }
    if (!g_ext_mods || !g_ext_cstm) return;

    char path[4096];
    ext_mod_save_path(path, sizeof(path));
    FILE *f = fopen(path, "rb");
    if (!f) return;
    ExtModHeader hdr;
    if (fread(&hdr, sizeof(hdr), 1, f) == 1 &&
        memcmp(hdr.magic, FT_EXT_MOD_MAGIC, 8) == 0 &&
        hdr.version == 1u) {
        uint32_t mc = hdr.mod_count;
        uint32_t cc = hdr.cstm_count;
        if (mc > FT_MAX_EXT_MODULES) mc = FT_MAX_EXT_MODULES;
        if (cc > FT_MAX_EXT_CSTM_ITEMS) cc = FT_MAX_EXT_CSTM_ITEMS;
        if (mc > 0 && fread(g_ext_mods, sizeof(ExtModEntry), mc, f) == mc) {
            g_ext_mod_count = mc;
        }
        if (cc > 0 && fread(g_ext_cstm, sizeof(ExtCstmEntry), cc, f) == cc) {
            g_ext_cstm_count = cc;
        }
    }
    fclose(f);
}

static void flush_ext_modules(void) {
    if (!g_modlimit_active) return;
    pthread_mutex_lock(&g_mod_lock);
    if (!g_ext_mods_loaded || (g_ext_mod_count == 0 && g_ext_cstm_count == 0)) {
        pthread_mutex_unlock(&g_mod_lock);
        return;
    }
    char path[4096];
    ext_mod_save_path(path, sizeof(path));
    make_parent_dirs(path);
    FILE *f = fopen(path, "wb");
    if (f) {
        ExtModHeader hdr;
        memcpy(hdr.magic, FT_EXT_MOD_MAGIC, 8);
        hdr.version = 1u;
        hdr.mod_count = g_ext_mod_count;
        hdr.cstm_count = g_ext_cstm_count;
        fwrite(&hdr, sizeof(hdr), 1, f);
        if (g_ext_mod_count > 0) {
            fwrite(g_ext_mods, sizeof(ExtModEntry), g_ext_mod_count, f);
        }
        if (g_ext_cstm_count > 0) {
            fwrite(g_ext_cstm, sizeof(ExtCstmEntry), g_ext_cstm_count, f);
        }
        fclose(f);
    }
    pthread_mutex_unlock(&g_mod_lock);
}

static void * __attribute__((sysv_abi)) ft_get_module_data(uint8_t *sd, int32_t id) {
    if ((uint32_t)id <= 0x3ffu) {
        return sd + FT_OFF_MOD_DATA_ARRAY + (size_t)(uint32_t)id * 2u;
    }
    if (id < 0) return NULL;
    pthread_mutex_lock(&g_mod_lock);
    load_ext_modules_locked();
    if (g_ext_mods) {
        for (uint32_t i = 0; i < g_ext_mod_count; ++i) {
            if (g_ext_mods[i].id == id) {
                void *ret = &g_ext_mods[i].flags;
                pthread_mutex_unlock(&g_mod_lock);
                return ret;
            }
        }
        if (g_ext_mod_count < FT_MAX_EXT_MODULES) {
            uint32_t idx = g_ext_mod_count++;
            g_ext_mods[idx].id = id;
            g_ext_mods[idx].flags = 0x000cu; /* unlocked + seen */
            g_ext_mods[idx].pad = 0;
            void *ret = &g_ext_mods[idx].flags;
            pthread_mutex_unlock(&g_mod_lock);
            return ret;
        }
    }
    pthread_mutex_unlock(&g_mod_lock);
    return NULL;
}

static void * __attribute__((sysv_abi)) ft_get_cstm_item_data(uint8_t *sd, int32_t id) {
    if ((uint32_t)id <= 0x5ffu) {
        return sd + FT_OFF_CSTM_DATA_ARRAY + (size_t)(uint32_t)id;
    }
    if (id < 0) return NULL;
    pthread_mutex_lock(&g_mod_lock);
    load_ext_modules_locked();
    if (g_ext_cstm) {
        for (uint32_t i = 0; i < g_ext_cstm_count; ++i) {
            if (g_ext_cstm[i].id == id) {
                void *ret = &g_ext_cstm[i].flags;
                pthread_mutex_unlock(&g_mod_lock);
                return ret;
            }
        }
        if (g_ext_cstm_count < FT_MAX_EXT_CSTM_ITEMS) {
            uint32_t idx = g_ext_cstm_count++;
            g_ext_cstm[idx].id = id;
            g_ext_cstm[idx].flags = 0x0cu; /* unlocked + seen */
            void *ret = &g_ext_cstm[idx].flags;
            pthread_mutex_unlock(&g_mod_lock);
            return ret;
        }
    }
    pthread_mutex_unlock(&g_mod_lock);
    return NULL;
}

static void __attribute__((sysv_abi)) ft_unlock_free_module(uint8_t *sd, int32_t id) {
    uint8_t *p = (uint8_t *)ft_get_module_data(sd, id);
    if (p) {
        p[0] = (uint8_t)((p[0] & (uint8_t)~0x03u) | 0x0cu);
    }
}

static void __attribute__((sysv_abi)) ft_unlock_free_cstm_item(uint8_t *sd, int32_t id) {
    uint8_t *p = (uint8_t *)ft_get_cstm_item_data(sd, id);
    if (p) {
        p[0] = (uint8_t)((p[0] & (uint8_t)~0x03u) | 0x0cu);
    }
}

static int cmp_extra_str(const void *a, const void *b) {
    int32_t ia = ((const ExtraStrEntry *)a)->id;
    int32_t ib = ((const ExtraStrEntry *)b)->id;
    return (ia > ib) - (ia < ib);
}

static void load_extra_strs_locked(void) {
    if (g_extra_strs_loaded) return;
    g_extra_strs_loaded = 1;

    char host_path[4096];
    FILE *f = NULL;
    if (g_image) {
        typedef const char * (* __attribute__((sysv_abi)) get_lang_fn)(void);
        const char *ldir = ((get_lang_fn)(g_image + FT_OFF_GET_LANG_DIR))();
        if (ldir) {
            const char *slash = strrchr(ldir, '/');
            const char *code = slash ? (slash + 1) : ldir;
            if (code[0] && code[1] && !code[2]) {
                char ps4_lang[128];
                snprintf(ps4_lang, sizeof(ps4_lang), "/app0/rom/ftml_extra_str_array_%c%c.txt",
                         (char)tolower((unsigned char)code[0]), (char)tolower((unsigned char)code[1]));
                if (runtime_file_translate(ps4_lang, host_path, sizeof(host_path))) {
                    f = fopen(host_path, "rb");
                }
            }
        }
    }
    if (!f && runtime_file_translate("/app0/rom/ftml_extra_str_array.txt", host_path, sizeof(host_path))) {
        f = fopen(host_path, "rb");
    }
    if (!f) return;

    uint32_t cap = 256u;
    g_extra_strs = (ExtraStrEntry *)calloc(cap, sizeof(ExtraStrEntry));
    if (!g_extra_strs) {
        fclose(f);
        return;
    }

    char line[4096];
    while (fgets(line, sizeof(line), f)) {
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = '\0';
        char *endp = NULL;
        long id = strtol(line, &endp, 10);
        if (endp == line || id < 0 || id > 0x7fffffffL) continue;
        char *val = tab + 1;
        size_t len = strlen(val);
        while (len > 0 && (val[len - 1] == '\n' || val[len - 1] == '\r')) {
            val[--len] = '\0';
        }
        char *copy = (char *)malloc(len + 1u);
        if (!copy) continue;
        size_t w = 0;
        for (size_t r = 0; r < len; ++r) {
            if (val[r] == '\\' && r + 1 < len) {
                if (val[r + 1] == 'n') { copy[w++] = '\n'; ++r; continue; }
                if (val[r + 1] == 't') { copy[w++] = '\t'; ++r; continue; }
                if (val[r + 1] == '\\') { copy[w++] = '\\'; ++r; continue; }
            }
            copy[w++] = val[r];
        }
        copy[w] = '\0';

        if (g_extra_str_count >= cap) {
            uint32_t ncap = cap * 2u;
            ExtraStrEntry *nptr = (ExtraStrEntry *)realloc(g_extra_strs, ncap * sizeof(ExtraStrEntry));
            if (!nptr) { free(copy); break; }
            g_extra_strs = nptr;
            cap = ncap;
        }
        g_extra_strs[g_extra_str_count].id = (int32_t)id;
        g_extra_strs[g_extra_str_count].text = copy;
        g_extra_str_count++;
    }
    fclose(f);

    if (g_extra_str_count > 1u) {
        qsort(g_extra_strs, g_extra_str_count, sizeof(ExtraStrEntry), cmp_extra_str);
        /* Deduplicate keeping last entry per ID */
        uint32_t out = 0;
        for (uint32_t i = 0; i < g_extra_str_count; ++i) {
            if (out > 0 && g_extra_strs[out - 1].id == g_extra_strs[i].id) {
                free(g_extra_strs[out - 1].text);
                g_extra_strs[out - 1].text = g_extra_strs[i].text;
            } else {
                g_extra_strs[out++] = g_extra_strs[i];
            }
        }
        g_extra_str_count = out;
    }
}

static const char * __attribute__((sysv_abi)) ft_str_array_get(int32_t id) {
    static const char k_empty[] = "";
    if (id < 0) return k_empty;

    pthread_mutex_lock(&g_str_lock);
    load_extra_strs_locked();
    if (g_extra_str_count > 0 && g_extra_strs) {
        uint32_t lo = 0, hi = g_extra_str_count;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2u;
            if (g_extra_strs[mid].id < id) lo = mid + 1u;
            else hi = mid;
        }
        if (lo < g_extra_str_count && g_extra_strs[lo].id == id) {
            const char *res = g_extra_strs[lo].text;
            pthread_mutex_unlock(&g_str_lock);
            return res ? res : k_empty;
        }
    }

    const char * const *str_ary = *(const char * const **)(g_image + FT_OFF_STR_ARY_PTR);
    const uint32_t *str_bin = *(const uint32_t * const *)(g_image + FT_OFF_STR_BIN_PTR);
    if (str_ary && str_bin) {
        if (str_bin != g_cached_str_bin) {
            uint32_t cnt = 0;
            const uint32_t *p = str_bin + 1;
            do {
                cnt++;
            } while (*p++ != 0u);
            g_cached_str_bin = str_bin;
            g_cached_str_count = cnt;
        }
        if ((uint32_t)id < g_cached_str_count) {
            const char *s = str_ary[(uint32_t)id];
            pthread_mutex_unlock(&g_str_lock);
            return s ? s : k_empty;
        }
    }
    pthread_mutex_unlock(&g_str_lock);
    return k_empty;
}

static void write_free_unlock_call48(uint8_t *image, uint64_t off, void *fn) {
    uint8_t buf[48];
    memset(buf, 0x90, sizeof(buf));
    uint64_t addr = (uint64_t)(uintptr_t)fn;
    buf[0]  = 0x50; /* push %rax */
    buf[1]  = 0x51; /* push %rcx */
    buf[2]  = 0x4c; buf[3] = 0x89; buf[4] = 0xe7; /* mov %r12, %rdi */
    buf[5]  = 0x8b; buf[6] = 0x31;                /* mov (%rcx), %esi */
    buf[7]  = 0x48; buf[8] = 0xb8;                /* movabs $fn, %rax */
    memcpy(buf + 9, &addr, 8);
    buf[17] = 0xff; buf[18] = 0xd0;               /* call *%rax */
    buf[19] = 0x59; /* pop %rcx */
    buf[20] = 0x58; /* pop %rax */
    write_patch_bytes(image, off, buf, sizeof(buf));
}

static void patch_module_limit(uint8_t *image, uint64_t size) {
    const char *env = getenv("BB_MODULE_LIMIT_PATCH");
    if (env && env[0] == '0') {
        puts("PATCH: Module/Customize/StrArray hook disabled (BB_MODULE_LIMIT_PATCH=0)");
        return;
    }
    if (size <= FT_OFF_STR_ARRAY_GET + 32u) return;

    static const uint32_t clamp_offs[] = {
        0x0e0dfcu, 0x0e0e86u, 0x0e2952u, 0x0e2af1u, 0x0e2bb1u, 0x0e3659u
    };
    static const uint8_t val_40b[4]   = {0x0b, 0x04, 0x00, 0x00};
    static const uint8_t val_max[4]   = {0xf0, 0xff, 0xff, 0x7f}; /* 0x7ffffff0 */

    static const uint8_t sig_mod_get[]  = {0x48, 0x63, 0xce, 0x31, 0xc0, 0x81, 0xfe, 0xff, 0x03, 0x00, 0x00};
    static const uint8_t sig_cstm_get[] = {0x48, 0x63, 0xce, 0x31, 0xc0, 0x81, 0xfe, 0xff, 0x05, 0x00, 0x00};
    static const uint8_t sig_free_mod[] = {0x48, 0x63, 0x11, 0x41, 0x80, 0x8c, 0x54, 0xd0, 0x30, 0x0e, 0x00, 0x04};
    static const uint8_t sig_free_cst[] = {0x48, 0x63, 0x11, 0x41, 0x80, 0x8c, 0x14, 0xd0, 0x38, 0x0e, 0x00, 0x04};
    static const uint8_t sig_str_get[]  = {0x31, 0xc0, 0x81, 0xff, 0x74, 0x06, 0x00, 0x00, 0x7f, 0x12};

    for (size_t i = 0; i < sizeof(clamp_offs) / sizeof(clamp_offs[0]); ++i) {
        if (memcmp(image + clamp_offs[i], val_40b, 4) != 0) return;
    }
    if (memcmp(image + FT_OFF_GET_MOD_DATA,     sig_mod_get,  sizeof(sig_mod_get))  != 0 ||
        memcmp(image + FT_OFF_GET_MOD_DATA_RO,  sig_mod_get,  sizeof(sig_mod_get))  != 0 ||
        memcmp(image + FT_OFF_GET_CSTM_DATA,    sig_cstm_get, sizeof(sig_cstm_get)) != 0 ||
        memcmp(image + FT_OFF_GET_CSTM_DATA_RO, sig_cstm_get, sizeof(sig_cstm_get)) != 0 ||
        memcmp(image + FT_OFF_FREE_MOD_INIT,    sig_free_mod, sizeof(sig_free_mod)) != 0 ||
        memcmp(image + FT_OFF_FREE_CSTM_INIT,   sig_free_cst, sizeof(sig_free_cst)) != 0 ||
        memcmp(image + FT_OFF_STR_ARRAY_GET,    sig_str_get,  sizeof(sig_str_get))  != 0) {
        return;
    }

    g_modlimit_active = 1;
    atexit(runtime_songlimit_flush);

    for (size_t i = 0; i < sizeof(clamp_offs) / sizeof(clamp_offs[0]); ++i) {
        write_patch_bytes(image, clamp_offs[i], val_max, 4);
    }
    write_abs_jump(image, FT_OFF_GET_MOD_DATA,     (void *)ft_get_module_data);
    write_abs_jump(image, FT_OFF_GET_MOD_DATA_RO,  (void *)ft_get_module_data);
    write_abs_jump(image, FT_OFF_GET_CSTM_DATA,    (void *)ft_get_cstm_item_data);
    write_abs_jump(image, FT_OFF_GET_CSTM_DATA_RO, (void *)ft_get_cstm_item_data);
    write_free_unlock_call48(image, FT_OFF_FREE_MOD_INIT,  (void *)ft_unlock_free_module);
    write_free_unlock_call48(image, FT_OFF_FREE_CSTM_INIT, (void *)ft_unlock_free_cstm_item);
    write_abs_jump(image, FT_OFF_STR_ARRAY_GET,    (void *)ft_str_array_get);

    puts("PATCH: FT CUSA05030 Module/Customize ID + str_array unlimited hook installed");
}

void runtime_songlimit_patch_image(uint8_t *image, uint64_t size) {
    if (!image) return;
    g_image = image;

    /* Install unlimited 32-bit PVID hook independently of SaveData hook toggle. */
    patch_pvid_limit(image, size);
    patch_sprite_limit(image, size);
    patch_module_limit(image, size);

    const char *env = getenv("BB_SONG_LIMIT_PATCH");
    if (env && env[0] == '0') {
        puts("PATCH: 300-song SaveData hook disabled (BB_SONG_LIMIT_PATCH=0)");
        return;
    }
    if (size <= FT_OFF_FLAG_OVERRIDE + 0xf0000u) return;

    /* Verify exact FT (CUSA05030) code signatures at every SaveData patch site. */
    static const uint8_t sig_init[]   = {0x55, 0x48, 0x89, 0xe5, 0x53, 0x50, 0x48, 0x89, 0xfb};
    static const uint8_t sig_find[]   = {0x31, 0xc0, 0x85, 0xf6, 0x78, 0x49, 0x31, 0xc9, 0x48, 0x89, 0xf8};
    static const uint8_t sig_cust[]   = {0x80, 0x3d, 0x39, 0x35, 0xa5, 0x00, 0x00, 0x74, 0x09};
    static const uint8_t sig_custro[] = {0x80, 0x3d, 0x79, 0x34, 0xa5, 0x00, 0x00, 0x74, 0x09};
    static const uint8_t sig_sound[]  = {0x81, 0xfe, 0xbc, 0x02, 0x00, 0x00, 0x74, 0x32, 0x84, 0xd2};
    static const uint8_t sig_t1[]     = {0x48, 0xc7, 0xc3, 0xff, 0xff, 0xff, 0xff, 0x4c, 0x89, 0xc9};
    static const uint8_t sig_t2[]     = {0x48, 0xc7, 0xc3, 0xff, 0xff, 0xff, 0xff, 0x4c, 0x89, 0xca};
    static const uint8_t sig_t3[]     = {0x48, 0xc7, 0xc3, 0xff, 0xff, 0xff, 0xff, 0x4c, 0x89, 0xc9};
    static const uint8_t sig_t4[]     = {0x48, 0xc7, 0xc2, 0xff, 0xff, 0xff, 0xff, 0x4c, 0x89, 0xc8};

    if (memcmp(image + FT_OFF_PV_RECORD_INIT, sig_init,   sizeof(sig_init))   != 0 ||
        memcmp(image + FT_OFF_FIND_OR_ALLOC,  sig_find,   sizeof(sig_find))   != 0 ||
        memcmp(image + FT_OFF_GET_CUSTOMIZE,  sig_cust,   sizeof(sig_cust))   != 0 ||
        memcmp(image + FT_OFF_GET_CUSTOM_RO,  sig_custro, sizeof(sig_custro)) != 0 ||
        memcmp(image + FT_OFF_GET_SOUND_CUST, sig_sound,  sizeof(sig_sound))  != 0 ||
        memcmp(image + FT_OFF_TROPHY_LOOP_1,  sig_t1,     sizeof(sig_t1))     != 0 ||
        memcmp(image + FT_OFF_TROPHY_LOOP_2,  sig_t2,     sizeof(sig_t2))     != 0 ||
        memcmp(image + FT_OFF_TROPHY_LOOP_3,  sig_t3,     sizeof(sig_t3))     != 0 ||
        memcmp(image + FT_OFF_TROPHY_LOOP_4,  sig_t4,     sizeof(sig_t4))     != 0) {
        if (env && env[0] == '1') {
            puts("PATCH: 300-song SaveData hook skipped (image is not FT CUSA05030)");
        }
        return;
    }

    g_songlimit_active = 1;
    atexit(runtime_songlimit_flush);

    write_abs_jump(image, FT_OFF_FIND_OR_ALLOC,  (void *)ft_find_or_alloc_pv_record);
    write_abs_jump(image, FT_OFF_GET_CUSTOMIZE,  (void *)ft_get_pv_customize);
    write_abs_jump(image, FT_OFF_GET_CUSTOM_RO,  (void *)ft_get_pv_customize_const);
    write_abs_jump(image, FT_OFF_GET_SOUND_CUST, (void *)ft_get_pv_sound_customize);

    static const uint8_t fix_t1[] = {0x48, 0x83, 0xc7, 0x08, 0x48, 0x89, 0xf2, 0xeb, 0x3f};
    static const uint8_t fix_t2[] = {0x48, 0x83, 0xc0, 0x08, 0x48, 0x89, 0xfb, 0xeb, 0x3f};
    static const uint8_t fix_t3[] = {0x48, 0x83, 0xc7, 0x08, 0x48, 0x89, 0xf2, 0xeb, 0x3f};
    static const uint8_t fix_t4[] = {0x48, 0x83, 0xc6, 0x08, 0x4c, 0x89, 0xd9, 0xeb, 0x30};

    write_patch_bytes(image, FT_OFF_TROPHY_LOOP_1, fix_t1, sizeof(fix_t1));
    write_patch_bytes(image, FT_OFF_TROPHY_LOOP_2, fix_t2, sizeof(fix_t2));
    write_patch_bytes(image, FT_OFF_TROPHY_LOOP_3, fix_t3, sizeof(fix_t3));
    write_patch_bytes(image, FT_OFF_TROPHY_LOOP_4, fix_t4, sizeof(fix_t4));

    printf("PATCH: FT CUSA05030 300-song SaveData hook installed (overflow capacity: +%u songs)\n",
           FT_MAX_OVERFLOW_SLOTS);
}

#else
void runtime_songlimit_patch_image(uint8_t *image, uint64_t size) {
    (void)image;
    (void)size;
}
#endif
