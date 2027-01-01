/*
 * Copyright (c) 2026 Greg Becker.  All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice, this
 *    list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
 * DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
 * SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
 * CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

/* This tool graphs the variables of one or more NUT UPSes live, in an X window.
 *
 * With no ups given it graphs the UPSes in its settings, else those from the
 * last run (see below), or, the first time, every UPS that upsd on localhost
 * knows.  Each reading asks upsd
 * for all of a UPS's variables (LIST VAR), so a variable ticked later shows
 * its history from the start.  The readings are kept for a day (-k: up to a
 * week), in memory and in a CSV file per UPS and day under
 * ~/.local/share/nutgraph/<ups>/, read back in at the next start: the graphs
 * go on across restarts, with a gap for the time nutgraph wasn't running,
 * and an outage keeps the time it began.  Files older than the history go.
 *
 * Each UPS gets a graph of its own, with one panel per unit: W and VA share a
 * panel, then %, V, A, Hz, temperature (converted to F), times (converted
 * to minutes) and round-trip times in ms; anything else goes in a last
 * panel.  A variable has the same color in every UPS's graph.  The legend
 * has one line per variable, with the latest value or the one under the
 * pointer.  The sidebar lists each UPS (a section of its own, opened with a
 * click) and its variables in sections by category (battery, input, ups...),
 * each opened with a click; sections holding a variable ticked at start open
 * by themselves.
 *
 * A UPS that doesn't answer (its host or upsd down, or upsd's driver lost it)
 * turns red with the time it went down (and the date, from the next day on),
 * in the sidebar (the error in its tooltip) and over its graph; its lines
 * break there and its legend shows "-" until it answers again, which it is
 * asked every interval.  Each UPS has a reader thread of its own, so one that
 * doesn't answer doesn't hold up the others.  A UPS not read yet gets a
 * placeholder: its name over an empty panel.
 *
 * Outages show as bands behind the lines: light red where the UPS didn't
 * answer, hatched grey where nutgraph wasn't running (nobody was looking).
 * With the pointer over one, a box says which it was, from when to when and
 * how long.
 *
 * The graph's title gives the UPS's maker and model, and its sidebar
 * tooltip the serial number.  If another device starts answering under a
 * UPS's name (cables switched, the UPS replaced), its lines break and a
 * dashed orange line marks the change; a variable the UPS stops reporting
 * gets a gap too.
 *
 * The settings, which only you write, are in ~/.config/nutgraph/nutgraph.conf;
 * a change to them is taken over while nutgraph runs.  What nutgraph
 * remembers itself (the variables ticked, the sections open, the interval,
 * the time window, the style, the window's size and position, the UPSes from
 * the last run, and the device each UPS was last seen to be) is in
 * ~/.local/state/nutgraph/state, written a second after each change and on
 * closing, and comes back at the next start (the position only if it is still
 * on a monitor); a UPS list or -i, -k, -o or -w on the command line beats
 * them.  A UPS starts folded unless it was left open.
 */
#include <sys/types.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>

#include <ctype.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sysexits.h>
#include <time.h>
#include <unistd.h>

#include <glib-unix.h>
#include <gtk/gtk.h>

#define NUT_PORT        3493
#define KEEPMAX         7               /* most days -k may keep */
#define MAXUPS          16
#define GRID_PX         30              /* least pixels between grid lines */
#define GRID_MIN        4               /* least grid lines in a panel */
#define CLIP_PCT        98              /* ms panel: percent of readings in range */
#define CLIP_MIN        10              /* ms panel: least readings to clip any */
#define GRAPH_GAP       12              /* pixels between one UPS's graph and the next */
#define HATCH           6               /* pixels between the lines of a hatched band */
#define DOT_GAP         6               /* pixels between readings that get dots on lines */
#define DOT_OUT         1.0             /* Auto: dots while readings are this far apart */
#define DOT_IN          1.5             /* Auto: back to dots once they are this far */
#define AUTO_FAST       2               /* auto: seconds between readings while learning */
#define AUTO_DOWN       10              /* auto: the same for a UPS down, not learned yet */
#define DOWN_EVERY      10              /* a UPS that doesn't answer: asked at least this often */
#define FAST_EVERY      2               /* and this often in its first FAST_FOR seconds */
#define FAST_FOR        180
#define CLOSED_ERR      "upsd closed the connection"    /* down at that very moment */
#define LEARN_SECS      600             /* auto: seconds of fast readings to learn from */
#define LEARN_GAPS      5               /* auto: a variable's gaps to learn from, at least */
#define AUTO_GRACE      60              /* auto: seconds away from it that keep what was learned */

#define PF_GUESS        0.5             /* a too small load's power factor */

#ifndef PROG_VERSION
#define PROG_VERSION    "1.0.0"         /* the Makefile adds the git commit */
#endif

#ifndef DATADIR
#define DATADIR         "/usr/local/share/nutgraph"     /* ups-idle.csv */
#endif

enum group {
    G_POWER, G_PERCENT, G_VOLT, G_AMP, G_HZ, G_TEMP, G_TIME, G_MS, G_OTHER,
    NGROUPS
};

struct ups {
    char               *name;       /* the UPS's name on upsd */
    char               *host;
    int                 port;
    char               *label;      /* name@host */
    char               *spec;       /* as given: name[@host[:port]] */
    char              **ticked;     /* saved: variables ticked */
    char              **opened;     /* saved: categories open */
    gboolean            open;       /* saved: the UPS unfolded */
    gboolean            folded;     /* its graph hidden, its title line left */
    double              hit[4];     /* its title's switch and name: x0 y0 x1 y1 */
    GtkWidget          *exp;        /* its section in the sidebar */
    GSocketClient      *client;     /* worker thread only */
    GSocketConnection  *conn;
    GDataInputStream   *in;
    int                 wake[2];    /* pipe: wake_readers() -> its worker */
    GtkWidget          *head;       /* its name by the arrow (main thread) */
    GtkWidget          *status;     /* and its readings under it */
    GtkWidget          *box;
    GHashTable         *sections;   /* category -> its box */
    gint64              down;       /* unreachable since (s), 0 if not */
    gint64              last_ok;    /* time of the last good reading */
    gboolean            fallback;   /* default ticks checked */
    char               *ident;      /* "mfr model / serial" of the device */
    char               *location;   /* where it is, from the config, or NULL */
    char               *nutloc;     /* or from NUT (device.location), or NULL */
    GArray             *changes;    /* times the device changed (gint64) */
    gint                ival;       /* auto: its own interval (s), atomic */
    int                 learned;    /* auto: the interval learned, 0 if none */
    gint64              learn_end;  /* auto: learning until then, 0 if not */
    int                 pollint;    /* its driver.parameter.pollinterval, or 0 */
    int                 pollfreq;   /* its driver.parameter.pollfreq, or 0 */
    double              overhead;   /* its own overhead, or 0 for the global one */
    double              idle;       /* its own draw at the wall (W), or 0 */
    const struct tidle *tidle;      /* or its model's (ups-idle.csv) */
    double              pf;         /* its VA's power factor, or 0 */
    gboolean            nototal;    /* left out of the totals (counted_in=) */
    char               *counted_in; /* the device it is counted in, or NULL */
    gboolean            nocrit;     /* no alarms, dim red (alarm=false) */
    char               *state;      /* ups.status of its last reading */
    double              load;       /* and its ups.load, battery.runtime */
    double              runtime;    /* (s) and battery.charge, or NAN */
    double              charge;
    double              vin;        /* and input.voltage, output.voltage */
    double              vout;
    GArray             *edays;      /* energy per day (struct eday), oldest first */
    gint64              etlast;     /* the last power reading counted, or 0 */
    double              elast;      /* its power (W, before the overhead) */
    char                esrc;       /* and where it came from: i, r or l */
    GArray             *spans;      /* outages, newest last (struct span) */
    gint64              started;    /* when nutgraph started reading it */
    FILE               *log;        /* today's history file, or NULL */
    char                logday[16]; /* its date, YYYY-MM-DD */
    GPtrArray          *loghdr;     /* the variables in its last header */
};

struct series {
    int         ups;
    char       *var;
    int         group;  /* enum group */
    const char *suffix;
    int         conv;   /* 1: C to F, 2: s to min */
    GArray     *t;      /* gint64, seconds */
    GArray     *v;      /* double */
    GtkWidget  *check;
    int         color;
    gint64      lastchange; /* auto: when it last changed, learning */
    GArray     *gaps;   /* auto: seconds between its changes (gint64) */
    gboolean    dotted; /* Auto drew it as dots last time */
};

/* A stretch without readings: the UPS didn't answer (SPAN_DOWN), or nutgraph
 * wasn't running (SPAN_OFF).  to is 0 while it lasts.
 */
struct span {
    gint64  from, to;
    int     kind;
};

#define SPAN_DOWN   0
#define SPAN_OFF    1

/* A UPS's energy on a day, before the overhead: how many Wh, over how many
 * seconds of readings, and from what: i for input.realpower (the wall), r
 * for ups.realpower (its output), v for its VA times the power factor
 * (ups.power, when its watt meter says 0), l for its load times its nominal
 * power.
 */
struct eday {
    char    day[12];    /* YYYY-MM-DD, local */
    double  wh;
    double  secs;
    char    src;
};

/* A model's own draw at the wall from ups-idle.csv, which holds only
 * verified values: an ENERGY STAR listing under the model as NUT reports it,
 * or a measurement with nothing plugged into the UPS.
 */
struct tidle {
    double  w;
    char   *src;        /* "energystar", "measured" */
};

struct pair {
    char   *var;
    double  val;
};

struct reading {
    int         ups;
    gint64      t;
    GPtrArray  *pairs;  /* struct pair */
    char       *err;
    char       *mfr;    /* device.mfr, or ups.mfr */
    char       *model;  /* device.model, or ups.model */
    char       *serial; /* device.serial, or ups.serial */
    char       *location; /* device.location */
    char       *status;   /* ups.status */
    gint64      took;     /* microseconds the reading took, for -vv */
    gboolean    unreachable;    /* upsd itself didn't answer, not just ERR */
};

static struct ups   upss[MAXUPS];
static int          nups;
static GPtrArray   *series;                 /* struct series, main thread */
static const char  *progname;
static char       **preset;                 /* -o */
static gint         interval;               /* seconds, 0 for auto, atomic */
static int          window = 60;            /* minutes */
static GHashTable  *colors;                 /* variable -> color + 1 */
static double       hover_x = -1;
static double       hover_y = -1;
static gboolean     hover_on;           /* the pointer is over a graph */

/* Where the last frame drew its graphs (y from, to), so the pointer's time
 * shows only over one of them, and the totals line's two halves (x, y, w,
 * h) with their tooltips.
 */
#define MAXPANELS       (MAXUPS * 12)
static double       panel_y[MAXPANELS][2];
static int          npanel_y;
static GdkRectangle tip_area[2];        /* 0 the 30 days, 1 the window */

/* -v: statistics in the bottom left corner of the graphs; -vv: what happens
 * (readings, learning, saves) on stderr too; -vvv: each frame and each
 * timer as well.
 */
static int          verbose;

/* For -v: the last frames drawn, a ring: when (microseconds), how long the
 * drawing took, and the process's voluntary context switches (its sleeps,
 * so its wake-ups) and CPU time then; and the timer last set for redrawing
 * as time passes, and why
 */
#define NFRAMES         256
struct fstat {
    gint64      t;
    gint64      took;
    long        csw;
    gint64      cpu;
};
static struct fstat frames[NFRAMES];
static int          frame_next;
static guint        tick_ms;
static const char  *tick_why = "";
static gboolean     graphs_shown = TRUE;    /* not all folded away */
static gboolean     axis_graphs = TRUE;     /* the axis under the last graph */
static double       stats_y;                /* -v: its line, at the bottom */

static void vlog(int level, const char *fmt, ...) G_GNUC_PRINTF(2, 3);

