/* input_movie.c — see input_movie.h. */
#include "input_movie.h"
#include "savestate.h"
#include "gpu.h"
#include "gpu_render.h"
#include "gpu_gl_renderer.h"
#include "host_osd.h"
#include "psx_cycles.h"
#include "psx_rewind.h"

extern uint8_t *g_psx_ram;   /* psx_cyc.h; 2 MB main RAM */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct MovieRow {
    uint32_t frame;
    PsxNetPad pad;
} MovieRow;

/* "mem <frame>[-<last>] <addr> <value> [8|16|32]": a memory input. Replay
 * writes <value> (hex, little-endian, <bits> wide, 32 by default) into main
 * RAM at <addr> (hex, any KSEG alias) at the start of each frame from
 * <frame> to <last> (one frame without "-<last>"), before the game runs it,
 * as a GameShark code would but at fixed movie frames: so an event can be
 * reached from a state near it (a finish line crossed, a flag set) and
 * replays the same everywhere. Data only: code the recompiler compiled is
 * not affected by a RAM write. Hand-written; a recording writes none. */
typedef struct MemRow {
    uint32_t first, last;
    uint32_t addr, value;
    int bytes;
} MemRow;
static MemRow *s_mem = NULL;
static size_t s_nmem = 0;

static void mem_apply(uint32_t frame) {
    for (size_t i = 0; i < s_nmem && g_psx_ram; i++) {
        const MemRow *m = &s_mem[i];
        if (frame < m->first || frame > m->last) continue;
        const uint32_t a = m->addr & 0x1FFFFFu;          /* 2 MB, mirrors folded */
        for (int b = 0; b < m->bytes && a + (uint32_t)b < 0x200000u; b++)
            g_psx_ram[a + (uint32_t)b] = (uint8_t)(m->value >> (8 * b));
    }
}

enum { MODE_OFF = 0, MODE_RECORD = 1, MODE_REPLAY = 2 };

static int s_inited = 0;
static int s_mode = MODE_OFF;
static char s_path[1024];

static int s_started = 0;        /* recording, or the replay's load done   */
static uint32_t s_frame = 0;     /* boundaries since the movie's frame 0   */
static uint32_t s_last_gen = 0;  /* savestate generation already handled  */

/* record */
static FILE *s_out = NULL;
static int s_have_prev = 0;
static PsxNetPad s_prev;
static int s_noted = 0;          /* note_pad called this boundary          */
static int s_rec_pending = 0;    /* start state requested, not yet written */
static char s_rec_base[1024];    /* movie path without extension           */
static long s_record_at = -1;    /* PSX_INPUT_RECORD_AT: start boundary    */
static long s_record_stop = -1;  /*   ...and stop boundary (":stop")       */

/* record + Rewind (input_movie.h, "Rewind while recording") */
enum { RW_DELETE = 0, RW_KEEP = 1 };
typedef struct RecRow {
    uint32_t frame;
    int is_state;                /* a "state" event, else a pad row        */
    PsxNetPad pad;
    char file[64];               /* the event's state file (base name)     */
} RecRow;
static volatile int s_rw_mode = RW_DELETE; /* PSX_INPUT_REWIND_MODE, or the UI */
static RecRow *s_rec = NULL;         /* every row written, in order        */
static size_t s_nrec = 0, s_rec_cap = 0;
static uint64_t *s_cyc = NULL;       /* guest cycles at each frame's start */
static size_t s_cyc_cap = 0;
static int s_restored = 0;           /* a machine restore was reported     */
static int s_rw_save_pending = 0;    /* keep: the post-rewind save staged  */
static unsigned s_rw_count = 0;      /* keep: state files written          */
static char s_rw_file[64];
static int s_record_after_load = 0;  /* PSX_INPUT_RECORD_AFTER_LOAD        */
static long s_rewind_at = -1;        /* PSX_INPUT_REWIND_AT (test hook)    */
static int s_rewind_steps = 1;
static int s_rewind_capture = 0;     /* PSX_INPUT_REWIND_CAPTURE (test hook) */

/* replay */
static MovieRow *s_rows = NULL;
static size_t s_nrows = 0, s_cap = 0, s_cursor = 0;
static uint32_t s_end = 0;       /* first frame NOT covered by the movie  */
static char s_replay_state[1100];/* <movie>.pst, when it exists           */
static int s_replay_state_done = 0;
typedef struct StateEvent { uint32_t frame; char path[1100]; } StateEvent;
static StateEvent *s_events = NULL;  /* keep-mode "state" rows             */
static size_t s_nevents = 0, s_next_event = 0;
static int s_ev_waiting = 0;         /* an event's load staged, not done   */
static uint32_t s_ev_frame = 0;
static int s_ap_held = 0;            /* an active pause holds the position  */
/* replay started at run time (input_movie_start_replay) */
static int s_rt_replay = 0;          /* this replay was started at run time */
static char s_rt_rec_path[1024];     /* PSX_INPUT_RECORD, given back after it */

