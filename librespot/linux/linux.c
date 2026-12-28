#include <ctype.h>
#include <curl/curl.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/eventfd.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/vfs.h>
#include <time.h>
#include <unistd.h>

static pthread_once_t curl_once = PTHREAD_ONCE_INIT;
static void init_curl_global(void) { curl_global_init(CURL_GLOBAL_ALL); }
static void ensure_curl(void) { pthread_once(&curl_once, init_curl_global); }

static uint64_t mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint64_t mono_ms(void) { return mono_ns() / 1000000ull; }

static char *dup_bytes(const uint8_t *p, size_t n) {
    char *s = malloc(n + 1);
    if (!s) return NULL;
    if (n && p) memcpy(s, p, n);
    s[n] = '\0';
    return s;
}

static void fill_random(uint8_t *buf, size_t n) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = getrandom(buf + got, n - got, 0);
        if (r > 0) got += (size_t)r;
        else if (errno != EINTR) break;
    }
    if (got < n) {
        int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            while (got < n) {
                ssize_t r = read(fd, buf + got, n - got);
                if (r <= 0) break;
                got += (size_t)r;
            }
            close(fd);
        }
    }
}

static void base64_encode(const uint8_t *in, size_t len, char *out) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i = 0, j = 0;
    while (i < len) {
        uint32_t a = in[i++];
        uint32_t b = i < len ? in[i++] : 0;
        uint32_t c = i < len ? in[i++] : 0;
        uint32_t t = (a << 16) | (b << 8) | c;
        out[j++] = tbl[(t >> 18) & 63];
        out[j++] = tbl[(t >> 12) & 63];
        out[j++] = (i > len + 1) ? '=' : tbl[(t >> 6) & 63];
        out[j++] = (i > len) ? '=' : tbl[t & 63];
    }
    size_t mod = len % 3;
    if (mod == 1) { out[j - 2] = '='; out[j - 1] = '='; }
    else if (mod == 2) { out[j - 1] = '='; }
    out[j] = '\0';
}

// ---- HTTP ----

static _Atomic int64_t under_way = 0;

struct header_kv {
    char *name;
    char *value;
};

struct bm_http {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    _Atomic int refs;
    _Atomic bool cancelled;

    char *method;
    char *url;
    char *req_headers;
    uint8_t *req_body;
    size_t req_body_len;
    uint32_t timeout_ms;
    int32_t gentle;

    uint8_t *data;
    size_t data_len;
    size_t data_cap;
    size_t taken;

    int32_t status;
    struct header_kv *resp_headers;
    size_t resp_headers_len;
    size_t resp_headers_cap;

    char *why;
    bool done;
    uint64_t last_activity_ms;
};

static void http_clear_resp_headers(struct bm_http *q) {
    for (size_t i = 0; i < q->resp_headers_len; i++) {
        free(q->resp_headers[i].name);
        free(q->resp_headers[i].value);
    }
    q->resp_headers_len = 0;
}

static void http_release(struct bm_http *q) {
    if (atomic_fetch_sub(&q->refs, 1) != 1) return;
    http_clear_resp_headers(q);
    free(q->resp_headers);
    free(q->method);
    free(q->url);
    free(q->req_headers);
    free(q->req_body);
    free(q->data);
    free(q->why);
    pthread_cond_destroy(&q->cv);
    pthread_mutex_destroy(&q->mu);
    free(q);
}

static size_t http_header_cb(char *buf, size_t size, size_t nitems, void *ud) {
    size_t total = size * nitems;
    struct bm_http *q = ud;
    if (atomic_load(&q->cancelled)) return 0;

    pthread_mutex_lock(&q->mu);
    q->last_activity_ms = mono_ms();
    size_t len = total;
    while (len > 0 && (buf[len - 1] == '\r' || buf[len - 1] == '\n')) len--;

    if (len >= 5 && strncasecmp(buf, "HTTP/", 5) == 0) {
        http_clear_resp_headers(q);
        const char *sp = memchr(buf, ' ', len);
        if (sp) q->status = (int32_t)strtol(sp + 1, NULL, 10);
        pthread_cond_broadcast(&q->cv);
    } else if (len == 0) {
        pthread_cond_broadcast(&q->cv);
    } else {
        const char *colon = memchr(buf, ':', len);
        if (colon) {
            size_t nlen = (size_t)(colon - buf);
            const char *v = colon + 1;
            size_t vlen = len - nlen - 1;
            while (vlen > 0 && (*v == ' ' || *v == '\t')) { v++; vlen--; }
            while (vlen > 0 && (v[vlen - 1] == ' ' || v[vlen - 1] == '\t')) vlen--;

            bool merged = false;
            for (size_t i = 0; i < q->resp_headers_len; i++) {
                if (strlen(q->resp_headers[i].name) == nlen &&
                    strncasecmp(q->resp_headers[i].name, buf, nlen) == 0) {
                    size_t old_len = strlen(q->resp_headers[i].value);
                    char *nv = realloc(q->resp_headers[i].value, old_len + 2 + vlen + 1);
                    if (nv) {
                        memcpy(nv + old_len, ", ", 2);
                        memcpy(nv + old_len + 2, v, vlen);
                        nv[old_len + 2 + vlen] = '\0';
                        q->resp_headers[i].value = nv;
                    }
                    merged = true;
                    break;
                }
            }
            if (!merged) {
                if (q->resp_headers_len == q->resp_headers_cap) {
                    size_t nc = q->resp_headers_cap ? q->resp_headers_cap * 2 : 16;
                    struct header_kv *nh = realloc(q->resp_headers, nc * sizeof(*nh));
                    if (nh) { q->resp_headers = nh; q->resp_headers_cap = nc; }
                }
                if (q->resp_headers_len < q->resp_headers_cap) {
                    char *kn = dup_bytes((const uint8_t *)buf, nlen);
                    char *kv = dup_bytes((const uint8_t *)v, vlen);
                    if (kn && kv) {
                        q->resp_headers[q->resp_headers_len++] = (struct header_kv){kn, kv};
                    } else { free(kn); free(kv); }
                }
            }
        }
    }
    pthread_mutex_unlock(&q->mu);
    return total;
}