/* A line on stderr from -vv on (level 2) or -vvv (3), after the time */
static void
vlog(int level, const char *fmt, ...)
{
    struct tm tm;
    time_t t;
    gint64 now;
    va_list ap;

    if (verbose < level)
        return;
    now = g_get_real_time();
    t = (time_t)(now / G_USEC_PER_SEC);
    localtime_r(&t, &tm);
    fprintf(stderr, "%02d:%02d:%02d.%03d ", tm.tm_hour, tm.tm_min, tm.tm_sec,
            (int)(now % G_USEC_PER_SEC / 1000));
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

/* A frame begins: note when, and the wake-ups and CPU time so far */
static struct fstat *
frame_begin(void)
{
    struct fstat *f = &frames[frame_next];
    struct rusage ru;

    frame_next = (frame_next + 1) % NFRAMES;
    f->t = g_get_monotonic_time();
    f->took = 0;
    getrusage(RUSAGE_SELF, &ru);
    f->csw = ru.ru_nvcsw;
    f->cpu = (gint64)(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) *
        G_USEC_PER_SEC + ru.ru_utime.tv_usec + ru.ru_stime.tv_usec;
    return f;
}

/* Frames a second and the milliseconds a frame took, over the last five
 * seconds' frames; wake-ups a second and CPU in percent of one core, over
 * the last minute's, since at a long Range frames come seldom (NAN when
 * there are too few frames to tell)
 */
static void
frame_stats(double *fps, double *ms, double *wake, double *cpu)
{
    gint64 now = g_get_monotonic_time(), since = now - 5 * G_USEC_PER_SEC;
    const struct fstat *f, *newest = NULL, *oldest = NULL;
    double took = 0, dt;
    int i, n = 0, nf = 0;

    for (i = 0; i < NFRAMES; i++) {
        f = &frames[i];
        if (f->t == 0 || f->t < now - 60 * G_USEC_PER_SEC)
            continue;
        if (newest == NULL || f->t > newest->t)
            newest = f;
        if (oldest == NULL || f->t < oldest->t)
            oldest = f;
        if (f->t < since)
            continue;
        nf++;
        if (f->took > 0) {
            took += f->took;
            n++;
        }
    }
    *fps = nf / 5.0;
    *ms = n > 0 ? took / n / 1000 : NAN;
    *wake = *cpu = NAN;
    if (newest != NULL && oldest != NULL &&
        (dt = (double)(newest->t - oldest->t)) > G_USEC_PER_SEC) {
        *wake = (newest->csw - oldest->csw) / (dt / G_USEC_PER_SEC);
        *cpu = (newest->cpu - oldest->cpu) / dt * 100;
    }
}
static char        *tip_text[2];        /* their tables, as markup */

/* A tooltip's table: a title, rows of cells (the first left-aligned, the
 * others right-aligned, each column as wide as its widest cell), a line of
 * dashes before row rule (the total), and a footnote.
 */
#define TCOLS           5
struct trow {
    char        c[TCOLS][32];
};

static double       pw_avg[MAXUPS];     /* each UPS's power this frame */
static gboolean     pw_ok[MAXUPS], pw_est[MAXUPS];
static int          bandpct = 85;      /* outage bands: % of a panel's height */
static double       cost;              /* price of a kWh, 0 for no costs shown */
static double       overhead = 1.0;    /* the wall's power over the UPS's output */
static GHashTable  *idletab;           /* ups-idle.csv: model -> tidle */
static char        *currency;          /* shown before a cost ("$") */
static GtkWidget   *area;
static GtkWidget   *mainwin, *mainpaned, *rangebox, *sidebox;
static gboolean     oflag;                  /* -o given: it beats saved ticks */
static char        *conf_path;         /* the settings, only set by hand */
static char        *state_path;        /* what nutgraph remembers itself */
static GFileMonitor *conf_mon;         /* tells of a change to the settings */
static guint        conf_pending;      /* reading them again, soon */
static gboolean     ups_args;          /* the UPSes from the command line */
static int          keep = 1;               /* -k: days of history kept */
static gint64       history = 24 * 60 * 60; /* seconds of readings kept */
static guint        save_pending;

/* The colors of the graphs, a light set and a dark one.  nutgraph takes the
 * one that suits its GTK theme (dark if the theme's text is light), unless
 * "theme" in the config says light or dark; the sidebar is GTK's own.
 */
struct colors {
    double  bg[3];          /* behind the graphs */
    double  text[3];        /* names and the legend */
    double  dim[3];         /* scales, the time axis, the model */
    double  faint[3];       /* an empty panel's text */
    double  grid[3];
    double  frame[3];       /* around a panel */
    double  alert[3];       /* not answering */
    double  change[3];      /* another device */
    double  pointer[4];     /* the line under the pointer */
    double  down[4];        /* the band where a UPS didn't answer */
    double  off[4];         /* the band where nutgraph wasn't running */
    double  hatch[4];       /* its lines */
    double  lines[10][3];   /* a color per variable name */
};

static const struct colors light = {
    { 1, 1, 1 }, { 0.06, 0.09, 0.16 }, { 0.35, 0.38, 0.42 },
    { 0.55, 0.57, 0.60 }, { 0.85, 0.87, 0.90 }, { 0.70, 0.73, 0.77 },
    { 0.80, 0.0, 0.0 }, { 0.92, 0.45, 0.05 }, { 0.2, 0.2, 0.2, 0.5 },
    { 0.85, 0.10, 0.10, 0.12 }, { 0.45, 0.47, 0.50, 0.07 },
    { 0.45, 0.47, 0.50, 0.40 },
    {
        { 0.15, 0.39, 0.92 }, { 0.86, 0.15, 0.47 }, { 0.40, 0.64, 0.05 },
        { 0.85, 0.47, 0.02 }, { 0.49, 0.23, 0.93 }, { 0.03, 0.57, 0.70 },
        { 0.75, 0.10, 0.10 }, { 0.30, 0.30, 0.30 }, { 0.80, 0.65, 0.00 },
        { 0.55, 0.35, 0.17 },
    },
};

static const struct colors dark = {
    { 0.12, 0.13, 0.15 }, { 0.88, 0.90, 0.93 }, { 0.62, 0.65, 0.70 },
    { 0.45, 0.47, 0.50 }, { 0.24, 0.26, 0.29 }, { 0.38, 0.40, 0.44 },
    { 1.0, 0.38, 0.35 }, { 1.0, 0.60, 0.20 }, { 0.85, 0.85, 0.85, 0.5 },
    { 0.95, 0.25, 0.25, 0.20 }, { 0.60, 0.62, 0.66, 0.08 },
    { 0.60, 0.62, 0.66, 0.35 },
    {
        { 0.35, 0.58, 1.00 }, { 0.98, 0.36, 0.62 }, { 0.55, 0.80, 0.20 },
        { 0.98, 0.62, 0.20 }, { 0.68, 0.50, 1.00 }, { 0.20, 0.75, 0.88 },
        { 0.95, 0.35, 0.35 }, { 0.75, 0.75, 0.75 }, { 0.95, 0.82, 0.25 },
        { 0.80, 0.60, 0.40 },
    },
};
#define NCOLORS (sizeof(light.lines) / sizeof(light.lines[0]))

static char        *theme;                  /* "auto", "light" or "dark" */
static gboolean     theme_arrows;           /* arrows=theme: the theme's */
static const struct colors *pal = &light;  /* the set in use (set on a theme change) */

/* How a series is drawn, by its name in the config and its label */
#define STYLE_AUTO      0               /* dots while readings are apart, then steps */
#define STYLE_LINES     1
#define STYLE_STEPS     2
#define STYLE_DOTS      3
#define NSTYLES         4
static const char  *styles[] = { "auto", "lines", "steps", "dots" };
static const char  *style_labels[] = { "Auto", "Lines", "Steps", "Dots" };
static int          style = STYLE_AUTO;

static const int    windows[] = { 5, 10, 15, 20, 30, 60, 120, 180, 240, 360, 480,
                              720, 1440, 2880, 4320, 7200, 10080 };
#define NWINDOWS        (sizeof(windows) / sizeof(windows[0]))

static void log_mark(struct ups *u, gint64 t, const char *what, const char *err);
static void span_words(char *buf, size_t len, int mins);
static void wake_readers(void);
static void set_ival(struct ups *u, int secs);
static void tick_plan(void);
static gboolean energy_save_all(gpointer data);
static gboolean fit_sidebar(gpointer data);
static struct series *series_of(int ups, const char *var);
static double idle_w(const struct ups *u);

static void
usage(void)
{
    printf("usage: %s [options] [ups[@host[:port]] ...]\n", progname);
    printf("usage: %s -h\n", progname);
    printf("usage: %s -V\n", progname);
    printf("-h       print this help list\n");
    printf("-i secs  seconds between readings, or auto (default: auto)\n");
    printf("-k days  days of history kept, 1 to %d (default: %d)\n", KEEPMAX, keep);
    printf("-o vars  variables ticked at start (default: ups.realpower,ups.power)\n");
    printf("-V       print version\n");
    printf("-v       verbose: statistics on the graphs; -vv, -vvv: logs on stderr\n");
    printf("-w mins  minutes of history shown (default: %d)\n", window);
    printf("\n");
    printf("ups  a UPS name as upsd knows it, optionally @host and :port\n");
    printf("     (default: the settings' list, the UPSes from the last run, or all\n");
    printf("     on localhost)\n");
}

/* The unit a variable is drawn in, from its name: NUT has no unit field.
 */
static void
classify(struct series *s)
{
    const char *v = s->var;

    s->conv = 0;
    s->suffix = "";
    if (strstr(v, "realpower") != NULL) {
        s->group = G_POWER;
        s->suffix = "W";
    } else if (strstr(v, "power") != NULL) {
        s->group = G_POWER;
        s->suffix = "VA";
    } else if (strstr(v, "load") != NULL || strstr(v, "charge") != NULL ||
        strstr(v, "loss") != NULL) {
        s->group = G_PERCENT;
        s->suffix = "%";
    } else if (strstr(v, "voltage") != NULL) {
        s->group = G_VOLT;
        s->suffix = "V";
    } else if (strstr(v, "current") != NULL) {
        s->group = G_AMP;
        s->suffix = "A";
    } else if (strstr(v, "frequency") != NULL) {
        s->group = G_HZ;
        s->suffix = "Hz";
    } else if (strstr(v, "temperature") != NULL) {
        s->group = G_TEMP;
        s->suffix = "\302\260F";
        s->conv = 1;
    } else if (strstr(v, "runtime") != NULL || strstr(v, "delay") != NULL ||
        strstr(v, "timer") != NULL) {
        s->group = G_TIME;
        s->suffix = "min";
        s->conv = 2;
    } else if (strstr(v, "rtt") != NULL) {
        s->group = G_MS;
        s->suffix = "ms";
    } else
        s->group = G_OTHER;
}

static double
convert(const struct series *s, double v)
{
    switch (s->conv) {
    case 1:
        return v * 9 / 5 + 32;
    case 2:
        return v / 60;
    }
    return v;
}

/* The NUT protocol, in the worker thread */

static void
nut_close(struct ups *u)
{
    g_clear_object(&u->in);
    g_clear_object(&u->conn);
}

static gboolean
nut_open(struct ups *u, char **errp)
{
    GError *error = NULL;

    if (u->conn != NULL)
        return TRUE;
    if (u->client == NULL) {
        u->client = g_socket_client_new();
        g_socket_client_set_timeout(u->client, 5);
    }
    u->conn = g_socket_client_connect_to_host(u->client, u->host, u->port,
                                              NULL, &error);
    if (u->conn == NULL) {
        *errp = g_strdup(error->message);
        g_error_free(error);
        return FALSE;
    }
    u->in = g_data_input_stream_new(
        g_io_stream_get_input_stream(G_IO_STREAM(u->conn)));
    g_data_input_stream_set_newline_type(u->in,
                                         G_DATA_STREAM_NEWLINE_TYPE_ANY);
    return TRUE;
}

static gboolean
nut_send(struct ups *u, const char *cmd, char **errp)
{
    GError *error = NULL;
    GOutputStream *out;

    out = g_io_stream_get_output_stream(G_IO_STREAM(u->conn));
    if (!g_output_stream_write_all(out, cmd, strlen(cmd), NULL, NULL,
        &error)) {
        *errp = g_strdup(error->message);
        g_error_free(error);
        return FALSE;
    }
    return TRUE;
}

static char *
nut_line(struct ups *u, char **errp)
{
    GError *error = NULL;
    char *line;

    line = g_data_input_stream_read_line(u->in, NULL, NULL, &error);
    if (line == NULL) {
        *errp = error != NULL ? g_strdup(error->message) :
            g_strdup("connection closed");
        g_clear_error(&error);
    }
    return line;
}

/* Parse 'VAR ups name "value"' into name and value; value is unescaped.
 */
static gboolean
parse_var(const char *line, char **name, char **value)
{
    const char *p, *q;
    GString *s;

    if (strncmp(line, "VAR ", 4) != 0)
        return FALSE;
    p = strchr(line + 4, ' ');          /* after the UPS name */
    if (p == NULL)
        return FALSE;
    p++;
    q = strchr(p, ' ');
    if (q == NULL || q[1] != '"')
        return FALSE;
    *name = g_strndup(p, q - p);
    s = g_string_new(NULL);
    for (p = q + 2; *p != '\0' && *p != '"'; p++) {
        if (*p == '\\' && p[1] != '\0')
            p++;
        g_string_append_c(s, *p);
    }
    *value = g_string_free(s, FALSE);
    return TRUE;
}

static gboolean
numeric(const char *s, double *d)
{
    char *end;

    if (*s == '\0')
        return FALSE;
    *d = strtod(s, &end);
    while (isspace((unsigned char)*end))
        end++;
    return *end == '\0';
}

/* Keep the text variables that tell which device a UPS is: its maker, model
 * and serial number, from device.* or else ups.*.  And where it is, if its
 * NUT host was told (device.location).  Takes value when it keeps it.
 */
static gboolean
keep_text(struct reading *r, const char *name, char *value)
{
    char **slot = NULL;

    if (strcmp(name, "device.mfr") == 0 ||
        (strcmp(name, "ups.mfr") == 0 && r->mfr == NULL))
        slot = &r->mfr;
    else if (strcmp(name, "device.model") == 0 ||
             (strcmp(name, "ups.model") == 0 && r->model == NULL))
        slot = &r->model;
    else if (strcmp(name, "device.serial") == 0 ||
             (strcmp(name, "ups.serial") == 0 && r->serial == NULL))
        slot = &r->serial;
    else if (strcmp(name, "device.location") == 0)
        slot = &r->location;
    else if (strcmp(name, "ups.status") == 0)
        slot = &r->status;
    if (slot == NULL)
        return FALSE;

    g_free(*slot);
    *slot = g_strstrip(value);
    return TRUE;
}

/* One reading of every numeric variable of a UPS, and of the variables that
 * say which device it is.
 */
static struct reading *
nut_read(int i)
{
    struct ups *u = &upss[i];
    struct reading *r;
    char *cmd, *line, *name, *value, *end;
    double d;

    r = g_new0(struct reading, 1);
    r->ups = i;
    r->t = g_get_real_time() / G_USEC_PER_SEC;
    r->pairs = g_ptr_array_new();
    if (!nut_open(u, &r->err)) {
        r->unreachable = TRUE;
        return r;
    }
    cmd = g_strdup_printf("LIST VAR %s\n", u->name);
    end = g_strdup_printf("END LIST VAR %s", u->name);
    if (!nut_send(u, cmd, &r->err))
        goto fail;
    for (;;) {
        if ((line = nut_line(u, &r->err)) == NULL)
            goto fail;
        if (strcmp(line, end) == 0) {
            g_free(line);
            break;
        }
        if (strncmp(line, "ERR ", 4) == 0) {
            r->err = g_strdup(line + 4);
            g_free(line);
            break;
        }
        if (parse_var(line, &name, &value)) {
            if (numeric(value, &d)) {
                struct pair *p = g_new(struct pair, 1);

                p->var = name;
                p->val = d;
                g_ptr_array_add(r->pairs, p);
            } else if (keep_text(r, name, value)) {
                value = NULL;       /* the reading has it now */
                g_free(name);
            } else
                g_free(name);
            g_free(value);
        }
        g_free(line);
    }
    g_free(cmd);
    g_free(end);
    return r;
fail:
    r->unreachable = TRUE;
    nut_close(u);
    g_free(cmd);
    g_free(end);
    return r;
}

/* The main thread: storing readings */

static gboolean
member(char **list, const char *s)
{
    char **p;

    for (p = list; p != NULL && *p != NULL; p++)
        if (strcmp(*p, s) == 0)
            return TRUE;
    return FALSE;
}

/* Tick a variable at start: the UPS's saved ticks, or -v / the default.
 */
static gboolean
want(int ups, const char *var)
{
    if (!oflag && upss[ups].ticked != NULL)
        return member(upss[ups].ticked, var);
    return member(preset, var);
}

/* The settings are in ~/.config/nutgraph/nutgraph.conf, which only you
 * write; nutgraph reads it at the start, takes a change to it over while it
 * runs, and never writes it (but once, to move its own state out of an
 * older one).  What nutgraph remembers itself (the window, the interval, the
 * Range and Style, the UPSes from the last run, and each UPS's ticks, open
 * sections, device and learned interval) is in ~/.local/state/nutgraph/state,
 * rewritten a second after a change and at the end.
 */

/* The name a setting has in kf: its name, or the older name it had where
 * only that is there (keep, cost, bands, axis, idle, pf, critical).
 */
static const char *
conf_key(GKeyFile *kf, const char *group, const char *name, const char *old)
{
    if (!g_key_file_has_key(kf, group, name, NULL) &&
        g_key_file_has_key(kf, group, old, NULL))
        return old;
    return name;
}

/* A UPS's settings: its overhead, its own draw, its small loads' power
 * factor, whether it counts in the totals, whether it raises an alarm, its
 * location.  A key that isn't there (or no settings at all) is unset.
 */
static void
ups_hand_conf(GKeyFile *kf, int u)
{
    const char *key;
    char *group;
    double d;

    upss[u].overhead = upss[u].idle = upss[u].pf = 0;
    upss[u].nototal = upss[u].nocrit = FALSE;
    g_free(upss[u].location);
    upss[u].location = NULL;
    g_free(upss[u].counted_in);
    upss[u].counted_in = NULL;
    if (kf == NULL)
        return;
    group = g_strdup_printf("ups %s", upss[u].spec);
    d = g_key_file_get_double(kf, group, "overhead", NULL);
    upss[u].overhead = d >= 1 && d <= 2 ? d : 0;    /* its own, measured */
    d = g_key_file_get_double(kf, group,
                              conf_key(kf, group, "idle_watts", "idle"), NULL);
    upss[u].idle = d > 0 && d <= 1000 ? d : 0;      /* its own draw */
    d = g_key_file_get_double(kf, group,
                              conf_key(kf, group, "power_factor", "pf"), NULL);
    upss[u].pf = d > 0 && d <= 1 ? d : 0;           /* its small loads' */
    /* counted_in=pdu1: counted already in another device (a machine on a
     * metered PDU), so not in the totals.  total=false, as it was, too.
     */
    upss[u].counted_in = g_key_file_get_string(kf, group, "counted_in", NULL);
    if (upss[u].counted_in != NULL &&
        *g_strstrip(upss[u].counted_in) == '\0') {
        g_free(upss[u].counted_in);
        upss[u].counted_in = NULL;
    }
    upss[u].nototal = upss[u].counted_in != NULL ||
        (g_key_file_has_key(kf, group, "total", NULL) &&
        !g_key_file_get_boolean(kf, group, "total", NULL));
    /* alarm=false: its not answering is no alarm (a lab machine whose
     * outlets are off at night)
     */
    key = conf_key(kf, group, "alarm", "critical");
    upss[u].nocrit = g_key_file_has_key(kf, group, key, NULL) &&
        !g_key_file_get_boolean(kf, group, key, NULL);
    upss[u].location = g_key_file_get_string(kf, group, "location", NULL);
    if (upss[u].location != NULL && *g_strstrip(upss[u].location) == '\0') {
        g_free(upss[u].location);
        upss[u].location = NULL;
    }
    g_free(group);
}

/* The settings that take effect at once, from kf (NULL for none): the cost,
 * the currency, the overhead, the outage bands, where the time axis goes,
 * and each UPS's own.
 */
static void
conf_apply(GKeyFile *kf)
{
    double d;
    char *str;
    int u, v;

    cost = 0;
    overhead = 1.0;
    bandpct = 85;
    axis_graphs = TRUE;
    g_free(currency);
    currency = NULL;
    if (kf != NULL) {
        /* time_axis=bottom: at the bottom of the window, not under the
         * graphs
         */
        if ((str = g_key_file_get_string(kf, "nutgraph",
            conf_key(kf, "nutgraph", "time_axis", "axis"), NULL)) != NULL) {
            axis_graphs = strcmp(str, "bottom") != 0;
            g_free(str);
        }
        if ((d = g_key_file_get_double(kf, "nutgraph",
            conf_key(kf, "nutgraph", "kwh_price", "cost"), NULL)) > 0)
            cost = d;
        if ((d = g_key_file_get_double(kf, "nutgraph", "overhead",
            NULL)) >= 1 && d <= 2)
            overhead = d;
        if ((v = g_key_file_get_integer(kf, "nutgraph",
            conf_key(kf, "nutgraph", "band_height", "bands"), NULL)) >= 10 &&
            v <= 100)
            bandpct = v;
        currency = g_key_file_get_string(kf, "nutgraph", "currency", NULL);
    }
    for (u = 0; u < nups; u++)
        ups_hand_conf(kf, u);
}

/* Read the settings.  -k beats history_days=; theme=, arrows= and
 * history_days= count from the start.  The UPS list in them is for main() to
 * look at.  NULL if there are none.
 */
static GKeyFile *
conf_load(gboolean kflag)
{
    GKeyFile *kf;
    char *str;
    int v;

    conf_path = g_build_filename(g_get_user_config_dir(), "nutgraph",
                                 "nutgraph.conf", NULL);
    kf = g_key_file_new();
    if (!g_key_file_load_from_file(kf, conf_path, G_KEY_FILE_KEEP_COMMENTS,
        NULL)) {
        g_key_file_free(kf);
        conf_apply(NULL);
        return NULL;
    }
    if (!kflag && (v = g_key_file_get_integer(kf, "nutgraph",
        conf_key(kf, "nutgraph", "history_days", "keep"), NULL)) >= 1 &&
        v <= KEEPMAX)
        keep = v;
    if ((str = g_key_file_get_string(kf, "nutgraph", "theme", NULL)) != NULL) {
        if (strcmp(str, "light") == 0 || strcmp(str, "dark") == 0)
            theme = str;
        else
            g_free(str);
    }
    if ((str = g_key_file_get_string(kf, "nutgraph", "arrows", NULL)) != NULL) {
        theme_arrows = strcmp(str, "theme") == 0;
        g_free(str);
    }
    conf_apply(kf);
    return kf;
}

/* The settings changed while nutgraph runs: take over what takes effect at
 * once; a new UPS list, theme, arrows or history_days counts from the next
 * start.
 */
static gboolean
conf_reload(gpointer data)
{
    GKeyFile *kf;
    char **specs;
    gboolean same;
    int u;

    (void)data;
    conf_pending = 0;
    kf = g_key_file_new();
    if (!g_key_file_load_from_file(kf, conf_path, G_KEY_FILE_NONE, NULL)) {
        g_key_file_free(kf);
        kf = NULL;                  /* gone: no settings */
    }
    vlog(2, "settings read again: %s", kf != NULL ? conf_path : "none");
    conf_apply(kf);
    if (kf != NULL && !ups_args) {
        specs = g_key_file_get_string_list(kf, "nutgraph", "ups", NULL, NULL);
        same = specs == NULL || (int)g_strv_length(specs) == nups;
        for (u = 0; same && specs != NULL && u < nups; u++)
            same = strcmp(specs[u], upss[u].spec) == 0;
        g_strfreev(specs);
        if (!same)
            warnx("%s: the UPS list changed; it takes effect at the next "
                  "start", conf_path);
    }
    if (kf != NULL)
        g_key_file_free(kf);
    gtk_widget_queue_draw(area);
    return G_SOURCE_REMOVE;
}

/* The settings file changed (or came, or went): read it again a moment
 * later, once an editor is done with it.
 */
static void
conf_event(GFileMonitor *m, GFile *f, GFile *other, GFileMonitorEvent ev,
           gpointer data)
{
    (void)m;
    (void)f;
    (void)other;
    (void)data;
    if (ev == G_FILE_MONITOR_EVENT_ATTRIBUTE_CHANGED ||
        ev == G_FILE_MONITOR_EVENT_PRE_UNMOUNT ||
        ev == G_FILE_MONITOR_EVENT_UNMOUNTED)
        return;
    if (conf_pending != 0)
        g_source_remove(conf_pending);
    conf_pending = g_timeout_add(300, conf_reload, NULL);
}

/* Watch the settings file, so a change to it is taken over at once */
static void
conf_watch(void)
{
    GFile *f = g_file_new_for_path(conf_path);

    conf_mon = g_file_monitor_file(f, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
    g_object_unref(f);
    if (conf_mon != NULL)
        g_signal_connect(conf_mon, "changed", G_CALLBACK(conf_event), NULL);
}

/* Older nutgraphs kept their own state in the settings file: move it to the
 * state file, once, when there is no state file yet, and drop the settings
 * they wrote there at their defaults (theme=auto, bands=85, and the like),
 * keeping the old file as nutgraph.conf.pre-state.
 */
static void
state_migrate(GKeyFile *conf)
{
    static const char *const mine[] = { "interval", "window", "style",
        "width", "height", "x", "y" };
    static const char *const ups_mine[] = { "open", "folded", "device",
        "interval", "ticked", "opened" };
    static const char *const defaults[][2] = { { "theme", "auto" },
        { "arrows", "cached" }, { "arrows", "builtin" }, { "bands", "85" },
        { "overhead", "1" }, { "currency", "$" }, { "keep", "1" },
        { "cost", "0" } };
    GKeyFile *st;
    GError *error = NULL;
    char **groups, **keys, *val, *old, *dir, *text;
    gsize len;
    guint g, i;
    gboolean moved = FALSE;

    if (conf == NULL || g_file_test(state_path, G_FILE_TEST_EXISTS))
        return;
    st = g_key_file_new();
    for (i = 0; i < G_N_ELEMENTS(mine); i++)
        if ((val = g_key_file_get_value(conf, "nutgraph", mine[i],
            NULL)) != NULL) {
            g_key_file_set_value(st, "nutgraph", mine[i], val);
            g_key_file_remove_key(conf, "nutgraph", mine[i], NULL);
            g_free(val);
            moved = TRUE;
        }
    groups = g_key_file_get_groups(conf, NULL);
    for (g = 0; groups[g] != NULL; g++) {
        if (strncmp(groups[g], "ups ", 4) != 0)
            continue;
        for (i = 0; i < G_N_ELEMENTS(ups_mine); i++)
            if ((val = g_key_file_get_value(conf, groups[g], ups_mine[i],
                NULL)) != NULL) {
                g_key_file_set_value(st, groups[g], ups_mine[i], val);
                g_key_file_remove_key(conf, groups[g], ups_mine[i], NULL);
                g_free(val);
                moved = TRUE;
            }
        keys = g_key_file_get_keys(conf, groups[g], NULL, NULL);
        if (keys != NULL && keys[0] == NULL)
            g_key_file_remove_group(conf, groups[g], NULL);
        g_strfreev(keys);
    }
    g_strfreev(groups);
    if (!moved) {
        g_key_file_free(st);
        return;
    }
    for (i = 0; i < G_N_ELEMENTS(defaults); i++)
        if ((val = g_key_file_get_value(conf, "nutgraph", defaults[i][0],
            NULL)) != NULL) {
            if (strcmp(val, defaults[i][1]) == 0)
                g_key_file_remove_key(conf, "nutgraph", defaults[i][0], NULL);
            g_free(val);
        }

    /* The old file kept, the state written, then the settings without it */
    old = g_strconcat(conf_path, ".pre-state", NULL);
    if (!g_file_test(old, G_FILE_TEST_EXISTS) &&
        g_file_get_contents(conf_path, &text, &len, NULL)) {
        g_file_set_contents(old, text, (gssize)len, NULL);
        g_free(text);
    }
    dir = g_path_get_dirname(state_path);
    g_mkdir_with_parents(dir, 0755);
    g_free(dir);
    if (!g_key_file_save_to_file(st, state_path, &error)) {
        warnx("%s: %s", state_path, error->message);
        g_clear_error(&error);
    } else if (!g_key_file_save_to_file(conf, conf_path, &error)) {
        warnx("%s: %s", conf_path, error->message);
        g_clear_error(&error);
    } else
        warnx("moved nutgraph's own state from %s to %s (the old file is "
              "%s)", conf_path, state_path, old);
    g_free(old);
    g_key_file_free(st);
}

/* Read the state from the last run, after moving it out of an older settings
 * file.  -i and -w beat its interval and window.  NULL if there is none.
 */
static GKeyFile *
state_load(GKeyFile *conf, gboolean iflag, gboolean wflag)
{
    GKeyFile *kf;
    char *str;
    int v;

    state_path = g_build_filename(g_get_user_state_dir(), "nutgraph",
                                  "state", NULL);
    state_migrate(conf);
    kf = g_key_file_new();
    if (!g_key_file_load_from_file(kf, state_path, G_KEY_FILE_NONE, NULL)) {
        g_key_file_free(kf);
        return NULL;
    }
    if (!iflag && (v = g_key_file_get_integer(kf, "nutgraph", "interval",
        NULL)) >= 0 && v <= 3600)
        interval = v;               /* 0 (or none saved): auto */
    if (!wflag && (v = g_key_file_get_integer(kf, "nutgraph", "window",
        NULL)) >= 1 && v <= 7 * 24 * 60)
        window = v;
    if ((str = g_key_file_get_string(kf, "nutgraph", "style", NULL)) != NULL) {
        for (v = 0; v < NSTYLES; v++)
            if (strcmp(str, styles[v]) == 0)
                style = v;
        g_free(str);
    }
    return kf;
}

/* A UPS's state from the last run: what was ticked and open, the device it was,
 * and the interval it learned.
 */
static void
ups_state(GKeyFile *kf, int u)
{
    char *group;
    int v;

    if (kf == NULL)
        return;
    group = g_strdup_printf("ups %s", upss[u].spec);
    upss[u].ticked = g_key_file_get_string_list(kf, group, "ticked", NULL,
                                                NULL);
    upss[u].opened = g_key_file_get_string_list(kf, group, "opened", NULL,
                                                NULL);
    upss[u].open = g_key_file_get_boolean(kf, group, "open", NULL);
    upss[u].folded = g_key_file_get_boolean(kf, group, "folded", NULL);
    upss[u].ident = g_key_file_get_string(kf, group, "device", NULL);
    v = g_key_file_get_integer(kf, group, "interval", NULL);
    if (v >= 1 && v <= 3600)
        upss[u].learned = v;        /* learned in auto */
    g_free(group);
}

/* Write the state, all of it, a new file in place of the old */
static void
save_state(void)
{
    GKeyFile *kf;
    GPtrArray *ticked, *opened, *specs;
    GHashTableIter it;
    struct series *s;
    gpointer cat, box;
    GError *error = NULL;
    char *dir, *group;
    gint width, height, x, y;
    guint i;
    int u;

    kf = g_key_file_new();
    g_key_file_set_integer(kf, "nutgraph", "interval",
                           g_atomic_int_get(&interval));
    g_key_file_set_integer(kf, "nutgraph", "window", window);
    g_key_file_set_string(kf, "nutgraph", "style", styles[style]);
    gtk_window_get_size(GTK_WINDOW(mainwin), &width, &height);
    g_key_file_set_integer(kf, "nutgraph", "width", width);
    g_key_file_set_integer(kf, "nutgraph", "height", height);
    gtk_window_get_position(GTK_WINDOW(mainwin), &x, &y);
    g_key_file_set_integer(kf, "nutgraph", "x", x);
    g_key_file_set_integer(kf, "nutgraph", "y", y);
    specs = g_ptr_array_new();
    for (u = 0; u < nups; u++)
        g_ptr_array_add(specs, upss[u].spec);
    g_key_file_set_string_list(kf, "nutgraph", "ups",
                               (const char * const *)specs->pdata, specs->len);
    g_ptr_array_free(specs, TRUE);

    for (u = 0; u < nups; u++) {
        group = g_strdup_printf("ups %s", upss[u].spec);
        g_key_file_set_boolean(kf, group, "open",
                               gtk_expander_get_expanded(GTK_EXPANDER(upss[u].exp)));
        if (upss[u].folded)
            g_key_file_set_boolean(kf, group, "folded", TRUE);
        if (upss[u].ident != NULL)
            g_key_file_set_string(kf, group, "device", upss[u].ident);
        if (upss[u].learned > 0)
            g_key_file_set_integer(kf, group, "interval", upss[u].learned);
        if (upss[u].sections == NULL) {
            /* No reading yet: keep what was saved
             */
            if (upss[u].ticked != NULL)
                g_key_file_set_string_list(kf, group, "ticked",
                                           (const char * const *)upss[u].ticked,
                                           g_strv_length(upss[u].ticked));
            if (upss[u].opened != NULL)
                g_key_file_set_string_list(kf, group, "opened",
                                           (const char * const *)upss[u].opened,
                                           g_strv_length(upss[u].opened));
            g_free(group);
            continue;
        }
        ticked = g_ptr_array_new();
        for (i = 0; i < series->len; i++) {
            s = g_ptr_array_index(series, i);
            if (s->ups == u && gtk_toggle_button_get_active(
                GTK_TOGGLE_BUTTON(s->check)))
                g_ptr_array_add(ticked, s->var);
        }
        g_key_file_set_string_list(kf, group, "ticked",
                                   (const char * const *)ticked->pdata, ticked->len);
        g_ptr_array_free(ticked, TRUE);
        opened = g_ptr_array_new();
        g_hash_table_iter_init(&it, upss[u].sections);
        while (g_hash_table_iter_next(&it, &cat, &box))
            if (gtk_expander_get_expanded(GTK_EXPANDER(
                gtk_widget_get_parent(box))))
                g_ptr_array_add(opened, cat);
        g_key_file_set_string_list(kf, group, "opened",
                                   (const char * const *)opened->pdata, opened->len);
        g_ptr_array_free(opened, TRUE);
        g_free(group);
    }

    dir = g_path_get_dirname(state_path);
    g_mkdir_with_parents(dir, 0755);
    g_free(dir);
    if (!g_key_file_save_to_file(kf, state_path, &error)) {
        warnx("%s: %s", state_path, error->message);
        g_error_free(error);
    } else
        vlog(2, "state saved: %s", state_path);
    g_key_file_free(kf);
}

static gboolean
save_now(gpointer data)
{
    (void)data;
    save_pending = 0;
    save_state();
    return G_SOURCE_REMOVE;
}

/* Save a second after the last change, so a burst of changes (the first
 * reading opening sections) writes the file once.
 */
static void
save_soon(void)
{
    if (save_pending != 0)
        g_source_remove(save_pending);
    save_pending = g_timeout_add(1000, save_now, NULL);
}

/* A UPS's name for the sidebar, in bold, and where it is after it: the
 * config's location, or else its NUT host's.  For a span or a label.
 */
static char *
head_markup(const struct ups *u)
{
    const char *loc = u->location != NULL ? u->location : u->nutloc;
    char *head, *all;

    if (loc == NULL || *loc == '\0')
        head = g_markup_printf_escaped("<b>%s</b>", u->label);
    else
        head = g_markup_printf_escaped("<b>%s</b> (%s)", u->label, loc);
    if (!u->nototal)
        return head;
    if (u->counted_in != NULL) {
        char *in = g_markup_escape_text(u->counted_in, -1);

        all = g_strconcat(head, " <small>counted in ", in, "</small>", NULL);
        g_free(in);
    } else
        all = g_strconcat(head, " <small>not in total</small>", NULL);
    g_free(head);
    return all;
}

/* Line a UPS's readings up under its name, wherever the theme puts the name
 * after the arrow.
 */
static void
line_up(GtkWidget *w, GdkRectangle *a, gpointer data)
{
    struct ups *u = &upss[GPOINTER_TO_INT(data)];
    gint x, y;

    (void)a;
    if (gtk_widget_translate_coordinates(w, u->exp, 0, 0, &x, &y) &&
        gtk_widget_get_margin_start(u->status) != x)
        gtk_widget_set_margin_start(u->status, x);
}

/* A UPS's categories show while it is open.
 */
static void
show_open(void)
{
    int u;

    for (u = 0; u < nups; u++)
        gtk_widget_set_visible(upss[u].box,
            gtk_expander_get_expanded(GTK_EXPANDER(upss[u].exp)));
}

static void
expanded(GObject *o, GParamSpec *ps, gpointer data)
{
    (void)o;
    (void)ps;
    show_open();
    (void)data;
    g_idle_add(fit_sidebar, GINT_TO_POINTER(TRUE));
    save_soon();
}

static gboolean
closing(GtkWidget *w, GdkEvent *ev, gpointer data)
{
    gint64 now;
    int u;

    (void)w;
    (void)ev;
    (void)data;
    if (save_pending != 0) {
        g_source_remove(save_pending);
        save_pending = 0;
    }
    save_state();                       /* the window's final size too */

    energy_save_all(NULL);          /* the energy log too */

    /* The end of the readings, so the history knows where nutgraph stopped */
    now = g_get_real_time() / G_USEC_PER_SEC;
    for (u = 0; u < nups; u++)
        log_mark(&upss[u], now, "STOP", NULL);
    return FALSE;
}

/* Interrupted (^C in its terminal), hung up or told to quit: save and write
 * the STOP lines as when its window closes, then quit.
 */
static gboolean
killed(gpointer data)
{
    closing(NULL, NULL, data);
    gtk_main_quit();
    return G_SOURCE_REMOVE;
}

/* Fit the sidebar to what it shows: its controls and the UPSes, folded or
 * open.  data is TRUE to let it narrow too (a UPS closed, at start), FALSE
 * to only widen (a reading's text grew), so the graphs don't move each time
 * a number gets shorter.  Run when idle, once the new sizes are known.
 */
static gboolean
fit_sidebar(gpointer data)
{
    gint nat, now;

    if (sidebox == NULL || mainpaned == NULL)
        return G_SOURCE_REMOVE;
    gtk_widget_get_preferred_width(sidebox, NULL, &nat);
    now = gtk_paned_get_position(GTK_PANED(mainpaned));
    if (nat > now || (GPOINTER_TO_INT(data) && nat != now))
        gtk_paned_set_position(GTK_PANED(mainpaned), nat);
    return G_SOURCE_REMOVE;
}

/* Whether a saved window position is still on one of the monitors, with room
 * for at least the title bar: a monitor may be gone or smaller since.  If
 * not, the window manager places the window.
 */
static gboolean
on_screen(int x, int y)
{
    GdkDisplay *display = gdk_display_get_default();
    GdkRectangle r;
    int m, n;

    n = display != NULL ? gdk_display_get_n_monitors(display) : 0;
    for (m = 0; m < n; m++) {
        gdk_monitor_get_geometry(gdk_display_get_monitor(display, m), &r);
        if (x >= r.x && x + 100 <= r.x + r.width &&
            y >= r.y && y + 50 <= r.y + r.height)
            return TRUE;
    }

    return FALSE;
}

static void
toggled(GtkToggleButton *b, gpointer data)
{
    (void)b;
    (void)data;
    gtk_widget_queue_draw(area);
    save_soon();
}

/* The box for a variable's category, the part of its name before the first
 * dot (battery, input, ups...): a section that opens with a click, with its
 * variables indented under it.  Sections come in the order upsd lists the
 * variables, which is alphabetical.
 */
static GtkWidget *
section(int ups, const char *var)
{
    struct ups *u = &upss[ups];
    GtkWidget *exp, *box;
    const char *dot;
    char *cat, *markup;

    dot = strchr(var, '.');
    cat = dot != NULL ? g_strndup(var, dot - var) : g_strdup(var);
    if (u->sections == NULL)
        u->sections = g_hash_table_new_full(g_str_hash, g_str_equal,
                                            g_free, NULL);
    if ((box = g_hash_table_lookup(u->sections, cat)) != NULL) {
        g_free(cat);
        return box;
    }
    markup = g_markup_printf_escaped("<b>%s</b>", cat);
    exp = gtk_expander_new(markup);
    gtk_expander_set_use_markup(GTK_EXPANDER(exp), TRUE);
    g_free(markup);
    box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_margin_start(box, 18);
    gtk_container_add(GTK_CONTAINER(exp), box);
    gtk_box_pack_start(GTK_BOX(u->box), exp, FALSE, FALSE, 0);
    gtk_widget_show_all(exp);
    if (member(u->opened, cat))
        gtk_expander_set_expanded(GTK_EXPANDER(exp), TRUE);
    g_signal_connect(exp, "notify::expanded", G_CALLBACK(expanded), NULL);
    g_hash_table_insert(u->sections, cat, box);
    return box;
}

/* The colors for the graphs: the config's theme, or else the set that suits
 * the GTK theme, dark if its text is light.
 */
static const struct colors *
colorset(void)
{
    GdkRGBA fg;

    if (theme != NULL && strcmp(theme, "dark") == 0)
        return &dark;
    if (theme != NULL && strcmp(theme, "light") == 0)
        return &light;
    if (mainwin == NULL)
        return &light;
    gtk_style_context_get_color(gtk_widget_get_style_context(mainwin),
                                GTK_STATE_FLAG_NORMAL, &fg);
    return 0.30 * fg.red + 0.59 * fg.green + 0.11 * fg.blue > 0.5 ?
        &dark : &light;
}

/* The theme changed: take the colors that suit it, and redraw.
 */
static void
theme_changed(GtkWidget *w, gpointer data)
{
    (void)w;
    (void)data;
    pal = colorset();
    gtk_widget_queue_draw(area);
}

/* A color of the set, and one with its alpha */
static void
rgb(cairo_t *cr, const double *c)
{
    cairo_set_source_rgb(cr, c[0], c[1], c[2]);
}

static void
rgba(cairo_t *cr, const double *c)
{
    cairo_set_source_rgba(cr, c[0], c[1], c[2], c[3]);
}

static struct series *
find_series(int ups, const char *var)
{
    struct series *s;
    GtkWidget *label, *box;
    const char *dot;
    gpointer c;
    char *text;
    guint i;

    for (i = 0; i < series->len; i++) {
        s = g_ptr_array_index(series, i);
        if (s->ups == ups && strcmp(s->var, var) == 0)
            return s;
    }
    s = g_new0(struct series, 1);
    s->ups = ups;
    s->var = g_strdup(var);
    classify(s);
    s->t = g_array_new(FALSE, FALSE, sizeof(gint64));
    s->v = g_array_new(FALSE, FALSE, sizeof(double));
    /* One color per variable name, the same in every UPS's graph
     */
    if (colors == NULL)
        colors = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                       NULL);
    if ((c = g_hash_table_lookup(colors, var)) != NULL)
        s->color = GPOINTER_TO_INT(c) - 1;
    else {
        s->color = g_hash_table_size(colors) % NCOLORS;
        g_hash_table_insert(colors, g_strdup(var),
                            GINT_TO_POINTER(s->color + 1));
    }
    g_ptr_array_add(series, s);

    text = g_strdup_printf(
        "<span foreground=\"#%02x%02x%02x\">\342\226\240</span> %s",
        (int)(pal->lines[s->color][0] * 255),
        (int)(pal->lines[s->color][1] * 255),
        (int)(pal->lines[s->color][2] * 255),
        (dot = strchr(var, '.')) != NULL ? dot + 1 : var);
    s->check = gtk_check_button_new();
    label = gtk_label_new(NULL);
    gtk_label_set_markup(GTK_LABEL(label), text);
    gtk_container_add(GTK_CONTAINER(s->check), label);
    g_free(text);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(s->check),
                                 want(ups, var));
    g_signal_connect(s->check, "toggled", G_CALLBACK(toggled), NULL);
    box = section(ups, var);
    gtk_box_pack_start(GTK_BOX(box), s->check, FALSE, FALSE, 0);
    /* With no saved sections, open the ones holding a ticked variable
     */
    if (upss[ups].opened == NULL && want(ups, var))
        gtk_expander_set_expanded(
            GTK_EXPANDER(gtk_widget_get_parent(box)), TRUE);
    gtk_widget_show_all(s->check);
    return s;
}

