/*
 * gc_server.c  —  GC Visualizer Backend
 * REST API serving GC state as JSON over HTTP (Windows + Linux/Docker).
 *
 * Compile (Linux):    gcc -Wall -O2 -o gc_server gc_server.c
 * Compile (Windows):  gcc -Wall -O2 -o gc_server.exe gc_server.c -lws2_32 -lpsapi
 * Run:                ./gc_server   (listens on PORT env var, default 8080)
 *
 * Environment variables:
 *   PORT             Listening TCP port (default: 8080)
 *   GC_PAYLOAD_KB    Backing payload per simulated object in KB
 *                    (default: 5120 on Windows, 512 on Linux)
 *   GC_MAX_SESSIONS  Max concurrent isolated visitor sessions (LRU-evicted)
 *                    (default: 16 on Windows, 8 on Linux; range: 1..32)
 *
 * Endpoints:
 *   GET  /health
 *   GET  /state/rc  |  /state/ms  |  /state/gen
 *   POST /rc/alloc  |  /rc/addref  |  /rc/dropref  |  /rc/cycle  |  /rc/reset
 *   POST /ms/alloc  |  /ms/connect |  /ms/disconnect |  /ms/gc/step |  /ms/reset
 *   POST /gen/alloc |  /gen/minor  |  /gen/major    |  /gen/reset
 *
 * Optional session isolation:
 *   Pass ?sid=<id> query param (or X-Session-Id header) on any route.
 */

#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <stdarg.h>
#include <time.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <psapi.h>
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "psapi.lib")
#define close_socket closesocket
#define write_socket(fd, buf, len) send((fd), (buf), (int)(len), 0)
#define read_socket(fd, buf, len) recv((fd), (buf), (int)(len), 0)
typedef int socklen_t;
#else
#include <sys/socket.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <unistd.h>
#define close_socket close
#define write_socket(fd, buf, len) write((fd), (buf), (len))
#define read_socket(fd, buf, len) read((fd), (buf), (len))
#endif

/* ═══════════════════════════════════════════════════════════════════════
   CONFIGURATION
   ═══════════════════════════════════════════════════════════════════════ */
#define DEFAULT_PORT      8080
#define BUF_SIZE          8192
#define JSON_CAP          32768
#define MAX_SESSIONS_CAP  32
#define SID_MAX           36

#ifdef _WIN32
#define DEFAULT_PAYLOAD_KB   5120
#define DEFAULT_MAX_SESSIONS 16
#else
#define DEFAULT_PAYLOAD_KB   512
#define DEFAULT_MAX_SESSIONS 8
#endif

#define LOG_MAX  48
#define LOG_LEN  128

#define RC_CAP       24
#define RC_MAX_REFS   8

#define MS_CAP       20
#define MS_EDGE_CAP   8
#define MS_ROOT_CAP   6

#define GEN_YOUNG_CAP   16
#define GEN_OLD_CAP     48
#define GEN_CHILD_CAP    4
#define GEN_PROMOTE_AGE  3
#define GEN_POOL_CAP    (GEN_YOUNG_CAP + GEN_OLD_CAP + 8)

static size_t payload_bytes = (size_t)DEFAULT_PAYLOAD_KB * 1024;
static int    max_sessions  = DEFAULT_MAX_SESSIONS;

/* ═══════════════════════════════════════════════════════════════════════
   OS PAYLOAD & STATS
   ═══════════════════════════════════════════════════════════════════════ */
static void init_payload(void **p) {
    *p = malloc(payload_bytes);
    if (*p) memset(*p, 1, payload_bytes);
}

static void free_payload(void **p) {
    if (*p) { free(*p); *p = NULL; }
}

static void os_stats_json(char *out, int outsz) {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS pmc;
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        double rss_mb = (double)pmc.WorkingSetSize / (1024.0 * 1024.0);
        snprintf(out, (size_t)outsz, "\"os\":{\"rss_mb\":%.1f,\"faults\":%llu}",
            rss_mb, (unsigned long long)pmc.PageFaultCount);
    } else {
        snprintf(out, (size_t)outsz, "\"os\":{\"rss_mb\":0,\"faults\":0}");
    }
#else
    double rss_mb = 0.0;
    unsigned long long faults = 0;

    FILE *f = fopen("/proc/self/statm", "r");
    if (f) {
        unsigned long size_pages = 0, resident_pages = 0;
        if (fscanf(f, "%lu %lu", &size_pages, &resident_pages) == 2) {
            long page_sz = sysconf(_SC_PAGESIZE);
            if (page_sz > 0) {
                rss_mb = ((double)resident_pages * (double)page_sz) / (1024.0 * 1024.0);
            }
        }
        fclose(f);
    }

    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        faults = (unsigned long long)(ru.ru_minflt + ru.ru_majflt);
    }

    snprintf(out, (size_t)outsz, "\"os\":{\"rss_mb\":%.1f,\"faults\":%llu}", rss_mb, faults);
#endif
}

/* ═══════════════════════════════════════════════════════════════════════
   SAFE JSON APPEND & LOG BUFFER
   ═══════════════════════════════════════════════════════════════════════ */
static void json_append(char *out, int outsz, int *pos, const char *fmt, ...) {
    if (*pos >= outsz - 1) return;
    va_list ap;
    va_start(ap, fmt);
    int written = vsnprintf(out + *pos, (size_t)(outsz - *pos), fmt, ap);
    va_end(ap);
    if (written > 0) {
        *pos += written;
        if (*pos >= outsz) *pos = outsz - 1;
    }
}

typedef struct {
    char entries[LOG_MAX][LOG_LEN];
    int  head;
    int  count;
} LogBuf;