static size_t http_write_cb(char *ptr, size_t size, size_t nmemb, void *ud) {
    size_t total = size * nmemb;
    struct bm_http *q = ud;
    if (atomic_load(&q->cancelled)) return 0;

    pthread_mutex_lock(&q->mu);
    q->last_activity_ms = mono_ms();
    if (total > 0) {
        if (q->taken == q->data_len) { q->taken = 0; q->data_len = 0; }
        else if (q->taken > 65536) {
            size_t rem = q->data_len - q->taken;
            memmove(q->data, q->data + q->taken, rem);
            q->data_len = rem;
            q->taken = 0;
        }
        if (q->data_len + total > q->data_cap) {
            size_t nc = q->data_cap ? q->data_cap * 2 : 16384;
            while (nc < q->data_len + total) nc *= 2;
            uint8_t *nd = realloc(q->data, nc);
            if (!nd) { pthread_mutex_unlock(&q->mu); return 0; }
            q->data = nd;
            q->data_cap = nc;
        }
        memcpy(q->data + q->data_len, ptr, total);
        q->data_len += total;
        pthread_cond_broadcast(&q->cv);
    }
    pthread_mutex_unlock(&q->mu);
    return total;
}

static int http_xfer_cb(void *ud, curl_off_t dlt, curl_off_t dln, curl_off_t ult, curl_off_t uln) {
    (void)dlt; (void)dln; (void)ult; (void)uln;
    struct bm_http *q = ud;
    if (atomic_load(&q->cancelled)) return 1;
    if (q->timeout_ms > 0) {
        pthread_mutex_lock(&q->mu);
        uint64_t idle = mono_ms() - q->last_activity_ms;
        pthread_mutex_unlock(&q->mu);
        if (idle >= q->timeout_ms) return 1;
    }
    return 0;
}

static void *http_thread(void *arg) {
    struct bm_http *q = arg;
    CURL *c = curl_easy_init();
    struct curl_slist *hdrs = NULL;
    bool has_accept_encoding = false;
    bool has_content_type = false;

    if (!c) {
        pthread_mutex_lock(&q->mu);
        q->why = strdup("curl_easy_init failed");
        q->done = true;
        atomic_fetch_sub(&under_way, 1);
        pthread_cond_broadcast(&q->cv);
        pthread_mutex_unlock(&q->mu);
        http_release(q);
        return NULL;
    }

    curl_easy_setopt(c, CURLOPT_URL, q->url);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, http_write_cb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, q);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, http_header_cb);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, q);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, http_xfer_cb);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, q);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);

    if (q->timeout_ms > 0) {
        curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, (long)q->timeout_ms);
    }

    if (strcasecmp(q->method, "HEAD") == 0) {
        curl_easy_setopt(c, CURLOPT_NOBODY, 1L);
    } else if (strcasecmp(q->method, "GET") != 0 || q->req_body_len > 0) {
        curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, q->method);
    }

    if (q->req_body_len > 0) {
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, (const char *)q->req_body);
        curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)q->req_body_len);
    } else if (strcasecmp(q->method, "POST") == 0 || strcasecmp(q->method, "PUT") == 0) {
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, "");
        curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)0);
    }

    hdrs = curl_slist_append(hdrs, "Expect:");
    if (q->req_headers && q->req_headers[0]) {
        char *p = q->req_headers;
        while (*p) {
            char *nl = strchr(p, '\n');
            size_t len = nl ? (size_t)(nl - p) : strlen(p);
            if (len > 0 && p[len - 1] == '\r') len--;
            if (len > 0) {
                char *line = dup_bytes((const uint8_t *)p, len);
                if (line) {
                    if (strncasecmp(line, "Accept-Encoding:", 16) == 0) has_accept_encoding = true;
                    if (strncasecmp(line, "Content-Type:", 13) == 0) has_content_type = true;
                    if (strstr(line, ": ")) hdrs = curl_slist_append(hdrs, line);
                    free(line);
                }
            }
            if (!nl) break;
            p = nl + 1;
        }
    }
    if (!has_content_type && q->req_body_len == 0 &&
        (strcasecmp(q->method, "POST") == 0 || strcasecmp(q->method, "PUT") == 0)) {
        hdrs = curl_slist_append(hdrs, "Content-Type:");
    }
    if (!has_accept_encoding) {
        curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    }
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs);

    CURLcode res = curl_easy_perform(c);
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);

    pthread_mutex_lock(&q->mu);
    if (code > 0 && q->status == 0) q->status = (int32_t)code;
    if (res != CURLE_OK) {
        char msg[256];
        if (res == CURLE_ABORTED_BY_CALLBACK && !atomic_load(&q->cancelled)) {
            snprintf(msg, sizeof msg, "The request timed out. (CURL %d)", (int)CURLE_OPERATION_TIMEDOUT);
        } else {
            snprintf(msg, sizeof msg, "%s (CURL %d)", curl_easy_strerror(res), (int)res);
        }
        q->why = strdup(msg);
    }
    q->done = true;
    atomic_fetch_sub(&under_way, 1);
    pthread_cond_broadcast(&q->cv);
    pthread_mutex_unlock(&q->mu);

    curl_slist_free_all(hdrs);
    curl_easy_cleanup(c);
    http_release(q);
    return NULL;
}

uint64_t bm_http_start(const uint8_t *method, size_t mn, const uint8_t *url, size_t un,
                       const uint8_t *headers, size_t hn, const uint8_t *body, size_t bn,
                       uint32_t timeout_ms, int32_t gentle) {
    ensure_curl();
    char *u = dup_bytes(url, un);
    if (!u) return 0;

    CURLU *cu = curl_url();
    if (!cu) { free(u); return 0; }
    CURLUcode uc = curl_url_set(cu, CURLUPART_URL, u, 0);
    char *host = NULL;
    char *scheme = NULL;
    if (uc == CURLUE_OK) {
        curl_url_get(cu, CURLUPART_HOST, &host, 0);
        curl_url_get(cu, CURLUPART_SCHEME, &scheme, 0);
    }
    bool valid = (uc == CURLUE_OK && host && host[0] && scheme &&
                  (strcasecmp(scheme, "http") == 0 || strcasecmp(scheme, "https") == 0));
    curl_free(host);
    curl_free(scheme);
    curl_url_cleanup(cu);
    if (!valid) { free(u); return 0; }

    struct bm_http *q = calloc(1, sizeof *q);
    if (!q) { free(u); return 0; }
    pthread_mutex_init(&q->mu, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&q->cv, &ca);
    pthread_condattr_destroy(&ca);

    atomic_init(&q->refs, 2);
    atomic_init(&q->cancelled, false);
    q->url = u;
    q->method = dup_bytes(method, mn);
    q->req_headers = dup_bytes(headers, hn);
    if (bn > 0) {
        q->req_body = malloc(bn);
        if (q->req_body) { memcpy(q->req_body, body, bn); q->req_body_len = bn; }
    }
    q->timeout_ms = timeout_ms;
    q->gentle = gentle;
    q->last_activity_ms = mono_ms();

    atomic_fetch_add(&under_way, 1);
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &attr, http_thread, q) != 0) {
        pthread_attr_destroy(&attr);
        atomic_fetch_sub(&under_way, 1);
        atomic_store(&q->refs, 1);
        http_release(q);
        return 0;
    }
    pthread_attr_destroy(&attr);
    return (uint64_t)(uintptr_t)q;
}