/* When a UPS stopped answering, for "not answering since ...": the time, and
 * the date too once it is no longer today.
 */
static void
fmt_since(char *buf, size_t len, gint64 since)
{
    struct tm tm, now;
    time_t t = (time_t)since, n = time(NULL);

    localtime_r(&t, &tm);
    localtime_r(&n, &now);
    if (tm.tm_year == now.tm_year && tm.tm_yday == now.tm_yday)
        strftime(buf, len, "%T", &tm);
    else
        strftime(buf, len, "%b %e %T", &tm);
}

/* Tick a variable, and open its section to show it */
static void
tick_var(struct series *s)
{
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(s->check), TRUE);
    gtk_expander_set_expanded(GTK_EXPANDER(gtk_widget_get_parent(
                              gtk_widget_get_parent(s->check))), TRUE);
}

/* The default ticks (ups.realpower, ups.power) find nothing on a UPS that
 * doesn't report power, as many smaller ones don't: tick ups.load instead,
 * which nearly all report, or for a host that nutbridge pings or asks for a
 * DNS name, its average and slowest round trip (*.rtt.avg, *.rtt.max).  Once
 * per UPS, as soon as its variables are known, and only with the defaults
 * (no -o, no saved ticks for it).
 */
static void
default_ticks(int ups)
{
    struct ups *u = &upss[ups];
    struct series *s, *load = NULL, *avg = NULL, *max = NULL;
    guint i;

    if (u->fallback || u->sections == NULL)
        return;
    u->fallback = TRUE;
    if (oflag || u->ticked != NULL)
        return;

    for (i = 0; i < series->len; i++) {
        s = g_ptr_array_index(series, i);
        if (s->ups != ups)
            continue;
        if (gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(s->check)))
            return;                 /* something is ticked already */
        if (strcmp(s->var, "ups.load") == 0)
            load = s;
        else if (g_str_has_suffix(s->var, ".rtt.avg"))
            avg = s;
        else if (g_str_has_suffix(s->var, ".rtt.max"))
            max = s;
    }

    if (load != NULL)
        tick_var(load);
    else {
        if (avg != NULL)
            tick_var(avg);
        if (max != NULL)
            tick_var(max);
    }
}

/* Add a reading to a series, and drop the ones older than the history.
 */
static void
append(struct series *s, gint64 t, double v)
{
    guint drop;

    g_array_append_val(s->t, t);
    g_array_append_val(s->v, v);

    for (drop = 0; drop < s->t->len &&
         g_array_index(s->t, gint64, drop) < t - history; drop++)
        ;
    if (drop > 0) {
        g_array_remove_range(s->t, 0, drop);
        g_array_remove_range(s->v, 0, drop);
    }
}

/* The history files: one CSV file per UPS and day, under
 * ~/.local/share/nutgraph/<ups>/YYYY-MM-DD.csv.  A header line names the
 * variables ("time,battery.charge,..."), and each reading is a line of the
 * time and their values (empty when a reading lacks one).  A new header
 * line comes whenever a UPS's set of variables changes.  "time,DOWN,error"
 * is a reading that failed, "time,STOP" the end of nutgraph (its window
 * closed, or a signal) and "time,START" a start, which is a gap too: nobody
 * read the UPS while nutgraph wasn't running, from its STOP line, or if it
 * was killed from its last line.
 */
static char *
log_dir(const struct ups *u)
{
    return g_build_filename(g_get_user_data_dir(), "nutgraph", u->spec, NULL);
}

/* Read ups-idle.csv, the verified idle draws by model: lines of
 * "device.model,W,source", "#" for comments.  Models match without regard
 * to case or the blanks around them.  The one next to the program first
 * (prog is argv[0], found in PATH if it has no directory), so a build runs
 * with its own without being installed; else the installed one.  No file,
 * no table.
 */
static void
idle_load(const char *prog)
{
    char *path, *dir, *exe, *line = NULL, **f, *key;
    struct tidle *ti;
    size_t cap = 0;
    double w;
    FILE *fp = NULL;

    idletab = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    if ((exe = g_find_program_in_path(prog)) != NULL) {
        dir = g_path_get_dirname(exe);
        path = g_build_filename(dir, "ups-idle.csv", NULL);
        fp = fopen(path, "r");
        g_free(path);
        g_free(dir);
        g_free(exe);
    }
    if (fp == NULL) {
        path = g_build_filename(DATADIR, "ups-idle.csv", NULL);
        fp = fopen(path, "r");
        g_free(path);
    }
    if (fp == NULL)
        return;

    while (getline(&line, &cap, fp) > 0) {
        g_strstrip(line);
        if (*line == '#' || *line == '\0')
            continue;
        f = g_strsplit(line, ",", -1);
        if (g_strv_length(f) >= 3 && (w = g_ascii_strtod(f[1], NULL)) > 0) {
            key = g_ascii_strdown(g_strstrip(f[0]), -1);
            ti = g_new(struct tidle, 1);
            ti->w = w;
            ti->src = g_strdup(g_strstrip(f[2]));
            g_hash_table_replace(idletab, key, ti);
        }
        g_strfreev(f);
    }
    free(line);
    fclose(fp);
}

/* A model's row in ups-idle.csv, or NULL.
 */
static const struct tidle *
idle_of(const char *model)
{
    const struct tidle *ti;
    char *key;

    if (idletab == NULL || model == NULL)
        return NULL;
    key = g_ascii_strdown(model, -1);
    ti = g_hash_table_lookup(idletab, g_strstrip(key));
    g_free(key);
    return ti;
}

/* The same from a device as nutgraph names it ("mfr model / serial", saved
 * in the config and the history): the row whose model is in it as a whole
 * word, so the idle counts from the start, before the first reading.
 */
static const struct tidle *
idle_of_ident(const char *ident)
{
    GHashTableIter it;
    gpointer key, val;
    const char *p;
    char *low;
    size_t n;
    const struct tidle *ti = NULL;

    if (idletab == NULL || ident == NULL)
        return NULL;
    low = g_ascii_strdown(ident, -1);
    g_hash_table_iter_init(&it, idletab);
    while (ti == NULL && g_hash_table_iter_next(&it, &key, &val)) {
        n = strlen(key);
        for (p = low; ti == NULL && (p = strstr(p, key)) != NULL; p++)
            if ((p == low || p[-1] == ' ') && (p[n] == '\0' || p[n] == ' '))
                ti = val;
    }
    g_free(low);
    return ti;
}

/* The power factor to take a UPS's VA at when its watt meter says 0:
 * power_factor= in its config section, or else PF_GUESS (small loads are
 * mostly power supplies without power factor correction).
 */
static double
pf_of(const struct ups *u)
{
    return u->pf > 0 ? u->pf : PF_GUESS;
}

/* A reading's power from the best source it has, before the overhead and the
 * UPS's own draw, and where it came from (*src, 0 for none): the wall
 * (input.realpower, i), the UPS's output (ups.realpower, r), its VA times
 * the power factor where it says 0 W but some VA (v), or its load times its
 * nominal power (l).
 */
static double
reading_w(const struct ups *u, double pin, double preal, double pva,
          double pload, double pnom, char *src)
{
    *src = 0;
    if (!isnan(pin)) {
        *src = 'i';
        return pin;
    }
    if (!isnan(preal) && (preal > 0 || !(pva > 0))) {
        *src = 'r';
        return preal;
    }
    if (pva > 0) {
        *src = 'v';
        return pva * pf_of(u);
    }
    if (!isnan(pload) && !isnan(pnom)) {
        *src = 'l';
        return pload * pnom / 100;
    }
    return NAN;
}

/* A variable's value in the reading at t, or NAN.
 */
static double
reading_at(int ups, const char *var, gint64 t)
{
    struct series *s;
    guint n;

    if ((s = series_of(ups, var)) == NULL || (n = s->t->len) == 0 ||
        g_array_index(s->t, gint64, n - 1) != t)
        return NAN;
    return g_array_index(s->v, double, n - 1);
}

/* wall.realpower, nutgraph's own variable: what the UPS draws at the wall in
 * the reading at t, with the overhead and its own draw (idle) where it gives
 * its output, as in the power in its title.
 */
static void
derive_wall(int ups, gint64 t)
{
    const struct ups *u = &upss[ups];
    double w, oh;
    char src;

    w = reading_w(u, reading_at(ups, "input.realpower", t),
                  reading_at(ups, "ups.realpower", t),
                  reading_at(ups, "ups.power", t),
                  reading_at(ups, "ups.load", t),
                  reading_at(ups, "ups.realpower.nominal", t), &src);
    if (src == 0)
        return;
    if (src != 'i') {
        oh = u->overhead > 0 ? u->overhead : overhead;
        w = w * oh + idle_w(u);
    }
    append(find_series(ups, "wall.realpower"), t, w);
}

/* What a UPS itself draws at the wall: idle_watts= in its config section, or
 * else its model's verified value, or else nothing.
 */
static double
idle_w(const struct ups *u)
{
    if (u->idle > 0)
        return u->idle;
    return u->tidle != NULL ? u->tidle->w : 0;
}

/* The energy log: energy.csv next to the history files, one line per day
 * ("2026-12-28,1312.4,86290,r": Wh before the overhead, seconds of readings,
 * the source), kept for good.  The history files go after a few days; this
 * is what adds up a month.  Kept in memory, written every ten minutes and
 * when nutgraph ends.
 */

/* A UPS's entry for a day, made if it has none.
 */
static struct eday *
eday_for(struct ups *u, const char *day)
{
    struct eday *e, ne;
    guint i;

    if (u->edays == NULL)
        u->edays = g_array_new(FALSE, FALSE, sizeof(struct eday));
    for (i = u->edays->len; i > 0; i--) {
        e = &g_array_index(u->edays, struct eday, i - 1);
        if (strcmp(e->day, day) == 0)
            return e;
        if (strcmp(e->day, day) < 0)
            break;
    }
    memset(&ne, 0, sizeof(ne));
    snprintf(ne.day, sizeof(ne.day), "%s", day);
    g_array_insert_val(u->edays, i, ne);
    return &g_array_index(u->edays, struct eday, i);
}

/* Add the energy between two power readings (the area under the straight
 * line from w0 at t0 to w1 at t1) to the days it falls in, split at local
 * midnights.
 */
static void
energy_add(struct ups *u, gint64 t0, gint64 t1, double w0, double w1, char src)
{
    struct eday *e;
    struct tm tm;
    char day[12];
    time_t tt;
    gint64 mid, end;
    double wm;

    while (t0 < t1) {
        tt = (time_t)t0;
        localtime_r(&tt, &tm);
        strftime(day, sizeof(day), "%F", &tm);
        tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
        tm.tm_mday++;
        tm.tm_isdst = -1;
        mid = (gint64)mktime(&tm);  /* the next local midnight */
        end = MIN(t1, mid);
        wm = w0 + (w1 - w0) * (double)(end - t0) / (double)(t1 - t0);
        e = eday_for(u, day);
        e->wh += (w0 + wm) / 2 * (double)(end - t0) / 3600;
        e->secs += (double)(end - t0);
        if (src != 'r' || (e->src != 'v' && e->src != 'l'))
            e->src = src;           /* a day with estimates stays marked */
        w0 = wm;
        t0 = end;
    }
}

/* Read a UPS's energy log at start.
 */
static void
energy_load(int ups)
{
    struct ups *u = &upss[ups];
    char *dir, *path, *line = NULL, **f;
    struct eday *e;
    size_t cap = 0;
    FILE *fp;

    dir = log_dir(u);
    path = g_build_filename(dir, "energy.csv", NULL);
    fp = fopen(path, "r");
    g_free(path);
    g_free(dir);
    if (fp == NULL)
        return;

    while (getline(&line, &cap, fp) > 0) {
        g_strchomp(line);
        f = g_strsplit(line, ",", -1);
        if (g_strv_length(f) >= 4 && strlen(f[0]) == 10 &&
            g_ascii_isdigit(f[0][0])) {
            e = eday_for(u, f[0]);
            e->wh = g_ascii_strtod(f[1], NULL);
            e->secs = g_ascii_strtod(f[2], NULL);
            e->src = f[3][0];
        }
        g_strfreev(f);
    }
    free(line);
    fclose(fp);
}

/* Write a UPS's energy log: to a new file, then renamed over the old one, so
 * a crash halfway leaves the old one whole.
 */
static void
energy_save(int ups)
{
    struct ups *u = &upss[ups];
    char *dir, *path, *tmp, wh[32], secs[32];
    struct eday *e;
    FILE *fp;
    guint i;

    if (u->edays == NULL || u->edays->len == 0)
        return;
    dir = log_dir(u);
    g_mkdir_with_parents(dir, 0755);
    path = g_build_filename(dir, "energy.csv", NULL);
    tmp = g_strconcat(path, ".new", NULL);
    if ((fp = fopen(tmp, "w")) != NULL) {
        fprintf(fp, "date,wh,seconds,source\n");
        for (i = 0; i < u->edays->len; i++) {
            e = &g_array_index(u->edays, struct eday, i);
            g_ascii_formatd(wh, sizeof(wh), "%.1f", e->wh);
            g_ascii_formatd(secs, sizeof(secs), "%.0f", e->secs);
            fprintf(fp, "%s,%s,%s,%c\n", e->day, wh, secs, e->src);
        }
        if (fclose(fp) == 0)
            rename(tmp, path);
        else
            warn("%s", tmp);
    } else {
        warn("%s", tmp);
    }
    g_free(tmp);
    g_free(path);
    g_free(dir);
}

static gboolean
energy_save_all(gpointer data)
{
    int u;

    (void)data;
    for (u = 0; u < nups; u++)
        energy_save(u);
    return G_SOURCE_CONTINUE;
}

/* The last 30 days of a UPS's energy, with the overhead and its own draw
 * (idle): Wh, the seconds its readings cover, and whether any of it is an
 * estimate.  FALSE if it has none.
 */
static gboolean
energy_sum(int ups, double *wh, double *secs, gboolean *est)
{
    struct ups *u = &upss[ups];
    struct eday *e;
    char from[12];
    double oh;
    struct tm tm;
    time_t tt;
    guint i;

    *wh = *secs = 0;
    *est = FALSE;
    if (u->edays == NULL)
        return FALSE;
    tt = time(NULL) - 29 * 86400;
    localtime_r(&tt, &tm);
    strftime(from, sizeof(from), "%F", &tm);
    oh = u->overhead > 0 ? u->overhead : overhead;
    for (i = 0; i < u->edays->len; i++) {
        e = &g_array_index(u->edays, struct eday, i);
        if (strcmp(e->day, from) < 0)
            continue;
        if (e->src == 'i')
            *wh += e->wh;
        else
            *wh += e->wh * oh + idle_w(u) * e->secs / 3600;
        *secs += e->secs;
        *est = *est || e->src == 'l' || e->src == 'v';
    }
    return *secs > 0;
}

/* A UPS's last 30 days for the sidebar, "103 kWh · $16.50 (29.6d)" or
 * "≈ 103 kWh · ...": the energy, its cost, and in parentheses how much of
 * the 30 days the readings cover.  With span, the totals line's
 * "30d = 412 kWh · $65.92", without the coverage (the UPSes' differ; the
 * graphs show it).
 */
static void
energy_fmt(char *buf, size_t len, double wh, double secs, gboolean est,
           gboolean span)
{
    char money[48] = "", amount[32], cover[24];
    double kwh = wh / 1000;

    if (cost > 0)
        snprintf(money, sizeof(money), " \302\267 %s%.2f",
                 currency != NULL ? currency : "$", kwh * cost);
    if (kwh < 1)                    /* the first hours: Wh and hours */
        snprintf(amount, sizeof(amount), "%.0f Wh", wh);
    else
        snprintf(amount, sizeof(amount), "%.*f kWh", kwh < 10 ? 1 : 0, kwh);
    if (secs < 86400)
        snprintf(cover, sizeof(cover), "%.1fh", secs / 3600);
    else
        snprintf(cover, sizeof(cover), "%.1fd", secs / 86400);
    if (span)                       /* the totals: no coverage, see the graphs */
        snprintf(buf, len, "30d %s %s%s", est ? "\342\211\210" : "=",
                 amount, money);
    else
        snprintf(buf, len, "%s%s%s (%s)", est ? "\342\211\210 " : "",
                 amount, money, cover);
}

/* A UPS's last 30 days for the sidebar, empty if it has none.
 */
static void
energy_text(int ups, char *buf, size_t len)
{
    double wh, secs;
    gboolean est;

    *buf = '\0';
    if (energy_sum(ups, &wh, &secs, &est))
        energy_fmt(buf, len, wh, secs, est, FALSE);
}

/* A UPS's last 30 days in words, for its tooltip: "Last 30 days: 250 Wh
 * used in 2.2 hours of readings, costing $0.04", "about 250 Wh" for an
 * estimate.
 */
static void
energy_tip(int ups, char *buf, size_t len)
{
    char money[48] = "", amount[32], cover[32];
    double wh, secs, kwh;
    gboolean est;

    *buf = '\0';
    if (!energy_sum(ups, &wh, &secs, &est))
        return;
    kwh = wh / 1000;
    if (kwh < 1)
        snprintf(amount, sizeof(amount), "%.0f Wh", wh);
    else
        snprintf(amount, sizeof(amount), "%.*f kWh", kwh < 10 ? 1 : 0, kwh);
    if (secs < 86400)
        snprintf(cover, sizeof(cover), "%.1f hours", secs / 3600);
    else
        snprintf(cover, sizeof(cover), "%.1f days", secs / 86400);
    if (cost > 0)
        snprintf(money, sizeof(money), ", costing %s%.2f",
                 currency != NULL ? currency : "$", kwh * cost);
    snprintf(buf, len, "Last 30 days: %s%s used in %s of readings%s",
             est ? "about " : "", amount, cover, money);
}

/* A tooltip's table as markup, in a fixed-width font: the title centered,
 * the header, the rows, a line of dashes before row rule, and the footnote
 * (or NULL).  Free it with g_free().
 */
static char *
table_markup(const char *title, const char *const *head, struct trow *rows,
             int nrows, int ncols, int rule, const char *foot)
{
    GString *out = g_string_new("<tt>");
    int w[TCOLS] = { 0 }, all = 0, r, c, k;
    const char *cell;
    char *esc;

    for (c = 0; c < ncols; c++)
        w[c] = (int)g_utf8_strlen(head[c], -1);
    for (r = 0; r < nrows; r++)
        for (c = 0; c < ncols; c++)
            w[c] = MAX(w[c], (int)g_utf8_strlen(rows[r].c[c], -1));
    for (c = 0; c < ncols; c++)
        all += w[c] + (c > 0 ? 2 : 0);

    /* The title centered over the table */
    for (k = (all - (int)g_utf8_strlen(title, -1)) / 2; k > 0; k--)
        g_string_append_c(out, ' ');
    esc = g_markup_escape_text(title, -1);
    g_string_append_printf(out, "<b>%s</b>\n", esc);
    g_free(esc);
    for (r = -1; r < nrows; r++) {
        if (r == rule && r > 0) {
            for (k = 0; k < all; k++)
                g_string_append_c(out, '-');
            g_string_append_c(out, '\n');
        }
        for (c = 0; c < ncols; c++) {
            cell = r < 0 ? head[c] : rows[r].c[c];
            k = w[c] - (int)g_utf8_strlen(cell, -1);
            if (c > 0)
                g_string_append(out, "  ");
            if (c > 0)
                while (k-- > 0)
                    g_string_append_c(out, ' ');
            esc = g_markup_escape_text(cell, -1);
            g_string_append(out, esc);
            g_free(esc);
            if (c == 0)
                while (k-- > 0)
                    g_string_append_c(out, ' ');
        }
        if (r + 1 < nrows || foot != NULL)
            g_string_append_c(out, '\n');
    }
    if (foot != NULL) {
        esc = g_markup_escape_text(foot, -1);
        g_string_append_printf(out, "\n<small>%s</small>", esc);
        g_free(esc);
    }
    g_string_append(out, "</tt>");
    return g_string_free(out, FALSE);
}

/* How many UPSes count in the totals: all but those with counted_in=.
 */
static int
in_total(void)
{
    int u, n = 0;

    for (u = 0; u < nups; u++)
        if (!upss[u].nototal)
            n++;
    return n;
}

/* All the UPSes' last 30 days added up, as energy_fmt's text in buf, and how
 * many of the UPSes in the total have some (*n) of how many are in it
 * (*nin), and the same as a table in tip.  Those with counted_in= are left
 * out.  FALSE if fewer than two have some.
 */
static gboolean
energy_all(char *buf, size_t len, int *n, int *nin, char **tip)
{
    struct trow rows[MAXUPS + 1], *r;
    double wh, secs, all = 0, least = 0;
    gboolean est, anyest = FALSE;
    int u, pass, nr = 0, rule = 0, nc = cost > 0 ? 3 : 2;

    *n = 0;
    *nin = in_total();
    for (u = 0; u < nups; u++) {
        if (upss[u].nototal || !energy_sum(u, &wh, &secs, &est))
            continue;
        all += wh;
        least = *n == 0 ? secs : fmin(least, secs);
        anyest = anyest || est;
        (*n)++;
    }
    if (*n < 2)
        return FALSE;
    energy_fmt(buf, len, all, least, anyest, TRUE);

    /* The same as a table, for its tooltip: each UPS in the total, then the
     * total
     */
    for (pass = 0; pass < 2; pass++) {
        for (u = 0; u < (pass == 1 ? 1 : nups); u++) {
            if (pass == 1) {
                wh = all;
                est = anyest;
            } else if (upss[u].nototal || !energy_sum(u, &wh, &secs, &est))
                continue;
            r = &rows[nr++];
            memset(r, 0, sizeof(*r));
            if (pass == 1) {
                rule = nr - 1;
                snprintf(r->c[0], sizeof(r->c[0]), "Total");
            } else
                snprintf(r->c[0], sizeof(r->c[0]), "%s", upss[u].label);
            snprintf(r->c[1], sizeof(r->c[1]), "%s%.1f",
                     est ? "\342\211\210" : "", wh / 1000);
            if (cost > 0)
                snprintf(r->c[2], sizeof(r->c[2]), "%s%.2f",
                         currency != NULL ? currency : "$",
                         wh / 1000 * cost);
        }
    }
    g_free(*tip);
    *tip = table_markup("Last 30 days", (const char *[]){ "UPS", "KWH",
                        "COST" }, rows, nr, nc, rule, NULL);
    return TRUE;
}