/* automated test harness (headless A/B runs) */
static int s_unthrottled = 0;    /* PSX_UNTHROTTLED: no wall-clock pacing   */
static int s_autoload_slot = -1; /* PSX_AUTOLOAD_SLOT: load this at boot    */
static int s_autoload_done = 0;
static uint32_t s_boundaries = 0;/* boundaries since launch                 */
static FILE *s_log = NULL;       /* PSX_REPLAY_LOG: per-frame state hashes  */
static int s_exit_at_end = 0;    /* PSX_REPLAY_EXIT: exit when movie ends   */

/* FNV-1a over 64-bit words (n must be a multiple of 8): ~8x faster than the
 * byte form, plenty for frame-equality checks. */
static uint64_t fnv64(const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p;
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, b + i, 8);
        h ^= w;
        h *= 1099511628211ull;
    }
    return h;
}

static long s_dump_frame = -1;   /* PSX_REPLAY_DUMP=<frame>:<file> */
static char s_dump_path[1024];
static uint32_t s_watch[8];      /* PSX_REPLAY_WATCH=<hex addr>[,..]: RAM words in the log */
static int s_nwatch = 0;
static FILE *s_video = NULL;     /* PSX_REPLAY_VIDEO=<file>: the displayed picture of each frame */

/* The VRAM as drawn. OpenGL draws on the GPU and refreshes the CPU copy
 * gpu_get_vram returns only when the guest reads it, so without the readback
 * it can be many frames old. */
static const uint16_t *drawn_vram(void) {
    if (gr_backend() == GR_BACKEND_OPENGL) gl_renderer_sync_cpu();
    return gpu_get_vram();
}

/* One record per replayed frame: u32 frame, x, y, w, h (the display area),
 * then w * h 1555 words. Read from the native-resolution VRAM, so at internal
 * resolution 1x it is exactly what the renderer drew (~150 KB a frame). */
static void video_frame(void) {
    const uint16_t *vram = drawn_vram();
    GpuDisplayInfo di;
    gpu_get_display_info(&di);
    if (!vram || di.width == 0 || di.height == 0 ||
        di.display_x + di.width > 1024u || di.display_y + di.height > 512u) return;
    const uint32_t head[5] = { s_frame, di.display_x, di.display_y, di.width, di.height };
    fwrite(head, 4, 5, s_video);
    for (uint32_t y = 0; y < di.height; y++)
        fwrite(vram + (di.display_y + y) * 1024u + di.display_x, 2, di.width, s_video);
}

static void log_frame_state(void) {
    if (s_video) video_frame();
    if (s_dump_frame >= 0 && (long)s_frame == s_dump_frame && g_psx_ram) {
        FILE *d = fopen(s_dump_path, "wb");
        if (d) { fwrite(g_psx_ram, 1, 2u * 1024u * 1024u, d); fclose(d); }
        /* and the VRAM beside it: <file>.vram, 1024x512 1555 words */
        char vp[1040];
        const uint16_t *vram = drawn_vram();
        snprintf(vp, sizeof vp, "%s.vram", s_dump_path);
        if (vram && (d = fopen(vp, "wb"))) { fwrite(vram, 2, 1024u * 512u, d); fclose(d); }
    }
    if (!s_log) return;
    const uint8_t *ram = g_psx_ram;
    const uint16_t *vram = gpu_get_vram();
    fprintf(s_log, "%u %016llx %016llx", (unsigned)s_frame,
            ram ? (unsigned long long)fnv64(ram, 2u * 1024u * 1024u) : 0ull,
            vram ? (unsigned long long)fnv64(vram, 1024u * 512u * 2u) : 0ull);
    for (int i = 0; i < s_nwatch && ram; i++) {   /* PSX_REPLAY_WATCH */
        uint32_t w;
        memcpy(&w, ram + (s_watch[i] & 0x1FFFFCu), 4);
        fprintf(s_log, " %08x", (unsigned)w);
    }
    fputc('\n', s_log);
}

static int pad_equal(const PsxNetPad *a, const PsxNetPad *b) {
    return a->buttons == b->buttons && a->lx == b->lx && a->ly == b->ly &&
           a->rx == b->rx && a->ry == b->ry && a->analog == b->analog;
}

static void record_close(void) {
    if (!s_out) return;
    fprintf(s_out, "end %u\n", (unsigned)s_frame);
    fclose(s_out);
    s_out = NULL;
}

/* Stop recording; `why` goes to the OSD. */
static void record_stop(const char *why) {
    char msg[128];
    if (!s_out) return;
    record_close();
    s_started = 0;
    snprintf(msg, sizeof msg, "%s (%u frames)", why, (unsigned)s_frame);
    host_osd_push(msg, 2500);
}

/* The movie's base path: a folder gets a new timestamped name, a file path
 * loses its extension. The movie is <base>.txt, its start state <base>.pst. */