static void lb_write(LogBuf *l, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(l->entries[l->head], LOG_LEN, fmt, ap);
    va_end(ap);
    l->head = (l->head + 1) % LOG_MAX;
    if (l->count < LOG_MAX) l->count++;
}

static void lb_clear(LogBuf *l) { l->head = l->count = 0; }

/* Write last N entries into a JSON array string (oldest → newest). */
static void lb_to_json(const LogBuf *l, char *out, int outsz) {
    int pos = 0;
    json_append(out, outsz, &pos, "[");
    int n     = l->count < LOG_MAX ? l->count : LOG_MAX;
    int start = ((l->head - n) % LOG_MAX + LOG_MAX) % LOG_MAX;
    for (int i = 0; i < n; i++) {
        const char *s = l->entries[(start + i) % LOG_MAX];
        if (i > 0) json_append(out, outsz, &pos, ",");
        json_append(out, outsz, &pos, "\"");
        for (; *s && pos < outsz - 6; s++) {
            unsigned char ch = (unsigned char)*s;
            if (ch == '"')       { out[pos++] = '\\'; out[pos++] = '"'; }
            else if (ch == '\\') { out[pos++] = '\\'; out[pos++] = '\\'; }
            else if (ch == '\n') { out[pos++] = '\\'; out[pos++] = 'n'; }
            else if (ch == '\r') { out[pos++] = '\\'; out[pos++] = 'r'; }
            else if (ch == '\t') { out[pos++] = '\\'; out[pos++] = 't'; }
            else if (ch < 0x20)  { continue; }
            else                 { out[pos++] = (char)ch; }
        }
        out[pos] = '\0';
        json_append(out, outsz, &pos, "\"");
    }
    json_append(out, outsz, &pos, "]");
}

/* ═══════════════════════════════════════════════════════════════════════
   SESSION STATE TYPES
   ═══════════════════════════════════════════════════════════════════════ */
typedef struct {
    int  id;
    int  alive;
    int  rc;
    int  cycle;
    int  dying;
    char name[16];
    int  refs[RC_MAX_REFS];
    int  ref_count;
    void *payload;
} RCObj;

typedef enum { MS_WHITE = 0, MS_GRAY, MS_BLACK } MSColor;

typedef struct {
    int     id;
    int     alive;
    MSColor color;
    int     is_root;
    char    name[16];
    int     edges[MS_EDGE_CAP];
    int     edge_count;
    void    *payload;
} MSNode;

typedef struct {
    int  id;
    int  age;
    int  alive;
    int  in_old;
    int  just_promoted;
    int  reachable;
    char name[20];
    int  children[GEN_CHILD_CAP];
    int  child_count;
    void *payload;
} GenObj;

typedef struct {
    char          id[SID_MAX + 1];
    unsigned long last_tick;

    /* 1. Reference Counting */
    RCObj  rc_objs[RC_CAP];
    int    rc_obj_top;
    int    rc_freed;
    int    rc_leaked;
    LogBuf rc_log;

    /* 2. Mark & Sweep */
    MSNode  ms_heap[MS_CAP];
    int     ms_roots[MS_ROOT_CAP];
    int     ms_root_count;
    int     ms_top;
    int     ms_gc_count;
    int     ms_last_freed;
    int     ms_stack[MS_CAP];
    int     ms_stack_top;
    int     ms_sweep_cur;
    char    ms_phase[16];
    LogBuf  ms_log;

    /* 3. Generational */
    GenObj  gen_pool[GEN_POOL_CAP];
    int     gen_pool_top;
    int     gen_next_id;
    int     gen_young_idx[GEN_YOUNG_CAP];
    int     gen_young_count;
    int     gen_old_idx[GEN_OLD_CAP];
    int     gen_old_count;
    int     gen_minor_count;
    int     gen_major_count;
    int     gen_root_idx;
    LogBuf  gen_log;
} Session;

/* ═══════════════════════════════════════════════════════════════════════
   1.  REFERENCE COUNTING ENGINE
   ═══════════════════════════════════════════════════════════════════════ */
static void rc_reset(Session *s) {
    for (int i = 0; i < s->rc_obj_top; i++) free_payload(&s->rc_objs[i].payload);
    memset(s->rc_objs, 0, sizeof(s->rc_objs));
    s->rc_obj_top = s->rc_freed = s->rc_leaked = 0;
    lb_clear(&s->rc_log);

    for (int i = 0; i < 3; i++) {
        int id = s->rc_obj_top++;
        s->rc_objs[id].id    = id;
        s->rc_objs[id].alive = 1;
        s->rc_objs[id].rc    = 0;
        init_payload(&s->rc_objs[id].payload);
        snprintf(s->rc_objs[id].name, 16, "obj%d", id);
        lb_write(&s->rc_log, "[ALLOC] %s rc=0", s->rc_objs[id].name);
    }
}

static void rc_do_alloc(Session *s) {
    if (s->rc_obj_top >= RC_CAP) {
        lb_write(&s->rc_log, "[ERR] heap full");
        return;
    }
    int id = s->rc_obj_top++;
    s->rc_objs[id].id        = id;
    s->rc_objs[id].alive     = 1;
    s->rc_objs[id].rc        = 0;
    s->rc_objs[id].cycle     = s->rc_objs[id].dying = 0;
    s->rc_objs[id].ref_count = 0;
    init_payload(&s->rc_objs[id].payload);
    snprintf(s->rc_objs[id].name, 16, "obj%d", id);
    lb_write(&s->rc_log, "[ALLOC] %s  rc=0", s->rc_objs[id].name);
}