/* Open today's file for a UPS, if it isn't already: at the first write and
 * after midnight.  Also deletes the files that fell out of the history.
 */
static FILE *
log_file(struct ups *u, gint64 now)
{
    char day[16], *dir, *path, keepday[16];
    const char *name;
    struct tm tm;
    time_t t = (time_t)now;
    GDir *gd;

    localtime_r(&t, &tm);
    strftime(day, sizeof(day), "%F", &tm);
    if (u->log != NULL && strcmp(day, u->logday) == 0)
        return u->log;

    if (u->log != NULL)
        fclose(u->log);
    u->log = NULL;
    if (u->loghdr != NULL)
        g_ptr_array_set_size(u->loghdr, 0);

    dir = log_dir(u);
    g_mkdir_with_parents(dir, 0755);
    path = g_strdup_printf("%s/%s.csv", dir, day);
    u->log = fopen(path, "a");
    if (u->log == NULL)
        warn("%s", path);
    else
        fseeko(u->log, 0, SEEK_END);

    /* Each day's file starts with which device it is, so a file stands on
     * its own once the earlier ones are gone: when it is new, not at every
     * start (a DEVICE line would look like nutgraph was running then).
     */
    if (u->log != NULL && u->ident != NULL && ftello(u->log) == 0) {
        char *id = g_strdelimit(g_strdup(u->ident), ",\n", ';');

        fprintf(u->log, "%jd,DEVICE,%s\n", (intmax_t)now, id);
        g_free(id);
    }
    g_free(path);
    snprintf(u->logday, sizeof(u->logday), "%s", day);

    /* Files named for a day before the history began go, keeping at least
     * yesterday's.
     */
    t = (time_t)(now - (gint64)(keep + 1) * 24 * 60 * 60);
    localtime_r(&t, &tm);
    strftime(keepday, sizeof(keepday), "%F", &tm);
    gd = g_dir_open(dir, 0, NULL);
    while (gd != NULL && (name = g_dir_read_name(gd)) != NULL) {
        if (strlen(name) == 14 && g_str_has_suffix(name, ".csv") &&
            strncmp(name, keepday, 10) < 0) {
            path = g_build_filename(dir, name, NULL);
            unlink(path);
            g_free(path);
        }
    }
    if (gd != NULL)
        g_dir_close(gd);
    g_free(dir);

    return u->log;
}

static void
log_reading(struct ups *u, const struct reading *r)
{
    struct pair *p;
    gboolean same;
    FILE *fp;
    guint i;

    fp = log_file(u, r->t);
    if (fp == NULL)
        return;

    if (u->loghdr == NULL)
        u->loghdr = g_ptr_array_new_with_free_func(g_free);
    same = u->loghdr->len == r->pairs->len;
    for (i = 0; same && i < r->pairs->len; i++) {
        p = g_ptr_array_index(r->pairs, i);
        same = strcmp(g_ptr_array_index(u->loghdr, i), p->var) == 0;
    }
    if (!same) {
        g_ptr_array_set_size(u->loghdr, 0);
        fprintf(fp, "time");
        for (i = 0; i < r->pairs->len; i++) {
            p = g_ptr_array_index(r->pairs, i);
            g_ptr_array_add(u->loghdr, g_strdup(p->var));
            fprintf(fp, ",%s", p->var);
        }
        fprintf(fp, "\n");
    }

    fprintf(fp, "%jd", (intmax_t)r->t);
    for (i = 0; i < r->pairs->len; i++) {
        p = g_ptr_array_index(r->pairs, i);
        fprintf(fp, ",%.10g", p->val);
    }
    fprintf(fp, "\n");
    fflush(fp);
}

static void
log_mark(struct ups *u, gint64 t, const char *what, const char *err)
{
    FILE *fp;
    char *e;

    fp = log_file(u, t);
    if (fp == NULL)
        return;

    if (err != NULL) {
        e = g_strdelimit(g_strdup(err), ",\n", ';');
        fprintf(fp, "%jd,%s,%s\n", (intmax_t)t, what, e);
        g_free(e);
    } else {
        fprintf(fp, "%jd,%s\n", (intmax_t)t, what);
    }
    fflush(fp);
}

/* A gap in each of a UPS's variables (NaN): the lines break there and the
 * legend shows "-".  Once per gap.
 */
static void
gap_all(int ups, gint64 t)
{
    struct series *s;
    double gap = NAN;
    guint i;

    for (i = 0; i < series->len; i++) {
        s = g_ptr_array_index(series, i);
        if (s->ups == ups && s->v->len > 0 &&
            !isnan(g_array_index(s->v, double, s->v->len - 1)))
            append(s, t, gap);
    }
}

/* Whether a UPS has an outage still going on.
 */
static gboolean
span_open(const struct ups *u)
{
    return u->spans != NULL && u->spans->len > 0 &&
        g_array_index(u->spans, struct span, u->spans->len - 1).to == 0;
}

/* Add an outage from a time, until to (0: still going on), and drop those
 * that ended before the history.
 */
static void
span_add(struct ups *u, int kind, gint64 from, gint64 to)
{
    struct span sp = { from, to, kind };

    if (u->spans == NULL)
        u->spans = g_array_new(FALSE, FALSE, sizeof(struct span));
    while (u->spans->len > 0 &&
           g_array_index(u->spans, struct span, 0).to != 0 &&
           g_array_index(u->spans, struct span, 0).to < from - history)
        g_array_remove_index(u->spans, 0);
    g_array_append_val(u->spans, sp);
}

/* End the outage going on, if any, at a time.
 */
static void
span_end(struct ups *u, gint64 to)
{
    if (span_open(u))
        g_array_index(u->spans, struct span, u->spans->len - 1).to = to;
}

/* A UPS stopped answering: it has been down since its last good reading, or
 * since nutgraph started if that is later (before, nobody was looking).  But
 * where upsd closed the connection (exact), it went down at that reading, t.
 */
static void
span_down(struct ups *u, gint64 t, gboolean exact)
{
    gint64 from = exact ? t : MAX(u->last_ok, u->started);

    span_add(u, SPAN_DOWN, from != 0 ? from : t, 0);
}

/* Whether a failed reading's error says upsd closed the connection, which
 * the reader sees the moment it happens: then the outage began right then,
 * not somewhere after the last good reading.
 */
static gboolean
down_exact(const char *err)
{
    return err != NULL && strcmp(err, CLOSED_ERR) == 0;
}

/* A gap in each variable a good reading didn't report, once: it stopped
 * reporting it (another device on the cable, or a driver change).
 */
static void
gap_missing(int ups, gint64 t)
{
    struct series *s;
    double gap = NAN;
    guint i;

    for (i = 0; i < series->len; i++) {
        s = g_ptr_array_index(series, i);
        if (s->ups == ups && s->t->len > 0 &&
            g_array_index(s->t, gint64, s->t->len - 1) != t &&
            !isnan(g_array_index(s->v, double, s->v->len - 1)))
            append(s, t, gap);
    }
}

/* Which device a UPS is, from its maker, model and serial number.  When it
 * changes, another device is answering under the UPS's name (cables switched,
 * a UPS replaced): the lines break there, the change is marked in its graph,
 * and the history file gets a DEVICE line, as it does when a UPS is first
 * seen.  live is FALSE while reading the history back in, which only replays.
 */
static void
device(int ups, gint64 t, const char *mfr, const char *model,
       const char *serial, gboolean live)
{
    struct ups *u = &upss[ups];
    char *id;

    if (model == NULL && serial == NULL)
        return;                     /* the UPS doesn't say */
    u->tidle = idle_of(model);

    id = g_strdup_printf("%s%s%s%s%s", mfr != NULL ? mfr : "",
                         mfr != NULL ? " " : "", model != NULL ? model : "",
                         serial != NULL && *serial != '\0' ? " / " : "",
                         serial != NULL ? serial : "");
    if (u->ident != NULL && strcmp(u->ident, id) == 0) {
        g_free(id);
        return;
    }

    if (u->ident != NULL) {
        gap_all(ups, t);
        if (u->changes == NULL)
            u->changes = g_array_new(FALSE, FALSE, sizeof(gint64));
        g_array_append_val(u->changes, t);
        u->learned = 0;             /* another device: learn its interval */
        u->etlast = 0;              /* and no energy across the change */
        u->learn_end = 0;
    }
    if (live)
        log_mark(u, t, "DEVICE", id);
    g_free(u->ident);
    u->ident = id;
}

/* nutgraph started at t: a gap.  Every reading writes a line, good or DOWN,
 * so nutgraph wasn't running from the last line (its STOP line, or the last
 * reading if it was killed): a grey band from there, and an outage of the
 * UPS going on ends there, since nobody knows what it did meanwhile.
 */
static void
restarted(int ups, gint64 last, gint64 t)
{
    struct ups *u = &upss[ups];

    gap_all(ups, t);
    span_end(u, last != 0 ? last : t);
    if (last != 0 && last < t)
        span_add(u, SPAN_OFF, last, t);
    u->started = t;
}

/* Read a UPS's history back in at start, from the files of the days the
 * history covers, oldest first.
 */
static void
load_history(int ups)
{
    struct ups *u = &upss[ups];
    char *dir, *path, day[16], **f, *line = NULL;
    char *saved;
    GPtrArray *hdr;                 /* the series of the header's variables */
    gint64 now, t0, t, last = 0;
    size_t cap = 0;
    struct tm tm;
    time_t tt;
    FILE *fp;
    int d;
    guint i;

    now = g_get_real_time() / G_USEC_PER_SEC;
    t0 = now - history;
    dir = log_dir(u);
    hdr = g_ptr_array_new();

    /* The device saved in the config is the last one seen; the history
     * starts from nothing, so its own DEVICE lines don't count as changes
     * against it, and the config's is the fallback if it has none.
     */
    saved = u->ident;
    u->ident = NULL;

    for (d = keep + 1; d >= 0; d--) {
        tt = (time_t)(now - (gint64)d * 24 * 60 * 60);
        localtime_r(&tt, &tm);
        strftime(day, sizeof(day), "%F", &tm);
        path = g_strdup_printf("%s/%s.csv", dir, day);
        fp = fopen(path, "r");
        g_free(path);
        if (fp == NULL)
            continue;

        g_ptr_array_set_size(hdr, 0);
        while (getline(&line, &cap, fp) > 0) {
            g_strchomp(line);
            f = g_strsplit(line, ",", -1);
            if (f[0] == NULL) {
                g_strfreev(f);
                continue;
            }

            if (strcmp(f[0], "time") == 0) {
                g_ptr_array_set_size(hdr, 0);
                for (i = 1; f[i] != NULL; i++)
                    g_ptr_array_add(hdr, find_series(ups, f[i]));
                g_strfreev(f);
                continue;
            }

            t = g_ascii_strtoll(f[0], NULL, 10);
            if (t > now) {
                g_strfreev(f);
                continue;
            }

            /* A start of nutgraph: it wasn't running since its STOP line, or
             * else (killed, crashed) since the last line before
             */
            if (f[1] != NULL && strcmp(f[1], "START") == 0) {
                if (t >= t0)
                    restarted(ups, last, t);
                last = t;
                g_strfreev(f);
                continue;
            }
            if (f[1] == NULL || strcmp(f[1], "DEVICE") != 0)
                last = t;
            if (t < t0) {
                g_strfreev(f);
                continue;
            }

            if (f[1] != NULL && strcmp(f[1], "STOP") == 0) {
                span_end(u, t);
                g_strfreev(f);
                continue;
            }

            if (f[1] != NULL && strcmp(f[1], "DOWN") == 0) {
                gboolean exact = down_exact(f[2]);

                gap_all(ups, t);
                if (u->down == 0)
                    u->down = exact || u->last_ok == 0 ? t : u->last_ok;
                if (!span_open(u))
                    span_down(u, t, exact);
                g_strfreev(f);
                continue;
            }

            /* Which device it was: a different one than before is a change */
            if (f[1] != NULL && strcmp(f[1], "DEVICE") == 0) {
                if (f[2] != NULL && u->ident != NULL &&
                    strcmp(u->ident, f[2]) != 0) {
                    gap_all(ups, t);
                    if (u->changes == NULL)
                        u->changes = g_array_new(FALSE, FALSE, sizeof(gint64));
                    g_array_append_val(u->changes, t);
                }
                if (f[2] != NULL) {
                    g_free(u->ident);
                    u->ident = g_strdup(f[2]);
                    u->tidle = idle_of_ident(u->ident);
                }
                g_strfreev(f);
                continue;
            }

            for (i = 1; f[i] != NULL && i - 1 < hdr->len; i++)
                if (*f[i] != '\0')
                    append(g_ptr_array_index(hdr, i - 1), t,
                           g_ascii_strtod(f[i], NULL));
            derive_wall(ups, t);
            span_end(u, t);
            u->last_ok = t;
            u->down = 0;
            g_strfreev(f);
        }
        fclose(fp);
    }

    free(line);
    g_ptr_array_free(hdr, TRUE);
    g_free(dir);
    if (u->ident == NULL)
        u->ident = saved;
    else
        g_free(saved);

    restarted(ups, last, now);
    log_mark(u, now, "START", NULL);
}

static gint
cmp_gint64(gconstpointer a, gconstpointer b)
{
    gint64 x = *(const gint64 *)a, y = *(const gint64 *)b;

    return x < y ? -1 : x > y;
}

/* The auto interval (Interval at "auto"): each UPS learns its own.  It is
 * read fast (at its driver's pollinterval, or every AUTO_FAST seconds) for
 * LEARN_SECS, noting for each variable the seconds between its changes.
 * Each variable with LEARN_GAPS changes or more gives the gap that the
 * shortest fifth of its gaps fall below (never its shortest one), so the odd
 * event a USB driver reports between its full refreshes doesn't count; the
 * UPS's interval is the shortest of those, no shorter than the driver's
 * pollinterval and no longer than its pollfreq, by when every value is
 * fresh.  Variables are taken one by one because they change in turn: the
 * power at a refresh, the load one reading later, which across variables
 * would look like a change every reading.  With no variable changing often
 * enough, it learns on until one has.  The interval learned is kept in the
 * config; a new device under the UPS's name, or Interval set to auto again
 * more than AUTO_GRACE seconds after leaving it, starts over.
 */
static void
pace(int ups, gint64 t, gboolean ok)
{
    struct ups *u = &upss[ups];
    struct series *s;
    guint i, k;
    int v, best = 0;

    if (g_atomic_int_get(&interval) != 0)
        return;
    if (!ok) {
        for (i = 0; i < series->len; i++) {
            s = g_ptr_array_index(series, i);
            if (s->ups == ups)
                s->lastchange = 0;  /* no gap across an outage */
        }
        if (u->learned == 0)
            set_ival(u, AUTO_DOWN);
        return;
    }
    if (u->learned > 0 && u->learn_end == 0) {
        set_ival(u, u->learned);
        return;
    }

    if (u->learn_end == 0) {
        u->learn_end = t + LEARN_SECS;
        for (i = 0; i < series->len; i++) {
            s = g_ptr_array_index(series, i);
            if (s->ups != ups)
                continue;
            s->lastchange = 0;
            if (s->gaps != NULL)
                g_array_set_size(s->gaps, 0);
        }
    }
    set_ival(u, u->pollint > 0 ? u->pollint : AUTO_FAST);
    if (t < u->learn_end)
        return;

    for (i = 0; i < series->len; i++) {
        s = g_ptr_array_index(series, i);
        if (s->ups != ups || s->gaps == NULL || s->gaps->len < LEARN_GAPS)
            continue;
        g_array_sort(s->gaps, cmp_gint64);
        k = s->gaps->len / 5;       /* at least the second shortest */
        v = (int)g_array_index(s->gaps, gint64, k);
        if (best == 0 || v < best)
            best = v;
    }
    if (best == 0)
        return;                     /* too few changes yet: learn on */
    if (u->pollint > 0 && best < u->pollint)
        best = u->pollint;
    if (u->pollfreq > 0 && best > u->pollfreq)
        best = u->pollfreq;
    u->learned = CLAMP(best, 1, 3600);
    u->learn_end = 0;
    vlog(2, "%s: learned: read every %ds", u->label, u->learned);
    set_ival(u, u->learned);
    save_soon();
}

static gboolean
store(gpointer data)
{
    struct reading *r = data;
    struct ups *u = &upss[r->ups];
    struct pair *p;
    struct series *s;
    gint64 gap;
    double last;
    double pin = NAN, preal = NAN, pva = NAN, pload = NAN, pnom = NAN;
    double w = NAN;
    char src = 0, energy[96];
    char when[16], since[32], *name, *head, *text;
    guint i;
    struct tm tm;
    time_t t;

    if (r->err == NULL) {
        device(r->ups, r->t, r->mfr, r->model, r->serial, TRUE);
        g_free(u->nutloc);
        u->nutloc = r->location;    /* where its NUT host says it is */
        g_free(u->state);
        u->state = r->status;       /* OL, OB LB, OL CHRG ... */
        r->status = NULL;
        u->load = u->runtime = u->charge = u->vin = u->vout = NAN;
        r->location = NULL;
        log_reading(u, r);
    }
    /* Each value; while the UPS learns its auto interval, the gap since the
     * variable last changed, if it did.  And the driver's polling.
     */
    for (i = 0; i < r->pairs->len; i++) {
        p = g_ptr_array_index(r->pairs, i);
        s = find_series(r->ups, p->var);
        if (s->v->len > 0) {
            last = g_array_index(s->v, double, s->v->len - 1);
            if (!isnan(last) && last != p->val && u->learn_end != 0) {
                if (s->lastchange != 0) {
                    gap = r->t - s->lastchange;
                    if (s->gaps == NULL)
                        s->gaps = g_array_new(FALSE, FALSE, sizeof(gint64));
                    g_array_append_val(s->gaps, gap);
                }
                s->lastchange = r->t;
            }
        }
        append(s, r->t, p->val);
        if (strcmp(p->var, "input.realpower") == 0)
            pin = p->val;
        else if (strcmp(p->var, "ups.realpower") == 0)
            preal = p->val;
        else if (strcmp(p->var, "ups.power") == 0)
            pva = p->val;
        else if (strcmp(p->var, "ups.load") == 0)
            pload = u->load = p->val;
        else if (strcmp(p->var, "battery.runtime") == 0)
            u->runtime = p->val;
        else if (strcmp(p->var, "battery.charge") == 0)
            u->charge = p->val;
        else if (strcmp(p->var, "input.voltage") == 0)
            u->vin = p->val;
        else if (strcmp(p->var, "output.voltage") == 0)
            u->vout = p->val;
        else if (strcmp(p->var, "ups.realpower.nominal") == 0)
            pnom = p->val;
        if (strcmp(p->var, "driver.parameter.pollinterval") == 0)
            u->pollint = (int)p->val;
        else if (strcmp(p->var, "driver.parameter.pollfreq") == 0)
            u->pollfreq = (int)p->val;
        g_free(p->var);
        g_free(p);
    }

    /* A variable the UPS no longer reports (another device on the cable, or
     * a driver change) gets a gap too, so its legend doesn't go on showing
     * its last value.
     */
    if (r->err == NULL)
        gap_missing(r->ups, r->t);

    /* A failed reading marks a gap in each of the UPS's variables, and the
     * outage in its history file: a DOWN line each time, so the file shows
     * nutgraph was running and the UPS down (not nutgraph stopped).  The
     * UPS has been down since its last good reading, if there was one (maybe
     * before a restart); its red band starts there, or at the restart.
     */
    if (r->err != NULL)
        vlog(2, "%s: not answering (%.0f ms): %s", u->label,
             r->took / 1000.0, r->err);
    else
        vlog(2, "%s: read %u variables in %.0f ms", u->label,
             r->pairs != NULL ? r->pairs->len : 0, r->took / 1000.0);
    if (r->err != NULL) {
        gboolean exact = down_exact(r->err);

        gap_all(r->ups, r->t);
        if (u->down == 0)
            u->down = exact || u->last_ok == 0 ? r->t : u->last_ok;
        if (!span_open(u))
            span_down(u, r->t, exact);
        log_mark(u, r->t, "DOWN", r->err);
        u->etlast = 0;              /* no energy across an outage */
    } else {
        span_end(u, r->t);
        u->down = 0;
        u->last_ok = r->t;
    }
    default_ticks(r->ups);

    /* Its power for the energy log, from the best source it has, and the
     * energy since its last reading (if that counted, and both are the wall
     * or both its output).  A UPS that says 0 W, or no W, but some VA has a
     * load too small for its watt meter: its VA times the power factor.
     */
    if (r->err == NULL) {
        w = reading_w(u, pin, preal, pva, pload, pnom, &src);
        derive_wall(r->ups, r->t);
        if (src == 0) {
            u->etlast = 0;
        } else {
            if (u->etlast != 0 && (u->esrc == 'i') == (src == 'i') &&
                r->t > u->etlast)
                energy_add(u, u->etlast, r->t, u->elast, w, src);
            u->etlast = r->t;
            u->elast = w;
            u->esrc = src;
        }
    }
    pace(r->ups, r->t, r->err == NULL);

    t = (time_t)r->t;
    localtime_r(&t, &tm);
    strftime(when, sizeof(when), "%T", &tm);
    if (r->err != NULL) {
        const double *red = pal->alert;

        /* In red, or with alarm=false its name as ever and the rest in
         * dim red
         */
        fmt_since(since, sizeof(since), u->down);
        head = head_markup(u);
        if (u->nocrit)
            name = head;
        else {
            name = g_strdup_printf("<span foreground=\"#%02x%02x%02x\">%s"
                                   "</span>", (int)(red[0] * 255),
                                   (int)(red[1] * 255), (int)(red[2] * 255),
                                   head);
            g_free(head);
        }
        /* The alpha as a number: a %s argument would be escaped */
        text = g_markup_printf_escaped("<span foreground=\"#%02x%02x%02x\""
                                       " alpha=\"%d%%\">"
                                       "<small>not answering since %s"
                                       "</small></span>",
                                       (int)(red[0] * 255), (int)(red[1] * 255),
                                       (int)(red[2] * 255),
                                       u->nocrit ? 70 : 100, since);
    } else {
        char rate[32] = "";

        /* In auto, how often this UPS is read, or that it is learning */
        if (g_atomic_int_get(&interval) == 0 && u->learn_end > r->t)
            snprintf(rate, sizeof(rate), ", learning (%ds)",
                     (int)(u->learn_end - r->t));
        else if (g_atomic_int_get(&interval) == 0 && u->learn_end != 0)
            snprintf(rate, sizeof(rate), ", learning...");
        else if (g_atomic_int_get(&interval) == 0)
            snprintf(rate, sizeof(rate), ", every %ds", u->learned);
        name = head_markup(u);
        text = g_markup_printf_escaped("<small>read %s%s</small>", when,
                                       rate);
    }
    /* The last 30 days' energy and cost under it, once there is some */
    energy_text(r->ups, energy, sizeof(energy));
    if (*energy != '\0') {
        char *esc = g_markup_escape_text(energy, -1), *full;

        full = g_strconcat(text, "\n<small>", esc, "</small>", NULL);
        g_free(text);
        g_free(esc);
        text = full;
    }
    gtk_label_set_markup(GTK_LABEL(u->head), name);
    gtk_label_set_markup(GTK_LABEL(u->status), text);
    gtk_widget_show(u->status);
    g_idle_add(fit_sidebar, GINT_TO_POINTER(FALSE));

    /* The tooltip: the error, which can be long and would widen the sidebar,
     * or else which device it is, and what it draws itself and from where.
     */
    g_free(name);
    if (r->err != NULL)
        name = g_strdup(r->err);
    else if (u->idle > 0)
        name = g_strdup_printf("%s\nidle %gW (config)", u->ident, u->idle);
    else if (u->tidle != NULL)
        name = g_strdup_printf("%s\nidle %gW (%s)", u->ident, u->tidle->w,
                               u->tidle->src);
    else
        name = g_strdup(u->ident);
    if (*energy != '\0') {          /* its last line in words */
        char tip[160], *full;

        energy_tip(r->ups, tip, sizeof(tip));
        full = g_strconcat(name, "\n", tip, NULL);
        g_free(name);
        name = full;
    }
    gtk_widget_set_tooltip_text(u->head, name);
    gtk_widget_set_tooltip_text(u->status, name);
    g_free(name);
    g_free(text);
    g_ptr_array_free(r->pairs, TRUE);
    g_free(r->err);
    g_free(r->mfr);
    g_free(r->model);
    g_free(r->serial);
    g_free(r->location);
    g_free(r->status);
    g_free(r);
    gtk_widget_queue_draw(area);
    tick_plan();                    /* it may blink now, or no longer */
    return G_SOURCE_REMOVE;
}

/* The readers sleep in poll() until their next reading, and a byte in their
 * pipe wakes them: 'i' when an interval changed, so a shorter one takes
 * effect at once, 'd' when another reader found their upsd gone and 'u' when
 * back, to read at once if they don't know yet.  A pipe that is full has a
 * wake-up pending already.
 */
static void
wake_readers(void)
{
    int i;

    for (i = 0; i < nups; i++)
        if (write(upss[i].wake[1], "i", 1) < 0)
            ;                       /* full: one is pending already */
}

/* Reader i found its upsd gone, or back: the other readers of the same upsd
 * read at once, rather than at their own next reading.  Each acts only on
 * news it doesn't have yet (gone while it had it answering, or back while it
 * had it gone), so it reads once, and they don't wake each other over and
 * over.
 */
static void
wake_host(int i, gboolean gone)
{
    int j;

    for (j = 0; j < nups; j++)
        if (j != i && upss[j].port == upss[i].port &&
            strcmp(upss[j].host, upss[i].host) == 0 &&
            write(upss[j].wake[1], gone ? "d" : "u", 1) < 0)
            ;                       /* full: one is pending already */
}

/* A UPS's own interval in auto, waking the readers when it changes.
 */
