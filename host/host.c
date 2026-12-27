// Addon host for The Long Dark on macOS.
//
// Loaded into the game with DYLD_INSERT_LIBRARIES. It patches no code: Unity
// looks up the IL2CPP entry points with dlsym, and we interpose dlsym to hand
// back wrappers for il2cpp_init and il2cpp_runtime_invoke. The invoke wrapper
// gives us a once-per-frame tick on the main thread, where addons run.
#include "tld_host.h"

#include <dirent.h>
#include <dlfcn.h>
#include <libgen.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

// ---------------------------------------------------------------- paths + log

static char g_dir[1024];
static FILE *g_log;

static void init_paths(void) {
    Dl_info info;
    if (dladdr((void *)init_paths, &info) && info.dli_fname) {
        char tmp[1024];
        strlcpy(tmp, info.dli_fname, sizeof tmp);
        strlcpy(g_dir, dirname(tmp), sizeof g_dir);
    } else {
        strlcpy(g_dir, ".", sizeof g_dir);
    }
    char p[1100];
    snprintf(p, sizeof p, "%s/logs", g_dir);
    mkdir(p, 0755);
    snprintf(p, sizeof p, "%s/dumps", g_dir);
    mkdir(p, 0755);
    snprintf(p, sizeof p, "%s/logs/host.log", g_dir);
    g_log = fopen(p, "w");
}

static void vlog(const char *fmt, va_list ap) {
    if (!g_log) return;
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    fprintf(g_log, "[%02d:%02d:%02d] ", tm.tm_hour, tm.tm_min, tm.tm_sec);
    vfprintf(g_log, fmt, ap);
    fputc('\n', g_log);
    fflush(g_log);
}

static void hlog(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vlog(fmt, ap);
    va_end(ap);
}

static const char *api_host_dir(void) { return g_dir; }

// ------------------------------------------------------------------- il2cpp

static void *g_ga; // GameAssembly handle

static void find_game_assembly(void) {
    uint32_t n = _dyld_image_count();
    for (uint32_t i = 0; i < n; i++) {
        const char *name = _dyld_get_image_name(i);
        if (name && strstr(name, "GameAssembly.dylib")) {
            g_ga = dlopen(name, RTLD_NOLOAD | RTLD_LAZY);
            return;
        }
    }
}

static void *sym(const char *name) {
    if (!g_ga) find_game_assembly();
    return g_ga ? dlsym(g_ga, name) : NULL;
}

#define IL2CPP_FUNCS(X)                                                        \
    X(void *, domain_get, (void))                                              \
    X(void **, domain_get_assemblies, (void *, size_t *))                      \
    X(void *, assembly_get_image, (void *))                                    \
    X(const char *, image_get_name, (void *))                                  \
    X(void *, class_from_name, (void *, const char *, const char *))           \
    X(void *, class_get_methods, (void *, void **))                            \
    X(void *, class_get_fields, (void *, void **))                             \
    X(void *, class_get_field_from_name, (void *, const char *))               \
    X(void *, class_get_type, (void *))                                        \
    X(void *, type_get_object, (void *))                                       \
    X(void *, class_get_parent, (void *))                                      \
    X(const char *, class_get_name, (void *))                                  \
    X(const char *, class_get_namespace, (void *))                             \
    X(const char *, method_get_name, (void *))                                 \
    X(uint32_t, method_get_param_count, (void *))                              \
    X(void *, method_get_param, (void *, uint32_t))                            \
    X(const char *, method_get_param_name, (void *, uint32_t))                 \
    X(void *, method_get_return_type, (void *))                                \
    X(uint32_t, method_get_flags, (void *, uint32_t *))                        \
    X(char *, type_get_name, (void *))                                         \
    X(const char *, field_get_name, (void *))                                  \
    X(void *, field_get_type, (void *))                                        \
    X(size_t, field_get_offset, (void *))                                      \
    X(int, field_get_flags, (void *))                                          \
    X(void, field_static_get_value, (void *, void *))                          \
    X(void, field_static_set_value, (void *, void *))                          \
    X(void, field_get_value, (void *, void *, void *))                         \
    X(void, field_set_value, (void *, void *, void *))                         \
    X(void *, object_get_class, (void *))                                      \
    X(void *, object_unbox, (void *))                                          \
    X(void *, string_new, (const char *))                                      \
    X(uint16_t *, string_chars, (void *))                                      \
    X(int32_t, string_length, (void *))                                        \
    X(void *, resolve_icall, (const char *))                                   \
    X(void, free, (void *))