static int rc_has_edge(const Session *s, int from, int to) {
    for (int r = 0; r < s->rc_objs[from].ref_count; r++) {
        if (s->rc_objs[from].refs[r] == to) return 1;
    }
    return 0;
}

static void rc_do_addref(Session *s) {
    int live[RC_CAP], n = 0;
    for (int i = 0; i < s->rc_obj_top; i++) {
        if (s->rc_objs[i].alive && !s->rc_objs[i].dying) live[n++] = i;
    }
    if (n < 2) {
        lb_write(&s->rc_log, "[WARN] need >=2 live objects");
        return;
    }
    for (int ai = 0; ai < n; ai++) {
        for (int bi = 0; bi < n; bi++) {
            if (ai == bi) continue;
            int a = live[ai], b = live[bi];
            if (!rc_has_edge(s, a, b) && s->rc_objs[a].ref_count < RC_MAX_REFS) {
                s->rc_objs[a].refs[s->rc_objs[a].ref_count++] = b;
                s->rc_objs[b].rc++;
                lb_write(&s->rc_log, "[REF] %s→%s  %s.rc=%d",
                         s->rc_objs[a].name, s->rc_objs[b].name,
                         s->rc_objs[b].name, s->rc_objs[b].rc);
                return;
            }
        }
    }
    lb_write(&s->rc_log, "[WARN] no new ref possible");
}

static void rc_cascade_release(Session *s, int id) {
    RCObj *o = &s->rc_objs[id];
    for (int i = 0; i < o->ref_count; i++) {
        int tid = o->refs[i];
        if (!s->rc_objs[tid].alive) continue;
        s->rc_objs[tid].rc--;
        lb_write(&s->rc_log, "[RELEASE] %s.rc=%d", s->rc_objs[tid].name, s->rc_objs[tid].rc);
        if (s->rc_objs[tid].rc <= 0) {
            free_payload(&s->rc_objs[tid].payload);
            lb_write(&s->rc_log, "[FREE] %s", s->rc_objs[tid].name);
            s->rc_objs[tid].alive = 0;
            s->rc_freed++;
            rc_cascade_release(s, tid);
        }
    }
}

static void rc_do_dropref(Session *s) {
    for (int i = 0; i < s->rc_obj_top; i++) {
        if (!s->rc_objs[i].alive) continue;
        for (int r = 0; r < s->rc_objs[i].ref_count; r++) {
            int tid = s->rc_objs[i].refs[r];
            if (!s->rc_objs[tid].alive) continue;
            s->rc_objs[i].refs[r] = s->rc_objs[i].refs[--s->rc_objs[i].ref_count];
            s->rc_objs[tid].rc--;
            lb_write(&s->rc_log, "[DROP] %s→%s  %s.rc=%d",
                     s->rc_objs[i].name, s->rc_objs[tid].name,
                     s->rc_objs[tid].name, s->rc_objs[tid].rc);
            if (s->rc_objs[tid].rc <= 0) {
                free_payload(&s->rc_objs[tid].payload);
                lb_write(&s->rc_log, "[FREE] %s", s->rc_objs[tid].name);
                s->rc_objs[tid].alive = 0;
                s->rc_freed++;
                rc_cascade_release(s, tid);
            }
            return;
        }
    }
    lb_write(&s->rc_log, "[WARN] no refs to drop");
}

static void rc_do_cycle(Session *s) {
    int live[RC_CAP], n = 0;
    for (int i = 0; i < s->rc_obj_top; i++) {
        if (s->rc_objs[i].alive && !s->rc_objs[i].cycle) live[n++] = i;
    }
    if (n < 2) {
        while (n < 2 && s->rc_obj_top < RC_CAP) {
            rc_do_alloc(s);
            n = 0;
            for (int i = 0; i < s->rc_obj_top; i++) {
                if (s->rc_objs[i].alive && !s->rc_objs[i].cycle) live[n++] = i;
            }
        }
    }
    if (n < 2) {
        lb_write(&s->rc_log, "[WARN] need 2 free slots/objects for a cycle");
        return;
    }
    int a = live[0], b = live[1];
    int need_ab = !rc_has_edge(s, a, b);
    int need_ba = !rc_has_edge(s, b, a);
    if ((need_ab && s->rc_objs[a].ref_count >= RC_MAX_REFS) ||
        (need_ba && s->rc_objs[b].ref_count >= RC_MAX_REFS)) {
        lb_write(&s->rc_log, "[WARN] ref limit reached for cycle");
        return;
    }
    if (need_ab) {
        s->rc_objs[a].refs[s->rc_objs[a].ref_count++] = b;
        s->rc_objs[b].rc++;
    }
    if (need_ba) {
        s->rc_objs[b].refs[s->rc_objs[b].ref_count++] = a;
        s->rc_objs[a].rc++;
    }
    s->rc_objs[a].cycle = s->rc_objs[b].cycle = 1;
    s->rc_leaked += 2;
    lb_write(&s->rc_log, "[CYCLE] %s↔%s  — will NEVER be freed!",
             s->rc_objs[a].name, s->rc_objs[b].name);
}