int64_t bm_http_under_way(void) { return atomic_load(&under_way); }

int32_t bm_http_state(uint64_t h) {
    struct bm_http *q = (struct bm_http *)(uintptr_t)h;
    pthread_mutex_lock(&q->mu);
    int32_t s = !q->done ? 0 : (q->why ? 2 : 1);
    pthread_mutex_unlock(&q->mu);
    return s;
}

int32_t bm_http_status(uint64_t h) {
    struct bm_http *q = (struct bm_http *)(uintptr_t)h;
    pthread_mutex_lock(&q->mu);
    int32_t s = q->status;
    pthread_mutex_unlock(&q->mu);
    return s;
}

size_t bm_http_header(uint64_t h, const uint8_t *name, size_t nn, uint8_t *out, size_t cap) {
    struct bm_http *q = (struct bm_http *)(uintptr_t)h;
    size_t res = 0;
    pthread_mutex_lock(&q->mu);
    for (size_t i = 0; i < q->resp_headers_len; i++) {
        if (strlen(q->resp_headers[i].name) == nn &&
            strncasecmp(q->resp_headers[i].name, (const char *)name, nn) == 0) {
            size_t len = strlen(q->resp_headers[i].value);
            if (len < cap) {
                memcpy(out, q->resp_headers[i].value, len);
                res = len;
            }
            break;
        }
    }
    pthread_mutex_unlock(&q->mu);
    return res;
}

size_t bm_http_why(uint64_t h, uint8_t *out, size_t cap) {
    struct bm_http *q = (struct bm_http *)(uintptr_t)h;
    size_t res = 0;
    pthread_mutex_lock(&q->mu);
    if (q->why) {
        size_t len = strlen(q->why);
        if (len > cap) len = cap;
        memcpy(out, q->why, len);
        res = len;
    }
    pthread_mutex_unlock(&q->mu);
    return res;
}

size_t bm_http_take(uint64_t h, uint8_t *out, size_t cap) {
    struct bm_http *q = (struct bm_http *)(uintptr_t)h;
    pthread_mutex_lock(&q->mu);
    size_t n = q->data_len - q->taken;
    if (n > cap) n = cap;
    if (n > 0) memcpy(out, q->data + q->taken, n);
    q->taken += n;
    if (q->taken == q->data_len) { q->taken = 0; q->data_len = 0; }
    pthread_mutex_unlock(&q->mu);
    return n;
}

void bm_http_wait(uint64_t h, uint32_t ms) {
    struct bm_http *q = (struct bm_http *)(uintptr_t)h;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t ns = (uint64_t)ts.tv_nsec + (uint64_t)(ms % 1000) * 1000000ull;
    ts.tv_sec += (time_t)(ms / 1000) + (time_t)(ns / 1000000000ull);
    ts.tv_nsec = (long)(ns % 1000000000ull);

    pthread_mutex_lock(&q->mu);
    while (!q->done && q->data_len == q->taken) {
        if (pthread_cond_timedwait(&q->cv, &q->mu, &ts) == ETIMEDOUT) break;
    }
    pthread_mutex_unlock(&q->mu);
}

void bm_http_drop(uint64_t h) {
    struct bm_http *q = (struct bm_http *)(uintptr_t)h;
    atomic_store(&q->cancelled, true);
    http_release(q);
}

// ---- WebSocket (RFC 6455 over libcurl CONNECT_ONLY) ----

struct ws_msg {
    uint8_t *data;
    size_t len;
    uint8_t opcode; // 1 text, 2 bin, 9 ping, 10 pong
    struct ws_msg *next;
};

struct bm_ws {
    pthread_mutex_t mu;
    _Atomic int refs;
    _Atomic bool closing;
    int wake_fd;

    char *connect_url;
    char *host_header;
    char *request_target;

    struct ws_msg *rx_head, *rx_tail;
    struct ws_msg *tx_head, *tx_tail;
    uint64_t heard_ms;
    bool done;
};

static void ws_wake(struct bm_ws *q) {
    uint64_t one = 1;
    ssize_t r = write(q->wake_fd, &one, sizeof one);
    (void)r;
}

static void ws_free_list(struct ws_msg *m) {
    while (m) {
        struct ws_msg *next = m->next;
        free(m->data);
        free(m);
        m = next;
    }
}

static void ws_release(struct bm_ws *q) {
    if (atomic_fetch_sub(&q->refs, 1) != 1) return;
    if (q->wake_fd >= 0) close(q->wake_fd);
    free(q->connect_url);
    free(q->host_header);
    free(q->request_target);
    ws_free_list(q->rx_head);
    ws_free_list(q->tx_head);
    pthread_mutex_destroy(&q->mu);
    free(q);
}

static bool buf_append(uint8_t **buf, size_t *len, size_t *cap, const void *src, size_t n) {
    if (*len + n > *cap) {
        size_t nc = *cap ? *cap * 2 : 4096;
        while (nc < *len + n) nc *= 2;
        uint8_t *nb = realloc(*buf, nc);
        if (!nb) return false;
        *buf = nb;
        *cap = nc;
    }
    if (n) memcpy(*buf + *len, src, n);
    *len += n;
    return true;
}

static bool ws_append_frame(uint8_t **tx, size_t *tx_len, size_t *tx_cap,
                            uint8_t opcode, const uint8_t *payload, size_t plen) {
    uint8_t hdr[14];
    size_t hlen = 0;
    hdr[hlen++] = (uint8_t)(0x80 | (opcode & 0x0F));
    if (plen < 126) {
        hdr[hlen++] = (uint8_t)(0x80 | plen);
    } else if (plen <= 0xFFFF) {
        hdr[hlen++] = 0x80 | 126;
        hdr[hlen++] = (uint8_t)((plen >> 8) & 0xFF);
        hdr[hlen++] = (uint8_t)(plen & 0xFF);
    } else {
        hdr[hlen++] = 0x80 | 127;
        for (int i = 7; i >= 0; i--) hdr[hlen++] = (uint8_t)((plen >> (i * 8)) & 0xFF);
    }
    uint8_t mask[4];
    fill_random(mask, 4);
    memcpy(hdr + hlen, mask, 4);
    hlen += 4;
    if (!buf_append(tx, tx_len, tx_cap, hdr, hlen)) return false;
    if (plen > 0) {
        size_t start = *tx_len;
        if (!buf_append(tx, tx_len, tx_cap, payload, plen)) return false;
        for (size_t i = 0; i < plen; i++) (*tx)[start + i] ^= mask[i & 3];
    }
    return true;
}