static void
set_ival(struct ups *u, int secs)
{
    if (g_atomic_int_get(&u->ival) == secs)
        return;
    g_atomic_int_set(&u->ival, secs);
    vlog(3, "%s: now read every %ds", u->label, secs);
    wake_readers();
}

/* The microseconds between readings of a UPS: the interval, or in auto its
 * own.
 */
static gint64
period(int i)
{
    gint secs = g_atomic_int_get(&interval);

    if (secs == 0)
        secs = g_atomic_int_get(&upss[i].ival);
    if (secs < 1)
        secs = AUTO_FAST;
    return (gint64)secs * G_USEC_PER_SEC;
}

static gpointer
worker(gpointer data)
{
    int i = GPOINTER_TO_INT(data);
    struct ups *u = &upss[i];
    struct pollfd fds[2];
    gboolean down, gone, was_gone = FALSE, closed = FALSE;
    gboolean bad, was_bad = FALSE;
    gint64 next, now, bad_since = 0, gap;
    char buf[64];
    int k, n, got;

    next = g_get_monotonic_time();
    for (;;) {
        gint64 t0 = g_get_monotonic_time();
        struct reading *r = nut_read(i);

        r->took = g_get_monotonic_time() - t0;  /* for -vv */
        down = r->err != NULL;
        gone = r->unreachable;
        /* Not answering, or its driver still starting (WAIT, no values
         * yet): either may pass any moment
         */
        bad = down || (r->status != NULL && strstr(r->status, "WAIT") != NULL);
        /* Woken by the close, and it failed: upsd went away just now */
        if (closed && gone) {
            g_free(r->err);
            r->err = g_strdup(CLOSED_ERR);
        }
        closed = FALSE;
        g_idle_add(store, r);
        /* upsd gone or back: the other readers of it look at once.  Not
         * for an ERR from upsd, such as one driver not connected: the
         * others are fine then.
         */
        if (gone != was_gone)
            wake_host(i, gone);
        was_gone = gone;
        next += period(i);
        /* One that doesn't answer, or whose driver is starting, is asked
         * every FAST_EVERY seconds for its first FAST_FOR, when it most
         * likely comes back (a restart, a blip), then at least every
         * DOWN_EVERY: quick at the start, and no busier than that while it
         * stays off on purpose.
         */
        now = g_get_monotonic_time();
        if (bad && !was_bad)
            bad_since = now;
        was_bad = bad;
        if (bad) {
            gap = now - bad_since < (gint64)FAST_FOR * G_USEC_PER_SEC ?
                FAST_EVERY : DOWN_EVERY;
            if (next - now > gap * G_USEC_PER_SEC)
                next = now + gap * G_USEC_PER_SEC;
        }

        /* Sleep until the next reading.  Wake earlier when wake_readers()
         * says an interval changed (a shorter one then counts from now), or
         * when upsd closes the connection, as it does when it stops: then
         * read at once, so the UPS shows as not answering now, not at its
         * next reading.
         */
        while ((now = g_get_monotonic_time()) < next) {
            fds[0].fd = u->wake[0];
            fds[0].events = POLLIN;
            fds[0].revents = 0;
            n = 1;
            if (u->conn != NULL) {
                fds[1].fd = g_socket_get_fd(
                    g_socket_connection_get_socket(u->conn));
                fds[1].events = POLLIN;
                fds[1].revents = 0;
                n = 2;
            }
            if (poll(fds, n, (int)((next - now + 999) / 1000)) < 0 &&
                errno != EINTR)
                err(EX_OSERR, "poll");
            if (fds[0].revents != 0) {
                while ((got = (int)read(u->wake[0], buf, sizeof(buf))) > 0)
                    for (k = 0; k < got; k++)
                        if ((buf[k] == 'd' && !was_gone) ||
                            (buf[k] == 'u' && was_gone))
                            next = g_get_monotonic_time();
                if (next - g_get_monotonic_time() > period(i))
                    next = g_get_monotonic_time() + period(i);
            }
            if (n == 2 && fds[1].revents != 0) {
                vlog(2, "%s: %s", u->label, CLOSED_ERR);
                closed = TRUE;
                next = g_get_monotonic_time();
            }
        }
        if (next < g_get_monotonic_time())
            next = g_get_monotonic_time();
    }
    return NULL;
}

/* Drawing */

static double
nice_step(double range, int ticks)
{
    double raw, mag, f;

    raw = range / ticks;
    mag = pow(10, floor(log10(raw)));
    f = raw / mag;
    if (f < 1.5)
        f = 1;
    else if (f < 3)
        f = 2;
    else if (f < 7)
        f = 5;
    else
        f = 10;
    return f * mag;
}

/* The next round step up from step: 1 -> 2 -> 2.5 -> 5 -> 10 times a power
 * of ten.
 */
static double
next_step(double step)
{
    double mag, f;

    mag = pow(10, floor(log10(step) + 1e-9));
    f = step / mag;
    if (f < 1.5)
        return 2 * mag;
    if (f < 2.25)
        return 2.5 * mag;
    if (f < 3.5)
        return 5 * mag;
    return 10 * mag;
}

/* A value with as many decimals as the step it is on has, at most 3: 25 and
 * 2.5 and 0.25 need 0, 1 and 2.
 */
static void
fmt_value(char *buf, size_t len, double v, double step)
{
    double scaled = step;
    int digits = 0;

    while (digits < 3 && fabs(scaled - round(scaled)) > 1e-6 * scaled) {
        scaled *= 10;
        digits++;
    }
    snprintf(buf, len, "%.*f", digits, v);
}

/* The value of a series at time t: the reading at or just before t.
 */
static gboolean
value_at(const struct series *s, gint64 t, double *v)
{
    guint lo, hi, mid;

    if (s->t->len == 0 || g_array_index(s->t, gint64, 0) > t)
        return FALSE;
    lo = 0;
    hi = s->t->len - 1;
    while (lo < hi) {
        mid = (lo + hi + 1) / 2;
        if (g_array_index(s->t, gint64, mid) <= t)
            lo = mid;
        else
            hi = mid - 1;
    }
    if (isnan(g_array_index(s->v, double, lo)))
        return FALSE;               /* in a gap: the UPS was unreachable */

    *v = convert(s, g_array_index(s->v, double, lo));
    return TRUE;
}

/* The index of the first reading of a series at or after t (its length if
 * there is none): the readings before the time window are skipped by a
 * binary search, not walked, since a day of them can be tens of thousands.
 */
static guint
first_at(const struct series *s, gint64 t)
{
    guint lo = 0, hi = s->t->len, mid;

    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        if (g_array_index(s->t, gint64, mid) < t)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static gboolean
shown(const struct series *s)
{
    return gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(s->check));
}

/* Whether a UPS that hasn't been read yet gets a placeholder graph: when it
 * will have variables ticked once it answers (its saved ticks, or -v / the
 * default).
 */
static gboolean
placeholder(int u)
{
    char **want;

    if (upss[u].sections != NULL)
        return FALSE;               /* read at least once */

    want = !oflag && upss[u].ticked != NULL ? upss[u].ticked : preset;

    return want != NULL && want[0] != NULL;
}

/* The time span and the plot's left and right edges, shared by the panels.
 */
struct frame {
    double  left, right;
    double  t0, now;        /* seconds, with the fraction: smooth scrolling */
    gint64  hover_t;
};

/* A series of a UPS by its variable's name, or NULL if it has none.
 */
static struct series *
series_of(int ups, const char *var)
{
    struct series *s;
    guint i;

    for (i = 0; i < series->len; i++) {
        s = g_ptr_array_index(series, i);
        if (s->ups == ups && strcmp(s->var, var) == 0)
            return s;
    }
    return NULL;
}

/* A UPS's average power over the time window, in W at the wall, and its
 * uncertainty.  From input.realpower if the UPS reports it (the wall itself),
 * else ups.realpower (its output) times the overhead for the UPS's losses
 * (its own, or else the global one) plus the UPS's own draw (idle).  Where it
 * says 0 W but some VA, or has only VA (ups.power), the VA times the power
 * factor, an estimate (*est); else its load times ups.realpower.nominal, an
 * estimate too, the same way.  The average is weighted by time, between
 * readings next to each other; gaps (the UPS not answering, nutgraph not
 * running) are left out.  The uncertainty is the standard error of the
 * readings: readings at times that have nothing to do with the load average
 * out the moments between them.
 */
static gboolean
power(int ups, const struct frame *f, double *avg, double *err, gboolean *est)
{
    struct series *s, *nom = NULL, *va;
    double scale, add, v, w, x, prev = NAN, e = 0, cover = 0;
    double sum = 0, sumsq = 0;
    gint64 t, tprev = 0;
    guint j, k;
    int n = 0;

    scale = upss[ups].overhead > 0 ? upss[ups].overhead : overhead;
    add = idle_w(&upss[ups]);
    va = series_of(ups, "ups.power");
    *est = FALSE;
    if ((s = series_of(ups, "input.realpower")) != NULL) {
        scale = 1;
        add = 0;
        va = NULL;
    } else if ((s = series_of(ups, "ups.realpower")) != NULL) {
        ;                           /* VA where it says 0 W, below */
    } else if (va != NULL) {
        s = va;                     /* only VA: times the power factor */
        va = NULL;
        scale *= pf_of(&upss[ups]);
        *est = TRUE;
    } else {
        s = series_of(ups, "ups.load");
        nom = series_of(ups, "ups.realpower.nominal");
        if (s == NULL || nom == NULL || nom->v->len == 0 ||
            isnan(g_array_index(nom->v, double, nom->v->len - 1)))
            return FALSE;
        scale *= g_array_index(nom->v, double, nom->v->len - 1) / 100;
        *est = TRUE;
    }

    for (j = first_at(s, (gint64)floor(f->t0)); j < s->t->len; j++) {
        t = g_array_index(s->t, gint64, j);
        v = g_array_index(s->v, double, j);
        if (isnan(v)) {
            prev = NAN;
            continue;
        }
        if (v == 0 && va != NULL) {
            /* 0 W but some VA: a load too small for the watt meter */
            k = first_at(va, t);
            if (k < va->t->len && g_array_index(va->t, gint64, k) == t &&
                (x = g_array_index(va->v, double, k)) > 0) {
                v = x * pf_of(&upss[ups]);
                *est = TRUE;
            }
        }
        w = v * scale + add;
        if (!isnan(prev)) {
            e += (prev + w) / 2 * (double)(t - tprev);
            cover += (double)(t - tprev);
        }
        sum += w;
        sumsq += w * w;
        n++;
        prev = w;
        tprev = t;
    }
    if (n == 0)
        return FALSE;

    *avg = cover > 0 ? e / cover : sum / n;
    *err = n > 1 ? sqrt(fmax(sumsq / n - (sum / n) * (sum / n), 0) / (n - 1)) :
        0;
    return TRUE;
}

/* The switch before a UPS's name in the graphs: a small triangle at x, y,
 * pointing right while its graph is folded away, down while it shows.
 */
static void
fold_switch(cairo_t *cr, double x, double y, gboolean folded)
{
    cairo_new_path(cr);
    if (folded) {
        cairo_move_to(cr, x - 2.5, y - 4.5);
        cairo_line_to(cr, x + 2.5, y);
        cairo_line_to(cr, x - 2.5, y + 4.5);
    } else {
        cairo_move_to(cr, x - 4.5, y - 2.5);
        cairo_line_to(cr, x + 4.5, y - 2.5);
        cairo_line_to(cr, x, y + 2.5);
    }
    cairo_close_path(cr);
    cairo_fill(cr);
}

/* Whether a word is in ups.status ("OL CHRG", "OB DISCHRG LB", ...).
 */
static gboolean
has_word(const char *status, const char *word)
{
    size_t n = strlen(word);
    const char *p;

    for (p = status; p != NULL && (p = strstr(p, word)) != NULL; p += n)
        if ((p == status || p[-1] == ' ') && (p[n] == '\0' || p[n] == ' '))
            return TRUE;
    return FALSE;
}

/* What a UPS's last reading says, for the middle of its title line: its
 * status in words, with its battery's charge while it is on battery or
 * charging ("ON BATTERY 87%", "charging 94%, online"), its voltage (the
 * line's on mains, its own output's on battery), its load (a bare number,
 * for st_label() to name) and its runtime; *bt stays empty.  Critical
 * (*crit) is what needs looking at now: on battery, low battery, shutting
 * down, overload, output off, replace battery; notable (*note) is what it is
 * doing besides plain online: charging, AVR, bypass, calibrating, put before
 * "online".  FALSE if it says nothing.
 */
static gboolean
status_parts(const struct ups *u, char *st, char *vt, char *ld, char *rt,
             char *bt, size_t len, gboolean *crit, gboolean *note)
{
    const char *s = u->state;
    double v;
    int m;

    *crit = *note = FALSE;
    *st = *vt = *ld = *rt = *bt = '\0';
    if (s == NULL || *s == '\0')
        return FALSE;
    *crit = TRUE;
    if (has_word(s, "FSD"))
        snprintf(st, len, "SHUTTING DOWN");
    else if (has_word(s, "OB") && has_word(s, "LB"))
        snprintf(st, len, "LOW BATTERY");
    else if (has_word(s, "OB"))
        snprintf(st, len, "ON BATTERY");
    else if (has_word(s, "OVER"))
        snprintf(st, len, "OVERLOAD");
    else if (has_word(s, "OFF"))
        snprintf(st, len, "OUTPUT OFF");
    else if (has_word(s, "RB"))
        snprintf(st, len, "REPLACE BATTERY");
    else {
        /* What it does besides first, so that "online" lines up */
        *crit = FALSE;
        if (has_word(s, "CHRG") && !isnan(u->charge))
            snprintf(st, len, "charging %.0f%%, ", u->charge);
        else if (has_word(s, "CHRG"))
            g_strlcat(st, "charging, ", len);
        if (has_word(s, "BOOST"))
            g_strlcat(st, "AVR boost, ", len);
        if (has_word(s, "TRIM"))
            g_strlcat(st, "AVR trim, ", len);
        if (has_word(s, "BYPASS"))
            g_strlcat(st, "bypass, ", len);
        if (has_word(s, "CAL"))
            g_strlcat(st, "calibrating, ", len);
        *note = *st != '\0';
        if (*note)
            strcpy(st + strlen(st) - 2, " ");   /* no comma before online */
        g_strlcat(st, has_word(s, "OL") ? "online" : s, len);
    }
    v = has_word(s, "OB") ? u->vout : u->vin;
    if (!isnan(v) && v > 0)
        snprintf(vt, len, "%.0fV", v);
    if (!isnan(u->load))
        snprintf(ld, len, "%.0f%%", u->load);
    if (!isnan(u->runtime)) {
        m = (int)(u->runtime / 60 + 0.5);
        if (m == 0 && u->runtime > 0)
            snprintf(rt, len, "<1min");
        else
            snprintf(rt, len, "%dmin", m);
    }
    if (*crit && has_word(s, "OB") && !isnan(u->charge)) {
        snprintf(bt, len, " %.0f%%", u->charge);
        g_strlcat(st, bt, len);     /* ON BATTERY 87%: what is left */
        *bt = '\0';
    }
    return TRUE;
}

/* Whether a UPS's status is critical, for the blink.
 */
static gboolean
status_crit(const struct ups *u)
{
    char st[64], vt[64], ld[64], rt[64], bt[64];
    gboolean crit, note;

    return status_parts(u, st, vt, ld, rt, bt, sizeof(ld), &crit, &note) &&
        crit;
}

/* A power line's figures, each in a column of its own, so that they line up
 * from one UPS to the next: the average with its error ("≈ " first for an
 * estimate), kWh a day, and with cost what that comes to a day and a month.
 */
struct pline {
    gboolean    ok;
    gboolean    rtt;            /* round trips, in the rtt columns */
    int         n;              /* columns: 2, or 4 with cost */
    char        col[4][48];
};

static struct pline plines[MAXUPS + 1];     /* each UPS's, then the total */
static double       colw[4], colsep;        /* the columns' widths, " · " */
static double       rttw[4];                /* and the round-trip lines' */

/* The column widths a line lines up with: power lines with each other,
 * round-trip lines with each other
 */
static const double *
pl_widths(const struct pline *pl)
{
    return pl->rtt ? rttw : colw;
}

/* A span of minutes as the Range field shows it: "30min", "1h", "2d".
 */
static void
span_text(char *buf, size_t len, int mins)
{
    if (mins < 60 || (mins <= 24 * 60 && mins % 60 != 0))
        snprintf(buf, len, "%dmin", mins);
    else if (mins <= 24 * 60 || mins % (24 * 60) != 0)
        snprintf(buf, len, "%dh", mins / 60);
    else
        snprintf(buf, len, "%dd", mins / (24 * 60));
}

/* A power line's columns: the average with its error, kWh a day, and with
 * kwh_price= its cost a day and a month.  span, if not NULL, names the window
 * the average is over ("avg 1h = ..."), for the total's line.
 */
static void
power_cols(struct pline *pl, double avg, double err, gboolean est,
           const char *span)
{
    const char *cur = currency != NULL ? currency : "$";
    double kwh = avg * 24 / 1000;

    pl->ok = TRUE;
    pl->rtt = FALSE;
    /* Between the label and the value: = when measured, the roughly sign
     * when an estimate, as for the 30 days
     */
    if (span != NULL)
        snprintf(pl->col[0], sizeof(pl->col[0]),
                 "avg %s %s %.0fW \302\261 %.0f", span,
                 est ? "\342\211\210" : "=", avg, fmax(err, 1));
    else
        snprintf(pl->col[0], sizeof(pl->col[0]), "avg %s%.0fW \302\261 %.0f",
                 est ? "\342\211\210 " : "", avg, fmax(err, 1));
    snprintf(pl->col[1], sizeof(pl->col[1]), "%.1f kWh/day", kwh);
    pl->n = 2;
    if (cost > 0) {
        snprintf(pl->col[2], sizeof(pl->col[2]), "%s%.2f/day", cur,
                 kwh * cost);
        snprintf(pl->col[3], sizeof(pl->col[3]), "%s%.2f/month", cur,
                 kwh * cost * 30.4);
        pl->n = 4;
    }
}

/* A round trip in ms as the title line shows it: finer when it is small, so
 * gw's 0.11 ms doesn't read as 0.1.
 */
static void
fmt_ms(char *buf, size_t len, double ms)
{
    snprintf(buf, len, ms < 1 ? "%.2f ms" : ms < 100 ? "%.1f ms" : "%.0f ms",
             ms);
}

/* A device that reports round trips instead of power (nutbridge's ping and
 * dns types): over the time window, the average of its *.rtt.avg, the most
 * of its *.rtt.max, and the average of its *.loss (NAN without one).  FALSE
 * if it has no *.rtt.avg readings in the window.
 */
static gboolean
round_trips(int ups, const struct frame *f, double *avg, double *max,
            double *loss)
{
    struct series *s;
    double sum[3] = { 0, 0, 0 }, v;
    int n[3] = { 0, 0, 0 }, k;
    guint i, j;

    *max = NAN;
    for (i = 0; i < series->len; i++) {
        s = g_ptr_array_index(series, i);
        if (s->ups != ups)
            continue;
        if (g_str_has_suffix(s->var, ".rtt.avg"))
            k = 0;
        else if (g_str_has_suffix(s->var, ".rtt.max"))
            k = 1;
        else if (g_str_has_suffix(s->var, ".loss"))
            k = 2;
        else
            continue;
        for (j = first_at(s, (gint64)floor(f->t0)); j < s->t->len; j++) {
            v = g_array_index(s->v, double, j);
            if (isnan(v))
                continue;
            if (k == 1)
                *max = isnan(*max) ? v : fmax(*max, v);
            sum[k] += v;
            n[k]++;
        }
    }
    if (n[0] == 0)
        return FALSE;
    *avg = sum[0] / n[0];
    if (n[1] == 0)
        *max = NAN;
    *loss = n[2] > 0 ? sum[2] / n[2] : NAN;
    return TRUE;
}

/* A round-trip line's columns, where a UPS has its power: the average round
 * trip over the window, the slowest, and the loss.
 */
static void
rtt_cols(struct pline *pl, double avg, double max, double loss)
{
    char ms[24];

    pl->ok = TRUE;
    pl->rtt = TRUE;
    fmt_ms(ms, sizeof(ms), avg);
    snprintf(pl->col[0], sizeof(pl->col[0]), "avg %s", ms);
    pl->n = 1;
    if (!isnan(max)) {
        fmt_ms(ms, sizeof(ms), max);
        snprintf(pl->col[pl->n++], sizeof(pl->col[0]), "max %s", ms);
    }
    if (!isnan(loss))
        snprintf(pl->col[pl->n++], sizeof(pl->col[0]), "loss %.1f%%", loss);
}

/* The totals line's window half as a table, for its tooltip: each UPS in
 * the total with its average power, kWh a day and with kwh_price= what that
 * costs a day and a month, then the total.
 */
static void
power_tip(double sum, gboolean anyest)
{
    struct trow rows[MAXUPS + 1], *r;
    const char *cur = currency != NULL ? currency : "$";
    char title[40], words[24];
    double w, kwh;
    gboolean est;
    int u, pass, nr = 0, rule = 0, nc = cost > 0 ? 5 : 3;

    for (pass = 0; pass < 2; pass++) {
        for (u = 0; u < (pass == 1 ? 1 : nups); u++) {
            if (pass == 1) {
                w = sum;
                est = anyest;
            } else if (upss[u].nototal || !pw_ok[u])
                continue;
            else {
                w = pw_avg[u];
                est = pw_est[u];
            }
            kwh = w * 24 / 1000;
            r = &rows[nr++];
            memset(r, 0, sizeof(*r));
            if (pass == 1) {
                rule = nr - 1;
                snprintf(r->c[0], sizeof(r->c[0]), "Total");
            } else
                snprintf(r->c[0], sizeof(r->c[0]), "%s", upss[u].label);
            snprintf(r->c[1], sizeof(r->c[1]), "%s%.0f",
                     est ? "\342\211\210" : "", w);
            snprintf(r->c[2], sizeof(r->c[2]), "%.1f", kwh);
            if (cost > 0) {
                snprintf(r->c[3], sizeof(r->c[3]), "%s%.2f", cur, kwh * cost);
                snprintf(r->c[4], sizeof(r->c[4]), "%s%.2f", cur,
                         kwh * cost * 30.4);
            }
        }
    }
    span_words(words, sizeof(words), window);
    snprintf(title, sizeof(title), "Last %s", words);
    g_free(tip_text[1]);
    tip_text[1] = table_markup(title, (const char *[]){ "UPS", "AVG W",
                               "KWH/DAY", "COST/DAY", "COST/MONTH" }, rows,
                               nr, nc, rule, NULL);
}

/* Every UPS's power line for this frame, and the total's (plines[MAXUPS]) if
 * two or more that count in it have one, and the columns' widths over all of
 * them: the total's in bold.  How many UPSes in the total have one.
 */
static int
power_layout(cairo_t *cr, const struct frame *f)
{
    cairo_text_extents_t te;
    double avg, err, sum = 0, sq = 0;
    gboolean est, anyest = FALSE;
    int u, i, n = 0;

    memset(colw, 0, sizeof(colw));
    memset(rttw, 0, sizeof(rttw));
    plines[MAXUPS].ok = FALSE;
    cairo_select_font_face(cr, "DejaVu Sans", CAIRO_FONT_SLANT_NORMAL,
                           CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 11);
    cairo_text_extents(cr, "  \302\267  ", &te);
    colsep = te.x_advance;
    for (u = 0; u < nups; u++) {
        double max, loss;

        plines[u].ok = pw_ok[u] = FALSE;
        if (!power(u, f, &avg, &err, &est)) {
            /* No power, but round trips: those in its place, not in the
             * totals
             */
            if (round_trips(u, f, &avg, &max, &loss)) {
                rtt_cols(&plines[u], avg, max, loss);
                for (i = 0; i < plines[u].n; i++) {
                    cairo_text_extents(cr, plines[u].col[i], &te);
                    rttw[i] = fmax(rttw[i], te.x_advance);
                }
            }
            continue;
        }
        pw_ok[u] = TRUE;
        pw_avg[u] = avg;
        pw_est[u] = est;
        power_cols(&plines[u], avg, err, est, NULL);
        for (i = 0; i < plines[u].n; i++) {
            cairo_text_extents(cr, plines[u].col[i], &te);
            colw[i] = fmax(colw[i], te.x_advance);
        }
        if (upss[u].nototal)
            continue;               /* its own line, but not in the sum */
        sum += avg;
        sq += err * err;
        anyest = anyest || est;
        n++;
    }
    if (n >= 2) {
        char span[16];

        span_text(span, sizeof(span), window);
        power_cols(&plines[MAXUPS], sum, sqrt(sq), anyest, span);
        power_tip(sum, anyest);
        cairo_select_font_face(cr, "DejaVu Sans", CAIRO_FONT_SLANT_NORMAL,
                               CAIRO_FONT_WEIGHT_BOLD);
        for (i = 0; i < plines[MAXUPS].n; i++) {
            cairo_text_extents(cr, plines[MAXUPS].col[i], &te);
            colw[i] = fmax(colw[i], te.x_advance);
        }
        cairo_select_font_face(cr, "DejaVu Sans", CAIRO_FONT_SLANT_NORMAL,
                               CAIRO_FONT_WEIGHT_NORMAL);
    }
    return n;
}

/* A graph drawn from y0 to y1, for the pointer's time over it.
 */
static void
panel_seen(double y0, double y1)
{
    if (npanel_y < MAXPANELS) {
        panel_y[npanel_y][0] = y0;
        panel_y[npanel_y][1] = y1;
        npanel_y++;
    }
}

/* A span of minutes in words: "30 minutes", "1 hour", "2 days".
 */
static void
span_words(char *buf, size_t len, int mins)
{
    int n;
    const char *unit;

    if (mins < 60 || (mins <= 24 * 60 && mins % 60 != 0)) {
        n = mins;
        unit = "minute";
    } else if (mins <= 24 * 60 || mins % (24 * 60) != 0) {
        n = mins / 60;
        unit = "hour";
    } else {
        n = mins / (24 * 60);
        unit = "day";
    }
    snprintf(buf, len, "%d %s%s", n, unit, n == 1 ? "" : "s");
}