static void rc_state_json(const Session *s, char *out, int outsz) {
    int pos = 0;
    json_append(out, outsz, &pos, "{\"objects\":[");
    int first = 1;
    for (int i = 0; i < s->rc_obj_top; i++) {
        const RCObj *o = &s->rc_objs[i];
        if (!first) json_append(out, outsz, &pos, ",");
        json_append(out, outsz, &pos,
            "{\"id\":%d,\"name\":\"%s\",\"rc\":%d,\"alive\":%d,\"cycle\":%d}",
            o->id, o->name, o->rc, o->alive, o->cycle);
        first = 0;
    }
    json_append(out, outsz, &pos, "],\"refs\":[");
    first = 1;
    for (int i = 0; i < s->rc_obj_top; i++) {
        if (!s->rc_objs[i].alive) continue;
        for (int r = 0; r < s->rc_objs[i].ref_count; r++) {
            if (!first) json_append(out, outsz, &pos, ",");
            json_append(out, outsz, &pos,
                "{\"from\":%d,\"to\":%d}", i, s->rc_objs[i].refs[r]);
            first = 0;
        }
    }
    char log_str[8192];
    lb_to_json(&s->rc_log, log_str, (int)sizeof(log_str));
    char os_str[128];
    os_stats_json(os_str, (int)sizeof(os_str));
    json_append(out, outsz, &pos,
        "],\"freed\":%d,\"leaked\":%d,\"log\":%s,%s}",
        s->rc_freed, s->rc_leaked, log_str, os_str);
}

/* ═══════════════════════════════════════════════════════════════════════
   2.  MARK & SWEEP ENGINE  (step-by-step with state machine)
   ═══════════════════════════════════════════════════════════════════════ */
static void ms_reset(Session *s) {
    for (int i = 0; i < s->ms_top; i++) free_payload(&s->ms_heap[i].payload);
    memset(s->ms_heap, 0, sizeof(s->ms_heap));
    s->ms_root_count = s->ms_top = s->ms_gc_count = s->ms_last_freed = 0;
    s->ms_stack_top  = s->ms_sweep_cur = 0;
    strcpy(s->ms_phase, "idle");
    lb_clear(&s->ms_log);

    const char *names[] = {"root0","root1","child0","child1","child2","child3","orphanA","orphanB"};
    for (int i = 0; i < 8; i++) {
        s->ms_heap[i].id    = i;
        s->ms_heap[i].alive = 1;
        s->ms_heap[i].color = MS_WHITE;
        init_payload(&s->ms_heap[i].payload);
        strncpy(s->ms_heap[i].name, names[i], 15);
        s->ms_heap[i].name[15] = '\0';
        s->ms_top = i + 1;
    }
    s->ms_heap[0].is_root = s->ms_heap[1].is_root = 1;
    s->ms_roots[0] = 0; s->ms_roots[1] = 1; s->ms_root_count = 2;
    s->ms_heap[0].edges[0] = 2; s->ms_heap[0].edges[1] = 3; s->ms_heap[0].edge_count = 2;
    s->ms_heap[1].edges[0] = 4; s->ms_heap[1].edge_count = 1;
    s->ms_heap[2].edges[0] = 5; s->ms_heap[2].edge_count = 1;
    lb_write(&s->ms_log, "Heap initialised: 2 roots, 4 children, 2 orphans");
}

static void ms_do_alloc(Session *s) {
    if (s->ms_top >= MS_CAP) {
        lb_write(&s->ms_log, "[ERR] heap full");
        return;
    }
    int id = s->ms_top++;
    s->ms_heap[id].id         = id;
    s->ms_heap[id].alive      = 1;
    s->ms_heap[id].color      = MS_WHITE;
    s->ms_heap[id].edge_count = 0;
    init_payload(&s->ms_heap[id].payload);
    snprintf(s->ms_heap[id].name, 16, "node%d", id);
    lb_write(&s->ms_log, "[ALLOC] %s", s->ms_heap[id].name);
}

static void ms_do_connect(Session *s) {
    for (int a = 0; a < s->ms_top; a++) {
        if (!s->ms_heap[a].alive || s->ms_heap[a].edge_count >= MS_EDGE_CAP) continue;
        for (int b = 0; b < s->ms_top; b++) {
            if (a == b || !s->ms_heap[b].alive) continue;
            int exists = 0;
            for (int e = 0; e < s->ms_heap[a].edge_count; e++) {
                if (s->ms_heap[a].edges[e] == b) { exists = 1; break; }
            }
            if (!exists) {
                s->ms_heap[a].edges[s->ms_heap[a].edge_count++] = b;
                lb_write(&s->ms_log, "[EDGE] %s→%s", s->ms_heap[a].name, s->ms_heap[b].name);
                return;
            }
        }
    }
    lb_write(&s->ms_log, "[WARN] no new edge possible");
}

static void ms_do_disconnect(Session *s) {
    for (int i = 0; i < s->ms_top; i++) {
        if (!s->ms_heap[i].alive || s->ms_heap[i].is_root || s->ms_heap[i].edge_count == 0) continue;
        int tgt = s->ms_heap[i].edges[--s->ms_heap[i].edge_count];
        lb_write(&s->ms_log, "[DISC] %s→%s removed", s->ms_heap[i].name, s->ms_heap[tgt].name);
        return;
    }
    lb_write(&s->ms_log, "[WARN] nothing to disconnect");
}