static void ws_push_rx(struct bm_ws *q, const uint8_t *data, size_t len) {
    struct ws_msg *m = calloc(1, sizeof *m);
    if (!m) return;
    if (len > 0) {
        m->data = malloc(len);
        if (!m->data) { free(m); return; }
        memcpy(m->data, data, len);
    }
    m->len = len;
    pthread_mutex_lock(&q->mu);
    if (q->rx_tail) q->rx_tail->next = m;
    else q->rx_head = m;
    q->rx_tail = m;
    q->heard_ms = mono_ms();
    pthread_mutex_unlock(&q->mu);
}

static bool ws_send_all_blocking(CURL *c, curl_socket_t sock, struct bm_ws *q, const uint8_t *buf, size_t len) {
    size_t sent = 0;
    while (sent < len && !atomic_load(&q->closing)) {
        size_t n = 0;
        CURLcode res = curl_easy_send(c, buf + sent, len - sent, &n);
        if (res == CURLE_OK) { sent += n; continue; }
        if (res != CURLE_AGAIN) return false;
        struct pollfd fds[2] = {
            {.fd = sock, .events = POLLOUT},
            {.fd = q->wake_fd, .events = POLLIN},
        };
        int pr = poll(fds, 2, 1000);
        if (pr < 0 && errno != EINTR) return false;
    }
    return sent == len;
}

static void *ws_thread(void *arg) {
    struct bm_ws *q = arg;
    CURL *c = curl_easy_init();
    uint8_t *rx = NULL, *tx = NULL, *frag = NULL;
    size_t rx_len = 0, rx_cap = 0, tx_len = 0, tx_cap = 0, tx_off = 0, frag_len = 0, frag_cap = 0;
    bool in_frag = false;

    if (!c) goto fail;

    curl_easy_setopt(c, CURLOPT_URL, q->connect_url);
    curl_easy_setopt(c, CURLOPT_CONNECT_ONLY, 1L);
    curl_easy_setopt(c, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, 15000L);

    if (curl_easy_perform(c) != CURLE_OK || atomic_load(&q->closing)) goto fail;

    curl_socket_t sock = CURL_SOCKET_BAD;
    if (curl_easy_getinfo(c, CURLINFO_ACTIVESOCKET, &sock) != CURLE_OK || sock == CURL_SOCKET_BAD) goto fail;

    uint8_t key_raw[16];
    char key_b64[32];
    fill_random(key_raw, sizeof key_raw);
    base64_encode(key_raw, sizeof key_raw, key_b64);

    char *req = NULL;
    int req_len = asprintf(&req,
                           "GET %s HTTP/1.1\r\n"
                           "Host: %s\r\n"
                           "Upgrade: websocket\r\n"
                           "Connection: Upgrade\r\n"
                           "Sec-WebSocket-Key: %s\r\n"
                           "Sec-WebSocket-Version: 13\r\n\r\n",
                           q->request_target, q->host_header, key_b64);
    if (req_len <= 0 || !req) goto fail;
    bool ok = ws_send_all_blocking(c, sock, q, (const uint8_t *)req, (size_t)req_len);
    free(req);
    if (!ok) goto fail;

    // Read HTTP 101 handshake response
    size_t hdr_end = 0;
    uint64_t deadline = mono_ms() + 15000;
    while (!atomic_load(&q->closing) && mono_ms() < deadline) {
        uint8_t tmp[4096];
        size_t n = 0;
        CURLcode res = curl_easy_recv(c, tmp, sizeof tmp, &n);
        if (res == CURLE_OK) {
            if (n == 0) goto fail;
            if (!buf_append(&rx, &rx_len, &rx_cap, tmp, n)) goto fail;
            for (size_t i = 0; i + 4 <= rx_len; i++) {
                if (rx[i] == '\r' && rx[i + 1] == '\n' && rx[i + 2] == '\r' && rx[i + 3] == '\n') {
                    hdr_end = i + 4;
                    break;
                }
            }
            if (hdr_end) break;
            if (rx_len > 65536) goto fail;
            continue;
        }
        if (res != CURLE_AGAIN) goto fail;
        struct pollfd fds[2] = {
            {.fd = sock, .events = POLLIN},
            {.fd = q->wake_fd, .events = POLLIN},
        };
        if (poll(fds, 2, 200) < 0 && errno != EINTR) goto fail;
    }
    if (!hdr_end || rx_len < 12 || strncmp((const char *)rx, "HTTP/1.", 7) != 0 || !strstr((const char *)rx, " 101")) {
        goto fail;
    }
    memmove(rx, rx + hdr_end, rx_len - hdr_end);
    rx_len -= hdr_end;

    pthread_mutex_lock(&q->mu);
    q->heard_ms = mono_ms();
    pthread_mutex_unlock(&q->mu);

    // Main RFC 6455 loop
    while (!atomic_load(&q->closing)) {
        // Pull queued outbound messages
        pthread_mutex_lock(&q->mu);
        struct ws_msg *out_list = q->tx_head;
        q->tx_head = q->tx_tail = NULL;
        pthread_mutex_unlock(&q->mu);

        while (out_list) {
            struct ws_msg *m = out_list;
            out_list = m->next;
            ws_append_frame(&tx, &tx_len, &tx_cap, m->opcode, m->data, m->len);
            free(m->data);
            free(m);
        }

        // Send as much as possible
        while (tx_off < tx_len) {
            size_t n = 0;
            CURLcode res = curl_easy_send(c, tx + tx_off, tx_len - tx_off, &n);
            if (res == CURLE_OK) { tx_off += n; continue; }
            if (res == CURLE_AGAIN) break;
            goto fail;
        }
        if (tx_off == tx_len) { tx_off = 0; tx_len = 0; }

        // Drain incoming bytes
        bool eof = false;
        while (true) {
            uint8_t tmp[16384];
            size_t n = 0;
            CURLcode res = curl_easy_recv(c, tmp, sizeof tmp, &n);
            if (res == CURLE_OK) {
                if (n == 0) { eof = true; break; }
                if (!buf_append(&rx, &rx_len, &rx_cap, tmp, n)) goto fail;
                continue;
            }
            if (res == CURLE_AGAIN) break;
            eof = true;
            break;
        }

        // Parse complete frames
        size_t pos = 0;
        while (pos + 2 <= rx_len) {
            uint8_t b0 = rx[pos], b1 = rx[pos + 1];
            bool fin = (b0 & 0x80) != 0;
            uint8_t op = b0 & 0x0F;
            bool masked = (b1 & 0x80) != 0;
            uint64_t plen = b1 & 0x7F;
            size_t hlen = 2;
            if (plen == 126) {
                if (pos + 4 > rx_len) break;
                plen = ((uint64_t)rx[pos + 2] << 8) | rx[pos + 3];
                hlen = 4;
            } else if (plen == 127) {
                if (pos + 10 > rx_len) break;
                plen = 0;
                for (int i = 0; i < 8; i++) plen = (plen << 8) | rx[pos + 2 + i];
                hlen = 10;
            }
            if (masked) hlen += 4;
            if (plen > (16u << 20)) goto fail;
            if (pos + hlen + plen > rx_len) break;

            uint8_t *payload = rx + pos + hlen;
            if (masked) {
                const uint8_t *mk = rx + pos + hlen - 4;
                for (size_t i = 0; i < plen; i++) payload[i] ^= mk[i & 3];
            }
            pos += hlen + (size_t)plen;

            if (op == 8) {
                // Close frame
                goto fail;
            } else if (op == 9) {
                // Ping -> reply with Pong
                ws_append_frame(&tx, &tx_len, &tx_cap, 10, payload, (size_t)plen);
                pthread_mutex_lock(&q->mu);
                q->heard_ms = mono_ms();
                pthread_mutex_unlock(&q->mu);
            } else if (op == 10) {
                // Pong
                pthread_mutex_lock(&q->mu);
                q->heard_ms = mono_ms();
                pthread_mutex_unlock(&q->mu);
            } else if (op == 1 || op == 2 || op == 0) {
                if (op != 0) { frag_len = 0; in_frag = true; }
                if (in_frag) {
                    if (frag_len + plen > (16u << 20)) goto fail;
                    if (!buf_append(&frag, &frag_len, &frag_cap, payload, (size_t)plen)) goto fail;
                    if (fin) {
                        ws_push_rx(q, frag, frag_len);
                        frag_len = 0;
                        in_frag = false;
                    }
                }
            }
        }
        if (pos > 0) {
            memmove(rx, rx + pos, rx_len - pos);
            rx_len -= pos;
        }
        if (eof) goto fail;

        struct pollfd fds[2] = {
            {.fd = sock, .events = (short)(POLLIN | (tx_off < tx_len ? POLLOUT : 0))},
            {.fd = q->wake_fd, .events = POLLIN},
        };
        int pr = poll(fds, 2, 1000);
        if (pr < 0 && errno != EINTR) goto fail;
        if (fds[1].revents & POLLIN) {
            uint64_t v;
            ssize_t r = read(q->wake_fd, &v, sizeof v);
            (void)r;
        }
    }

fail:
    free(rx);
    free(tx);
    free(frag);
    if (c) curl_easy_cleanup(c);
    pthread_mutex_lock(&q->mu);
    q->done = true;
    pthread_mutex_unlock(&q->mu);
    ws_release(q);
    return NULL;
}

