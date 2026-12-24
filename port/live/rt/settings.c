// Persistent player settings: see settings.h. A small table of keys, each with the value read from the file, the
// environment's value (FF_<KEY>, looked up once) and the value set at run time. Values are interned strings that are
// never freed, so a pointer settings_get returned stays valid while other threads set new values.
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt.h"
#include "settings.h"

#define MAX_KEYS 128
#define MAX_CB 16

typedef struct {
    char key[48];
    const char *file;   // the file's value at load (NULL: not in the file)
    const char *env;    // FF_<KEY> (NULL: unset)
    const char *set;    // set at run time (NULL: never)
    int env_looked;
} Entry;

static PlatMutex g_lock;   // zeroed: a valid unlocked mutex on both platforms (platform_ps4.c creates it on first use)
static Entry g_e[MAX_KEYS];
static int g_n;
static int g_loaded;       // under g_lock
static uint32_t g_gen;
static int g_saved_ok;
static struct { void (*fn)(const char *, const char *, void *); void *ctx; } g_cb[MAX_CB];
static int g_ncb;
static char g_path[256];

static const char *intern(const char *s) {
    size_t n = strlen(s);
    char *p = malloc(n + 1);
    if (!p) return "";
    memcpy(p, s, n + 1);
    return p;
}

static void find_path(void) {
    if (g_path[0]) return;
    const char *e = plat_getenv("FF_SETTINGS");
#if defined(__PS4__) || defined(__ORBIS__) || defined(__FreeBSD__)
    const char *def = "/data/FFRL00001/settings.ini";
#else
    const char *def = "build/live-linux/settings.ini";
#endif
    snprintf(g_path, sizeof g_path, "%s", e && *e ? e : def);
}

const char *settings_path(void) {
    find_path();
    return g_path;
}

static Entry *lookup(const char *key, int create) {
    for (int i = 0; i < g_n; i++)
        if (!strcmp(g_e[i].key, key)) return &g_e[i];
    if (!create || g_n == MAX_KEYS || strlen(key) >= sizeof g_e[0].key) return NULL;
    Entry *e = &g_e[g_n++];
    memset(e, 0, sizeof *e);
    snprintf(e->key, sizeof e->key, "%s", key);
    return e;
}

static void env_of(Entry *e) {
    if (e->env_looked) return;
    e->env_looked = 1;
    char name[64] = "FF_";
    size_t k = 3;
    for (const char *p = e->key; *p && k + 1 < sizeof name; p++) name[k++] = (char)toupper((unsigned char)*p);
    name[k] = 0;
    const char *v = plat_getenv(name);
    if (v) e->env = intern(v);
}

static char *trim(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    char *z = s + strlen(s);
    while (z > s && (z[-1] == ' ' || z[-1] == '\t' || z[-1] == '\r' || z[-1] == '\n')) *--z = 0;
    return s;
}

static void load_locked(void) {
    if (g_loaded) return;
    g_loaded = 1;
    find_path();
    PlatFile *f = plat_open(g_path, 0);
    if (!f) {
        rt_log("settings: no %s (defaults; the quick menu's Save writes it)", g_path);
        return;
    }
    int64_t size = plat_file_size(f);
    char *text = size >= 0 && size < (1 << 20) ? calloc(1, (size_t)size + 1) : NULL;
    if (!text || plat_pread(f, text, (uint64_t)size, 0) != size) {
        rt_log("settings: cannot read %s", g_path);
        free(text);
        plat_close(f);
        return;
    }
    plat_close(f);
    int n = 0;
    for (char *line = text, *next; line && *line; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = 0;
        char *s = trim(line);
        if (!*s || *s == '#' || *s == ';' || *s == '[') continue;
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = trim(s), *v = trim(eq + 1);
        if (!*k) continue;
        Entry *e = lookup(k, 1);
        if (!e) continue;
        e->file = intern(v);
        n++;
    }
    free(text);
    rt_log("settings: %d values from %s", n, g_path);
}

void settings_load(void) {
    plat_mutex_lock(&g_lock);
    load_locked();
    // log the environment overrides of the keys the file has
    for (int i = 0; i < g_n; i++) {
        env_of(&g_e[i]);
        if (g_e[i].env) rt_log("settings: %s = %s (environment, over the file's %s)", g_e[i].key, g_e[i].env,
                               g_e[i].file ? g_e[i].file : "-");
    }
    plat_mutex_unlock(&g_lock);
}

static const char *value_of(Entry *e, const char *def) {
    if (!e) return def;
    if (e->set) return e->set;
    env_of(e);
    if (e->env) return e->env;
    if (e->file) return e->file;
    return def;
}