static void record_make_base(void) {
    size_t n = strlen(s_path);
    if (n && (s_path[n - 1] == '/' || s_path[n - 1] == '\\')) {
        time_t t = time(NULL);
        struct tm tmv;
#ifdef _WIN32
        localtime_s(&tmv, &t);
#else
        localtime_r(&t, &tmv);
#endif
        snprintf(s_rec_base, sizeof s_rec_base, "%sinput_%04d%02d%02d_%02d%02d%02d",
                 s_path, tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                 tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    } else {
        char *dot, *sep;
        snprintf(s_rec_base, sizeof s_rec_base, "%s", s_path);
        dot = strrchr(s_rec_base, '.');
        sep = strrchr(s_rec_base, '/');
        if (!sep) sep = strrchr(s_rec_base, '\\');
        if (dot && (!sep || dot > sep)) *dot = '\0';
    }
}

static const char *rec_base_name(void) {
    const char *name = strrchr(s_rec_base, '/');
    const char *alt = strrchr(s_rec_base, '\\');
    if (alt > name) name = alt;
    return name ? name + 1 : s_rec_base;
}

static void record_header(void) {
    fprintf(s_out,
            "# psxrecomp input movie v3\n"
            "# start: first VBlank after loading %s.pst (saved when recording began)\n"
            "# frame buttons(P1, bit set = pressed) lx ly rx ry type   -- rows on change\n"
            "# state <frame> <file>: the machine just before that frame is <file> (Rewind, keep mode)\n",
            rec_base_name());
}

static void write_row(const RecRow *r) {
    if (r->is_state)
        fprintf(s_out, "state %u %s\n", (unsigned)r->frame, r->file);
    else
        /* v3: buttons active-high in the file (the pad word is active-low). */
        fprintf(s_out, "%u %04X %02X %02X %02X %02X %u\n", (unsigned)r->frame,
                (unsigned)(r->pad.buttons ^ 0xFFFFu), (unsigned)r->pad.lx, (unsigned)r->pad.ly,
                (unsigned)r->pad.rx, (unsigned)r->pad.ry, (unsigned)r->pad.analog);
}

/* Append a row to the movie (memory + file). */
static void rec_add(const RecRow *r) {
    if (s_nrec == s_rec_cap) {
        size_t nc = s_rec_cap ? s_rec_cap * 2 : 1024;
        RecRow *nr = (RecRow *)realloc(s_rec, nc * sizeof *nr);
        if (!nr) { record_stop("Recording stopped: out of memory"); return; }
        s_rec = nr; s_rec_cap = nc;
    }
    s_rec[s_nrec++] = *r;
    write_row(r);
    fflush(s_out);
}

/* Remember the guest cycle count at the start of frame f (delete mode finds
 * the frame a Rewind went back to by it). */
static void cyc_note(uint32_t f, uint64_t cycles) {
    if (f >= s_cyc_cap) {
        size_t nc = s_cyc_cap ? s_cyc_cap * 2 : 4096;
        while (nc <= f) nc *= 2;
        uint64_t *n = (uint64_t *)realloc(s_cyc, nc * sizeof *n);
        if (!n) return;
        s_cyc = n; s_cyc_cap = nc;
    }
    s_cyc[f] = cycles;
}

static void record_open(void) {
    char path[1100];
    snprintf(path, sizeof path, "%s.txt", s_rec_base);
    s_out = fopen(path, "w");
    s_have_prev = 0;
    s_nrec = 0;
    s_rw_count = 0;
    s_rw_save_pending = 0;
    s_restored = 0;
    if (!s_out) return;
    record_header();
    fflush(s_out);
}

/* Delete mode: the movie again from its start up to (not including) frame
 * f; later rows are gone. */
static void record_truncate(uint32_t f) {
    char path[1100];
    while (s_nrec && s_rec[s_nrec - 1].frame >= f) s_nrec--;
    fclose(s_out);
    snprintf(path, sizeof path, "%s.txt", s_rec_base);
    s_out = fopen(path, "w");
    if (!s_out) { s_started = 0; host_osd_push("Recording failed: cannot rewrite the movie", 3000); return; }
    record_header();
    s_have_prev = 0;
    for (size_t i = 0; i < s_nrec; i++) {
        write_row(&s_rec[i]);
        if (!s_rec[i].is_state) { s_prev = s_rec[i].pad; s_have_prev = 1; }
    }
    fflush(s_out);
}

/* A Rewind restored the machine while recording (first boundary after it). */
static void record_on_rewind(void) {
    char msg[160];
    if (s_rw_mode == RW_DELETE) {
        const uint64_t now = psx_get_cycle_count();
        uint32_t f = 0;
        if (s_frame == 0 || now < s_cyc[0]) {
            record_stop("Recording stopped: Rewind went back before it started");
            return;
        }
        while (f < s_frame && s_cyc[f] < now) f++;
        /* f: the first recorded frame starting at or after the restored
         * point; equal cycles = the very boundary the original run had. */
        const int exact = f < s_frame && s_cyc[f] == now;
        record_truncate(f);
        if (!s_out) return;
        snprintf(msg, sizeof msg, "Recording: back to frame %u%s, later input deleted",
                 (unsigned)f, exact ? "" : " (approx.)");
        s_frame = f;
        host_osd_push(msg, 2500);
        return;
    }
    /* Keep: the restored machine becomes a state file the movie loads at
     * this point; the frames go on counting. */
    if (s_rw_save_pending) return;                 /* the previous one first */
    {
        char pst[1200];
        snprintf(s_rw_file, sizeof s_rw_file, "%s_rw%u.pst", rec_base_name(), s_rw_count + 1);
        snprintf(pst, sizeof pst, "%.*s%s", (int)(rec_base_name() - s_rec_base), s_rec_base, s_rw_file);
        if (!savestate_request_save_file(pst)) {
            record_stop("Recording stopped: cannot save the Rewind state");
            return;
        }
        s_rw_save_pending = 1;
    }
}

void input_movie_note_restore(void) {
    s_restored = 1;
}

void input_movie_set_rewind_keep(int keep) {
    if (!s_inited) input_movie_init();     /* the environment first, then this */
    s_rw_mode = keep ? RW_KEEP : RW_DELETE;
}

int input_movie_rewind_keep(void) {
    if (!s_inited) input_movie_init();
    return s_rw_mode == RW_KEEP;
}

static void rt_replay_back_to_record(void);

void input_movie_toggle_record(void) {
    char pst[1100];
    if (!s_inited) input_movie_init();
    /* A run-time replay that has ended gives the recording back. */
    if (s_mode == MODE_REPLAY && s_started && s_frame >= s_end) rt_replay_back_to_record();
    if (s_mode == MODE_REPLAY) {
        host_osd_push("Recording is off while a movie replays", 2500);
        return;
    }
    if (s_mode != MODE_RECORD) {
        host_osd_push("Recording needs PSX_INPUT_RECORD (file or folder\\)", 3000);
        return;
    }
    if (s_out) { record_stop("Recording stopped"); return; }
    if (s_rec_pending) return;                     /* start already staged */
    record_make_base();
    snprintf(pst, sizeof pst, "%s.pst", s_rec_base);
    if (!savestate_request_save_file(pst)) {
        host_osd_push("Recording failed: cannot save the start state", 3000);
        return;
    }
    s_rec_pending = 1;
}

int input_movie_recording(void) {
    return s_out != NULL || s_rec_pending;
}

static void replay_load(void) {
    FILE *f = fopen(s_path, "r");
    if (!f) return;
    char line[256];
    unsigned bt_xor = 0; /* v3 files: buttons active-high, flipped back to the pad word */
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, "# psxrecomp input movie v", 25) == 0) {
            bt_xor = atoi(p + 25) >= 3 ? 0xFFFFu : 0u;
            continue;
        }
        if (*p == '#' || *p == '\n' || *p == '\r' || *p == 0) continue;
        unsigned fr, bt, lx = 0x80, ly = 0x80, rx = 0x80, ry = 0x80, ty = 0;
        char file[512];
        if (sscanf(p, "end %u", &fr) == 1) { s_end = fr; continue; }
        if (strncmp(p, "mem ", 4) == 0) {
            unsigned first, last, addr, value, bits = 32;
            int used = 0;
            if (sscanf(p + 4, "%u-%u %x %x%n", &first, &last, &addr, &value, &used) == 4) {
            } else if (sscanf(p + 4, "%u %x %x%n", &first, &addr, &value, &used) == 3) {
                last = first;
            } else {
                fprintf(stderr, "psxrecomp: input replay: bad mem row: %s", p);
                continue;
            }
            sscanf(p + 4 + used, "%u", &bits);
            if ((bits != 8 && bits != 16 && bits != 32) || last < first) {
                fprintf(stderr, "psxrecomp: input replay: bad mem row: %s", p);
                continue;
            }
            MemRow *nm = (MemRow *)realloc(s_mem, (s_nmem + 1) * sizeof *nm);
            if (!nm) break;
            s_mem = nm;
            s_mem[s_nmem].first = first;
            s_mem[s_nmem].last = last;
            s_mem[s_nmem].addr = addr;
            s_mem[s_nmem].value = value;
            s_mem[s_nmem].bytes = (int)bits / 8;
            s_nmem++;
            continue;
        }
        if (sscanf(p, "state %u %511s", &fr, file) == 2) {
            /* Keep-mode Rewind: <file> is beside the movie. */
            StateEvent *ne = (StateEvent *)realloc(s_events, (s_nevents + 1) * sizeof *ne);
            if (!ne) break;
            s_events = ne;
            {
                char *sep = strrchr(s_path, '/'), *alt = strrchr(s_path, '\\');
                if (alt > sep) sep = alt;
                snprintf(s_events[s_nevents].path, sizeof s_events[s_nevents].path, "%.*s%s",
                         sep ? (int)(sep + 1 - s_path) : 0, s_path, file);
            }
            s_events[s_nevents++].frame = fr;
            continue;
        }
        if (sscanf(p, "%u %x %x %x %x %x %u", &fr, &bt, &lx, &ly, &rx, &ry, &ty) < 2)
            continue;
        if (s_nrows == s_cap) {
            size_t nc = s_cap ? s_cap * 2 : 256;
            MovieRow *nr = (MovieRow *)realloc(s_rows, nc * sizeof *nr);
            if (!nr) break;
            s_rows = nr; s_cap = nc;
        }
        MovieRow *r = &s_rows[s_nrows++];
        memset(r, 0, sizeof *r);
        r->frame = fr;
        r->pad.buttons = (uint16_t)(bt ^ bt_xor);
        r->pad.lx = (uint8_t)lx; r->pad.ly = (uint8_t)ly;
        r->pad.rx = (uint8_t)rx; r->pad.ry = (uint8_t)ry;
        r->pad.analog = (uint8_t)ty;
        r->pad.connected = 1;
    }
    fclose(f);
    if (!s_end && s_nrows) s_end = s_rows[s_nrows - 1].frame + 1;
    if (!s_end)                                  /* only memory inputs */
        for (size_t i = 0; i < s_nmem; i++)
            if (s_mem[i].last + 1 > s_end) s_end = s_mem[i].last + 1;

    /* v2 movies carry their start state beside them: <movie>.pst. */
    {
        char *dot, *sep;
        FILE *st;
        snprintf(s_replay_state, sizeof s_replay_state, "%s", s_path);
        dot = strrchr(s_replay_state, '.');
        sep = strrchr(s_replay_state, '/');
        if (!sep) sep = strrchr(s_replay_state, '\\');
        if (dot && (!sep || dot > sep)) *dot = '\0';
        strncat(s_replay_state, ".pst", sizeof s_replay_state - strlen(s_replay_state) - 1);
        st = fopen(s_replay_state, "rb");
        if (st) fclose(st);
        else s_replay_state[0] = '\0';
    }
}