static int ms_do_step(Session *s) {
    if (strcmp(s->ms_phase, "idle") == 0) {
        for (int i = 0; i < s->ms_top; i++) s->ms_heap[i].color = MS_WHITE;
        s->ms_stack_top = 0;
        s->ms_sweep_cur = 0;
        for (int i = 0; i < s->ms_root_count; i++) {
            int r = s->ms_roots[i];
            if (s->ms_heap[r].alive) {
                s->ms_heap[r].color = MS_GRAY;
                s->ms_stack[s->ms_stack_top++] = r;
                lb_write(&s->ms_log, "[MARK] %s → GRAY (root)", s->ms_heap[r].name);
            }
        }
        strcpy(s->ms_phase, "marking");
        lb_write(&s->ms_log, "=== GC #%d: mark phase ===", s->ms_gc_count + 1);
        return 1;
    }

    if (strcmp(s->ms_phase, "marking") == 0) {
        if (s->ms_stack_top == 0) {
            strcpy(s->ms_phase, "sweeping");
            s->ms_sweep_cur = 0;
            lb_write(&s->ms_log, "=== GC #%d: sweep phase ===", s->ms_gc_count + 1);
            return 1;
        }
        int id = s->ms_stack[--s->ms_stack_top];
        s->ms_heap[id].color = MS_BLACK;
        lb_write(&s->ms_log, "[MARK] %s → BLACK", s->ms_heap[id].name);
        for (int e = 0; e < s->ms_heap[id].edge_count; e++) {
            int c = s->ms_heap[id].edges[e];
            if (s->ms_heap[c].alive && s->ms_heap[c].color == MS_WHITE) {
                s->ms_heap[c].color = MS_GRAY;
                s->ms_stack[s->ms_stack_top++] = c;
                lb_write(&s->ms_log, "[MARK] %s → GRAY", s->ms_heap[c].name);
            }
        }
        return 1;
    }

    if (strcmp(s->ms_phase, "sweeping") == 0) {
        while (s->ms_sweep_cur < s->ms_top && !s->ms_heap[s->ms_sweep_cur].alive) {
            s->ms_sweep_cur++;
        }
        if (s->ms_sweep_cur >= s->ms_top) {
            strcpy(s->ms_phase, "idle");
            s->ms_gc_count++;
            lb_write(&s->ms_log, "=== GC #%d done: freed %d ===", s->ms_gc_count, s->ms_last_freed);
            s->ms_last_freed = 0;
            return 0;
        }
        MSNode *n = &s->ms_heap[s->ms_sweep_cur];
        if (n->color == MS_WHITE) {
            free_payload(&n->payload);
            lb_write(&s->ms_log, "[SWEEP] free '%s' (unreachable)", n->name);
            n->alive = 0;
            s->ms_last_freed++;
        } else {
            n->color = MS_WHITE;
        }
        s->ms_sweep_cur++;
        return 1;
    }
    return 0;
}

static void ms_state_json(const Session *s, char *out, int outsz) {
    int pos = 0;
    const char *color_names[] = {"white","gray","black"};
    json_append(out, outsz, &pos, "{\"nodes\":[");
    int first = 1;
    for (int i = 0; i < s->ms_top; i++) {
        const MSNode *n = &s->ms_heap[i];
        if (!first) json_append(out, outsz, &pos, ",");
        json_append(out, outsz, &pos,
            "{\"id\":%d,\"name\":\"%s\",\"alive\":%d,\"color\":\"%s\",\"is_root\":%d,\"edges\":[",
            n->id, n->name, n->alive, color_names[n->color], n->is_root);
        for (int e = 0; e < n->edge_count; e++) {
            json_append(out, outsz, &pos, "%s%d", e ? "," : "", n->edges[e]);
        }
        json_append(out, outsz, &pos, "]}");
        first = 0;
    }
    char log_str[8192];
    lb_to_json(&s->ms_log, log_str, (int)sizeof(log_str));
    char os_str[128];
    os_stats_json(os_str, (int)sizeof(os_str));
    json_append(out, outsz, &pos,
        "],\"phase\":\"%s\",\"gc_count\":%d,\"log\":%s,%s}",
        s->ms_phase, s->ms_gc_count, log_str, os_str);
}

/* ═══════════════════════════════════════════════════════════════════════
   3.  GENERATIONAL ENGINE
   ═══════════════════════════════════════════════════════════════════════ */
static void gen_reset(Session *s) {
    for (int i = 0; i < s->gen_pool_top; i++) free_payload(&s->gen_pool[i].payload);
    memset(s->gen_pool, 0, sizeof(s->gen_pool));
    s->gen_pool_top = s->gen_next_id = s->gen_young_count = s->gen_old_count = 0;
    s->gen_minor_count = s->gen_major_count = 0;
    s->gen_root_idx = -1;
    lb_clear(&s->gen_log);

    s->gen_root_idx = s->gen_pool_top++;
    GenObj *r = &s->gen_pool[s->gen_root_idx];
    r->id = s->gen_next_id++;
    r->alive = 1;
    init_payload(&r->payload);
    snprintf(r->name, 20, "root");
    s->gen_young_idx[s->gen_young_count++] = s->gen_root_idx;
    lb_write(&s->gen_log, "[NEW] root → young");

    for (int i = 0; i < 3; i++) {
        int idx = s->gen_pool_top++;
        GenObj *o = &s->gen_pool[idx];
        o->id = s->gen_next_id++;
        o->alive = 1;
        init_payload(&o->payload);
        snprintf(o->name, 20, "obj%d", o->id);
        s->gen_young_idx[s->gen_young_count++] = idx;
        lb_write(&s->gen_log, "[NEW] %s → young", o->name);
    }
}

static void gen_do_alloc(Session *s, int n) {
    for (int k = 0; k < n; k++) {
        if (s->gen_young_count >= GEN_YOUNG_CAP) {
            lb_write(&s->gen_log, "[WARN] nursery full — run minor GC first");
            return;
        }
        if (s->gen_pool_top >= GEN_POOL_CAP) {
            lb_write(&s->gen_log, "[ERR] pool exhausted");
            return;
        }
        int idx = s->gen_pool_top++;
        GenObj *o = &s->gen_pool[idx];
        memset(o, 0, sizeof(*o));
        o->id = s->gen_next_id++;
        o->alive = 1;
        init_payload(&o->payload);
        snprintf(o->name, 20, "obj%d", o->id);
        s->gen_young_idx[s->gen_young_count++] = idx;
        lb_write(&s->gen_log, "[NEW] %s → young (age 0)", o->name);
    }
}