const char *settings_get(const char *key, const char *def) {
    plat_mutex_lock(&g_lock);
    load_locked();
    const char *v = value_of(lookup(key, 1), def);
    plat_mutex_unlock(&g_lock);
    return v;
}

int settings_get_int(const char *key, int def) {
    const char *v = settings_get(key, NULL);
    if (!v || !*v) return def;
    char *end;
    long x = strtol(v, &end, 0);
    return end == v ? def : (int)x;
}

float settings_get_float(const char *key, float def) {
    const char *v = settings_get(key, NULL);
    if (!v || !*v) return def;
    char *end;
    float x = strtof(v, &end);
    return end == v ? def : x;
}

void settings_set(const char *key, const char *value) {
    if (!key || !value) return;
    plat_mutex_lock(&g_lock);
    load_locked();
    Entry *e = lookup(key, 1);
    int changed = 0;
    if (e) {
        const char *now = value_of(e, NULL);
        changed = !now || strcmp(now, value);
        if (!e->set || strcmp(e->set, value)) e->set = intern(value);
    }
    if (changed) __atomic_add_fetch(&g_gen, 1, __ATOMIC_RELEASE);
    int ncb = g_ncb;
    plat_mutex_unlock(&g_lock);
    if (!e) {
        rt_log("settings: cannot keep %s (table full or key too long)", key);
        return;
    }
    if (!changed) return;
    rt_log("settings: %s = %s", key, value);
    for (int i = 0; i < ncb; i++) g_cb[i].fn(key, value, g_cb[i].ctx);
}

uint32_t settings_generation(void) { return __atomic_load_n(&g_gen, __ATOMIC_ACQUIRE); }

void settings_on_change(void (*fn)(const char *, const char *, void *), void *ctx) {
    plat_mutex_lock(&g_lock);
    if (g_ncb < MAX_CB) g_cb[g_ncb].fn = fn, g_cb[g_ncb].ctx = ctx, g_ncb++;
    plat_mutex_unlock(&g_lock);
}

int settings_changed_since_boot(const char *key, const char *def) {
    plat_mutex_lock(&g_lock);
    load_locked();
    Entry *e = lookup(key, 0);
    int r = 0;
    if (e && e->set) {
        env_of(e);
        const char *boot = e->env ? e->env : e->file ? e->file : def;
        r = !boot || strcmp(boot, e->set);
    }
    plat_mutex_unlock(&g_lock);
    return r;
}

int settings_saved_ok(void) { return __atomic_load_n(&g_saved_ok, __ATOMIC_RELAXED); }

static int cmp_key(const void *a, const void *b) { return strcmp(*(const char *const *)a, *(const char *const *)b); }

void settings_save(void) {
    plat_mutex_lock(&g_lock);
    load_locked();
    // "key = value" lines sorted by key: the values set at run time and those the file had
    size_t cap = 512 + (size_t)g_n * 320, len = 0;
    char *out = malloc(cap);
    const char *keys[MAX_KEYS];
    int nk = 0;
    for (int i = 0; i < g_n; i++)
        if (g_e[i].set || g_e[i].file) keys[nk++] = g_e[i].key;
    qsort(keys, (size_t)nk, sizeof *keys, cmp_key);
    if (out) {
        len += (size_t)snprintf(out + len, cap - len,
                                "# FF Resonance settings (quick menu: L3+R3). key = value; FF_<KEY> in the environment "
                                "overrides a line.\n");
        for (int i = 0; i < nk; i++) {
            Entry *e = lookup(keys[i], 0);
            const char *v = e->set ? e->set : e->file;
            if (len + strlen(e->key) + strlen(v) + 8 < cap) len += (size_t)snprintf(out + len, cap - len, "%s = %s\n", e->key, v);
        }
    }
    find_path();
    char tmp[300];
    snprintf(tmp, sizeof tmp, "%s.tmp", g_path);
    plat_mutex_unlock(&g_lock);
    int ok = 0;
    if (out) {
        char dir[256];
        snprintf(dir, sizeof dir, "%s", g_path);
        char *slash = strrchr(dir, '/');
        if (slash && slash != dir) {
            *slash = 0;
            plat_mkdir_p(dir);
        }
        PlatFile *f = plat_open(tmp, 1);
        if (f) {
            ok = plat_truncate(f, 0) == 0 && plat_pwrite(f, out, len, 0) == (int64_t)len;
            plat_close(f);
            if (ok) ok = plat_rename(tmp, g_path) == 0;   // (rename replaces the old file in one step)
        }
        free(out);
    }
    __atomic_store_n(&g_saved_ok, ok, __ATOMIC_RELAXED);
    rt_log("settings: %s %s (%d values)", ok ? "saved" : "could not save", g_path, nk);
}
