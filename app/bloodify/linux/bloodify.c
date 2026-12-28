#include <errno.h>
#include <limits.h>
#include <malloc.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

extern uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b);
extern uint64_t blood_ui_toggle_fullscreen(uint64_t host);

static _Atomic uint64_t g_host = 0;
static _Atomic bool g_visible = true;
static _Atomic bool g_pending = false;
static void (*_Atomic g_hook)(void) = NULL;

int32_t bl_testing = 0;
double bl_test_up = -1.0;

void bl_hook(void (*f)(void)) { atomic_store(&g_hook, f); }

void bl_wake(void) {
    void (*f)(void) = atomic_load(&g_hook);
    if (f) f();
    uint64_t h = atomic_load(&g_host);
    if (h && !atomic_exchange(&g_pending, true)) blood_ui_post_event(h, 0x5001, 0, 0, 0);
}

void bl_awake(void) { atomic_store(&g_pending, false); }
void bl_host(uint64_t host) { atomic_store(&g_host, host); }
int32_t bl_visible(void) { return atomic_load(&g_visible) || (bl_testing == 1); }

// ---- Message and folder path queues ----

typedef struct { int32_t what; double value; } Said;
static pthread_mutex_t g_qmu = PTHREAD_MUTEX_INITIALIZER;
static Said g_said[64];
static uint32_t g_head = 0, g_tail = 0;

struct path_node {
    char *path;
    struct path_node *next;
};
static struct path_node *g_paths_head = NULL, *g_paths_tail = NULL;

static void say(int32_t what, double value) {
    pthread_mutex_lock(&g_qmu);
    if (g_tail - g_head < 64) g_said[g_tail++ % 64] = (Said){ what, value };
    pthread_mutex_unlock(&g_qmu);
    bl_wake();
}

int32_t bl_next(double *value) {
    int32_t what = 0;
    pthread_mutex_lock(&g_qmu);
    if (g_head != g_tail) {
        Said s = g_said[g_head++ % 64];
        *value = s.value;
        what = s.what;
    }
    pthread_mutex_unlock(&g_qmu);
    return what;
}

uint64_t bl_path(uint8_t *out, size_t room) {
    char *p = NULL;
    pthread_mutex_lock(&g_qmu);
    struct path_node *node = g_paths_head;
    if (node) {
        g_paths_head = node->next;
        if (!g_paths_head) g_paths_tail = NULL;
        p = node->path;
        free(node);
    }
    pthread_mutex_unlock(&g_qmu);
    if (!p) return 0;
    size_t n = strlen(p);
    if (n > room) n = 0;
    if (n) memcpy(out, p, n);
    free(p);
    return (uint64_t)n;
}

static void push_path(const char *p) {
    struct path_node *node = calloc(1, sizeof *node);
    if (!node) return;
    node->path = strdup(p);
    if (!node->path) { free(node); return; }
    pthread_mutex_lock(&g_qmu);
    if (g_paths_tail) g_paths_tail->next = node;
    else g_paths_head = node;
    g_paths_tail = node;
    pthread_mutex_unlock(&g_qmu);
    say(40, 0.0);
}

// ---- Trail steps for diagnostics ----

static pthread_mutex_t g_step_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_steps[16][160];
static uint32_t g_step_count = 0;

void bl_step(const uint8_t *s, size_t n) {
    pthread_mutex_lock(&g_step_mu);
    char *dst = g_steps[g_step_count++ % 16];
    size_t k = n < 159 ? n : 159;
    if (k && s) memcpy(dst, s, k);
    dst[k] = '\0';
    pthread_mutex_unlock(&g_step_mu);
}

// ---- Process helpers ----

static void spawn_detached(char *const argv[]) {
    pid_t p1 = fork();
    if (p1 < 0) return;
    if (p1 == 0) {
        pid_t p2 = fork();
        if (p2 == 0) {
            execvp(argv[0], argv);
            _exit(127);
        }
        _exit(0);
    }
    int st;
    waitpid(p1, &st, 0);
}