#define X(ret, name, args) static ret (*i_##name) args;
IL2CPP_FUNCS(X)
#undef X

static bool resolve_il2cpp(void) {
    bool ok = true;
#define X(ret, name, args)                                                     \
    i_##name = (ret (*) args) sym("il2cpp_" #name);                            \
    if (!i_##name) { hlog("missing il2cpp_" #name); ok = false; }
    IL2CPP_FUNCS(X)
#undef X
    return ok;
}

typedef void *(*invoke_fn)(void *method, void *obj, void **params, void **exc);
typedef int (*init_fn)(const char *domain);
static invoke_fn g_orig_invoke;
static init_fn g_orig_init;

// ---------------------------------------------------------------- host API

static TldClass *api_find_class(const char *assembly, const char *ns, const char *name) {
    size_t n = 0;
    void **asms = i_domain_get_assemblies(i_domain_get(), &n);
    for (size_t i = 0; i < n; i++) {
        void *img = i_assembly_get_image(asms[i]);
        if (assembly && strcmp(i_image_get_name(img), assembly) != 0) continue;
        void *k = i_class_from_name(img, ns ? ns : "", name);
        if (k) return k;
    }
    return NULL;
}

static TldMethod *api_find_method(TldClass *klass, const char *name, int argc) {
    for (void *k = klass; k; k = i_class_get_parent(k)) {
        void *it = NULL, *m;
        while ((m = i_class_get_methods(k, &it))) {
            if (strcmp(i_method_get_name(m), name) != 0) continue;
            if (argc < 0 || (int)i_method_get_param_count(m) == argc) return m;
        }
    }
    return NULL;
}

// param_types is a comma-separated list of full type names, "" for none.
static TldMethod *api_find_method_sig(TldClass *klass, const char *name, const char *param_types) {
    for (void *k = klass; k; k = i_class_get_parent(k)) {
        void *it = NULL, *m;
        while ((m = i_class_get_methods(k, &it))) {
            if (strcmp(i_method_get_name(m), name) != 0) continue;
            char sig[512] = "";
            uint32_t pc = i_method_get_param_count(m);
            for (uint32_t p = 0; p < pc; p++) {
                char *t = i_type_get_name(i_method_get_param(m, p));
                if (p) strlcat(sig, ",", sizeof sig);
                strlcat(sig, t, sizeof sig);
                i_free(t);
            }
            if (strcmp(sig, param_types) == 0) return m;
        }
    }
    return NULL;
}

static TldObject *api_type_object(TldClass *klass) {
    return klass ? i_type_get_object(i_class_get_type(klass)) : NULL;
}

static TldField *api_find_field(TldClass *klass, const char *name) {
    for (void *k = klass; k; k = i_class_get_parent(k)) {
        void *f = i_class_get_field_from_name(k, name);
        if (f) return f;
    }
    return NULL;
}

static char *api_string_utf8(TldObject *str) {
    if (!str) return NULL;
    int32_t len = i_string_length(str);
    const uint16_t *c = i_string_chars(str);
    char *out = malloc((size_t)len * 3 + 1), *p = out;
    for (int32_t i = 0; i < len; i++) {
        uint32_t u = c[i];
        if (u >= 0xD800 && u < 0xDC00 && i + 1 < len) { // surrogate pair
            u = 0x10000 + ((u - 0xD800) << 10) + (c[++i] - 0xDC00);
            *p++ = (char)(0xF0 | (u >> 18));
            *p++ = (char)(0x80 | ((u >> 12) & 0x3F));
            *p++ = (char)(0x80 | ((u >> 6) & 0x3F));
            *p++ = (char)(0x80 | (u & 0x3F));
        } else if (u < 0x80) {
            *p++ = (char)u;
        } else if (u < 0x800) {
            *p++ = (char)(0xC0 | (u >> 6));
            *p++ = (char)(0x80 | (u & 0x3F));
        } else {
            *p++ = (char)(0xE0 | (u >> 12));
            *p++ = (char)(0x80 | ((u >> 6) & 0x3F));
            *p++ = (char)(0x80 | (u & 0x3F));
        }
    }
    *p = 0;
    return out;
}

static TldObject *api_invoke(TldMethod *method, TldObject *obj, void **args, bool *threw) {
    if (threw) *threw = false;
    if (!method) {
        hlog("invoke: method is NULL");
        if (threw) *threw = true;
        return NULL;
    }
    void *exc = NULL;
    void *ret = g_orig_invoke(method, obj, args, &exc);
    if (exc) {
        void *k = i_object_get_class(exc);
        hlog("invoke %s threw %s.%s", i_method_get_name(method), i_class_get_namespace(k), i_class_get_name(k));
        if (threw) *threw = true;
        return NULL;
    }
    return ret;
}

static void *api_unbox(TldObject *boxed) { return boxed ? i_object_unbox(boxed) : NULL; }
static void api_get_static(TldField *f, void *out) { i_field_static_get_value(f, out); }
static void api_set_static(TldField *f, void *v) { i_field_static_set_value(f, v); }
static void api_get_field(TldObject *o, TldField *f, void *out) { i_field_get_value(o, f, out); }
static void api_set_field(TldObject *o, TldField *f, void *v) { i_field_set_value(o, f, v); }
static TldObject *api_new_string(const char *s) { return i_string_new(s); }
static void *api_resolve_icall(const char *name) { return i_resolve_icall(name); }

static uint8_t (*g_key_down)(int);
static bool api_key_down(int keycode) { return g_key_down && g_key_down(keycode); }

static void api_dump_class(TldClass *klass) {
    if (!klass) return;
    char path[1200];
    snprintf(path, sizeof path, "%s/dumps/%s.txt", g_dir, i_class_get_name(klass));
    FILE *f = fopen(path, "w");
    if (!f) return;
    for (void *k = klass; k; k = i_class_get_parent(k)) {
        const char *ns = i_class_get_namespace(k);
        fprintf(f, "class %s%s%s\n", ns, *ns ? "." : "", i_class_get_name(k));
        void *it = NULL, *fld;
        while ((fld = i_class_get_fields(k, &it))) {
            char *t = i_type_get_name(i_field_get_type(fld));
            bool is_static = i_field_get_flags(fld) & 0x10;
            fprintf(f, "  field %s%s %s  // offset 0x%zx\n", is_static ? "static " : "", t,
                    i_field_get_name(fld), i_field_get_offset(fld));
            i_free(t);
        }
        void *m;
        it = NULL;
        while ((m = i_class_get_methods(k, &it))) {
            uint32_t iflags = 0;
            bool is_static = i_method_get_flags(m, &iflags) & 0x10;
            char *rt = i_type_get_name(i_method_get_return_type(m));
            fprintf(f, "  method %s%s %s(", is_static ? "static " : "", rt, i_method_get_name(m));
            i_free(rt);
            uint32_t pc = i_method_get_param_count(m);
            for (uint32_t p = 0; p < pc; p++) {
                char *pt = i_type_get_name(i_method_get_param(m, p));
                fprintf(f, "%s%s %s", p ? ", " : "", pt, i_method_get_param_name(m, p));
                i_free(pt);
            }
            fprintf(f, ")\n");
        }
        // Stop at engine base classes: their members are documented by Unity.
        void *parent = i_class_get_parent(k);
        if (parent && strncmp(i_class_get_namespace(parent), "UnityEngine", 11) == 0) break;
        fprintf(f, "\n");
    }
    fclose(f);
    hlog("dumped %s", path);
}

static TldHost g_api = {
    .api_version = TLD_HOST_API_VERSION,
    .log = hlog,
    .find_class = api_find_class,
    .find_method = api_find_method,
    .find_field = api_find_field,
    .invoke = api_invoke,
    .unbox = api_unbox,
    .get_static = api_get_static,
    .set_static = api_set_static,
    .get_field = api_get_field,
    .set_field = api_set_field,
    .new_string = api_new_string,
    .string_utf8 = api_string_utf8,
    .key_down = api_key_down,
    .resolve_icall = api_resolve_icall,
    .il2cpp_symbol = sym,
    .dump_class = api_dump_class,
    .host_dir = api_host_dir,
    .find_method_sig = api_find_method_sig,
    .type_object = api_type_object,
};

// ------------------------------------------------------------------ addons

#define MAX_ADDONS 32
static bool g_any_late;
typedef struct {
    char name[128];
    void (*update)(void);
    void (*late_update)(void);
    void (*unload)(void);
    char path[1400];
    time_t mtime;
    int reloads;
} Addon;
static Addon g_addons[MAX_ADDONS];
static int g_addon_count;

static time_t file_mtime(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 ? st.st_mtime : 0;
}

// Opens an addon and runs its load function. The file is opened as given, so
// a reload has to come from a fresh copy: the loader keeps the first image it
// saw for a path.
static bool open_addon(Addon *a, const char *file) {
    void *h = dlopen(file, RTLD_NOW | RTLD_LOCAL);
    if (!h) { hlog("addon %s: failed to load: %s", a->name, dlerror()); return false; }
    int (*load)(const TldHost *) = (int (*)(const TldHost *))dlsym(h, "tld_addon_load");
    if (!load) { hlog("addon %s: no tld_addon_load export, skipped", a->name); return false; }
    int rc = load(&g_api);
    if (rc != 0) { hlog("addon %s: load returned %d, disabled", a->name, rc); return false; }
    a->update = (void (*)(void))dlsym(h, "tld_addon_update");
    a->late_update = (void (*)(void))dlsym(h, "tld_addon_late_update");
    a->unload = (void (*)(void))dlsym(h, "tld_addon_unload");
    if (a->late_update) g_any_late = true;
    return true;
}

static bool copy_file(const char *from, const char *to) {
    FILE *in = fopen(from, "rb"), *out = in ? fopen(to, "wb") : NULL;
    if (!out) { if (in) fclose(in); return false; }
    char buf[65536];
    size_t n;
    bool ok = true;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0) ok = ok && fwrite(buf, 1, n, out) == n;
    fclose(in);
    return fclose(out) == 0 && ok;
}