/* Draw a power line at y in the current font and color, each figure at the
 * right of its column, the last column at the right edge; left out if it
 * would run into what is already on the line (up to endx).  Where it starts,
 * or -1 if it was left out.
 */
static double
draw_pline(cairo_t *cr, const struct frame *f, const struct pline *pl,
           double y, double endx)
{
    cairo_text_extents_t te;
    const double *w = pl_widths(pl);
    double x, x0;
    int i;

    if (!pl->ok)
        return -1;
    x = f->right - colsep * (pl->n - 1);
    for (i = 0; i < pl->n; i++)
        x -= w[i];
    if (x < endx + 24)
        return -1;                  /* no room: leave it out */
    x0 = x;
    for (i = 0; i < pl->n; i++) {
        if (i > 0) {
            cairo_move_to(cr, x, y);
            cairo_show_text(cr, "  \302\267  ");
            x += colsep;
        }
        cairo_text_extents(cr, pl->col[i], &te);
        cairo_move_to(cr, x + w[i] - te.x_advance, y);
        cairo_show_text(cr, pl->col[i]);
        x += w[i];
    }
    return x0;
}

/* The statuses' columns, the same on every title line: the status, the
 * voltage, the load, the runtime, the battery, at stx, as wide as stw[],
 * stn of them dropped (voltage, load, battery, runtime in that order) where
 * the lines are short; stn 5 for none shown.
 */
static double       stw[5], stsep, stgap, stx;   /* " \302\267 ", " " */
static int          stn;

/* Whether column i (0 status, 1 voltage, 2 load, 3 runtime, 4 battery) shows
 * with drop columns dropped.
 */
static gboolean
st_shows(int i, int drop)
{
    return i == 0 || (i == 1 && drop < 1) || (i == 2 && drop < 2) ||
        (i == 3 && drop < 4) || (i == 4 && drop < 3);
}

/* The name that goes before column i's number, at the left of its column:
 * "load", "battery", or none.
 */
static const char *
st_label(int i)
{
    return i == 2 ? "load " : i == 4 ? "battery " : NULL;
}

/* Lay the statuses out for this frame: their columns' widths over every
 * UPS that answers (each in its own weight, so a critical one in bold fits
 * too, and the columns stay tight otherwise), and where the block starts:
 * centered between the longest name and model and the power figures,
 * dropping columns until it fits there.
 */
static void
status_layout(cairo_t *cr, const struct frame *f)
{
    char p[5][64], *model, *sl;
    double endx[MAXUPS], costx, lo = f->left, hi = f->right, w, x;
    gboolean crit, note, any = FALSE, anycrit = FALSE;
    cairo_text_extents_t te;
    int u, i, drop;

    memset(stw, 0, sizeof(stw));
    stn = 5;
    for (u = 0; u < nups; u++) {
        endx[u] = -1;
        if (upss[u].down != 0 ||
            !status_parts(&upss[u], p[0], p[1], p[2], p[3], p[4],
                          sizeof(p[0]), &crit, &note))
            continue;
        /* In its own weight: the columns widen for a critical one in bold,
         * and stay tight otherwise (alarm=false: never bold)
         */
        crit = crit && !upss[u].nocrit;
        anycrit = anycrit || crit;
        cairo_select_font_face(cr, "DejaVu Sans", CAIRO_FONT_SLANT_NORMAL,
                               crit ? CAIRO_FONT_WEIGHT_BOLD :
                               CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, 11);
        for (i = 0; i < 5; i++) {
            double lw = 0;

            if (st_label(i) != NULL) {
                if (p[i][0] == '\0')
                    continue;
                cairo_text_extents(cr, st_label(i), &te);
                lw = te.x_advance;  /* as wide as the widest load, no wider */
            }
            cairo_text_extents(cr, p[i], &te);
            stw[i] = fmax(stw[i], lw + te.x_advance);
        }
        /* Where its name and model end, as its title draws them */
        cairo_select_font_face(cr, "DejaVu Sans", CAIRO_FONT_SLANT_NORMAL,
                               CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_font_size(cr, 12.5);
        cairo_text_extents(cr, upss[u].label, &te);
        endx[u] = f->left + te.x_advance;
        if (upss[u].ident != NULL) {
            model = g_strdup(upss[u].ident);
            if ((sl = strstr(model, " / ")) != NULL)
                *sl = '\0';
            cairo_select_font_face(cr, "DejaVu Sans", CAIRO_FONT_SLANT_NORMAL,
                                   CAIRO_FONT_WEIGHT_NORMAL);
            cairo_set_font_size(cr, 11);
            cairo_text_extents(cr, "   ", &te);
            endx[u] += te.x_advance;
            cairo_text_extents(cr, model, &te);
            endx[u] += te.x_advance;
            g_free(model);
        }
        costx = f->right;
        if (plines[u].ok) {
            costx -= colsep * (plines[u].n - 1);
            for (i = 0; i < plines[u].n; i++)
                costx -= pl_widths(&plines[u])[i];
        }
        lo = any ? fmax(lo, endx[u] + 24) : endx[u] + 24;
        hi = any ? fmin(hi, costx - 24) : costx - 24;
        any = TRUE;
    }
    if (!any)
        return;
    cairo_select_font_face(cr, "DejaVu Sans", CAIRO_FONT_SLANT_NORMAL,
                           anycrit ? CAIRO_FONT_WEIGHT_BOLD :
                           CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 11);
    cairo_text_extents(cr, "  \302\267  ", &te);
    stsep = te.x_advance;
    cairo_text_extents(cr, " ", &te);
    stgap = te.x_advance;           /* the volts right after the status */
    for (drop = 0; drop < 5; drop++) {
        w = stw[0];
        for (i = 1; i < 5; i++)
            if (st_shows(i, drop) && stw[i] > 0)
                w += (i == 1 ? stgap : stsep) + stw[i];
        x = (lo + hi - w) / 2;      /* centered in the room the lines leave */
        if (x >= lo) {
            stx = x;
            stn = drop;
            return;
        }
    }
}

/* Draw a UPS's status at y in its columns, in the current color: each part
 * at the right of its column, against the dot after it, and a number's name
 * ("load", "battery") at the left of its column.
 */
static void
draw_status(cairo_t *cr, const struct ups *u, double y)
{
    char p[5][64], *sl;
    const char *base;
    gboolean crit, note;
    cairo_text_extents_t te;
    cairo_pattern_t *pat;
    double x = stx, dot;
    int i;

    if (stn >= 5 || !status_parts(u, p[0], p[1], p[2], p[3], p[4],
                                  sizeof(p[0]), &crit, &note))
        return;
    cairo_text_extents(cr, "  \302\267  ", &te);
    dot = (stsep - te.x_advance) / 2;   /* a normal dot in a bold one's room */
    cairo_text_extents(cr, p[0], &te);
    cairo_move_to(cr, x + stw[0] - te.x_advance, y);
    base = has_word(u->state, "OL") ? "online" : u->state;
    if (note && strlen(p[0]) > strlen(base)) {
        /* What it does besides, before its "online": charging in dim red,
         * as the battery isn't full yet; the rest in the line's color
         */
        sl = p[0] + strlen(p[0]) - strlen(base) - 1;   /* the space */
        pat = cairo_pattern_reference(cairo_get_source(cr));
        *sl = '\0';
        if (strstr(p[0], "charging") != NULL)
            cairo_set_source_rgba(cr, pal->alert[0], pal->alert[1],
                                  pal->alert[2], 0.7);
        cairo_show_text(cr, p[0]);
        cairo_set_source(cr, pat);
        cairo_pattern_destroy(pat);
        *sl = ' ';
        cairo_show_text(cr, sl);
    } else {
        cairo_show_text(cr, p[0]);   /* at the right of its column too */
    }
    x += stw[0];
    for (i = 1; i < 5; i++) {
        double sep = i == 1 ? stgap : stsep;    /* no dot before the volts */

        if (!st_shows(i, stn) || stw[i] == 0)
            continue;
        if (p[i][0] != '\0') {
            if (i > 1) {
                cairo_move_to(cr, x + dot, y);
                cairo_show_text(cr, "  \302\267  ");
            }
            if (st_label(i) != NULL) {
                cairo_move_to(cr, x + sep, y);
                cairo_show_text(cr, st_label(i));
            }
            cairo_text_extents(cr, p[i], &te);
            cairo_move_to(cr, x + sep + stw[i] - te.x_advance, y);
            cairo_show_text(cr, p[i]);
        }
        x += sep + stw[i];
    }
}

/* A UPS's outages as bands across a panel, behind its lines: light red where
 * the UPS didn't answer (a fact: nutgraph was looking), hatched grey where
 * nutgraph wasn't running (unknown: nobody was).  They fill bandpct
 * percent of the panel's height, centered ("bands" in the config, 10 to
 * 100).  The hatching is anchored to the time axis, so it moves along with
 * its band.
 */
static void
draw_bands(cairo_t *cr, const struct frame *f, int ups, double py, double ph)
{
    struct span *sp;
    double x0, x1, top, bottom, scale, phase, hx;
    guint i;

    if (upss[ups].spans == NULL)
        return;
    top = py + ph * (100 - bandpct) / 200.0;
    bottom = py + ph - ph * (100 - bandpct) / 200.0;
    scale = (f->right - f->left) / (double)(f->now - f->t0);
    phase = fmod(f->left - (double)f->t0 * scale, HATCH);
    if (phase < 0)
        phase += HATCH;
    for (i = 0; i < upss[ups].spans->len; i++) {
        sp = &g_array_index(upss[ups].spans, struct span, i);
        if ((sp->to != 0 && sp->to < f->t0) || sp->from > f->now)
            continue;
        x0 = f->left + (double)(MAX(sp->from, f->t0) - f->t0) /
            (f->now - f->t0) * (f->right - f->left);
        x1 = f->left + (double)((sp->to != 0 ? sp->to : f->now) - f->t0) /
            (f->now - f->t0) * (f->right - f->left);
        cairo_rectangle(cr, round(x0), round(top), MAX(round(x1) - round(x0), 1),
                        round(bottom) - round(top));
        if (sp->kind == SPAN_DOWN) {
            rgba(cr, pal->down);
            cairo_fill(cr);
            continue;
        }

        /* Not running: a faint tint, and lines at 45 degrees over it */
        rgba(cr, pal->off);
        cairo_fill_preserve(cr);
        cairo_save(cr);
        cairo_clip(cr);
        rgba(cr, pal->hatch);
        cairo_set_line_width(cr, 1);
        hx = phase + floor((x0 - (bottom - top) - phase) / HATCH) * HATCH;
        for (; hx <= x1; hx += HATCH) {
            cairo_move_to(cr, hx, bottom);
            cairo_line_to(cr, hx + (bottom - top), top);
        }
        cairo_stroke(cr);
        cairo_restore(cr);
    }
}

/* A length of time, roughly: 45 s, 17 min, 4 h 11 min, 2 d 3 h.
 */
static void
fmt_length(char *buf, size_t len, gint64 secs)
{
    if (secs < 60)
        snprintf(buf, len, "%d s", (int)secs);
    else if (secs < 3600)
        snprintf(buf, len, "%d min", (int)(secs / 60));
    else if (secs < 86400)
        snprintf(buf, len, "%d h %d min", (int)(secs / 3600),
                 (int)(secs % 3600 / 60));
    else
        snprintf(buf, len, "%d d %d h", (int)(secs / 86400),
                 (int)(secs % 86400 / 3600));
}

/* The pointer over an outage of a UPS: what it was, from when to when and
 * how long, in a box next to the pointer, halfway down the UPS's graph.
 */
static void
draw_span_info(cairo_t *cr, const struct frame *f, int ups, double top,
               double bottom)
{
    struct span *sp = NULL;
    cairo_text_extents_t te;
    char from[32], to[32], length[32], msg[128];
    gint64 end;
    double x;
    guint i;

    if (upss[ups].spans == NULL || !hover_on)
        return;
    for (i = 0; i < upss[ups].spans->len; i++) {
        sp = &g_array_index(upss[ups].spans, struct span, i);
        end = sp->to != 0 ? sp->to : (gint64)f->now;
        if (f->hover_t >= sp->from && f->hover_t <= end)
            break;
        sp = NULL;
    }
    if (sp == NULL)
        return;

    fmt_since(from, sizeof(from), sp->from);
    fmt_length(length, sizeof(length), end - sp->from);
    if (sp->to == 0) {
        snprintf(msg, sizeof(msg), "not answering since %s, %s", from, length);
    } else {
        fmt_since(to, sizeof(to), sp->to);
        snprintf(msg, sizeof(msg), "%s %s to %s, %s", sp->kind == SPAN_DOWN ?
                 "not answering" : "nutgraph not running", from, to, length);
    }

    cairo_text_extents(cr, msg, &te);
    x = hover_x + 8;
    if (x + te.x_advance + 6 > f->right)
        x = hover_x - 8 - te.x_advance;    /* no room right of the pointer */
    cairo_set_source_rgba(cr, pal->bg[0], pal->bg[1], pal->bg[2], 0.92);
    cairo_rectangle(cr, x - 4, (top + bottom) / 2 - 12, te.x_advance + 8, 17);
    cairo_fill(cr);
    if (sp->kind == SPAN_DOWN)
        rgb(cr, pal->alert);
    else
        rgb(cr, pal->dim);
    cairo_move_to(cr, x, (top + bottom) / 2);
    cairo_show_text(cr, msg);
}

/* A pixel column of a series: the readings in it, or a gap (cnt 0), and
 * whether one of them is above the panel's range (pinned to its top).
 */
struct column {
    double  x;
    double  yfirst, ylast, ymin, ymax;
    int     cnt;
    gboolean spike;
};

/* The k-th smallest of a[0..n-1] (from 0), reordering a: Hoare's selection,
 * linear on the average, where sorting a week of readings would not be.
 */
static double
kth_smallest(double *a, int n, int k)
{
    double pivot, tmp;
    int lo = 0, hi = n - 1, i, j;

    while (lo < hi) {
        pivot = a[(lo + hi) / 2];
        i = lo;
        j = hi;
        while (i <= j) {
            while (a[i] < pivot)
                i++;
            while (a[j] > pivot)
                j--;
            if (i <= j) {
                tmp = a[i];
                a[i++] = a[j];
                a[j--] = tmp;
            }
        }
        if (k <= j)
            hi = j;
        else if (k >= i)
            lo = i;
        else
            break;
    }
    return a[k];
}

/* A small triangle at the top of the panel over each column with a reading
 * above the range.
 */
static void
mark_spikes(cairo_t *cr, const GArray *cols, double py)
{
    const struct column *c;
    guint j;

    for (j = 0; j < cols->len; j++) {
        c = &g_array_index(cols, struct column, j);
        if (c->cnt == 0 || !c->spike)
            continue;
        cairo_move_to(cr, c->x - 3, py + 6);
        cairo_line_to(cr, c->x + 3, py + 6);
        cairo_line_to(cr, c->x, py + 1);
        cairo_close_path(cr);
        cairo_fill(cr);
    }
}

/* Whether the readings next to column k are at least DOT_GAP pixels away
 * (a gap or the end counts as far): then a line alone wouldn't show where
 * the reading is, or a lone one between gaps wouldn't show at all.
 */
static gboolean
alone(const GArray *cols, guint k)
{
    const struct column *c, *prev, *next;

    c = &g_array_index(cols, struct column, k);
    prev = k > 0 ? c - 1 : NULL;
    next = k + 1 < cols->len ? c + 1 : NULL;
    if (prev != NULL && prev->cnt > 0 && c->x - prev->x < DOT_GAP)
        return FALSE;
    if (next != NULL && next->cnt > 0 && next->x - c->x < DOT_GAP)
        return FALSE;
    return TRUE;
}

/* Whether column k is a reading with no reading next to it, only gaps or
 * the ends.
 */
static gboolean
lone(const GArray *cols, guint k)
{
    const struct column *c = &g_array_index(cols, struct column, k);

    return (k == 0 || (c - 1)->cnt == 0) &&
        (k + 1 == cols->len || (c + 1)->cnt == 0);
}

/* Whether a series' readings show as dots, for Auto: while they are DOT_OUT
 * pixels apart or more on the average, and from steps back to dots only once
 * they are DOT_IN apart.  The average moves smoothly as the window or the
 * time axis moves; the two thresholds keep a graph near the line from
 * flipping between the two every second.
 */
static gboolean
sparse(const GArray *cols, gboolean dotted)
{
    const struct column *c, *first = NULL, *last = NULL;
    double span = 0;
    guint j;
    int pairs = 0, n = 0;

    /* The pixels from the first reading to the last of each run between
     * gaps, and the gaps between readings in them
     */
    for (j = 0; j <= cols->len; j++) {
        c = j < cols->len ? &g_array_index(cols, struct column, j) : NULL;
        if (c != NULL && c->cnt > 0) {
            if (first == NULL)
                first = c;
            last = c;
            n += c->cnt;
            continue;
        }
        if (n > 1) {
            span += last->x - first->x;
            pairs += n - 1;
        }
        first = NULL;
        n = 0;
    }
    if (pairs == 0)
        return TRUE;
    return span / pairs >= (dotted ? DOT_OUT : DOT_IN);
}

/* One series in a panel, in the style chosen: lines from reading to
 * reading (with a dot on each reading that is DOT_GAP pixels or more from
 * the next), steps that hold each reading until the next (a dot on one alone
 * between gaps), or dots alone.
 * Auto picks dots while the readings are a pixel or more apart, then steps.
 * More readings than pixels (a long window): the readings that fall in the
 * same pixel column become one vertical stroke from their lowest to their
 * highest, so the path stays as long as the plot is wide and the spikes
 * still show.
 */
static void
plot(cairo_t *cr, const struct frame *f, struct series *s, double py,
     double ph, double lo, double hi)
{
    struct column *c, *prev = NULL, nc;
    GArray *cols;
    double x, y, ycap = py + 8;
    gboolean spike;
    gint64 t;
    guint j;
    int n = 0, st;

    /* The readings in the window (and the one before, for the line in from
     * the left edge), by pixel column
     */
    cols = g_array_new(FALSE, FALSE, sizeof(struct column));
    j = first_at(s, (gint64)floor(f->t0));
    for (j = j > 0 ? j - 1 : 0; j < s->t->len; j++) {
        t = g_array_index(s->t, gint64, j);
        c = cols->len > 0 ?
            &g_array_index(cols, struct column, cols->len - 1) : NULL;
        if (isnan(g_array_index(s->v, double, j))) {
            if (c != NULL && c->cnt > 0) {
                memset(&nc, 0, sizeof(nc));
                g_array_append_val(cols, nc);
            }
            continue;
        }
        x = f->left + (double)(t - f->t0) / (f->now - f->t0) *
            (f->right - f->left);
        y = py + ph - 10 - (convert(s, g_array_index(s->v, double, j)) - lo) /
            (hi - lo) * (ph - 24);
        /* Above the range (a spike in a clipped panel): pinned just above
         * the top grid line, and marked
         */
        spike = y < ycap;
        if (spike)
            y = ycap;
        if (c != NULL && c->cnt > 0 && (int)floor(x) == (int)floor(c->x)) {
            c->ymin = MIN(c->ymin, y);
            c->ymax = MAX(c->ymax, y);
            c->ylast = y;
            c->cnt++;
            c->spike = c->spike || spike;
            continue;
        }
        nc.x = x;
        nc.yfirst = nc.ylast = nc.ymin = nc.ymax = y;
        nc.cnt = 1;
        nc.spike = spike;
        g_array_append_val(cols, nc);
    }

    /* Auto: dots while the readings show apart, then steps */
    st = style;
    if (st == STYLE_AUTO)
        st = (s->dotted = sparse(cols, s->dotted)) ? STYLE_DOTS : STYLE_STEPS;

    /* Dots: a dot per reading, a stroke per column of several, as wide as
     * the lines of the other styles (a round end shows one of no length)
     */
    if (st == STYLE_DOTS) {
        cairo_set_line_width(cr, 1.6);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        for (j = 0; j < cols->len; j++) {
            c = &g_array_index(cols, struct column, j);
            if (c->cnt == 1) {
                cairo_new_sub_path(cr);
                cairo_arc(cr, c->x, c->yfirst, 1.2, 0, 2 * M_PI);
                cairo_fill(cr);
            } else if (c->cnt > 1) {
                cairo_move_to(cr, c->x, c->ymin);
                cairo_line_to(cr, c->x, c->ymax);
                cairo_stroke(cr);
            }
        }
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_BUTT);
        mark_spikes(cr, cols, py);
        g_array_free(cols, TRUE);
        return;
    }

    /* Lines or steps; a gap starts a new line after it */
    cairo_set_line_width(cr, 1.6);
    for (j = 0; j < cols->len; j++) {
        c = &g_array_index(cols, struct column, j);
        if (c->cnt == 0) {
            n = 0;
            continue;
        }
        if (n++ == 0) {
            cairo_move_to(cr, c->x, c->yfirst);
        } else {
            if (st == STYLE_STEPS)
                cairo_line_to(cr, c->x, prev->ylast);
            cairo_line_to(cr, c->x, c->yfirst);
        }
        if (c->cnt > 1) {
            cairo_line_to(cr, c->x, c->ymin);
            cairo_line_to(cr, c->x, c->ymax);
            cairo_line_to(cr, c->x, c->ylast);
        }
        prev = c;
    }
    cairo_stroke(cr);

    /* A dot where a line alone wouldn't show the reading: on lines where
     * the readings are far apart, on steps where one stands alone between
     * gaps
     */
    for (j = 0; j < cols->len; j++) {
        c = &g_array_index(cols, struct column, j);
        if (c->cnt == 1 && (st == STYLE_LINES ? alone(cols, j) :
                            lone(cols, j))) {
            cairo_new_sub_path(cr);
            cairo_arc(cr, c->x, c->yfirst, 1.8, 0, 2 * M_PI);
            cairo_fill(cr);
        }
    }
    mark_spikes(cr, cols, py);
    g_array_free(cols, TRUE);
}

/* One panel: the ticked variables of one UPS in one unit, ph high at py.
 */
static void
draw_panel(cairo_t *cr, const struct frame *f, int ups, int g, double py,
           double ph)
{
    struct series *s;
    cairo_text_extents_t te;
    double lo, hi, step, v, x, y;
    char buf[64], vbuf[32], nbuf[16];
    double vlo, vhi;
    double namew, valw;
    GArray *vals = NULL;
    gint64 t;
    guint i, j;
    int n, nsteps, nlines, pass;

    /* The range of the visible readings */
    lo = HUGE_VAL;
    hi = -HUGE_VAL;
    if (g == G_MS)
        vals = g_array_new(FALSE, FALSE, sizeof(double));
    for (i = 0; i < series->len; i++) {
        s = g_ptr_array_index(series, i);
        if (s->ups != ups || s->group != g || !shown(s))
            continue;
        for (j = first_at(s, (gint64)floor(f->t0)); j < s->t->len; j++) {
            if (isnan(g_array_index(s->v, double, j)))
                continue;
            v = convert(s, g_array_index(s->v, double, j));
            lo = MIN(lo, v);
            hi = MAX(hi, v);
            if (vals != NULL)
                g_array_append_val(vals, v);
        }
    }
    /* Round trips: a spike or two (a host busy booting) would squash the
     * rest into the bottom of the panel, so the range holds CLIP_PCT percent
     * of the readings, and plot() pins and marks the ones above it at the
     * top.  A rise that lasts (a line under load) is more than the rest, so
     * it still scales the panel.
     */
    if (vals != NULL) {
        if (vals->len >= CLIP_MIN)
            hi = MIN(hi, kth_smallest((double *)(void *)vals->data,
                                      (int)vals->len,
                                      (int)((vals->len - 1) * CLIP_PCT / 100)));
        g_array_free(vals, TRUE);
    }
    if (lo > hi) {
        lo = 0;
        hi = 1;
    }
    if (hi - lo < 1e-9) {
        lo -= 1;
        hi += 1;
    }
    /* The grid: the same number of lines in every panel of a height, as many
     * as fit with GRID_PX pixels between them, at least GRID_MIN and at most
     * 9; on the smallest round step (1, 2, 2.5, 5 times a power of ten) that
     * holds the readings in that many intervals.  The intervals left over go
     * half below and half above, so the lines stay centered, but not below
     * zero when no reading is.
     */
    nsteps = (int)((ph - 24) / GRID_PX);
    if (nsteps < GRID_MIN - 1)
        nsteps = GRID_MIN - 1;
    if (nsteps > 8)
        nsteps = 8;
    vlo = lo;
    vhi = hi;
    for (step = nice_step(vhi - vlo, 16); ; step = next_step(step)) {
        n = (int)(ceil(vhi / step - 1e-9) - floor(vlo / step + 1e-9));
        if (n <= nsteps)
            break;
    }
    lo = (floor(vlo / step + 1e-9) - (nsteps - n) / 2) * step;
    if (lo < 0 && vlo >= 0)
        lo = 0;
    hi = lo + nsteps * step;

    draw_bands(cr, f, ups, py, ph);

    /* Grid and y labels */
    cairo_set_line_width(cr, 1);
    for (v = lo; v <= hi + step / 2; v += step) {
        y = py + ph - 10 - (v - lo) / (hi - lo) * (ph - 24);
        rgb(cr, pal->grid);
        cairo_move_to(cr, f->left, round(y) + 0.5);
        cairo_line_to(cr, f->right, round(y) + 0.5);
        cairo_stroke(cr);
        fmt_value(buf, sizeof(buf), v, step);
        cairo_text_extents(cr, buf, &te);
        rgb(cr, pal->dim);
        cairo_move_to(cr, f->left - 6 - te.x_advance, y + 4);
        cairo_show_text(cr, buf);
    }

    /* The series */
    cairo_save(cr);
    cairo_rectangle(cr, f->left, py, f->right - f->left, ph);
    cairo_clip(cr);
    for (i = 0; i < series->len; i++) {
        s = g_ptr_array_index(series, i);
        if (s->ups != ups || s->group != g || !shown(s))
            continue;
        rgb(cr, pal->lines[s->color]);
        plot(cr, f, s, py, ph, lo, hi);
    }

    /* Where another device started answering under this UPS's name: a
     * dashed orange line through the panel.
     */
    if (upss[ups].changes != NULL) {
        static const double dash[] = { 4, 3 };

        rgb(cr, pal->change);
        cairo_set_line_width(cr, 1.2);
        cairo_set_dash(cr, dash, 2, 0);
        for (j = 0; j < upss[ups].changes->len; j++) {
            t = g_array_index(upss[ups].changes, gint64, j);
            if (t < f->t0 || t > f->now)
                continue;
            x = f->left + (double)(t - f->t0) / (f->now - f->t0) *
                (f->right - f->left);
            cairo_move_to(cr, round(x) + 0.5, py);
            cairo_line_to(cr, round(x) + 0.5, py + ph);
            cairo_stroke(cr);
        }
        cairo_set_dash(cr, NULL, 0, 0);
    }
    cairo_restore(cr);

    /* Legend, one line per variable, with the latest values or those under
     * the pointer: the values (with their units) start in one column after
     * the longest name, so the numbers line up (141 VA over 132 W).  The
     * first pass measures the names, the second draws.
     */
    namew = valw = 0;
    nlines = 0;
    x = f->left + 8;
    for (pass = 0; pass < 2; pass++) {
        y = py + 16;
        for (i = 0; i < series->len; i++) {
            s = g_ptr_array_index(series, i);
            if (s->ups != ups || s->group != g || !shown(s))
                continue;

            snprintf(buf, sizeof(buf), "%s:", s->var);
            if (value_at(s, f->hover_t, &v)) {
                fmt_value(nbuf, sizeof(nbuf), v, fabs(v) >= 100 ? 1 : 0.1);
                snprintf(vbuf, sizeof(vbuf), "%s %s", nbuf, s->suffix);
            } else {
                snprintf(vbuf, sizeof(vbuf), "-");
            }

            if (pass == 0) {
                cairo_text_extents(cr, buf, &te);
                namew = MAX(namew, te.x_advance);
                cairo_text_extents(cr, vbuf, &te);
                valw = MAX(valw, te.x_advance);
                nlines++;
                continue;
            }

            rgb(cr, pal->lines[s->color]);
            cairo_rectangle(cr, x, y - 8, 9, 9);
            cairo_fill(cr);
            rgb(cr, pal->text);
            cairo_move_to(cr, x + 13, y);
            cairo_show_text(cr, buf);
            cairo_move_to(cr, x + 13 + namew + 6, y);
            cairo_show_text(cr, vbuf);
            y += 16;
        }

        if (pass == 0 && nlines > 0) {
            cairo_set_source_rgba(cr, pal->bg[0], pal->bg[1], pal->bg[2], 0.85);
            cairo_rectangle(cr, x - 3, py + 4,
                            13 + namew + 6 + valw + 7, nlines * 16 + 1);
            cairo_fill(cr);
        }
    }

    /* Panel frame */
    rgb(cr, pal->frame);
    cairo_set_line_width(cr, 1);
    cairo_rectangle(cr, f->left + 0.5, round(py) + 0.5, f->right - f->left,
                    round(ph) - 1);
    cairo_stroke(cr);
}