// ---- Window & desktop hooks ----

void bl_before(void) {}
int32_t bl_follow(void) { return 0; }
int32_t bl_live(void) { return 0; }
void bl_size(double *w, double *h) { (void)w; (void)h; }

int32_t bl_setup(uint64_t host) {
    atomic_store(&g_host, host);
    return host ? 1 : 0;
}

int32_t bl_alone(void) { return 1; }
void bl_now(const uint8_t *name, size_t nn, const uint8_t *by, size_t bn,
            const uint8_t *album, size_t an, double length, double at, int32_t state) {
    (void)name; (void)nn; (void)by; (void)bn; (void)album; (void)an;
    (void)length; (void)at; (void)state;
}
void bl_art(const uint8_t *rgba, size_t n, uint32_t side) { (void)rgba; (void)n; (void)side; }
void bl_lights(int32_t on) { (void)on; }
void bl_drag(int32_t twice) { (void)twice; }

void bl_fullscreen(void) {
    uint64_t h = atomic_load(&g_host);
    if (h) blood_ui_toggle_fullscreen(h);
}

void bl_hide_pointer(void) {}
int32_t bl_still(void) { return 0; }
void bl_key_watch(void) {}
uint64_t bl_key_copied(uint8_t *out, size_t room) { (void)out; (void)room; return 0; }
int32_t bl_pid(void) { return (int32_t)getpid(); }

void bl_copy(const uint8_t *s, size_t n) {
    if (!s || !n) return;
    int pfd[2];
    if (pipe(pfd) != 0) return;
    pid_t p1 = fork();
    if (p1 < 0) { close(pfd[0]); close(pfd[1]); return; }
    if (p1 == 0) {
        close(pfd[1]);
        pid_t p2 = fork();
        if (p2 == 0) {
            dup2(pfd[0], STDIN_FILENO);
            close(pfd[0]);
            if (getenv("WAYLAND_DISPLAY")) execlp("wl-copy", "wl-copy", (char *)NULL);
            execlp("xclip", "xclip", "-selection", "clipboard", (char *)NULL);
            execlp("xsel", "xsel", "--clipboard", "--input", (char *)NULL);
            _exit(127);
        }
        _exit(0);
    }
    close(pfd[0]);
    size_t done = 0;
    while (done < n) {
        ssize_t w = write(pfd[1], s + done, n - done);
        if (w <= 0) break;
        done += (size_t)w;
    }
    close(pfd[1]);
    int st;
    waitpid(p1, &st, 0);
}

void bl_details(const uint8_t *why, size_t n) {
    struct utsname u;
    const char *rel = uname(&u) == 0 ? u.release : "linux";
    char buf[4096];
    int pos = snprintf(buf, sizeof buf, "Bloodify on Linux %s\n", rel);
    if (why && n && pos > 0 && (size_t)pos < sizeof buf) {
        pos += snprintf(buf + pos, sizeof buf - (size_t)pos, "why: %.*s\n", (int)n, (const char *)why);
    }
    pthread_mutex_lock(&g_step_mu);
    uint32_t start = g_step_count > 16 ? g_step_count - 16 : 0;
    for (uint32_t i = start; i < g_step_count && pos > 0 && (size_t)pos < sizeof buf; i++) {
        pos += snprintf(buf + pos, sizeof buf - (size_t)pos, "%s\n", g_steps[i % 16]);
    }
    pthread_mutex_unlock(&g_step_mu);
    if (pos > 0) bl_copy((const uint8_t *)buf, (size_t)pos < sizeof buf ? (size_t)pos : sizeof buf - 1);
}

void bl_reveal(const uint8_t *s, size_t n) {
    if (!s || !n) return;
    char *path = strndup((const char *)s, n);
    if (!path) return;
    struct stat st;
    if (stat(path, &st) == 0 && !S_ISDIR(st.st_mode)) {
        char *slash = strrchr(path, '/');
        if (slash && slash != path) *slash = '\0';
    }
    char *argv[] = {"xdg-open", path, NULL};
    spawn_detached(argv);
    free(path);
}