static void gen_mark_obj(Session *s, int idx) {
    GenObj *o = &s->gen_pool[idx];
    if (!o->alive || o->reachable) return;
    o->reachable = 1;
    for (int i = 0; i < o->child_count; i++) {
        gen_mark_obj(s, o->children[i]);
    }
}

static void gen_do_minor(Session *s) {
    s->gen_minor_count++;
    lb_write(&s->gen_log, "--- Minor GC #%d ---", s->gen_minor_count);

    if (s->gen_root_idx >= 0) gen_mark_obj(s, s->gen_root_idx);

    int new_young[GEN_YOUNG_CAP], new_ycnt = 0;
    int freed = 0, promoted = 0;

    for (int i = 0; i < s->gen_young_count; i++) {
        int idx = s->gen_young_idx[i];
        GenObj *o = &s->gen_pool[idx];
        o->just_promoted = 0;
        if (!o->reachable) {
            free_payload(&o->payload);
            lb_write(&s->gen_log, "[FREE] %s (young)", o->name);
            o->alive = 0;
            freed++;
        } else {
            o->age++;
            o->reachable = 0;
            if (o->age >= GEN_PROMOTE_AGE) {
                if (s->gen_old_count < GEN_OLD_CAP) {
                    s->gen_old_idx[s->gen_old_count++] = idx;
                    o->in_old = 1;
                    o->just_promoted = 1;
                    lb_write(&s->gen_log, "[PROMOTE] %s age=%d → old", o->name, o->age);
                    promoted++;
                } else {
                    new_young[new_ycnt++] = idx;
                }
            } else {
                new_young[new_ycnt++] = idx;
                lb_write(&s->gen_log, "[SURVIVE] %s age=%d", o->name, o->age);
            }
        }
    }
    s->gen_young_count = new_ycnt;
    memcpy(s->gen_young_idx, new_young, (size_t)new_ycnt * sizeof(int));
    lb_write(&s->gen_log, "freed=%d promoted=%d survived=%d", freed, promoted, new_ycnt);
}

static void gen_do_major(Session *s) {
    s->gen_major_count++;
    lb_write(&s->gen_log, "=== Major GC #%d ===", s->gen_major_count);
    gen_do_minor(s);

    if (s->gen_root_idx >= 0) gen_mark_obj(s, s->gen_root_idx);
    int new_old[GEN_OLD_CAP], new_ocnt = 0;
    int freed = 0;
    for (int i = 0; i < s->gen_old_count; i++) {
        int idx = s->gen_old_idx[i];
        GenObj *o = &s->gen_pool[idx];
        o->just_promoted = 0;
        if (!o->reachable) {
            free_payload(&o->payload);
            lb_write(&s->gen_log, "[FREE] %s (old)", o->name);
            o->alive = 0;
            o->in_old = 0;
            freed++;
        } else {
            o->reachable = 0;
            new_old[new_ocnt++] = idx;
        }
    }
    s->gen_old_count = new_ocnt;
    memcpy(s->gen_old_idx, new_old, (size_t)new_ocnt * sizeof(int));
    lb_write(&s->gen_log, "old freed=%d old remaining=%d", freed, new_ocnt);
}

static void gen_state_json(const Session *s, char *out, int outsz) {
    int pos = 0;
    json_append(out, outsz, &pos, "{\"young\":[");
    for (int i = 0; i < s->gen_young_count; i++) {
        const GenObj *o = &s->gen_pool[s->gen_young_idx[i]];
        json_append(out, outsz, &pos, "%s{\"id\":%d,\"name\":\"%s\",\"age\":%d}",
            i ? "," : "", o->id, o->name, o->age);
    }
    json_append(out, outsz, &pos, "],\"old\":[");
    for (int i = 0; i < s->gen_old_count; i++) {
        const GenObj *o = &s->gen_pool[s->gen_old_idx[i]];
        json_append(out, outsz, &pos,
            "%s{\"id\":%d,\"name\":\"%s\",\"age\":%d,\"just_promoted\":%d}",
            i ? "," : "", o->id, o->name, o->age, o->just_promoted);
    }
    char log_str[8192];
    lb_to_json(&s->gen_log, log_str, (int)sizeof(log_str));
    char os_str[128];
    os_stats_json(os_str, (int)sizeof(os_str));
    json_append(out, outsz, &pos,
        "],\"minor_count\":%d,\"major_count\":%d,\"young_cap\":%d,\"old_cap\":%d,\"log\":%s,%s}",
        s->gen_minor_count, s->gen_major_count,
        GEN_YOUNG_CAP, GEN_OLD_CAP, log_str, os_str);
}

/* ═══════════════════════════════════════════════════════════════════════
   SESSION POOL (LRU eviction frees all payloads)
   ═══════════════════════════════════════════════════════════════════════ */
static Session *sessions[MAX_SESSIONS_CAP];
static unsigned long session_tick = 0;

static void session_free_payloads(Session *s) {
    if (!s) return;
    for (int i = 0; i < s->rc_obj_top; i++)   free_payload(&s->rc_objs[i].payload);
    for (int i = 0; i < s->ms_top; i++)       free_payload(&s->ms_heap[i].payload);
    for (int i = 0; i < s->gen_pool_top; i++) free_payload(&s->gen_pool[i].payload);
}