/* The loaded movie forgotten (rows, memory inputs, Rewind events). */
static void replay_clear(void) {
    free(s_rows); s_rows = NULL; s_nrows = s_cap = s_cursor = 0;
    free(s_mem); s_mem = NULL; s_nmem = 0;
    free(s_events); s_events = NULL; s_nevents = s_next_event = 0;
    s_ev_waiting = 0;
    s_end = 0;
    s_replay_state[0] = '\0';
    s_replay_state_done = 0;
}

/* After a run-time replay: the mode the run had (recording armed with its
 * PSX_INPUT_RECORD path, else off). */
static void rt_replay_back_to_record(void) {
    replay_clear();
    s_rt_replay = 0;
    s_started = 0;
    s_frame = 0;
    if (s_rt_rec_path[0]) {
        snprintf(s_path, sizeof s_path, "%s", s_rt_rec_path);
        s_mode = MODE_RECORD;
    } else {
        s_path[0] = '\0';
        s_mode = MODE_OFF;
    }
}

int input_movie_start_replay(const char *movie) {
    char msg[160];
    const char *name;
    if (!s_inited) input_movie_init();
    if (!movie || !movie[0] || strlen(movie) >= sizeof s_path) return 0;
    if (s_rec_pending || s_rw_save_pending) {
        host_osd_push("Replay: a recording is starting, try again", 2500);
        return 0;
    }
    if (s_out) record_stop("Recording stopped: a replay starts");
    if (s_mode == MODE_RECORD) snprintf(s_rt_rec_path, sizeof s_rt_rec_path, "%s", s_path);
    else if (!s_rt_replay) s_rt_rec_path[0] = '\0';
    replay_clear();
    snprintf(s_path, sizeof s_path, "%s", movie);
    s_mode = MODE_REPLAY;
    s_rt_replay = 1;
    s_started = 0;
    s_frame = 0;
    replay_load();
    name = strrchr(s_path, '/');
    if (strrchr(s_path, '\\') > name) name = strrchr(s_path, '\\');
    name = name ? name + 1 : s_path;
    if (!s_end || !s_replay_state[0] || !savestate_request_load_file(s_replay_state)) {
        snprintf(msg, sizeof msg, "Replay: %s %s", name,
                 !s_end ? "has no input" : !s_replay_state[0] ? "has no start state (.pst)" : "cannot load its start state");
        rt_replay_back_to_record();
        host_osd_push(msg, 3000);
        return 0;
    }
    s_replay_state_done = 1;
    {
        PSXSavestateStatus st;
        savestate_get_status(&st);
        s_last_gen = st.generation;      /* the start state's load starts it */
    }
    snprintf(msg, sizeof msg, "Replay: %s (%u frames)", name, (unsigned)s_end);
    host_osd_push(msg, 2500);
    return 1;
}