/* One graph per UPS with ticked variables, its name on top and one panel per
 * unit under it; the time axis at the bottom is shared.
 */
static gboolean
draw_graphs(GtkWidget *w, cairo_t *cr, gpointer data)
{
    struct series *s;
    struct frame f;
    gboolean has[MAXUPS][NGROUPS];
    gboolean empty[MAXUPS];
    double width, height, top, bottom, ph, py, x, tstep, tick, gtop, off;
    double axisrow;
    int npanels, ntitles, u, g, lastshown;
    gboolean moved = FALSE;          /* time_axis=graphs: the axis placed */
    char tbuf[16];
    cairo_text_extents_t te;
    struct tm tm;
    time_t tt;
    guint i;
    gboolean hovering, any;

    (void)data;
    width = gtk_widget_get_allocated_width(w);
    height = gtk_widget_get_allocated_height(w);
    rgb(cr, pal->bg);
    cairo_paint(cr);
    cairo_select_font_face(cr, "DejaVu Sans", CAIRO_FONT_SLANT_NORMAL,
                           CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 11);

    memset(has, 0, sizeof(has));
    for (i = 0; i < series->len; i++) {
        s = g_ptr_array_index(series, i);
        if (shown(s))
            has[s->ups][s->group] = TRUE;
    }
    npanels = ntitles = 0;
    for (u = 0; u < nups; u++) {
        int k = 0;

        upss[u].hit[2] = 0;         /* no title, nothing to click */
        any = FALSE;
        for (g = 0; g < NGROUPS; g++)
            if (has[u][g]) {
                k++;
                any = TRUE;
            }
        empty[u] = !any && placeholder(u);
        if (empty[u]) {
            k++;                    /* one empty panel until it answers */
            any = TRUE;
        }
        if (any)
            ntitles++;
        if (!upss[u].folded)
            npanels += k;           /* a folded one keeps only its title */
    }
    if (ntitles == 0) {
        rgb(cr, pal->dim);
        cairo_move_to(cr, 20, 30);
        cairo_show_text(cr, "Tick a variable on the left to graph it.");
        return FALSE;
    }

    f.left = 64;
    f.right = width - 16;
    f.now = g_get_real_time() / (double)G_USEC_PER_SEC;
    f.t0 = f.now - (double)window * 60;
    top = 4;

    /* All the UPSes' power together, in a line of its own above the graphs,
     * once two or more have some: the averages added up, their errors added
     * as squares, an estimate if any of them is.  Those with counted_in= are
     * left out.  In bold, its figures in the columns of each graph's own.
     * On its left, how many of the UPSes it adds up when some have nothing,
     * and their last 30 days added up; the 30 days give way first where the
     * line is short.
     */
    {
        cairo_text_extents_t te;
        char what[32] = "", days[128], month[160] = "";
        double x = f.left, need = 24;
        int n = power_layout(cr, &f), dn, din, i;
        double x0;

        status_layout(cr, &f);

        tip_area[0].width = tip_area[1].width = 0;
        if (n >= 2) {
            if (n < in_total())     /* only when some are left out */
                snprintf(what, sizeof(what), "%d of %d UPSes", n,
                         in_total());
            if (energy_all(days, sizeof(days), &dn, &din, &tip_text[0])) {
                if (dn == din)
                    snprintf(month, sizeof(month), "total %s", days);
                else
                    snprintf(month, sizeof(month), "total, %d of %d, %s",
                             dn, din, days);
            }
            for (i = 0; i < plines[MAXUPS].n; i++)
                need += colw[i] + (i > 0 ? colsep : 0);
            cairo_select_font_face(cr, "DejaVu Sans", CAIRO_FONT_SLANT_NORMAL,
                                   CAIRO_FONT_WEIGHT_BOLD);
            rgb(cr, pal->text);
            if (*what != '\0') {
                cairo_set_font_size(cr, 12.5);
                cairo_move_to(cr, x, top + 16);
                cairo_show_text(cr, what);
                cairo_text_extents(cr, what, &te);
                x += te.x_advance;
            }
            cairo_set_font_size(cr, 11);
            if (*month != '\0') {
                cairo_text_extents(cr, month, &te);
                if (*what != '\0')
                    x += colsep;
                if (x + te.x_advance + need <= f.right) {
                    if (*what != '\0') {
                        cairo_move_to(cr, x - colsep, top + 16);
                        cairo_show_text(cr, "  \302\267  ");
                    }
                    cairo_move_to(cr, x, top + 16);
                    cairo_show_text(cr, month);
                    tip_area[0].x = (int)x;
                    tip_area[0].y = (int)top;
                    tip_area[0].width = (int)ceil(te.x_advance);
                    tip_area[0].height = 22;
                    x += te.x_advance;
                } else if (*what != '\0')
                    x -= colsep;    /* no room for the 30 days */
            }
            x0 = draw_pline(cr, &f, &plines[MAXUPS], top + 16, x);
            if (x0 >= 0) {
                tip_area[1].x = (int)x0;
                tip_area[1].y = (int)top;
                tip_area[1].width = (int)ceil(f.right - x0);
                tip_area[1].height = 22;
            }
            cairo_select_font_face(cr, "DejaVu Sans", CAIRO_FONT_SLANT_NORMAL,
                                   CAIRO_FONT_WEIGHT_NORMAL);
            top += 22 + GRAPH_GAP;
        }
    }

    /* The time axis under the graphs: right under the last graph shown, the
     * folded ones after it under the axis, or with time_axis=bottom at the
     * bottom of the window (the same height either way); with -v a line at the
     * very bottom, wherever the axis is
     */
    axisrow = 28;
    bottom = height - axisrow - (verbose >= 1 ? 14 : 0);
    ph = npanels == 0 ? 0 :
        (bottom - top - ntitles * 22.0 - (ntitles - 1) * GRAPH_GAP) / npanels;
    lastshown = -1;
    for (u = 0; axis_graphs && u < nups; u++) {
        any = empty[u];
        for (g = 0; g < NGROUPS; g++)
            any = any || has[u][g];
        if (any && !upss[u].folded)
            lastshown = u;
    }
    /* The pointer counts only over a graph, as the last frame drew them, not
     * over the title lines or between graphs
     */
    hovering = FALSE;
    if (hover_x >= f.left && hover_x <= f.right)
        for (i = 0; i < (guint)npanel_y && !hovering; i++)
            hovering = hover_y >= panel_y[i][0] && hover_y < panel_y[i][1];
    hover_on = hovering;
    npanel_y = 0;
    f.hover_t = (gint64)(hovering ? f.t0 + (hover_x - f.left) /
                         (f.right - f.left) * (f.now - f.t0) : f.now);

    py = top;
    for (u = 0; u < nups; u++) {
        any = empty[u];
        for (g = 0; g < NGROUPS; g++)
            any = any || has[u][g];
        if (!any)
            continue;
        if (lastshown >= 0 && u > lastshown && !moved) {
            bottom = py;            /* time_axis=graphs: the axis here */
            py += axisrow;
            moved = TRUE;
        }
        if (py > top)
            py += GRAPH_GAP;        /* space between graphs */

        /* The switch that folds its graph away, left of its name; it and
         * the name take a click
         */
        rgb(cr, pal->dim);
        fold_switch(cr, f.left - 12, py + 11.5, upss[u].folded);
        cairo_set_font_size(cr, 12.5);
        cairo_select_font_face(cr, "DejaVu Sans",
                               CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
        cairo_move_to(cr, f.left, py + 16);
        if (upss[u].down != 0 && !upss[u].nocrit)
            rgb(cr, pal->alert);
        else
            rgb(cr, pal->text);
        cairo_show_text(cr, upss[u].label);
        upss[u].hit[0] = f.left - 22;
        upss[u].hit[1] = py;
        cairo_get_current_point(cr, &upss[u].hit[2], &upss[u].hit[3]);
        upss[u].hit[3] = py + 22;

        /* Which device it is, after the name: maker and model, without the
         * serial number (that is in the sidebar's tooltip)
         */
        if (upss[u].ident != NULL) {
            char *model = g_strdup(upss[u].ident), *sl = strstr(model, " / ");

            if (sl != NULL)
                *sl = '\0';
            cairo_select_font_face(cr, "DejaVu Sans", CAIRO_FONT_SLANT_NORMAL,
                                   CAIRO_FONT_WEIGHT_NORMAL);
            cairo_set_font_size(cr, 11);
            rgb(cr, pal->dim);
            cairo_show_text(cr, "   ");
            cairo_show_text(cr, model);
            g_free(model);
        }

        /* A UPS that doesn't answer: "not answering since ..." centered over
         * its graph, or after the model if that leaves no room, in bold red
         * that turns light for one second in every five; with alarm=false
         * in dim red, steady.
         */
        if (upss[u].down != 0) {
            char since[32], msg[64];
            double endx, mx, alpha;

            cairo_get_current_point(cr, &endx, &mx);
            fmt_since(since, sizeof(since), upss[u].down);
            snprintf(msg, sizeof(msg), "not answering since %s", since);
            cairo_select_font_face(cr, "DejaVu Sans", CAIRO_FONT_SLANT_NORMAL,
                                   upss[u].nocrit ? CAIRO_FONT_WEIGHT_NORMAL :
                                   CAIRO_FONT_WEIGHT_BOLD);
            cairo_set_font_size(cr, 12.5);
            cairo_text_extents(cr, msg, &te);
            mx = (f.left + f.right - te.x_advance) / 2;
            if (mx < endx + 24)
                mx = endx + 24;
            if (upss[u].nocrit)
                alpha = 0.7;
            else
                alpha = (gint64)f.now % 5 == 1 ? 0.35 : 1.0;
            cairo_set_source_rgba(cr, pal->alert[0], pal->alert[1], pal->alert[2],
                                  alpha);
            cairo_move_to(cr, mx, py + 16);
            cairo_show_text(cr, msg);
        }

        /* Its average power and what it costs, at the right; and between
         * that and its name, unless it isn't answering, its status, in the
         * columns every line shares: critical in bold red that turns light
         * for one second in five, notable in the text's color, plain online
         * dim.
         */
        {
            char st[64], vt[64], ld[64], rt[64], bt[64];
            double endx, endy;
            gboolean crit, note;

            cairo_get_current_point(cr, &endx, &endy);
            cairo_select_font_face(cr, "DejaVu Sans", CAIRO_FONT_SLANT_NORMAL,
                                   CAIRO_FONT_WEIGHT_NORMAL);
            cairo_set_font_size(cr, 11);
            rgb(cr, pal->dim);
            draw_pline(cr, &f, &plines[u], py + 16, endx);
            if (upss[u].down == 0 &&
                status_parts(&upss[u], st, vt, ld, rt, bt, sizeof(st), &crit,
                             &note)) {
                if (crit && upss[u].nocrit) {   /* alarm=false: dim red */
                    cairo_set_source_rgba(cr, pal->alert[0], pal->alert[1],
                                          pal->alert[2], 0.7);
                } else if (crit) {
                    cairo_select_font_face(cr, "DejaVu Sans",
                                           CAIRO_FONT_SLANT_NORMAL,
                                           CAIRO_FONT_WEIGHT_BOLD);
                    cairo_set_source_rgba(cr, pal->alert[0], pal->alert[1],
                                          pal->alert[2],
                                          (gint64)f.now % 5 == 1 ? 0.35 : 1.0);
                } else {
                    rgb(cr, note ? pal->text : pal->dim);
                }
                draw_status(cr, &upss[u], py + 16);
            }
        }
        cairo_select_font_face(cr, "DejaVu Sans",
                               CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, 11);
        py += 22;
        gtop = py;
        if (upss[u].folded)
            continue;

        /* A UPS not read yet: an empty panel, so the layout doesn't jump when
         * its first reading comes in.
         */
        if (empty[u]) {
            const char *msg = upss[u].down != 0 ? "no readings yet" :
                "waiting for the first reading";

            draw_bands(cr, &f, u, py, ph);
            rgb(cr, pal->frame);
            cairo_set_line_width(cr, 1);
            cairo_rectangle(cr, f.left + 0.5, round(py) + 0.5,
                            f.right - f.left, round(ph) - 1);
            cairo_stroke(cr);
            cairo_text_extents(cr, msg, &te);
            rgb(cr, pal->faint);
            cairo_move_to(cr, (f.left + f.right - te.x_advance) / 2,
                          py + ph / 2 + 4);
            cairo_show_text(cr, msg);
            py += ph;
            panel_seen(py - ph, py);
            draw_span_info(cr, &f, u, py - ph, py);
            continue;
        }

        for (g = 0; g < NGROUPS; g++) {
            if (!has[u][g])
                continue;
            panel_seen(py, py + ph);
            draw_panel(cr, &f, u, g, py, ph);
            py += ph;
        }
        draw_span_info(cr, &f, u, gtop, py);
    }

    stats_y = height - 6;           /* -v: at the very bottom */
    graphs_shown = npanels > 0;
    if (npanels == 0)
        return FALSE;               /* all folded: no graphs to time */

    /* Time axis: the window's start at its left end and now at its right,
     * and between them labels on round local times (whole hours, local
     * midnight for days), on the finest step that gives at most 10 and fits;
     * over more than a day, a label at midnight is the date instead of 00:00,
     * and the ends have the date too.  A round label too close to an end's
     * is left out.
     */
    {
        static const int steps[] = { 10, 30, 60, 120, 300, 600, 900, 1800,
            3600, 7200, 10800, 21600, 43200, 86400 };
        const char *endfmt;
        double span = f.now - f.t0, lw, l0, l1;
        int k, most;

        cairo_text_extents(cr, span > 86400 ? "Dec 29" : "00:00", &te);
        most = (int)MIN(10, (f.right - f.left) / (te.x_advance + 24));
        for (k = 0; k + 1 < (int)G_N_ELEMENTS(steps) &&
             span / steps[k] > MAX(most, 1); k++)
            ;
        tstep = steps[k];
        endfmt = span > 86400 ? "%b %e %H:%M" : tstep < 60 ? "%T" : "%H:%M";

        /* The two ends: the start left-aligned, now right-aligned */
        rgb(cr, pal->dim);
        tt = (time_t)f.t0;
        localtime_r(&tt, &tm);
        strftime(tbuf, sizeof(tbuf), endfmt, &tm);
        cairo_text_extents(cr, tbuf, &te);
        cairo_move_to(cr, f.left, bottom + 18);
        cairo_show_text(cr, tbuf);
        l0 = f.left + te.x_advance + 12;            /* round labels from */
        tt = (time_t)f.now;
        localtime_r(&tt, &tm);
        strftime(tbuf, sizeof(tbuf), endfmt, &tm);
        cairo_text_extents(cr, tbuf, &te);
        cairo_move_to(cr, f.right - te.x_advance, bottom + 18);
        cairo_show_text(cr, tbuf);
        l1 = f.right - te.x_advance - 12;           /* to */

        off = tm.tm_gmtoff;
        for (tick = ceil((f.t0 + off) / tstep) * tstep - off; tick <= f.now;
            tick += tstep) {
            tt = (time_t)tick;
            localtime_r(&tt, &tm);
            if (span > 86400 && tm.tm_hour == 0 && tm.tm_min == 0)
                strftime(tbuf, sizeof(tbuf), "%b %e", &tm);
            else
                strftime(tbuf, sizeof(tbuf), tstep < 60 ? "%T" : "%H:%M",
                         &tm);
            x = f.left + (tick - f.t0) / span * (f.right - f.left);
            cairo_text_extents(cr, tbuf, &te);
            lw = te.x_advance;
            if (x - lw / 2 < l0 || x + lw / 2 > l1)
                continue;           /* too close to an end's label */
            cairo_move_to(cr, x - lw / 2, bottom + 18);
            cairo_show_text(cr, tbuf);
        }
    }

    /* The pointer's time: a line over each graph's panels (not across the
     * title lines and the gaps between graphs), and the time under the axis
     */
    if (hovering) {
        rgba(cr, pal->pointer);
        cairo_set_line_width(cr, 1);
        for (i = 0; i < (guint)npanel_y; i++) {
            cairo_move_to(cr, round(hover_x) + 0.5, panel_y[i][0]);
            cairo_line_to(cr, round(hover_x) + 0.5, panel_y[i][1]);
        }
        cairo_stroke(cr);
        tt = (time_t)f.hover_t;
        localtime_r(&tt, &tm);
        strftime(tbuf, sizeof(tbuf), "%T", &tm);
        cairo_text_extents(cr, tbuf, &te);
        rgb(cr, pal->bg);
        cairo_rectangle(cr, hover_x - te.x_advance / 2 - 3, bottom + 5,
                        te.x_advance + 6, 16);
        cairo_fill(cr);
        rgb(cr, pal->text);
        cairo_move_to(cr, hover_x - te.x_advance / 2, bottom + 18);
        cairo_show_text(cr, tbuf);
    }
    return FALSE;
}

/* -v: at the bottom of the window, centered under the graphs, how nutgraph
 * is doing: frames a second and the milliseconds a frame takes, the timer
 * for redrawing as time passes (and what it waits for), its wake-ups a
 * second and CPU, and the readings it holds
 */
static void
draw_stats(cairo_t *cr, double width)
{
    cairo_text_extents_t te;
    struct series *s;
    double fps, ms, wake, cpu;
    char line[160], w[24], c[24], d[24], t[32];
    guint i, points = 0;

    frame_stats(&fps, &ms, &wake, &cpu);
    for (i = 0; i < series->len; i++) {
        s = g_ptr_array_index(series, i);
        points += s->t->len;
    }
    snprintf(d, sizeof(d), isnan(ms) ? "-" : "%.1fms", ms);
    snprintf(w, sizeof(w), isnan(wake) ? "-" : "%.1f/s", wake);
    snprintf(c, sizeof(c), isnan(cpu) ? "-" : "%.2f%%", cpu);
    if (tick_ms == 0)
        snprintf(t, sizeof(t), "none");
    else
        snprintf(t, sizeof(t), "%.2fs %s", tick_ms / 1000.0, tick_why);
    snprintf(line, sizeof(line), "%.1f fps \302\267 draw %s \302\267 timer "
             "%s \302\267 wake-ups %s \302\267 cpu %s \302\267 %u readings",
             fps, d, t, w, c, points);
    cairo_select_font_face(cr, "DejaVu Sans Mono", CAIRO_FONT_SLANT_NORMAL,
                           CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 11);
    rgb(cr, pal->dim);
    cairo_text_extents(cr, line, &te);
    cairo_move_to(cr, MAX((64 + width - 16 - te.x_advance) / 2, 4),
                  stats_y);
    cairo_show_text(cr, line);
}

/* A frame: the graphs, timed for -v, and with -v the statistics under them */
static gboolean
draw(GtkWidget *w, cairo_t *cr, gpointer data)
{
    struct fstat *f = frame_begin();
    gboolean shown = graphs_shown;

    draw_graphs(w, cr, data);
    if (graphs_shown != shown)
        tick_plan();                /* folded away or back: an axis or not */
    f->took = MAX(g_get_monotonic_time() - f->t, 1);
    if (verbose >= 1)
        draw_stats(cr, gtk_widget_get_allocated_width(w));
    vlog(3, "frame drawn in %.1f ms", f->took / 1000.0);
    return FALSE;
}

/* A click on a UPS's switch or name in the graphs folds its graph away, or
 * shows it again.
 */
static gboolean
clicked(GtkWidget *w, GdkEventButton *ev, gpointer data)
{
    struct ups *u;
    int i;

    (void)data;
    if (ev->type != GDK_BUTTON_PRESS || ev->button != 1)
        return FALSE;
    for (i = 0; i < nups; i++) {
        u = &upss[i];
        if (u->hit[2] > 0 && ev->x >= u->hit[0] && ev->x <= u->hit[2] &&
            ev->y >= u->hit[1] && ev->y <= u->hit[3]) {
            u->folded = !u->folded;
            gtk_widget_queue_draw(w);
            save_soon();
            return TRUE;
        }
    }
    return FALSE;
}

/* The mouse wheel over the graphs steps through the ranges: up for a shorter
 * one, down for a longer one, as the Range box would (which follows).  A
 * touchpad scrolls in small steps: a whole one moves a range.
 */
static gboolean
wheel(GtkWidget *w, GdkEventScroll *ev, gpointer data)
{
    static double sum;
    int step = 0, i, n;

    (void)w;
    (void)data;
    if (ev->direction == GDK_SCROLL_UP)
        step = -1;
    else if (ev->direction == GDK_SCROLL_DOWN)
        step = 1;
    else if (ev->direction == GDK_SCROLL_SMOOTH) {
        sum += ev->delta_y;
        if (sum <= -1 || sum >= 1) {
            step = sum < 0 ? -1 : 1;
            sum = 0;
        }
    }
    if (step == 0)
        return TRUE;

    i = gtk_combo_box_get_active(GTK_COMBO_BOX(rangebox)) + step;
    n = gtk_tree_model_iter_n_children(
        gtk_combo_box_get_model(GTK_COMBO_BOX(rangebox)), NULL);
    if (i >= 0 && i < n)
        gtk_combo_box_set_active(GTK_COMBO_BOX(rangebox), i);
    return TRUE;
}

static gboolean
motion(GtkWidget *w, GdkEventMotion *ev, gpointer data)
{
    (void)data;
    hover_x = ev->x;
    hover_y = ev->y;
    gtk_widget_queue_draw(w);
    return FALSE;
}

static gboolean
leave(GtkWidget *w, GdkEventCrossing *ev, gpointer data)
{
    (void)ev;
    (void)data;
    hover_x = hover_y = -1;
    gtk_widget_queue_draw(w);
    return FALSE;
}

/* The tooltips of the totals line's two halves, the 30 days and the window,
 * in words.
 */
static gboolean
graph_tip(GtkWidget *w, gint x, gint y, gboolean kb, GtkTooltip *tip,
          gpointer data)
{
    GdkRectangle *a;
    int i;

    (void)w;
    (void)kb;
    (void)data;
    for (i = 0; i < 2; i++) {
        a = &tip_area[i];
        if (a->width > 0 && x >= a->x && x < a->x + a->width &&
            y >= a->y && y < a->y + a->height && tip_text[i] != NULL) {
            gtk_tooltip_set_markup(tip, tip_text[i]);
            gtk_tooltip_set_tip_area(tip, a);
            return TRUE;
        }
    }
    return FALSE;
}

/* Redrawing as time passes, with one timer set for the next moment the
 * graphs change by themselves: when the time axis has moved by another pixel
 * column (at 1 hour over 1100 pixels, every 3.3 s; at 5 minutes, every
 * 0.27 s, so it scrolls smoothly), or, while a UPS isn't answering or its
 * status is critical, when that turns light or back (seconds 1 and 2 of
 * every five).  With every graph folded away there is no axis to move: only
 * a blink sets it, and with nothing blinking there is no timer.  Planned
 * again after each firing, a new reading, a new Range, a resize, and a graph
 * folded or unfolded; a new reading, the pointer and the controls ask for a
 * redraw themselves.
 */
static guint        tick_id;

static gboolean tick(gpointer data);

static void
tick_plan(void)
{
    gint64 now = g_get_real_time(), next, s;
    double width = gtk_widget_get_allocated_width(area) - 64 - 16;
    double col = (double)window * 60 * G_USEC_PER_SEC / MAX(width, 1);
    gboolean blink = FALSE;
    int u;

    if (tick_id != 0)
        g_source_remove(tick_id);
    tick_id = 0;
    next = G_MAXINT64;
    tick_why = "(none)";
    if (graphs_shown) {
        next = (gint64)((floor(now / col) + 1) * col);
        tick_why = "(axis)";
    }
    for (u = 0; u < nups; u++)
        blink = blink || (!upss[u].nocrit &&
                           (upss[u].down != 0 || status_crit(&upss[u])));
    if (blink) {
        for (s = now / G_USEC_PER_SEC + 1; s % 5 != 1 && s % 5 != 2; s++)
            ;
        if (s * G_USEC_PER_SEC < next) {
            next = s * G_USEC_PER_SEC;
            tick_why = "(blink)";
        }
    }
    if (next == G_MAXINT64) {
        tick_ms = 0;                /* nothing changes by itself */
        vlog(3, "no redraw timer: every graph folded, nothing blinking");
        return;
    }
    tick_ms = (guint)MAX((next - now) / 1000 + 1, 1);
    tick_id = g_timeout_add(tick_ms, tick, NULL);
    vlog(3, "next redraw in %u ms %s", tick_ms, tick_why);
}

static gboolean
tick(gpointer data)
{
    (void)data;
    tick_id = 0;
    gtk_widget_queue_draw(area);
    tick_plan();
    return G_SOURCE_REMOVE;
}

static void
area_resized(GtkWidget *w, GdkRectangle *a, gpointer data)
{
    (void)w;
    (void)a;
    (void)data;
    tick_plan();
}

/* The interval as text in its box: the seconds and their unit, "2s", or
 * "auto".
 */
static gboolean
interval_output(GtkSpinButton *b, gpointer data)
{
    char buf[16];

    (void)data;
    if (gtk_spin_button_get_value_as_int(b) == 0)
        snprintf(buf, sizeof(buf), "auto");
    else
        snprintf(buf, sizeof(buf), "%ds", gtk_spin_button_get_value_as_int(b));
    gtk_entry_set_text(GTK_ENTRY(b), buf);
    return TRUE;
}

/* The interval typed in: "auto", or a number, seconds unless followed by m
 * or h (for minutes or hours; "s", "sec", "min" and the like work too).
 */
static gint
interval_input(GtkSpinButton *b, gdouble *value, gpointer data)
{
    const char *text = gtk_entry_get_text(GTK_ENTRY(b));
    char *end;
    double v;

    (void)data;
    while (isspace((unsigned char)*text))
        text++;
    if (g_ascii_tolower(*text) == 'a') {
        *value = 0;                 /* auto */
        return TRUE;
    }
    v = g_ascii_strtod(text, &end);
    if (end == text)
        return GTK_INPUT_ERROR;
    while (isspace((unsigned char)*end))
        end++;
    switch (g_ascii_tolower(*end)) {
    case 'h':
        v *= 60;
        /* FALLTHROUGH */
    case 'm':
        v *= 60;
        break;
    case 's':
    case '\0':
        break;
    default:
        return GTK_INPUT_ERROR;
    }
    while (g_ascii_isalpha(*end))
        end++;
    while (isspace((unsigned char)*end))
        end++;
    if (*end != '\0')
        return GTK_INPUT_ERROR;

    *value = v;
    return TRUE;
}

/* A label for a control in the sidebar, flush left.
 */
static GtkWidget *
side_label(const char *text)
{
    GtkWidget *l = gtk_label_new(text);

    gtk_widget_set_halign(l, GTK_ALIGN_START);
    return l;
}

static void
interval_changed(GtkSpinButton *b, gpointer data)
{
    static gint64 left;             /* when the interval left auto */
    int v = gtk_spin_button_get_value_as_int(b), was, u;
    gint64 now = g_get_real_time() / G_USEC_PER_SEC;

    (void)data;
    was = g_atomic_int_get(&interval);
    if (was == 0 && v != 0)
        left = now;

    /* Set to auto again: each UPS learns its interval afresh, unless auto was
     * left less than AUTO_GRACE seconds ago (a slip of the mouse wheel, a
     * quick look at another interval): then the intervals learned stay.
     */
    if (v == 0 && was != 0 && now - left > AUTO_GRACE)
        for (u = 0; u < nups; u++) {
            upss[u].learned = 0;
            upss[u].learn_end = 0;
        }
    g_atomic_int_set(&interval, v);
    wake_readers();
    save_soon();
}

static void
window_changed(GtkComboBox *c, gpointer data)
{
    (void)data;
    window = windows[gtk_combo_box_get_active(c)];
    gtk_widget_queue_draw(area);
    tick_plan();
    save_soon();
}

static void
style_changed(GtkComboBox *c, gpointer data)
{
    (void)data;
    style = gtk_combo_box_get_active(c);
    gtk_widget_queue_draw(area);
    save_soon();
}

/* Setup */

static void
add_ups(const char *spec)
{
    struct ups *u;
    char *s, *at, *colon;
    int k;

    if (nups == MAXUPS)
        errx(EX_USAGE, "at most %d UPSes", MAXUPS);
    u = &upss[nups++];
    s = g_strdup(spec);
    u->port = NUT_PORT;
    u->host = g_strdup("localhost");
    if ((at = strchr(s, '@')) != NULL) {
        *at++ = '\0';
        if ((colon = strrchr(at, ':')) != NULL) {
            *colon++ = '\0';
            u->port = atoi(colon);
        }
        g_free(u->host);
        u->host = g_strdup(at);
    }
    u->spec = g_strdup(spec);
    u->name = s;
    u->label = strcmp(u->host, "localhost") == 0 ? g_strdup(u->name) :
        g_strdup_printf("%s@%s", u->name, u->host);

    /* Its worker's wake-up pipe, before anything can call wake_readers() */
    if (pipe(u->wake) != 0)
        err(EX_OSERR, "a pipe for %s", u->label);
    for (k = 0; k < 2; k++)
        if (fcntl(u->wake[k], F_SETFD, FD_CLOEXEC) == -1 ||
            fcntl(u->wake[k], F_SETFL, O_NONBLOCK) == -1)
            err(EX_OSERR, "a pipe for %s", u->label);
}

/* No UPS given: every UPS upsd on localhost knows (LIST UPS).
 */
static void
local_upses(void)
{
    struct ups tmp = { 0 };
    char *err = NULL, *line, *name, *p;

    tmp.host = "localhost";
    tmp.port = NUT_PORT;
    if (!nut_open(&tmp, &err) || !nut_send(&tmp, "LIST UPS\n", &err))
        errx(EX_UNAVAILABLE, "upsd on localhost: %s", err);
    while ((line = nut_line(&tmp, &err)) != NULL) {
        if (strcmp(line, "END LIST UPS") == 0) {
            g_free(line);
            break;
        }
        if (strncmp(line, "UPS ", 4) == 0) {
            name = line + 4;
            if ((p = strchr(name, ' ')) != NULL)
                *p = '\0';
            add_ups(name);
        }
        g_free(line);
    }
    nut_close(&tmp);
    g_clear_object(&tmp.client);
    if (nups == 0)
        errx(EX_UNAVAILABLE, "upsd on localhost knows no UPS");
}

/* Another nutgraph was started: bring this one's window to the front.
 */
static void
raise_window(GApplication *app, gpointer data)
{
    (void)app;
    (void)data;
    if (mainwin != NULL)
        gtk_window_present(GTK_WINDOW(mainwin));
}

/* GTK looks at its icon directories at most every 5 seconds when it looks
 * up an icon, to see whether they changed: each theme in the chain (yours,
 * hicolor, Adwaita, ...) in each directory of its search path, most of which
 * don't exist (36 stats here).  Keep only the directories that do; one made
 * later counts from the next start.
 */
static void
icon_dirs(void)
{
    GtkIconTheme *it = gtk_icon_theme_get_default();
    gchar **path;
    const gchar **keep;
    gint n, i, k = 0;

    gtk_icon_theme_get_search_path(it, &path, &n);
    keep = g_new0(const gchar *, n + 1);
    for (i = 0; i < n; i++)
        if (g_file_test(path[i], G_FILE_TEST_IS_DIR))
            keep[k++] = path[i];
    if (k > 0 && k < n)
        gtk_icon_theme_set_search_path(it, keep, k);
    g_free(keep);
    g_strfreev(path);
}

/* The sidebar's arrows (each UPS's expander, the Range field's) from the
 * icon theme's files, looked up once rather than each time GTK draws them:
 * GTK 3 looks a theme's arrow up again on every draw, the sidebar is drawn
 * after every reading, and a lookup more than 5 seconds after the last one
 * stats every icon theme directory.  A recolored url() is loaded once per
 * style and drawn from memory.  Looked up again when the icon theme changes;
 * left to the theme where an arrow isn't found, and with arrows=theme in the
 * config.
 */
static GtkCssProvider *arrow_css;

/* An icon's file in the icon theme, or NULL */
static char *
arrow_file(GtkIconTheme *it, const char *name)
{
    GtkIconInfo *info;
    const char *file;
    char *path = NULL;

    if ((info = gtk_icon_theme_lookup_icon(it, name, 16, 0)) == NULL)
        return NULL;
    if ((file = gtk_icon_info_get_filename(info)) != NULL)
        path = g_strdup(file);
    g_object_unref(info);
    return path;
}

/* How many columns of an icon, drawn 16 pixels wide, are empty on its left:
 * a closed expander's arrow starts that far right of the expander's edge
 */
static int
arrow_blank(const char *file)
{
    GdkPixbuf *pb;
    const guchar *px;
    int x, y, w, h, stride, n = 0;

    pb = gdk_pixbuf_new_from_file_at_size(file, 16, 16, NULL);
    if (pb == NULL || !gdk_pixbuf_get_has_alpha(pb) ||
        gdk_pixbuf_get_n_channels(pb) != 4) {
        if (pb != NULL)
            g_object_unref(pb);
        return 0;
    }
    w = gdk_pixbuf_get_width(pb);
    h = gdk_pixbuf_get_height(pb);
    stride = gdk_pixbuf_get_rowstride(pb);
    px = gdk_pixbuf_read_pixels(pb);
    for (x = 0; x < w; x++) {
        for (y = 0; y < h; y++)
            if (px[y * stride + x * 4 + 3] > 0)
                break;
        if (y < h)
            break;
        n++;
    }
    g_object_unref(pb);
    return n < w ? n : 0;
}

/* The sidebar's edges: 8 pixels around it (10 on the right, where the
 * controls' own edges and shadows end a little short of the divider), but
 * the UPSes start arrow_shift further left and the controls as far right,
 * so the closed arrows line up with the Interval, Range and Style labels.
 */
static int          arrow_shift;
static GtkWidget   *sidegrid;

static void
sidebar_margins(void)
{
    if (sidebox == NULL)
        return;
    gtk_widget_set_margin_top(sidebox, 8);
    gtk_widget_set_margin_bottom(sidebox, 8);
    gtk_widget_set_margin_end(sidebox, 10);
    gtk_widget_set_margin_start(sidebox, 8 - arrow_shift);
    if (sidegrid != NULL)
        gtk_widget_set_margin_start(sidegrid, arrow_shift);
}

static void
arrows_load(GtkIconTheme *it, gpointer data)
{
    GdkScreen *screen = gdk_screen_get_default();
    char *end, *down, *css, *eu, *du;

    (void)data;
    if (arrow_css != NULL) {
        gtk_style_context_remove_provider_for_screen(screen,
            GTK_STYLE_PROVIDER(arrow_css));
        g_clear_object(&arrow_css);
    }
    arrow_shift = 0;
    end = arrow_file(it, "pan-end-symbolic");
    down = arrow_file(it, "pan-down-symbolic");
    if (end != NULL && down != NULL &&
        (eu = g_filename_to_uri(end, NULL, NULL)) != NULL) {
        du = g_filename_to_uri(down, NULL, NULL);
        css = g_strdup_printf("expander arrow { -gtk-icon-source: "
                              "-gtk-recolor(url(\"%s\")); }\n"
                              "expander arrow:checked, combobox arrow { "
                              "-gtk-icon-source: "
                              "-gtk-recolor(url(\"%s\")); }\n", eu,
                              du != NULL ? du : eu);
        g_free(eu);
        g_free(du);
        arrow_shift = MIN(arrow_blank(end), 8);
        arrow_css = gtk_css_provider_new();
        if (gtk_css_provider_load_from_data(arrow_css, css, -1, NULL))
            gtk_style_context_add_provider_for_screen(screen,
                GTK_STYLE_PROVIDER(arrow_css),
                GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
        else {
            g_clear_object(&arrow_css);
            arrow_shift = 0;
        }
        g_free(css);
    }
    g_free(end);
    g_free(down);
    sidebar_margins();
}

static void
arrows_setup(void)
{
    GtkIconTheme *it = gtk_icon_theme_get_default();

    if (theme_arrows)
        return;
    arrows_load(it, NULL);
    g_signal_connect(it, "changed", G_CALLBACK(arrows_load), NULL);
}

int
main(int argc, char *argv[])
{
    GtkWidget *win, *paned, *side, *scroll, *list, *grid, *spin, *combo;
    GApplication *app;
    GError *error = NULL;
    GKeyFile *kf, *st;
    gboolean iflag = FALSE, kflag = FALSE, wflag = FALSE;
    char buf[32], **specs;
    const char *self = argv[0];     /* before argv moves past the options */
    unsigned w, nwin;
    int ch, i, width, height, x, y;
    gboolean placed = FALSE;

    progname = strrchr(argv[0], '/');
    progname = progname ? progname + 1 : argv[0];

    preset = g_strsplit("ups.realpower,ups.power", ",", -1);

    while ((ch = getopt(argc, argv, ":hi:k:o:Vvw:")) != -1) {
        switch (ch) {
        case 'h':
            usage();
            exit(0);

        case 'i':
            if (strcmp(optarg, "auto") == 0)
                interval = 0;
            else if ((interval = atoi(optarg)) < 1 || interval > 3600)
                errx(EX_USAGE, "invalid interval -i %s (auto, or 1 to 3600 "
                     "seconds)", optarg);
            iflag = TRUE;
            break;

        case 'k':
            keep = atoi(optarg);
            if (keep < 1 || keep > KEEPMAX)
                errx(EX_USAGE, "invalid history -k %s (1 to %d days)", optarg,
                     KEEPMAX);
            kflag = TRUE;
            break;

        case 'o':
            g_strfreev(preset);
            preset = g_strsplit(optarg, ",", -1);
            oflag = TRUE;
            break;

        case 'V':
            printf("%s\n", PROG_VERSION);
            exit(0);

        case 'v':
            verbose++;
            break;

        case 'w':
            window = atoi(optarg);
            if (window < 1 || window > KEEPMAX * 24 * 60)
                errx(EX_USAGE, "invalid window -w %s (1 to %d minutes)", optarg,
                     KEEPMAX * 24 * 60);
            wflag = TRUE;
            break;

        case ':':
            errx(EX_USAGE, "option -%c requires an argument, use -h for help", optopt);

        default:
            errx(EX_USAGE, "invalid option -%c, use -h for help", optopt);
        }
    }
    argc -= optind;
    argv += optind;

    /* One nutgraph per user: a second one asks the first to bring its window
     * to the front, and exits.  Without a session bus each runs on its own.
     */
    app = g_application_new("io.github.beckerg.nutgraph",
                            G_APPLICATION_DEFAULT_FLAGS);
    if (!g_application_register(app, NULL, &error)) {
        warnx("%s; running anyway", error->message);
        g_clear_error(&error);
    } else if (g_application_get_is_remote(app)) {
        g_application_activate(app);
        g_dbus_connection_flush_sync(g_application_get_dbus_connection(app),
                                     NULL, NULL);
        if (argc > 0 || iflag || kflag || wflag || oflag)
            warnx("already running: its window comes to the front, and the "
                  "arguments are ignored");
        return 0;
    }
    g_signal_connect(app, "activate", G_CALLBACK(raise_window), NULL);

    gtk_init(&argc, &argv);
    icon_dirs();
    series = g_ptr_array_new();
    kf = conf_load(kflag);
    st = state_load(kf, iflag, wflag);
    arrows_setup();

    /* A theme set in the config: GTK's dark variant for the sidebar too, if
     * the GTK theme has one
     */
    if (theme != NULL)
        g_object_set(gtk_settings_get_default(),
                     "gtk-application-prefer-dark-theme",
                     strcmp(theme, "dark") == 0, NULL);

    /* The history kept, in memory and in the files, and the window shown in
     * it.
     */
    history = (gint64)keep * 24 * 60 * 60;
    if (window > keep * 24 * 60)
        window = keep * 24 * 60;
    /* The UPSes: the command line's, else the settings' list, else those from
     * the last run, else all on localhost
     */
    specs = NULL;
    if (argc == 0 && kf != NULL)
        specs = g_key_file_get_string_list(kf, "nutgraph", "ups", NULL, NULL);
    if (argc == 0 && (specs == NULL || specs[0] == NULL) && st != NULL) {
        g_strfreev(specs);
        specs = g_key_file_get_string_list(st, "nutgraph", "ups", NULL, NULL);
    }
    ups_args = argc > 0;
    if (argc > 0)
        for (i = 0; i < argc; i++)
            add_ups(argv[i]);
    else if (specs != NULL && specs[0] != NULL)
        for (i = 0; specs[i] != NULL; i++)
            add_ups(specs[i]);
    else
        local_upses();
    g_strfreev(specs);
    for (i = 0; i < nups; i++) {
        ups_hand_conf(kf, i);
        ups_state(st, i);
    }
    width = 1100;
    height = 650;
    if (st != NULL) {
        if ((ch = g_key_file_get_integer(st, "nutgraph", "width",
            NULL)) >= 300)
            width = ch;
        if ((ch = g_key_file_get_integer(st, "nutgraph", "height",
            NULL)) >= 200)
            height = ch;
        if (g_key_file_has_key(st, "nutgraph", "x", NULL) &&
            g_key_file_has_key(st, "nutgraph", "y", NULL)) {
            x = g_key_file_get_integer(st, "nutgraph", "x", NULL);
            y = g_key_file_get_integer(st, "nutgraph", "y", NULL);
            placed = on_screen(x, y);
        }
        g_key_file_free(st);
    }
    if (kf != NULL)
        g_key_file_free(kf);

    mainwin = win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(win), "nutgraph");
    gtk_window_set_default_size(GTK_WINDOW(win), width, height);
    if (placed)
        gtk_window_move(GTK_WINDOW(win), x, y);
    g_signal_connect(win, "delete-event", G_CALLBACK(closing), NULL);
    conf_watch();                   /* a change to the settings, at once */
    g_signal_connect(win, "destroy", G_CALLBACK(gtk_main_quit), NULL);
    g_unix_signal_add(SIGHUP, killed, NULL);
    g_unix_signal_add(SIGINT, killed, NULL);
    g_unix_signal_add(SIGTERM, killed, NULL);

    mainpaned = paned = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_container_add(GTK_CONTAINER(win), paned);

    side = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    sidebox = side;
    gtk_paned_pack1(GTK_PANED(paned), side, FALSE, FALSE);

    sidegrid = grid = gtk_grid_new();
    sidebar_margins();              /* the arrows under the labels */
    gtk_grid_set_row_spacing(GTK_GRID(grid), 4);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 6);
    /* "Interval", "Range" and "Style" on the left; the controls share one
     * column, so they come out the same width, no wider than the widest needs
     * (not the sidebar's width).  The interval shows its unit in the box
     * ("2s").
     */
    gtk_grid_attach(GTK_GRID(grid), side_label("Interval"), 0, 0, 1, 1);
    spin = gtk_spin_button_new_with_range(0, 3600, 1);  /* 0: auto */
    gtk_spin_button_set_numeric(GTK_SPIN_BUTTON(spin), FALSE);  /* "2s" */
    g_signal_connect(spin, "input", G_CALLBACK(interval_input), NULL);
    g_signal_connect(spin, "output", G_CALLBACK(interval_output), NULL);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(spin), interval);
    g_signal_connect(spin, "value-changed", G_CALLBACK(interval_changed),
                     NULL);
    gtk_entry_set_width_chars(GTK_ENTRY(spin), 6);
    gtk_grid_attach(GTK_GRID(grid), spin, 1, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), side_label("Range"), 0, 1, 1, 1);
    combo = gtk_combo_box_text_new();
    /* The windows that fit in the history kept (-k) */
    for (nwin = 0; nwin < NWINDOWS && windows[nwin] <= keep * 24 * 60; nwin++) {
        w = windows[nwin];
        span_text(buf, sizeof(buf), (int)w);
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(combo), buf);
    }
    for (w = 0; w + 1 < nwin && windows[w] < window; w++)
        ;
    window = windows[w];
    gtk_combo_box_set_active(GTK_COMBO_BOX(combo), (gint)w);
    g_signal_connect(combo, "changed", G_CALLBACK(window_changed), NULL);
    rangebox = combo;
    gtk_grid_attach(GTK_GRID(grid), combo, 1, 1, 1, 1);

    gtk_grid_attach(GTK_GRID(grid), side_label("Style"), 0, 2, 1, 1);
    combo = gtk_combo_box_text_new();
    for (i = 0; i < NSTYLES; i++)
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(combo),
                                       style_labels[i]);
    gtk_combo_box_set_active(GTK_COMBO_BOX(combo), style);
    g_signal_connect(combo, "changed", G_CALLBACK(style_changed), NULL);
    gtk_grid_attach(GTK_GRID(grid), combo, 1, 2, 1, 1);
    gtk_box_pack_start(GTK_BOX(side), grid, FALSE, FALSE, 0);

    scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_propagate_natural_width(GTK_SCROLLED_WINDOW(scroll),
                                                    TRUE);
    list = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_container_add(GTK_CONTAINER(scroll), list);
    gtk_box_pack_start(GTK_BOX(side), scroll, TRUE, TRUE, 0);
    /* Each UPS is a section too, folded at start unless it was left open:
     * its name and last reading on top, its categories under it.
     */
    for (i = 0; i < nups; i++) {
        GtkWidget *exp, *sect;
        char *name;

        /* The arrow takes only the name (GTK centers it on its label), so
         * the readings are a label of their own under it, lined up with the
         * name, and the categories come after them, shown while open.
         */
        /* 12 pixels between UPSes (10 and the list's 2), and over the first
         * as many (6 and the sidebar's 6 under the controls)
         */
        sect = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_widget_set_margin_top(sect, i > 0 ? 10 : 6);
        upss[i].head = gtk_label_new(NULL);
        gtk_label_set_xalign(GTK_LABEL(upss[i].head), 0);
        name = head_markup(&upss[i]);
        gtk_label_set_markup(GTK_LABEL(upss[i].head), name);
        g_free(name);
        upss[i].exp = exp = gtk_expander_new(NULL);
        gtk_expander_set_label_widget(GTK_EXPANDER(exp), upss[i].head);
        gtk_expander_set_expanded(GTK_EXPANDER(exp), upss[i].open);
        g_signal_connect(exp, "notify::expanded", G_CALLBACK(expanded),
                         NULL);
        g_signal_connect(upss[i].head, "size-allocate", G_CALLBACK(line_up),
                         GINT_TO_POINTER(i));
        gtk_box_pack_start(GTK_BOX(sect), exp, FALSE, FALSE, 0);
        upss[i].status = gtk_label_new(NULL);
        gtk_label_set_xalign(GTK_LABEL(upss[i].status), 0);
        gtk_widget_set_no_show_all(upss[i].status, TRUE);
        gtk_box_pack_start(GTK_BOX(sect), upss[i].status, FALSE, FALSE, 0);
        upss[i].box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_widget_set_margin_start(upss[i].box, 12);
        gtk_box_pack_start(GTK_BOX(sect), upss[i].box, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(list), sect, FALSE, FALSE, 0);
    }

    area = gtk_drawing_area_new();
    gtk_widget_add_events(area, GDK_POINTER_MOTION_MASK |
                          GDK_LEAVE_NOTIFY_MASK | GDK_SCROLL_MASK |
                          GDK_SMOOTH_SCROLL_MASK | GDK_BUTTON_PRESS_MASK);
    g_signal_connect(area, "draw", G_CALLBACK(draw), NULL);
    g_signal_connect(area, "size-allocate", G_CALLBACK(area_resized), NULL);
    g_signal_connect(area, "motion-notify-event", G_CALLBACK(motion), NULL);
    g_signal_connect(area, "leave-notify-event", G_CALLBACK(leave), NULL);
    gtk_widget_set_has_tooltip(area, TRUE);
    g_signal_connect(area, "query-tooltip", G_CALLBACK(graph_tip), NULL);
    g_signal_connect(area, "scroll-event", G_CALLBACK(wheel), NULL);
    g_signal_connect(area, "button-press-event", G_CALLBACK(clicked), NULL);
    gtk_paned_pack2(GTK_PANED(paned), area, TRUE, FALSE);

    gtk_widget_show_all(win);
    show_open();                    /* the folded UPSes' categories hidden */
    g_idle_add(fit_sidebar, GINT_TO_POINTER(TRUE));

    /* The colors for the theme, now that the window has its style, and again
     * whenever the theme changes.  Not looked up while drawing: asking GTK's
     * style for a color then marks the window to be drawn again, and it was
     * redrawn sixty times a second.
     */
    pal = colorset();
    g_signal_connect(mainwin, "style-updated", G_CALLBACK(theme_changed), NULL);
    tick_plan();
    g_timeout_add_seconds(600, energy_save_all, NULL);

    /* The history of last time, from the files, before the first reading
     * (which names each UPS's model, so the idle table first)
     */
    idle_load(self);
    for (i = 0; i < nups; i++) {
        upss[i].tidle = idle_of_ident(upss[i].ident);
        load_history(i);
        energy_load(i);
        default_ticks(i);
    }

    /* One reader thread per UPS, so a host that doesn't answer doesn't
     * hold up the readings of the others.
     */
    for (i = 0; i < nups; i++) {
        upss[i].ival = upss[i].learned > 0 ? upss[i].learned : AUTO_FAST;
        g_thread_unref(g_thread_new(upss[i].label, worker, GINT_TO_POINTER(i)));
    }

    gtk_main();
    return 0;
}