uint64_t bm_ws_start(const uint8_t *url, size_t un) {
    ensure_curl();
    char *u = dup_bytes(url, un);
    if (!u) return 0;

    bool secure = false;
    const char *rest = NULL;
    if (strncasecmp(u, "wss://", 6) == 0) { secure = true; rest = u + 6; }
    else if (strncasecmp(u, "ws://", 5) == 0) { secure = false; rest = u + 5; }
    else { free(u); return 0; }

    char *http_url = NULL;
    if (asprintf(&http_url, "%s://%s", secure ? "https" : "http", rest) < 0) { free(u); return 0; }
    free(u);

    CURLU *cu = curl_url();
    if (!cu) { free(http_url); return 0; }
    CURLUcode uc = curl_url_set(cu, CURLUPART_URL, http_url, 0);
    char *host = NULL, *port = NULL, *path = NULL, *query = NULL;
    if (uc == CURLUE_OK) {
        curl_url_get(cu, CURLUPART_HOST, &host, 0);
        curl_url_get(cu, CURLUPART_PORT, &port, 0);
        curl_url_get(cu, CURLUPART_PATH, &path, 0);
        curl_url_get(cu, CURLUPART_QUERY, &query, 0);
    }
    curl_url_cleanup(cu);

    if (uc != CURLUE_OK || !host || !host[0]) {
        curl_free(host); curl_free(port); curl_free(path); curl_free(query);
        free(http_url);
        return 0;
    }

    struct bm_ws *q = calloc(1, sizeof *q);
    if (!q) {
        curl_free(host); curl_free(port); curl_free(path); curl_free(query);
        free(http_url);
        return 0;
    }
    pthread_mutex_init(&q->mu, NULL);
    atomic_init(&q->refs, 2);
    atomic_init(&q->closing, false);
    q->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    q->connect_url = http_url;
    if (port && port[0]) asprintf(&q->host_header, "%s:%s", host, port);
    else q->host_header = strdup(host);

    const char *pstr = (path && path[0]) ? path : "/";
    if (query && query[0]) asprintf(&q->request_target, "%s?%s", pstr, query);
    else q->request_target = strdup(pstr);
    q->heard_ms = mono_ms();

    curl_free(host); curl_free(port); curl_free(path); curl_free(query);

    if (q->wake_fd < 0 || !q->host_header || !q->request_target) {
        atomic_store(&q->refs, 1);
        ws_release(q);
        return 0;
    }

    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &attr, ws_thread, q) != 0) {
        pthread_attr_destroy(&attr);
        atomic_store(&q->refs, 1);
        ws_release(q);
        return 0;
    }
    pthread_attr_destroy(&attr);
    return (uint64_t)(uintptr_t)q;
}

int64_t bm_ws_size(uint64_t h) {
    struct bm_ws *q = (struct bm_ws *)(uintptr_t)h;
    pthread_mutex_lock(&q->mu);
    int64_t n = q->rx_head ? (int64_t)q->rx_head->len : (q->done ? -2 : -1);
    pthread_mutex_unlock(&q->mu);
    return n;
}