void input_movie_stop_replay(void) {
    if (!s_inited || s_mode != MODE_REPLAY) return;
    rt_replay_back_to_record();
    host_osd_push("Replay stopped: P1 is live", 2000);
}

int input_movie_replay_info(char *path, int cap, uint32_t *frame, uint32_t *end) {
    const int st = input_movie_replay_state();
    if (path && cap > 0) snprintf(path, (size_t)cap, "%s", st ? s_path : "");
    if (frame) *frame = st && s_started ? s_frame : 0;
    if (end) *end = st ? s_end : 0;
    return st;
}

void input_movie_init(void) {
    if (s_inited) return;
    s_inited = 1;
    {
        const char *e;
        if ((e = getenv("PSX_UNTHROTTLED")) && e[0] && e[0] != '0') s_unthrottled = 1;
        if ((e = getenv("PSX_AUTOLOAD_SLOT")) && e[0]) s_autoload_slot = atoi(e);
        if ((e = getenv("PSX_REPLAY_EXIT")) && e[0] && e[0] != '0') s_exit_at_end = 1;
        if ((e = getenv("PSX_REPLAY_WATCH")) && e[0]) {
            const char *q = e;
            while (*q && s_nwatch < 8) {
                char *end;
                unsigned long v = strtoul(q, &end, 16);
                if (end == q) break;
                s_watch[s_nwatch++] = (uint32_t)v;
                q = (*end == ',') ? end + 1 : end;
            }
        }
        if ((e = getenv("PSX_REPLAY_DUMP")) && e[0]) {
            char *colon = strchr(e, ':');
            if (colon && colon != e) {
                s_dump_frame = atol(e);
                snprintf(s_dump_path, sizeof s_dump_path, "%s", colon + 1);
            }
        }
        if ((e = getenv("PSX_REPLAY_VIDEO")) && e[0]) s_video = fopen(e, "wb");
        if ((e = getenv("PSX_REPLAY_LOG")) && e[0]) {
            s_log = fopen(e, "w");
            if (s_log) fprintf(s_log, "# frame fnv64(RAM 2MB) fnv64(VRAM)\n");
        }
        if ((e = getenv("PSX_INPUT_RECORD_AT")) && e[0]) {
            const char *colon = strchr(e, ':');
            s_record_at = atol(e);
            if (colon) s_record_stop = atol(colon + 1);
        }
        if ((e = getenv("PSX_INPUT_RECORD_AFTER_LOAD")) && e[0] && e[0] != '0') s_record_after_load = 1;
        if ((e = getenv("PSX_INPUT_REWIND_MODE")) && e[0])
            s_rw_mode = (e[0] == 'k' || e[0] == 'K' || e[0] == '2') ? RW_KEEP : RW_DELETE;
        if ((e = getenv("PSX_INPUT_REWIND_AT")) && e[0]) {
            const char *colon = strchr(e, ':');
            s_rewind_at = atol(e);
            if (colon) s_rewind_steps = atoi(colon + 1);
        }
    }
    {
        const char *c = getenv("PSX_INPUT_REWIND_CAPTURE");
        if (c && c[0] && c[0] != '0') s_rewind_capture = 1;
    }
    const char *rec = getenv("PSX_INPUT_RECORD");
    const char *rep = getenv("PSX_INPUT_REPLAY");
    if (rep && *rep) {
        snprintf(s_path, sizeof s_path, "%s", rep);
        s_mode = MODE_REPLAY;
        replay_load();
        printf("psxrecomp: input replay %s (%u rows, %u Rewind states, %u memory inputs, %u frames)%s%s\n",
               s_path, (unsigned)s_nrows, (unsigned)s_nevents, (unsigned)s_nmem, (unsigned)s_end,
               s_replay_state[0] ? ", start state " : "", s_replay_state);
        /* A replay stopped or ended gives PSX_INPUT_RECORD's recording back,
         * as a run-time replay does (rt_replay_back_to_record). */
        if (rec && *rec) {
            snprintf(s_rt_rec_path, sizeof s_rt_rec_path, "%s", rec);
            atexit(record_close);
        }
    } else if (rec && *rec) {
        snprintf(s_path, sizeof s_path, "%s", rec);
        s_mode = MODE_RECORD;
        atexit(record_close);
        printf("psxrecomp: input record %s (starts when the record hotkey is pressed; Rewind: %s input)\n",
               s_path, s_rw_mode == RW_KEEP ? "keep" : "delete");
    }
    PSXSavestateStatus st;
    savestate_get_status(&st);
    s_last_gen = st.generation;
}