// Picks up a rebuilt addon while the game runs: about once a second each
// addon's file is checked, and a changed one is loaded again from a copy. The
// old copy gets a chance to tidy up (tld_addon_unload) and is then no longer
// called. Changes to the host itself still need the game restarted.
static void reload_changed_addons(void) {
    for (int i = 0; i < g_addon_count; i++) {
        Addon *a = &g_addons[i];
        time_t now_mtime = file_mtime(a->path);
        if (!now_mtime || now_mtime == a->mtime) continue;
        a->mtime = now_mtime;
        char dir[1200], copy[1500];
        snprintf(dir, sizeof dir, "%s/reload", g_dir);
        mkdir(dir, 0755);
        snprintf(copy, sizeof copy, "%s/%d-%d-%s", dir, (int)getpid(), ++a->reloads, a->name);
        if (!copy_file(a->path, copy)) { hlog("addon %s: changed, but could not be copied for a reload", a->name); continue; }
        Addon fresh = *a;
        if (a->unload) a->unload();
        fresh.update = fresh.late_update = fresh.unload = NULL;
        if (open_addon(&fresh, copy)) {
            *a = fresh;
            hlog("addon %s: reloaded (%d)", a->name, a->reloads);
        } else {
            a->update = a->late_update = a->unload = NULL;
            hlog("addon %s: the new build did not load; the addon is off until the next good build", a->name);
        }
        unlink(copy); // the image stays loaded; the file is no longer needed
    }
}