size_t bm_ws_take(uint64_t h, uint8_t *out, size_t cap) {
    struct bm_ws *q = (struct bm_ws *)(uintptr_t)h;
    size_t n = 0;
    pthread_mutex_lock(&q->mu);
    struct ws_msg *m = q->rx_head;
    if (m) {
        q->rx_head = m->next;
        if (!q->rx_head) q->rx_tail = NULL;
        n = m->len < cap ? m->len : cap;
        if (n > 0) memcpy(out, m->data, n);
    }
    pthread_mutex_unlock(&q->mu);
    if (m) { free(m->data); free(m); }
    return n;
}

void bm_ws_send(uint64_t h, const uint8_t *p, size_t n) {
    struct bm_ws *q = (struct bm_ws *)(uintptr_t)h;
    struct ws_msg *m = calloc(1, sizeof *m);
    if (!m) return;
    if (n > 0) {
        m->data = malloc(n);
        if (!m->data) { free(m); return; }
        memcpy(m->data, p, n);
    }
    m->len = n;
    m->opcode = 1;
    pthread_mutex_lock(&q->mu);
    if (q->tx_tail) q->tx_tail->next = m;
    else q->tx_head = m;
    q->tx_tail = m;
    pthread_mutex_unlock(&q->mu);
    ws_wake(q);
}

int64_t bm_ws_ping(uint64_t h, int32_t send) {
    struct bm_ws *q = (struct bm_ws *)(uintptr_t)h;
    if (send) {
        struct ws_msg *m = calloc(1, sizeof *m);
        if (m) {
            m->opcode = 9;
            pthread_mutex_lock(&q->mu);
            if (q->tx_tail) q->tx_tail->next = m;
            else q->tx_head = m;
            q->tx_tail = m;
            pthread_mutex_unlock(&q->mu);
            ws_wake(q);
        }
    }
    pthread_mutex_lock(&q->mu);
    uint64_t now = mono_ms();
    int64_t ms = now > q->heard_ms ? (int64_t)(now - q->heard_ms) : 0;
    pthread_mutex_unlock(&q->mu);
    return ms;
}

void bm_ws_drop(uint64_t h) {
    struct bm_ws *q = (struct bm_ws *)(uintptr_t)h;
    atomic_store(&q->closing, true);
    ws_wake(q);
    ws_release(q);
}

// ---- Vault (XDG 0600 file store) ----

#define KEY_NOT_FOUND (-25300)

static bool mkdir_p(const char *path, mode_t mode) {
    char *tmp = strdup(path);
    if (!tmp) return false;
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) { free(tmp); return false; }
            *p = '/';
        }
    }
    bool ok = (mkdir(tmp, mode) == 0 || errno == EEXIST);
    free(tmp);
    return ok;
}

static char *vault_path(const uint8_t *s, size_t sn, const uint8_t *a, size_t an, bool make_dir) {
    const char *xdg = getenv("XDG_DATA_HOME");
    const char *home = getenv("HOME");
    char *dir = NULL;
    if (xdg && xdg[0]) asprintf(&dir, "%s/bloodify/vault", xdg);
    else if (home && home[0]) asprintf(&dir, "%s/.local/share/bloodify/vault", home);
    else dir = strdup("/tmp/bloodify-vault");
    if (!dir) return NULL;
    if (make_dir && !mkdir_p(dir, 0700)) { free(dir); return NULL; }

    static const char hex[] = "0123456789abcdef";
    size_t flen = sn * 2 + 1 + an * 2;
    char *fname = malloc(flen + 1);
    if (!fname) { free(dir); return NULL; }
    size_t k = 0;
    for (size_t i = 0; i < sn; i++) { fname[k++] = hex[s[i] >> 4]; fname[k++] = hex[s[i] & 15]; }
    fname[k++] = '_';
    for (size_t i = 0; i < an; i++) { fname[k++] = hex[a[i] >> 4]; fname[k++] = hex[a[i] & 15]; }
    fname[k] = '\0';

    char *full = NULL;
    asprintf(&full, "%s/%s.key", dir, fname);
    free(dir);
    free(fname);
    return full;
}

static bool put_all(int fd, const uint8_t *data, size_t len, uint64_t at) {
    size_t done = 0;
    while (done < len) {
        ssize_t k = pwrite(fd, data + done, len - done, (off_t)(at + done));
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return false;
        done += (size_t)k;
    }
    return true;
}

int32_t bm_key_set(const uint8_t *s, size_t sn, const uint8_t *a, size_t an,
                   const uint8_t *d, size_t dn, int32_t quiet) {
    (void)quiet;
    char *path = vault_path(s, sn, a, an, true);
    if (!path) return -1;
    char *tmp = NULL;
    asprintf(&tmp, "%s.%d.tmp", path, (int)getpid());
    if (!tmp) { free(path); return -1; }
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) { free(tmp); free(path); return -errno; }
    bool ok = put_all(fd, d, dn, 0);
    close(fd);
    if (!ok || rename(tmp, path) != 0) {
        int err = errno ? -errno : -1;
        unlink(tmp);
        free(tmp);
        free(path);
        return err;
    }
    free(tmp);
    free(path);
    return 0;
}

int32_t bm_key_get(const uint8_t *s, size_t sn, const uint8_t *a, size_t an,
                   uint8_t *out, size_t cap, uint64_t *n, int32_t quiet) {
    (void)quiet;
    char *path = vault_path(s, sn, a, an, false);
    if (!path) return KEY_NOT_FOUND;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    free(path);
    if (fd < 0) return errno == ENOENT ? KEY_NOT_FOUND : -errno;
    struct stat st;
    if (fstat(fd, &st) != 0) { int e = -errno; close(fd); return e; }
    if ((uint64_t)st.st_size > cap) { close(fd); return -25301; }
    size_t got = 0;
    while (got < (size_t)st.st_size) {
        ssize_t k = pread(fd, out + got, (size_t)st.st_size - got, (off_t)got);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) break;
        got += (size_t)k;
    }
    close(fd);
    if (got != (size_t)st.st_size) return -1;
    *n = got;
    return 0;
}

int32_t bm_key_delete(const uint8_t *s, size_t sn, const uint8_t *a, size_t an, int32_t quiet) {
    (void)quiet;
    char *path = vault_path(s, sn, a, an, false);
    if (!path) return KEY_NOT_FOUND;
    int r = unlink(path);
    int e = errno;
    free(path);
    if (r == 0) return 0;
    return e == ENOENT ? KEY_NOT_FOUND : -e;
}