void input_movie_begin_frame(void) {
    if (!s_inited) input_movie_init();
    s_boundaries++;
    if (s_boundaries >= 60) {
        /* A movie with its own start state loads that; otherwise the slot. */
        if (s_mode == MODE_REPLAY && s_replay_state[0] && !s_replay_state_done) {
            if (savestate_request_load_file(s_replay_state)) s_replay_state_done = 1;
        } else if (s_autoload_slot >= 0 && !s_autoload_done) {
            if (savestate_request_load(s_autoload_slot)) s_autoload_done = 1;
        }
    }
    if (s_mode == MODE_RECORD && s_record_at >= 0 && (long)s_boundaries == s_record_at)
        input_movie_toggle_record();
    if (s_mode == MODE_RECORD && s_record_stop >= 0 && (long)s_boundaries == s_record_stop) {
        if (s_out) record_stop("Recording stopped");
        if (s_exit_at_end) {
            if (s_log) { fprintf(s_log, "end %u\n", (unsigned)s_frame); fclose(s_log); s_log = NULL; }
            printf("psxrecomp: input record stopped at boundary %ld, exiting\n", s_record_stop);
            fflush(stdout);
            exit(0);
        }
    }
    /* Test hook (headless): at this boundary since launch, go back
     * s_rewind_steps Rewind snapshots, as F8 + Left + Cross would. Headless
     * runs without the debug host layer take no snapshots by themselves. */
    if ((s_rewind_at >= 0 && s_mode == MODE_RECORD) || s_rewind_capture) {
        psx_rewind_note_frame();
        if ((long)s_boundaries == s_rewind_at && psx_rewind_toggle()) {
            psx_rewind_move(-s_rewind_steps);
            if (!psx_rewind_accept()) (void)psx_rewind_cancel();
        }
    }
    if (s_mode == MODE_OFF) return;
    s_noted = 0;
    PSXSavestateStatus st;
    savestate_get_status(&st);
    if (st.generation == s_last_gen) {
        if (s_mode == MODE_RECORD && s_restored) {
            s_restored = 0;                  /* no savestate load: a Rewind */
            if (s_out && s_started) record_on_rewind();
        }
        if (s_mode == MODE_RECORD && s_out && s_started) cyc_note(s_frame, psx_get_cycle_count());
        if (s_mode == MODE_REPLAY && s_started && !s_ev_waiting && s_next_event < s_nevents &&
            s_events[s_next_event].frame <= s_frame) {
            /* Keep-mode Rewind event: the machine before this frame is that
             * file. Frames stand still until its load is done. */
            if (savestate_request_load_file(s_events[s_next_event].path)) {
                s_ev_waiting = 1;
                s_ev_frame = s_events[s_next_event].frame;
            } else {
                host_osd_push("Replay: cannot load a Rewind state of the movie", 3000);
                s_next_event = s_nevents;
            }
        }
        if (s_mode == MODE_REPLAY && s_started && !s_ev_waiting && s_frame < s_end)
            mem_apply(s_frame);              /* the movie's memory inputs */
        return;
    }
    s_last_gen = st.generation;
    s_restored = 0;                          /* a savestate load, not a Rewind */
    if (s_mode == MODE_RECORD) {
        if (st.last_load && s_rec_pending == 2) {
            /* The start state is back: recording and replay both run from a
             * loaded machine (a cold-booted one runs differently: e.g. the
             * CD is accelerated after a load), so the movie replays exact. */
            s_rec_pending = 0;
            if (!st.last_ok) {
                host_osd_push("Recording failed: cannot reload the start state", 3000);
                return;
            }
            record_open();
            if (!s_out) {
                host_osd_push("Recording failed: cannot write the movie", 3000);
                return;
            }
            s_started = 1;
            s_frame = 0;
            host_osd_push(s_rw_mode == RW_KEEP ? "Recording input (Rewind: keep input)"
                                               : "Recording input (Rewind: delete input)", 2000);
        } else if (st.last_load) {
            /* Another state replaced the machine: the movie no longer
             * describes what runs. */
            if (st.last_ok) record_stop("Recording stopped: state loaded");
            /* PSX_INPUT_RECORD_AFTER_LOAD: the first state loaded starts a
             * recording, as F1 pressed right then would. */
            if (s_record_after_load && st.last_ok && !s_out && !s_rec_pending) {
                s_record_after_load = 0;
                input_movie_toggle_record();
            }
        } else if (s_rw_save_pending) {
            /* Keep: the post-Rewind machine is saved; it stands for the
             * machine just before this frame. */
            s_rw_save_pending = 0;
            if (s_out && s_started) {
                if (!st.last_ok) {
                    record_stop("Recording stopped: cannot save the Rewind state");
                    return;
                }
                RecRow r;
                memset(&r, 0, sizeof r);
                r.frame = s_frame;
                r.is_state = 1;
                snprintf(r.file, sizeof r.file, "%s", s_rw_file);
                rec_add(&r);
                s_rw_count++;
                s_have_prev = 0;             /* this frame's pad is written again */
                host_osd_push("Recording: Rewind kept, input goes on", 2000);
            }
        } else if (s_rec_pending == 1) {
            /* The start state is saved; load it back (above) before frame 0. */
            char pst[1100];
            if (!st.last_ok) {
                s_rec_pending = 0;
                host_osd_push("Recording failed: cannot save the start state", 3000);
                return;
            }
            snprintf(pst, sizeof pst, "%s.pst", s_rec_base);
            if (!savestate_request_load_file(pst)) {
                s_rec_pending = 0;
                host_osd_push("Recording failed: cannot reload the start state", 3000);
                return;
            }
            s_rec_pending = 2;
        }
    } else if (st.last_load && st.last_ok && !s_started) {   /* replay: first load only */
        s_started = 1;
        s_frame = 0;
        s_cursor = 0;
    } else if (st.last_load && !st.last_ok && !s_started && s_rt_replay) {
        rt_replay_back_to_record();                          /* its start state did not load */
        host_osd_push("Replay: its start state did not load", 3000);
        return;
    } else if (st.last_load && s_ev_waiting) {               /* replay: a Rewind event */
        s_ev_waiting = 0;
        s_next_event++;
        if (st.last_ok) {
            s_frame = s_ev_frame;                            /* this boundary */
        } else {
            host_osd_push("Replay: a Rewind state of the movie did not load", 3000);
            s_next_event = s_nevents;
        }
    }
    if (s_mode == MODE_RECORD && s_out && s_started) cyc_note(s_frame, psx_get_cycle_count());
    if (s_mode == MODE_REPLAY && s_started && !s_ev_waiting && s_frame < s_end)
        mem_apply(s_frame);                  /* frame 0, right after the load */
}