static void load_addons(void) {
    char dir[1100];
    snprintf(dir, sizeof dir, "%s/addons", g_dir);
    mkdir(dir, 0755);
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) && g_addon_count < MAX_ADDONS) {
        size_t len = strlen(e->d_name);
        if (len < 7 || strcmp(e->d_name + len - 6, ".dylib") != 0) continue;
        Addon *a = &g_addons[g_addon_count];
        memset(a, 0, sizeof *a);
        strlcpy(a->name, e->d_name, sizeof a->name);
        snprintf(a->path, sizeof a->path, "%s/%s", dir, e->d_name);
        a->mtime = file_mtime(a->path);
        if (!open_addon(a, a->path)) continue;
        g_addon_count++;
        hlog("addon %s: loaded", e->d_name);
    }
    closedir(d);
    hlog("%d addon(s) active", g_addon_count);
}

// TLD_METHOD_MAP=1 writes dumps/method-map.txt: the address of every method
// in Assembly-CSharp, as it appears in GameAssembly.dylib on disk. With a
// disassembler this shows which game methods a given method calls.
static void run_method_map(void) {
    const char *env = getenv("TLD_METHOD_MAP");
    if (!env || !*env) return;
    size_t (*class_count)(void *) = (size_t (*)(void *))sym("il2cpp_image_get_class_count");
    void *(*get_class)(void *, size_t) = (void *(*)(void *, size_t))sym("il2cpp_image_get_class");
    if (!class_count || !get_class) { hlog("method map: image class API missing"); return; }
    char path[1200];
    snprintf(path, sizeof path, "%s/dumps/method-map.txt", g_dir);
    FILE *f = fopen(path, "w");
    if (!f) return;
    size_t n = 0, written = 0;
    void **asms = i_domain_get_assemblies(i_domain_get(), &n);
    for (size_t a = 0; a < n; a++) {
        void *img = i_assembly_get_image(asms[a]);
        if (strcmp(i_image_get_name(img), "Assembly-CSharp.dll") != 0) continue;
        size_t classes = class_count(img);
        for (size_t c = 0; c < classes; c++) {
            void *k = get_class(img, c);
            if (!k) continue;
            void *it = NULL, *m;
            while ((m = i_class_get_methods(k, &it))) {
                void *ptr = *(void **)m; // MethodInfo starts with the method pointer
                if (!ptr) continue;
                Dl_info info;
                if (!dladdr(ptr, &info) || !info.dli_fbase) continue;
                fprintf(f, "%lx\t%s.%s/%u\n", (unsigned long)((char *)ptr - (char *)info.dli_fbase),
                        i_class_get_name(k), i_method_get_name(m), i_method_get_param_count(m));
                written++;
            }
        }
    }
    fclose(f);
    hlog("method map: %zu methods written to %s", written, path);
}