size_t bm_os_version(uint8_t *out, size_t cap) {
    struct utsname u;
    if (uname(&u) != 0) return 0;
    size_t n = strlen(u.release);
    if (n > cap) n = cap;
    memcpy(out, u.release, n);
    return n;
}

// ---- Disk cache ----

struct bm_file {
    _Atomic int refs;
    int fd;
    char *folder;
    char *name;
    uint64_t most;
    uint64_t own;
    _Atomic int64_t waiting;
    _Atomic bool refused;
};

static void file_release(struct bm_file *f) {
    if (atomic_fetch_sub(&f->refs, 1) != 1) return;
    if (f->fd >= 0) close(f->fd);
    free(f->folder);
    free(f->name);
    free(f);
}

static bool is_ours(const char *n) {
    return strlen(n) == 45 && strspn(n, "0123456789abcdef") == 40 &&
           (!strcmp(n + 40, ".song") || !strcmp(n + 40, ".fact") || !strcmp(n + 40, ".temp"));
}

typedef struct { char name[46]; uint64_t size; struct timespec used; } Kept;

static int older(const void *a, const void *b) {
    const Kept *x = a, *y = b;
    if (x->used.tv_sec != y->used.tv_sec) return x->used.tv_sec < y->used.tv_sec ? -1 : 1;
    return x->used.tv_nsec < y->used.tv_nsec ? -1 : x->used.tv_nsec > y->used.tv_nsec;
}

static uint64_t cost(const struct stat *s) {
    uint64_t b = (uint64_t)s->st_blocks * 512;
    uint64_t sz = (uint64_t)s->st_size;
    return b > sz ? b : sz;
}

static uint64_t look(const char *folder, uint64_t most, const char *spare, uint64_t own) {
    DIR *d = opendir(folder);
    if (!d) return 0;
    Kept *all = NULL;
    size_t n = 0, room = 0;
    uint64_t sum = 0;
    for (struct dirent *e; (e = readdir(d));) {
        struct stat s;
        if (!is_ours(e->d_name) || fstatat(dirfd(d), e->d_name, &s, AT_SYMLINK_NOFOLLOW) || !S_ISREG(s.st_mode))
            continue;
        if (n == room) {
            Kept *more = realloc(all, (room = room * 2 + 64) * sizeof(Kept));
            if (!more) break;
            all = more;
        }
        strcpy(all[n].name, e->d_name);
        all[n].size = (spare && !strcmp(spare, e->d_name)) ? own : cost(&s);
        all[n].used = s.st_mtim;
        sum += all[n++].size;
    }
    if (sum > most) {
        qsort(all, n, sizeof(Kept), older);
        for (size_t i = 0; i < n && sum > most; i++) {
            if (spare && !strcmp(spare, all[i].name)) continue;
            if (!unlinkat(dirfd(d), all[i].name, 0)) sum -= all[i].size;
        }
    }
    free(all);
    closedir(d);
    return sum;
}

enum disk_job_kind { JOB_PUT, JOB_NOTE, JOB_CLEAR };

struct disk_job {
    enum disk_job_kind kind;
    struct bm_file *f;
    uint64_t at, mark_at;
    uint8_t *data, *mark;
    size_t data_len, mark_len;
    char *folder, *name;
    pthread_mutex_t *sync_mu;
    pthread_cond_t *sync_cv;
    bool *sync_done;
    struct disk_job *next;
};

static pthread_once_t disk_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t disk_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t disk_cv = PTHREAD_COND_INITIALIZER;
static struct disk_job *disk_head = NULL, *disk_tail = NULL;

static void *disk_worker(void *arg) {
    (void)arg;
    uint64_t used = 0, since = 0;
    char *where = NULL;

    while (true) {
        pthread_mutex_lock(&disk_mu);
        while (!disk_head) pthread_cond_wait(&disk_cv, &disk_mu);
        struct disk_job *j = disk_head;
        disk_head = j->next;
        if (!disk_head) disk_tail = NULL;
        pthread_mutex_unlock(&disk_mu);

        if (j->kind == JOB_PUT) {
            struct bm_file *f = j->f;
            uint64_t margin = f->most / 8 < (8u << 20) ? f->most / 8 : (8u << 20);
            uint64_t end_aligned = (j->at + j->data_len + 16383) / 16384 * 16384;
            uint64_t own = f->own > end_aligned ? f->own : end_aligned;
            uint64_t more = own - f->own;
            bool same_where = where && strcmp(where, f->folder) == 0;
            if (!atomic_load(&f->refused) &&
                (!same_where || since >= (4u << 20) || used + more > f->most - margin)) {
                uint64_t all = look(f->folder, f->most - margin, f->name, own);
                used = all > more ? all - more : 0;
                since = 0;
                free(where);
                where = strdup(f->folder);
                struct statfs s;
                struct stat here;
                bool low = fstat(f->fd, &here) || !here.st_nlink ||
                           fstatfs(f->fd, &s) || (uint64_t)s.f_bavail * (uint64_t)s.f_bsize < 500000000ull;
                if (low || used + more > f->most - margin) atomic_store(&f->refused, true);
            }
            if (!atomic_load(&f->refused)) {
                if (put_all(f->fd, j->data, j->data_len, j->at) &&
                    put_all(f->fd, j->mark, j->mark_len, j->mark_at)) {
                    used += more;
                    f->own = own;
                    since += j->data_len;
                } else {
                    atomic_store(&f->refused, true);
                }
            }
            atomic_fetch_sub(&f->waiting, (int64_t)j->data_len);
            file_release(f);
            free(j->data);
            free(j->mark);
        } else if (j->kind == JOB_NOTE) {
            if (mkdir_p(j->folder, 0700)) {
                char *half = NULL, *dest = NULL;
                asprintf(&half, "%s/%040x.temp", j->folder, (unsigned)getpid());
                asprintf(&dest, "%s/%s", j->folder, j->name);
                if (half && dest) {
                    int fd = open(half, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
                    if (fd >= 0) {
                        bool whole = put_all(fd, j->data, j->data_len, 0);
                        close(fd);
                        if (!whole || rename(half, dest) != 0) unlink(half);
                    }
                }
                free(half);
                free(dest);
            }
            free(j->folder);
            free(j->name);
            free(j->data);
        } else if (j->kind == JOB_CLEAR) {
            look(j->folder, 0, NULL, 0);
            free(j->folder);
            pthread_mutex_lock(j->sync_mu);
            *j->sync_done = true;
            pthread_cond_signal(j->sync_cv);
            pthread_mutex_unlock(j->sync_mu);
        }
        free(j);
    }
    return NULL;
}

static void start_disk_worker(void) {
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&th, &attr, disk_worker, NULL);
    pthread_attr_destroy(&attr);
}

