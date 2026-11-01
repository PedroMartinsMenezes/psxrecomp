/* input_movie.c — see input_movie.h. */
#include "input_movie.h"
#include "savestate.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct MovieRow {
    uint32_t frame;
    PsxNetPad pad;
} MovieRow;

enum { MODE_OFF = 0, MODE_RECORD = 1, MODE_REPLAY = 2 };

static int s_inited = 0;
static int s_mode = MODE_OFF;
static char s_path[1024];

static int s_started = 0;        /* a load has happened since launch      */
static uint32_t s_frame = 0;     /* boundaries since that load            */
static uint32_t s_last_gen = 0;  /* savestate generation already handled  */

/* record */
static FILE *s_out = NULL;
static int s_have_prev = 0;
static PsxNetPad s_prev;
static int s_noted = 0;          /* note_pad called this boundary          */

/* replay */
static MovieRow *s_rows = NULL;
static size_t s_nrows = 0, s_cap = 0, s_cursor = 0;
static uint32_t s_end = 0;       /* first frame NOT covered by the movie  */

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

static void record_restart(int slot) {
    if (s_out) fclose(s_out);
    char path[1100];
    size_t n = strlen(s_path);
    if (n && (s_path[n - 1] == '/' || s_path[n - 1] == '\\')) {
        /* A directory: one new timestamped file per load, never overwrite. */
        time_t t = time(NULL);
        struct tm tmv;
#ifdef _WIN32
        localtime_s(&tmv, &t);
#else
        localtime_r(&t, &tmv);
#endif
        snprintf(path, sizeof path, "%sinput_%04d%02d%02d_%02d%02d%02d_slot%d.txt",
                 s_path, tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                 tmv.tm_hour, tmv.tm_min, tmv.tm_sec, slot + 1);
    } else {
        snprintf(path, sizeof path, "%s", s_path);
    }
    s_out = fopen(path, "w");
    s_have_prev = 0;
    if (!s_out) return;
    fprintf(s_out,
            "# psxrecomp input movie v1\n"
            "# start: first VBlank after loading savestate slot %d (UI state %d)\n"
            "# frame buttons(P1 active-low) lx ly rx ry type   -- rows on change\n",
            slot, slot + 1);
    fflush(s_out);
}

static void replay_load(void) {
    FILE *f = fopen(s_path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\n' || *p == '\r' || *p == 0) continue;
        unsigned fr, bt, lx = 0x80, ly = 0x80, rx = 0x80, ry = 0x80, ty = 0;
        if (sscanf(p, "end %u", &fr) == 1) { s_end = fr; continue; }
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
        r->pad.buttons = (uint16_t)bt;
        r->pad.lx = (uint8_t)lx; r->pad.ly = (uint8_t)ly;
        r->pad.rx = (uint8_t)rx; r->pad.ry = (uint8_t)ry;
        r->pad.analog = (uint8_t)ty;
        r->pad.connected = 1;
    }
    fclose(f);
    if (!s_end && s_nrows) s_end = s_rows[s_nrows - 1].frame + 1;
}

void input_movie_init(void) {
    if (s_inited) return;
    s_inited = 1;
    const char *rec = getenv("PSX_INPUT_RECORD");
    const char *rep = getenv("PSX_INPUT_REPLAY");
    if (rep && *rep) {
        snprintf(s_path, sizeof s_path, "%s", rep);
        s_mode = MODE_REPLAY;
        replay_load();
        printf("psxrecomp: input replay %s (%u rows, %u frames)\n",
               s_path, (unsigned)s_nrows, (unsigned)s_end);
    } else if (rec && *rec) {
        snprintf(s_path, sizeof s_path, "%s", rec);
        s_mode = MODE_RECORD;
        atexit(record_close);
        printf("psxrecomp: input record %s (starts at next savestate load)\n", s_path);
    }
    PSXSavestateStatus st;
    savestate_get_status(&st);
    s_last_gen = st.generation;
}

void input_movie_begin_frame(void) {
    if (!s_inited) input_movie_init();
    if (s_mode == MODE_OFF) return;
    s_noted = 0;
    PSXSavestateStatus st;
    savestate_get_status(&st);
    if (st.generation == s_last_gen) return;
    s_last_gen = st.generation;
    if (!(st.last_load && st.last_ok)) return;      /* a save, or a failed load */
    if (s_mode == MODE_RECORD) {
        s_started = 1;
        s_frame = 0;
        record_restart(st.last_slot);
    } else if (!s_started) {                         /* replay: first load only */
        s_started = 1;
        s_frame = 0;
        s_cursor = 0;
    }
}

int input_movie_active(void) {
    if (!s_started) return 0;
    if (s_mode == MODE_RECORD) return s_out != NULL;
    if (s_mode == MODE_REPLAY) return s_frame < s_end;
    return 0;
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
    fprintf(s_out, "%u %04X %02X %02X %02X %02X %u\n", (unsigned)s_frame,
            (unsigned)pad->buttons, (unsigned)pad->lx, (unsigned)pad->ly,
            (unsigned)pad->rx, (unsigned)pad->ry, (unsigned)pad->analog);
    fflush(s_out);
}

void input_movie_end_frame(void) {
    if (s_mode == MODE_OFF || !s_started) return;
    s_frame++;
}