static void session_init(Session *s, const char *sid) {
    memset(s, 0, sizeof(*s));
    strncpy(s->id, sid, SID_MAX);
    s->id[SID_MAX] = '\0';
    s->last_tick = ++session_tick;
    rc_reset(s);
    ms_reset(s);
    gen_reset(s);
}

static Session *get_session(const char *raw_sid) {
    char sid[SID_MAX + 1];
    int len = 0;
    if (raw_sid) {
        for (int i = 0; raw_sid[i] && len < SID_MAX; i++) {
            unsigned char c = (unsigned char)raw_sid[i];
            if (isalnum(c) || c == '-' || c == '_') sid[len++] = (char)c;
        }
    }
    if (len == 0) {
        strcpy(sid, "default");
    } else {
        sid[len] = '\0';
    }

    int empty_slot = -1;
    int lru_slot   = 0;
    for (int i = 0; i < max_sessions; i++) {
        if (!sessions[i]) {
            if (empty_slot < 0) empty_slot = i;
            continue;
        }
        if (strcmp(sessions[i]->id, sid) == 0) {
            sessions[i]->last_tick = ++session_tick;
            return sessions[i];
        }
        if (!sessions[lru_slot] || sessions[i]->last_tick < sessions[lru_slot]->last_tick) {
            lru_slot = i;
        }
    }

    if (empty_slot >= 0) {
        Session *s = (Session *)calloc(1, sizeof(Session));
        if (!s) return sessions[lru_slot];
        sessions[empty_slot] = s;
        session_init(s, sid);
        return s;
    }

    /* Evict least-recently-used session */
    Session *evicted = sessions[lru_slot];
    session_free_payloads(evicted);
    session_init(evicted, sid);
    return evicted;
}

static void extract_sid(const char *req_buf, const char *query, char *out, size_t outsz) {
    out[0] = '\0';
    if (query) {
        const char *p = query;
        while (*p) {
            if (strncmp(p, "sid=", 4) == 0) {
                p += 4;
                size_t k = 0;
                while (*p && *p != '&' && k < outsz - 1) out[k++] = *p++;
                out[k] = '\0';
                return;
            }
            const char *amp = strchr(p, '&');
            if (!amp) break;
            p = amp + 1;
        }
    }

    /* Fallback: X-Session-Id header (case-insensitive) */
    const char *line = strchr(req_buf, '\n');
    while (line) {
        line++;
        if (*line == '\r' || *line == '\n' || *line == '\0') break;
        const char *hdr = "x-session-id:";
        size_t hlen = strlen(hdr);
        int match = 1;
        for (size_t i = 0; i < hlen; i++) {
            if (tolower((unsigned char)line[i]) != hdr[i]) { match = 0; break; }
        }
        if (match) {
            const char *val = line + hlen;
            while (*val == ' ' || *val == '\t') val++;
            size_t k = 0;
            while (*val && *val != '\r' && *val != '\n' && k < outsz - 1) out[k++] = *val++;
            out[k] = '\0';
            return;
        }
        line = strchr(line, '\n');
    }
}

/* ═══════════════════════════════════════════════════════════════════════
   HTTP SERVER
   ═══════════════════════════════════════════════════════════════════════ */
static char json_buf[JSON_CAP];

static void send_all(int fd, const char *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int n = (int)write_socket(fd, buf + sent, len - sent);
        if (n <= 0) break;
        sent += (size_t)n;
    }
}

static void http_send(int fd, int code, const char *ctype, const char *body) {
    char hdr[512];
    const char *status = (code == 200) ? "OK"
                       : (code == 204) ? "No Content"
                       : (code == 400) ? "Bad Request"
                       : "Not Found";
    size_t blen = body ? strlen(body) : 0;
    int hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
        "Access-Control-Allow-Headers: Content-Type, X-Session-Id\r\n"
        "Access-Control-Allow-Private-Network: true\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n\r\n",
        code, status, ctype, blen);
    if (hlen > 0) send_all(fd, hdr, (size_t)hlen);
    if (body && blen > 0) send_all(fd, body, blen);
}