// Dumps the classes in a comma or newline separated list to dumps/.
// "Outer/Inner" names a nested class; "Namespace.Class" a namespaced one.
static void dump_list(const char *text) {
    void *(*nested)(void *, void **) = (void *(*)(void *, void **))sym("il2cpp_class_get_nested_types");
    char *list = strdup(text), *save = NULL;
    for (char *name = strtok_r(list, ",\n\r ", &save); name; name = strtok_r(NULL, ",\n\r ", &save)) {
        char *inner = strchr(name, '/');
        if (inner) *inner++ = 0;
        char *dot = strrchr(name, '.');
        const char *ns = "";
        const char *cls = name;
        if (dot) { *dot = 0; ns = name; cls = dot + 1; }
        void *k = api_find_class(NULL, ns, cls);
        if (k && inner && nested) {
            void *it = NULL, *n, *found = NULL;
            while ((n = nested(k, &it))) {
                if (strcmp(i_class_get_name(n), inner) == 0) { found = n; break; }
            }
            k = found;
        }
        if (k) api_dump_class(k);
        else hlog("dump: class %s%s%s not found", cls, inner ? "/" : "", inner ? inner : "");
    }
    free(list);
}

// TLD_DUMP="GameManager,PlayerManager" dumps those classes. So does a list
// in dumps/request.txt, which is renamed once it has been handled.
static void run_env_dumps(void) {
    const char *env = getenv("TLD_DUMP");
    if (env && *env) dump_list(env);
    char path[1200], done[1200];
    snprintf(path, sizeof path, "%s/dumps/request.txt", g_dir);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char buf[4096];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    dump_list(buf);
    snprintf(done, sizeof done, "%s/dumps/request-done.txt", g_dir);
    rename(path, done);
    hlog("dump: handled dumps/request.txt");
}

// --------------------------------------------------------------- frame tick