static void disk_enqueue(struct disk_job *j) {
    pthread_once(&disk_once, start_disk_worker);
    pthread_mutex_lock(&disk_mu);
    if (disk_tail) disk_tail->next = j;
    else disk_head = j;
    disk_tail = j;
    pthread_cond_signal(&disk_cv);
    pthread_mutex_unlock(&disk_mu);
}

uint64_t bm_disk_open(const uint8_t *folder, size_t fn, const uint8_t *name, size_t nn,
                      uint64_t most, int32_t afresh) {
    if (!fn || !nn) return 0;
    char *fdir = dup_bytes(folder, fn);
    char *fname = dup_bytes(name, nn);
    if (!fdir || !fname || !is_ours(fname) || !mkdir_p(fdir, 0700)) {
        free(fdir); free(fname);
        return 0;
    }
    char *path = NULL;
    asprintf(&path, "%s/%s", fdir, fname);
    if (!path) { free(fdir); free(fname); return 0; }
    if (afresh) unlink(path);
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    free(path);
    if (fd < 0) { free(fdir); free(fname); return 0; }
    futimens(fd, NULL);

    struct bm_file *f = calloc(1, sizeof *f);
    if (!f) { close(fd); free(fdir); free(fname); return 0; }
    atomic_init(&f->refs, 1);
    f->fd = fd;
    f->folder = fdir;
    f->name = fname;
    f->most = most;
    struct stat s;
    f->own = fstat(fd, &s) ? 0 : cost(&s);
    return (uint64_t)(uintptr_t)f;
}

uint64_t bm_disk_length(uint64_t h) {
    struct bm_file *f = (struct bm_file *)(uintptr_t)h;
    struct stat s;
    return fstat(f->fd, &s) ? 0 : (uint64_t)s.st_size;
}

int32_t bm_disk_get(uint64_t h, uint64_t at, uint8_t *out, size_t n) {
    struct bm_file *f = (struct bm_file *)(uintptr_t)h;
    size_t got = 0;
    while (got < n) {
        ssize_t k = pread(f->fd, out + got, n - got, (off_t)(at + got));
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return 0;
        got += (size_t)k;
    }
    return 1;
}

int32_t bm_disk_put(uint64_t h, uint64_t at, const uint8_t *data, size_t n,
                    uint64_t mark_at, const uint8_t *mark, size_t mn) {
    struct bm_file *f = (struct bm_file *)(uintptr_t)h;
    if (atomic_load(&f->refused) || atomic_load(&f->waiting) > (1 << 20)) return 0;
    struct disk_job *j = calloc(1, sizeof *j);
    if (!j) return 0;
    j->kind = JOB_PUT;
    j->f = f;
    j->at = at;
    j->mark_at = mark_at;
    if (n > 0) {
        j->data = malloc(n);
        if (!j->data) { free(j); return 0; }
        memcpy(j->data, data, n);
        j->data_len = n;
    }
    if (mn > 0) {
        j->mark = malloc(mn);
        if (!j->mark) { free(j->data); free(j); return 0; }
        memcpy(j->mark, mark, mn);
        j->mark_len = mn;
    }
    atomic_fetch_add(&f->refs, 1);
    atomic_fetch_add(&f->waiting, (int64_t)n);
    disk_enqueue(j);
    return 1;
}

int32_t bm_disk_state(uint64_t h) {
    struct bm_file *f = (struct bm_file *)(uintptr_t)h;
    return atomic_load(&f->waiting) ? 1 : (atomic_load(&f->refused) ? 2 : 0);
}

void bm_disk_close(uint64_t h) {
    file_release((struct bm_file *)(uintptr_t)h);
}

size_t bm_disk_note(const uint8_t *folder, size_t fn, const uint8_t *name, size_t nn, uint8_t *out, size_t cap) {
    if (!fn || !nn) return 0;
    char *fdir = dup_bytes(folder, fn);
    char *fname = dup_bytes(name, nn);
    if (!fdir || !fname || !is_ours(fname)) { free(fdir); free(fname); return 0; }
    char *path = NULL;
    asprintf(&path, "%s/%s", fdir, fname);
    free(fdir); free(fname);
    if (!path) return 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    free(path);
    if (fd < 0) return 0;
    struct stat s;
    size_t got = 0;
    if (!fstat(fd, &s) && S_ISREG(s.st_mode) && s.st_size > 0 && (uint64_t)s.st_size <= cap) {
        ssize_t k = pread(fd, out, (size_t)s.st_size, 0);
        if (k == s.st_size) got = (size_t)k;
        futimens(fd, NULL);
    }
    close(fd);
    return got;
}

void bm_disk_note_put(const uint8_t *folder, size_t fn, const uint8_t *name, size_t nn,
                      const uint8_t *data, size_t n) {
    if (!fn || !nn) return;
    char *fdir = dup_bytes(folder, fn);
    char *fname = dup_bytes(name, nn);
    if (!fdir || !fname || !is_ours(fname)) { free(fdir); free(fname); return; }
    struct disk_job *j = calloc(1, sizeof *j);
    if (!j) { free(fdir); free(fname); return; }
    j->kind = JOB_NOTE;
    j->folder = fdir;
    j->name = fname;
    if (n > 0) {
        j->data = malloc(n);
        if (!j->data) { free(fdir); free(fname); free(j); return; }
        memcpy(j->data, data, n);
        j->data_len = n;
    }
    disk_enqueue(j);
}

uint64_t bm_disk_size(const uint8_t *folder, size_t fn) {
    char *fdir = dup_bytes(folder, fn);
    if (!fdir) return 0;
    uint64_t r = look(fdir, UINT64_MAX, NULL, 0);
    free(fdir);
    return r;
}

void bm_disk_clear(const uint8_t *folder, size_t fn) {
    char *fdir = dup_bytes(folder, fn);
    if (!fdir) return;
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
    bool done = false;
    struct disk_job *j = calloc(1, sizeof *j);
    if (!j) { free(fdir); return; }
    j->kind = JOB_CLEAR;
    j->folder = fdir;
    j->sync_mu = &mu;
    j->sync_cv = &cv;
    j->sync_done = &done;
    disk_enqueue(j);
    pthread_mutex_lock(&mu);
    while (!done) pthread_cond_wait(&cv, &mu);
    pthread_mutex_unlock(&mu);
    pthread_cond_destroy(&cv);
    pthread_mutex_destroy(&mu);
}