static void handle_request(int fd, const char *method, const char *path, const char *sid) {
    if (strcmp(path, "/health") == 0) {
        char os_str[128];
        os_stats_json(os_str, (int)sizeof(os_str));
        snprintf(json_buf, sizeof(json_buf), "{\"status\":\"ok\",%s}", os_str);
        http_send(fd, 200, "application/json", json_buf);
        return;
    }

    Session *s = get_session(sid);
    if (!s) {
        http_send(fd, 400, "application/json", "{\"error\":\"session allocation failed\"}");
        return;
    }

    if (strcmp(path, "/state/rc") == 0) {
        rc_state_json(s, json_buf, JSON_CAP);
        http_send(fd, 200, "application/json", json_buf);
        return;
    }
    if (strcmp(path, "/state/ms") == 0) {
        ms_state_json(s, json_buf, JSON_CAP);
        http_send(fd, 200, "application/json", json_buf);
        return;
    }
    if (strcmp(path, "/state/gen") == 0) {
        gen_state_json(s, json_buf, JSON_CAP);
        http_send(fd, 200, "application/json", json_buf);
        return;
    }

    if (strcmp(method, "POST") != 0) {
        http_send(fd, 404, "text/plain", "Not Found");
        return;
    }

    if      (strcmp(path, "/rc/alloc")      == 0) { rc_do_alloc(s);      rc_state_json(s, json_buf, JSON_CAP); }
    else if (strcmp(path, "/rc/addref")     == 0) { rc_do_addref(s);     rc_state_json(s, json_buf, JSON_CAP); }
    else if (strcmp(path, "/rc/dropref")    == 0) { rc_do_dropref(s);    rc_state_json(s, json_buf, JSON_CAP); }
    else if (strcmp(path, "/rc/cycle")      == 0) { rc_do_cycle(s);      rc_state_json(s, json_buf, JSON_CAP); }
    else if (strcmp(path, "/rc/reset")      == 0) { rc_reset(s);         rc_state_json(s, json_buf, JSON_CAP); }
    else if (strcmp(path, "/ms/alloc")      == 0) { ms_do_alloc(s);      ms_state_json(s, json_buf, JSON_CAP); }
    else if (strcmp(path, "/ms/connect")    == 0) { ms_do_connect(s);    ms_state_json(s, json_buf, JSON_CAP); }
    else if (strcmp(path, "/ms/disconnect") == 0) { ms_do_disconnect(s); ms_state_json(s, json_buf, JSON_CAP); }
    else if (strcmp(path, "/ms/gc/step")    == 0) { ms_do_step(s);       ms_state_json(s, json_buf, JSON_CAP); }
    else if (strcmp(path, "/ms/reset")      == 0) { ms_reset(s);         ms_state_json(s, json_buf, JSON_CAP); }
    else if (strcmp(path, "/gen/alloc")     == 0) { gen_do_alloc(s, 3);  gen_state_json(s, json_buf, JSON_CAP); }
    else if (strcmp(path, "/gen/minor")     == 0) { gen_do_minor(s);     gen_state_json(s, json_buf, JSON_CAP); }
    else if (strcmp(path, "/gen/major")     == 0) { gen_do_major(s);     gen_state_json(s, json_buf, JSON_CAP); }
    else if (strcmp(path, "/gen/reset")     == 0) { gen_reset(s);        gen_state_json(s, json_buf, JSON_CAP); }
    else {
        http_send(fd, 404, "text/plain", "Not Found");
        return;
    }

    http_send(fd, 200, "application/json", json_buf);
}

static volatile sig_atomic_t running = 1;
static int server_fd = -1;

static void on_shutdown(int sig) {
    (void)sig;
    running = 0;
    if (server_fd >= 0) {
        close_socket(server_fd);
        server_fd = -1;
    }
}

static int parse_env_int(const char *name, int fallback, int min_v, int max_v) {
    const char *raw = getenv(name);
    if (!raw || !*raw) return fallback;
    char *end = NULL;
    long val = strtol(raw, &end, 10);
    if (end == raw || val < min_v || val > max_v) return fallback;
    return (int)val;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);

    signal(SIGINT, on_shutdown);
#ifdef SIGTERM
    signal(SIGTERM, on_shutdown);
#endif
#ifdef SIGPIPE
    signal(SIGPIPE, SIG_IGN);
#endif

    int port       = parse_env_int("PORT", DEFAULT_PORT, 1, 65535);
    int payload_kb = parse_env_int("GC_PAYLOAD_KB", DEFAULT_PAYLOAD_KB, 64, 16384);
    max_sessions   = parse_env_int("GC_MAX_SESSIONS", DEFAULT_MAX_SESSIONS, 1, MAX_SESSIONS_CAP);
    payload_bytes  = (size_t)payload_kb * 1024;

#ifdef _WIN32
    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
        fprintf(stderr, "WSAStartup failed.\n");
        return 1;
    }
#endif

    server_fd = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) {
        perror("socket");
        return 1;
    }

    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port        = htons((unsigned short)port);

    if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close_socket(server_fd);
        return 1;
    }
    if (listen(server_fd, 32) < 0) {
        perror("listen");
        close_socket(server_fd);
        return 1;
    }

    printf("GC backend listening on http://0.0.0.0:%d (payload=%dKB, max_sessions=%d)\n",
           port, payload_kb, max_sessions);

    static char req_buf[BUF_SIZE];
    while (running) {
        struct sockaddr_in client_addr;
        socklen_t clen = sizeof(client_addr);
        int cfd = (int)accept(server_fd, (struct sockaddr *)&client_addr, &clen);
        if (cfd < 0) {
            if (!running) break;
            continue;
        }

#ifdef _WIN32
        DWORD tv = 5000;
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));
#else
        struct timeval tv;
        tv.tv_sec = 5;
        tv.tv_usec = 0;
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif

        int n = (int)read_socket(cfd, req_buf, BUF_SIZE - 1);
        if (n <= 0) {
            close_socket(cfd);
            continue;
        }
        req_buf[n] = '\0';

        char method[16] = {0}, target[256] = {0};
        if (sscanf(req_buf, "%15s %255s", method, target) != 2) {
            http_send(cfd, 400, "text/plain", "Bad Request");
            close_socket(cfd);
            continue;
        }

        char *query = strchr(target, '?');
        if (query) {
            *query = '\0';
            query++;
        }

        char sid[SID_MAX + 1];
        extract_sid(req_buf, query, sid, sizeof(sid));

        if (strcmp(target, "/health") != 0) {
            printf("[%s] %s (sid=%s)\n", method, target, sid[0] ? sid : "default");
        }

        if (strcmp(method, "OPTIONS") == 0) {
            http_send(cfd, 204, "text/plain", NULL);
        } else {
            handle_request(cfd, method, target, sid);
        }
        close_socket(cfd);
    }

    for (int i = 0; i < max_sessions; i++) {
        if (sessions[i]) {
            session_free_payloads(sessions[i]);
            free(sessions[i]);
            sessions[i] = NULL;
        }
    }
    if (server_fd >= 0) close_socket(server_fd);
#ifdef _WIN32
    WSACleanup();
#endif
    return 0;
}