static pthread_t g_main_thread;
static bool g_started, g_start_failed, g_in_tick;
static int (*g_frame_count)(void);
static int g_last_frame = -1;

static void start(void) {
    if (!resolve_il2cpp()) { g_start_failed = true; return; }
    g_frame_count = (int (*)(void))i_resolve_icall("UnityEngine.Time::get_frameCount()");
    g_key_down = (uint8_t (*)(int))i_resolve_icall("UnityEngine.Input::GetKeyDownInt(UnityEngine.KeyCode)");
    hlog("frame counter: %s, keyboard: %s", g_frame_count ? "ok" : "MISSING", g_key_down ? "ok" : "MISSING");
    if (!g_frame_count) { g_start_failed = true; return; }
    run_env_dumps();
    run_method_map();
    load_addons();
    g_started = true;
}

static void tick(void) {
    if (!g_started) {
        if (g_start_failed) return;
        start();
        if (!g_started) return;
    }
    int frame = g_frame_count();
    if (frame == g_last_frame) return;
    g_last_frame = frame;
    static int ticks;
    if (++ticks == 1 || ticks == 300) hlog("tick %d at frame %d", ticks, frame);
    static time_t last_check;
    time_t t = time(NULL);
    if (t != last_check) { last_check = t; reload_changed_addons(); }
    for (int i = 0; i < g_addon_count; i++)
        if (g_addons[i].update) g_addons[i].update();
}

// Unity's time manager does not exist during early startup, and asking it for
// the frame count then crashes. The first Update call means the player loop
// is running and the engine is safe to use.
static bool g_loop_running;
static const char *(*g_method_name)(void *);

static bool player_loop_running(void *method) {
    if (g_loop_running) return true;
    if (!g_method_name) g_method_name = (const char *(*)(void *))sym("il2cpp_method_get_name");
    if (!g_method_name || !method) return false;
    const char *name = g_method_name(method);
    if (name && (strcmp(name, "Update") == 0 || strcmp(name, "LateUpdate") == 0)) {
        g_loop_running = true;
        hlog("player loop running");
    }
    return g_loop_running;
}

// Once per frame, just before the game's first LateUpdate: after every
// script's Update has run, and before the interface is drawn. An addon that
// has to have the last word on something the game sets each frame uses this.
static int g_last_late_frame = -1;

static void late_tick(void *method) {
    if (!g_started || !g_any_late || g_last_late_frame == g_last_frame || !g_method_name || !method) return;
    const char *name = g_method_name(method);
    if (!name || strcmp(name, "LateUpdate") != 0) return;
    g_last_late_frame = g_last_frame;
    for (int i = 0; i < g_addon_count; i++)
        if (g_addons[i].late_update) g_addons[i].late_update();
}

static void *my_runtime_invoke(void *method, void *obj, void **params, void **exc) {
    if (!g_in_tick && pthread_equal(pthread_self(), g_main_thread) && player_loop_running(method)) {
        g_in_tick = true;
        tick();
        late_tick(method);
        g_in_tick = false;
    }
    return g_orig_invoke(method, obj, params, exc);
}

static int my_init(const char *domain) {
    int rc = g_orig_init(domain);
    g_main_thread = pthread_self();
    hlog("il2cpp_init done (rc %d)", rc);
    return rc;
}

// ------------------------------------------------------------ dlsym hook

static void *my_dlsym(void *handle, const char *name) {
    void *real = dlsym(handle, name);
    if (!real || !name) return real;
    if (strcmp(name, "il2cpp_init") == 0) {
        g_orig_init = (init_fn)real;
        hlog("hooked il2cpp_init");
        return (void *)my_init;
    }
    if (strcmp(name, "il2cpp_runtime_invoke") == 0) {
        g_orig_invoke = (invoke_fn)real;
        hlog("hooked il2cpp_runtime_invoke");
        return (void *)my_runtime_invoke;
    }
    return real;
}

__attribute__((used, section("__DATA,__interpose"))) static struct {
    void *replacement, *original;
} g_interpose[] = {{(void *)my_dlsym, (void *)dlsym}};

__attribute__((constructor)) static void host_init(void) {
    init_paths();
    hlog("tld-addon-host loaded into pid %d, dir %s", getpid(), g_dir);
}