int input_movie_active(void) {
    if (!s_started) return 0;
    if (s_mode == MODE_RECORD) return s_out != NULL;
    if (s_mode == MODE_REPLAY) return s_frame < s_end;
    return 0;
}

int input_movie_replay_state(void) {
    if (!s_inited || s_mode != MODE_REPLAY) return 0;
    return s_started && s_frame >= s_end ? 2 : 1;
}

int input_movie_replay_pad(PsxNetPad *out) {
    if (s_mode != MODE_REPLAY || !s_started || s_frame >= s_end || !s_nrows)
        return 0;
    while (s_cursor + 1 < s_nrows && s_rows[s_cursor + 1].frame <= s_frame)
        s_cursor++;
    if (s_rows[s_cursor].frame > s_frame) {          /* before the first row */
        memset(out, 0, sizeof *out);
        out->buttons = 0xFFFFu;
        out->lx = out->ly = out->rx = out->ry = 0x80;
        out->connected = 1;
        return 1;
    }
    *out = s_rows[s_cursor].pad;
    return 1;
}

void input_movie_note_pad(const PsxNetPad *pad) {
    if (s_mode != MODE_RECORD || !s_out || s_noted) return;
    s_noted = 1;                                      /* first P1 apply wins */
    if (s_have_prev && pad_equal(pad, &s_prev)) return;
    s_prev = *pad;
    s_have_prev = 1;
    {
        RecRow r;
        memset(&r, 0, sizeof r);
        r.frame = s_frame;
        r.pad = *pad;
        rec_add(&r);
    }
}