void bl_browse(const uint8_t *s, size_t n) {
    if (!s || n < 8) return;
    char *url = strndup((const char *)s, n);
    if (!url) return;
    if (strncmp(url, "https://", 8) == 0 || strncmp(url, "http://", 7) == 0) {
        char *argv[] = {"xdg-open", url, NULL};
        spawn_detached(argv);
    }
    free(url);
}

static _Atomic bool g_folder_busy = false;

static void *folder_thread(void *arg) {
    (void)arg;
    FILE *fp = popen("zenity --file-selection --directory --multiple --separator='\n' 2>/dev/null "
                     "|| kdialog --getexistingdirectory \"$HOME\" 2>/dev/null", "r");
    if (fp) {
        char line[PATH_MAX];
        while (fgets(line, sizeof line, fp)) {
            size_t len = strlen(line);
            while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
            if (len > 0) push_path(line);
        }
        pclose(fp);
    }
    atomic_store(&g_folder_busy, false);
    return NULL;
}

void bl_folder(void) {
    if (atomic_exchange(&g_folder_busy, true)) return;
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &attr, folder_thread, NULL) != 0) atomic_store(&g_folder_busy, false);
    pthread_attr_destroy(&attr);
}

void bl_busy(int32_t on) { (void)on; }
void bl_playing(void) {}
void bl_line(int32_t what, double at, double total, double wake, double zoom, const uint8_t *font, size_t n) {
    (void)what; (void)at; (void)total; (void)wake; (void)zoom; (void)font; (void)n;
}
double bl_pointer_up(void) { return bl_testing ? bl_test_up : -1.0; }

// ---- Visuals textures (stubbed until Phase 3 Vulkan port) ----

int32_t bl_textures(uint64_t w, uint64_t h, uint64_t *out, size_t n) {
    (void)w; (void)h; (void)out; (void)n;
    return 0;
}
void bl_texture_free(uint64_t t) { (void)t; }

// ---- Resources & telemetry ----

uint64_t bl_resources(uint8_t *out, size_t room) {
    if (access("app/bloodify/fonts/geist-regular.ttf", R_OK) == 0) return 0;
    char exe[PATH_MAX];
    ssize_t k = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (k <= 0) return 0;
    exe[k] = '\0';
    char *slash = strrchr(exe, '/');
    if (!slash) return 0;
    *slash = '\0';
    char probe[PATH_MAX];
    snprintf(probe, sizeof probe, "%s/fonts/geist-regular.ttf", exe);
    if (access(probe, R_OK) != 0) return 0;
    size_t n = strlen(exe);
    if (n > room) return 0;
    memcpy(out, exe, n);
    return (uint64_t)n;
}

double bl_memory(void) {
    FILE *f = fopen("/proc/self/status", "r");
    if (!f) return 0.0;
    char line[256];
    double mb = 0.0;
    while (fgets(line, sizeof line, f)) {
        unsigned long kb = 0;
        if (sscanf(line, "VmRSS: %lu kB", &kb) == 1) {
            mb = (double)kb / 1024.0;
            break;
        }
    }
    fclose(f);
    return mb;
}

double bl_cpu(void) {
    struct rusage r;
    getrusage(RUSAGE_SELF, &r);
    return (double)r.ru_utime.tv_sec + (double)r.ru_stime.tv_sec +
           ((double)r.ru_utime.tv_usec + (double)r.ru_stime.tv_usec) / 1e6;
}

void bl_give_back(void) { malloc_trim(0); }
void bl_leave(void) { _exit(0); }

uint64_t blood_mac_set_external_texture(uint64_t host, uint64_t slot, uint64_t kind, uint64_t object, uint64_t flags) {
    (void)host; (void)slot; (void)kind; (void)object; (void)flags;
    return 0;
}