void input_movie_end_frame(void) {
    if (s_mode == MODE_OFF || !s_started) return;
    if (s_ev_waiting) return;            /* replay: frames stand still until the load */
    if (((s_mode == MODE_REPLAY && s_frame < s_end) || (s_mode == MODE_RECORD && s_out)) &&
        !s_ap_held)
        log_frame_state();
    s_frame++;
    if (s_mode == MODE_REPLAY && s_exit_at_end && s_frame >= s_end) {
        if (s_log) { fprintf(s_log, "end %u\n", (unsigned)s_frame); fclose(s_log); s_log = NULL; }
        printf("psxrecomp: input replay finished at frame %u, exiting (rewind snapshots %u)\n", (unsigned)s_frame, (unsigned)psx_rewind_snap_count());
        fflush(stdout);
        exit(0);
    }
}

/* Active pause during a replay (main.cpp, entered from the user's pause):
 * the kept machine is a mid-frame snapshot, and every turn and the final
 * restore put it back. The movie's position goes back with it, so each turn
 * replays the same frame with the movie's pad and leaving the pause goes on
 * exactly where it was. Turns are not written to PSX_REPLAY_LOG. */
static uint32_t s_ap_frame = 0;
static size_t s_ap_cursor = 0, s_ap_next_event = 0;
static int s_ap_ev_waiting = 0;
static int s_ap_on = 0;              /* the host's active pause is on        */

void input_movie_active_pause_set(int on) {
    s_ap_on = on ? 1 : 0;
    if (on) s_ap_held = 0;           /* noted again at this pause's capture */
}

void input_movie_active_pause_captured(void) {
    s_ap_held = 0;
    if (!s_ap_on || s_mode != MODE_REPLAY || !s_started) return;
    s_ap_held = 1;
    s_ap_frame = s_frame;
    s_ap_cursor = s_cursor;
    s_ap_next_event = s_next_event;
    s_ap_ev_waiting = s_ev_waiting;
}

void input_movie_active_pause_restored(void) {
    if (!s_ap_held) return;
    s_frame = s_ap_frame;
    s_cursor = s_ap_cursor;
    s_next_event = s_ap_next_event;
    s_ev_waiting = s_ap_ev_waiting;
    if (!s_ap_on) s_ap_held = 0;     /* the last restore: the replay goes on */
}

int input_movie_active_pause_held(void) {
    return s_ap_held;
}

int input_movie_unthrottled(void) {
    if (!s_inited) input_movie_init();
    return s_unthrottled;
}
