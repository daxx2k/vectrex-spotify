/* vectrex_av.c - Spotify AUDIO + VIDEO + CONTROLS bridge for PiTrex/Vectrex.
 *
 * Streams FIFO PCM -> Vectrex DAC @ 8 kHz on a SCHED_FIFO real-time thread
 * (lock-free ring buffer, 0 underruns), plus:
 *   1) VIDEO: periodic 2-line raster text (TITLE + ARTIST) drawn by FRAME-
 *      INTERLEAVING inside the RT loop. The one shared DAC is time-shared:
 *      each draw is a short, bounded audio mute. Samples that would have played
 *      during the draw are DROPPED (ring tail advanced) so playback stays
 *      time-synced instead of drifting/underrunning.
 *   2) CONTROLS: the RT loop reads the Vectrex buttons/joystick (VIA) during the
 *      interleave window, edge-detects presses, and sets an atomic action flag.
 *      A NON-RT thread performs the go-librespot HTTP POST (NEVER on RT thread).
 *   3) METADATA: a NON-RT thread reads /tmp/vx_nowplaying.txt (written ~1 Hz by
 *      nowplaying_poll.py) into a lock-free double buffer the RT loop draws from.
 *
 * The one-DAC hardware truth: drawing/reading the VIA cannot overlap emitting an
 * audio sample. So text costs a small periodic buzz. VX_DRAW_MODE picks the
 * trade-off (see below).
 *
 * Usage: sudo ./vectrex_av [fifo_path]
 *   env:
 *     VX_RATE       output rate (default 8000)
 *     VX_GAIN       gain applied before ->8-bit (default 1.5; loudness is mainly
 *                     controlled live by the joystick via go-librespot volume)
 *     VX_MARGIN_US  spin margin us (default 15)
 *     VX_PRIO       SCHED_FIFO prio (default 20)
 *     VX_DRAW_MODE  always | paused   (default always)
 *                     always = draw title+artist even while playing (~5% buzz)
 *                     paused = draw only when paused/stopped (0 audio impact
 *                              while playing; buttons still work via a cheap
 *                              VIA-only poll, no beam recal)
 *     VX_DRAW_HZ    interleave cadence Hz (default 25). Measured burst ~5 ms, so
 *                     duty loss ~= draw_hz * 5 ms: 25Hz~12.5%, 15Hz~7.5%, 10Hz~5%.
 *                     Higher = BRIGHTER/steadier text + more buzz; lower = dimmer/
 *                     flicker but cleaner audio.
 *     VX_BRIGHT     raster brightness 0..127 (default 110)
 *     TEXT SIZING (SCALE-TO-FILL-WIDTH). xSize is computed PER STRING so every
 *     line spans ~fill_w regardless of length => short titles become BIG/wide and
 *     the width is consistent (no per-update jitter). ySize tracks xSize, capped
 *     at -14 (int8 glyph-height limit). Joystick RIGHT/LEFT toggles the SHORT-
 *     title look (RIGHT = fixed scroll_xs size, LEFT = fill-width). LONG titles
 *     (more chars than fit at scroll_xs) AUTO-MARQUEE in every text mode:
 *       VX_FILL_W     target line span in pos-units (default 115 = usable width)
 *       VX_XS_MAX     max per-char width, hard <=127 (default 120)
 *       VX_XS_MIN     min per-char width before static-truncate (default 34)
 *       VX_SCROLL_XS  fixed per-char width while scrolling (default 85)
 *       VX_SCROLL     start with scroll on(1)/off(0) (default 1 = on, so long
 *                       titles marquee out of the box; joystick LEFT turns it off)
 *       VX_CW_PCT     per-char advance = xSize*CW_PCT/100 (default 15 = 0.15,
 *                       from vecho.c). Drives sizing math, centering & marquee.
 *       VX_USABLE_W   proven visible width in pos-units (default 115)
 *       VX_TITLE_Y / VX_ARTIST_Y  line top-Y (default 26 / -22)
 *       VX_XOFF       horizontal nudge if x=0 isn't screen center (default 0)
 *       VX_SCROLL_DIV marquee: advance 1 char per N bursts (4)
 *     (VX_TITLE_XS/YS, VX_ARTIST_XS/YS are legacy/ignored: size is now automatic.)
 *   Text is clamped to the safe centered area x in [-60,+57].
 *     VX_NP_FILE    metadata file (default /tmp/vx_nowplaying.txt)
 *     VX_API_HOST   go-librespot API host (default 127.0.0.1)
 *     VX_API_PORT   go-librespot API port (default 3678)
 *     VX_VOL_STEP   relative volume step for vol up/down (default 10)
 *     VX_CTRL       1=enable button/joystick controls (default 1)
 *   Spotify 3D LOGO: a genuinely EXTRUDED medallion = circle + 3 "sound-wave"
 *   bars, each with a FRONT face (+z) and BACK face (-z) plus connecting edges,
 *   so you see real THICKNESS as it turns (cube.c-style rotate X then Y, ortho
 *   project). Vector count is kept minimal (3*seg rim + 3*(2*arc+conn) bars) to
 *   protect the shared-DAC audio budget. Scale AND depth are MODE-DEPENDENT:
 *       VX_LOGO_SCALE_FULL   radius in LOGO-ONLY mode: big & centred, fills the
 *                              screen (default 56). Bigger = longer vectors.
 *       VX_LOGO_SCALE_SMALL  radius in BIG-LOGO+TEXT mode (default 40; alias
 *                              VX_LOGO_SCALE). Upper emblem; text in bottom band.
 *       VX_LOGO_DEPTH_FULL   half-thickness in LOGO-ONLY (default 12, fuller coin)
 *       VX_LOGO_DEPTH_SMALL  half-thickness in LOGO+TEXT (default 3, COIN-THIN)
 *       VX_LOGO_X / VX_LOGO_Y  logo centre for LOGO+TEXT (default 0 / 18 = upper)
 *       VX_LOGO_SEG           circle segments (default 12; lower=cheaper/cruder)
 *       VX_LOGO_SPIN          1=auto-spin, 0=static/hold (default 1)
 *       VX_LOGO_SPIN_DEG      auto Y-spin degrees per redraw (default 5)
 *       VX_LOGO_TILT          INITIAL X-tilt degrees (shows thickness; default 22)
 *       VX_LOGO_MANUAL_DEG    joystick orient nudge deg/redraw per unit (default 6)
 *       VX_LOGO_DRAW_DIV      redraw logo every Nth burst (default 2). Raise to 3
 *                              if the big full-screen 3D logo stutters audio (keeps
 *                              the thickness, trades redraw rate for audio budget).
 *       VX_LT_TITLE_Y / VX_LT_ARTIST_Y  bottom-band text Y in LOGO+TEXT
 *                              (default -40 / -58; clears the upper coin)
 *       VX_BRIGHT_ARTIST_PCT  artist intensity as % of VX_BRIGHT (default 72)
 *       VX_ARTIST_XS_PCT      artist width as % of title width (default 78)
 *   COMPOSITION: title is hero (full bright + wider); artist secondary (dimmer +
 *   narrower). TEXT ONLY uses generous vertical spacing. LOGO+TEXT puts a dominant
 *   coin-thin emblem in the UPPER half and BOTH marquees in a BOTTOM band so text
 *   never collides with the silhouette. LOGO ONLY fills the screen.
 *   The logo's ORIENTATION (yaw g_rot_y, pitch g_rot_x, spin) is SHARED runtime
 *   state that PERSISTS across mode changes: orient the big logo by hand, cycle to
 *   LOGO+TEXT, and the small coin renders at the SAME angles (just scaled + coin-
 *   thin). Auto-spin, if on, continues yaw from wherever the user left it; pitch
 *   (tilt) holds until nudged again.
 *
 *   Button map (joystick 1), works in ALL modes: 1=prev, 2=play/pause, 3=next.
 *   Button 4 CYCLES the visualization mode (edge-detected, non-RT effect):
 *       0 TEXT ONLY  ->  1 BIG LOGO + SCROLLING TEXT  ->  2 LOGO ONLY (big 3D)
 *       ->  3 OFF  ->  (wrap). Default = mode 1 (LOGO+TEXT), overridable with
 *       VX_VIZ_MODE. OFF draws nothing (cleanest audio); LOGO+TEXT / LOGO-ONLY
 *       are the heaviest on the shared DAC.
 *   Joystick is MODE-DEPENDENT:
 *       - LOGO ONLY (mode 2): joystick ORIENTS the 3D logo. X = yaw (Y-axis),
 *         Y = pitch/tilt (X-axis). Held = tumble; centred = auto-spin resumes
 *         (yaw), tilt holds. (NOT volume/scroll in this mode.)
 *       - TEXT ONLY & LOGO+TEXT: UP/DOWN = volume +/-, LEFT/RIGHT = text marquee
 *         scroll toggle (RIGHT on / LEFT off). (LOGO+TEXT always scrolls its text
 *         regardless, so the toggle mainly affects TEXT ONLY.)
 *       Axes act independently. All visuals + input keep running while PAUSED
 *       (idle draw path draws the current mode, mux muted, ~30 Hz).
 *
 *   IDLE / BOOT screen + silence mute (the DAC reaches the amp only via mux 0x86;
 *   at boot/idle/pause we park it at 0x81 so the speaker is truly silent -- this
 *   killed the "startup buzz". Drawing still moves the beam but never the amp):
 *       VX_IDLE_MUTE     1=auto-mute the amp on sustained silence (default 1)
 *       VX_SILENCE_MS    silent ms before muting (default 150)
 *       VX_SILENCE_THRESH |sample| <= this counts as silence (default 1)
 *       VX_IDLE_LOGO     1=show a small spinning "ready" coin at idle (default 1),
 *                          shown ONLY once the sidecar reports ready=1 (device up
 *                          & castable); before that the tube stays blank.
 *       VX_IDLE_LOGO_R   idle coin radius (default 22)
 *       VX_IDLE_LOGO_D   idle coin half-depth (default 2 = thin coin)
 *       VX_IDLE_CAP      caption under the coin (default "System Ready...",
 *                          folded to uppercase by the raster font)
 *       VX_IDLE_CAP_Y    caption top-Y, more negative = lower (default -56)
 *       VX_PREBUF_MS     audio buffered before playback starts (default 3000)
 *
 *   TELEMETRY (stderr -> journald, ~1 Hz, from telemetry_thread; free to leave on):
 *     TEL  ring=<samples buffered> min=<low-watermark this sec>(<seconds>)
 *          in=<frames/s decoded> out=<samples/s to DAC> under_1s=<underruns this
 *          sec> tot=<underruns total> draw_us=<last draw-burst cost> bursts=<draw+
 *          input passes> mode=<viz_mode> scr=<scroll_enabled> btn=0x<button mask>
 *          joy=<x,y> rot=<pitch,yaw deg> t=<title xSize x ySize> a=<artist ..>
 *          MARQ len=<title chars> on=<marqueeing?> off=<scroll offset>
 *     TEL2 amp=<DAC->amp armed?> ready=<sidecar ready> idle_mute=<enabled?>
 *     Health check: under_1s/tot ~ 0 with visuals OFF = clean audio. Inspect with
 *       journalctl -u vectrex-audio -n 20 | grep -aE 'TEL|CTRL'.
 */
#include <pitrex/pitrexio-gpio.h>
#include <vectrex/vectrexInterface.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <time.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/time.h>
#include <math.h>

/* PiTrex input caching: v_readButtons/v_readJoystick1Digital only actually read
 * once per "round" (guarded by ioDone bits); the bits are cleared by v_WaitRecal.
 * Since we DON'T call v_WaitRecal every burst (visuals-off / paused modes), we
 * MUST clear ioDone ourselves before reading, else buttons freeze on the cached
 * value. (Confirmed in vectrexInterface.c: "reset ioDone manually to zero".) */
extern uint8_t ioDone;

#define IN_RATE   44100
#define RING_SIZE (1 << 17)
#define RING_MASK (RING_SIZE - 1)

static int OUT_RATE = 8000;
static double GAIN = 1.5;   /* known-good baseline; loudness is controlled live via
                             * the joystick (go-librespot /player/volume, max=loud) */
static int reader_prio = 0;

static signed char ring[RING_SIZE];
static volatile size_t r_head = 0;
static volatile size_t r_tail = 0;
static volatile int running = 1;
static const char *fifo_path = "/tmp/spotify.fifo";
static volatile long underruns = 0;
static volatile long in_bytes = 0;
static volatile long out_samples = 0;
static volatile long draw_burst_us = 0;  /* last interleave burst length (µs) */
static volatile long draw_bursts = 0;    /* total interleave bursts done */

/* ---- video / metadata ---- */
enum { DRAW_ALWAYS = 0, DRAW_PAUSED = 1 };
static int draw_mode = DRAW_ALWAYS;
static int draw_hz = 25;  /* higher redraw = brighter/steadier text (~5ms burst => ~12.5% duty) */
static int brightness = 110;   /* raster intensity 0..127 (was 45, too dim) */
static int ctrl_enabled = 1;
static const char *np_file = "/tmp/vx_nowplaying.txt";

/* input debug (shown in telemetry so button presses can be verified remotely) */
static volatile int last_btn_mask = 0;
static volatile int last_joy_x = 0, last_joy_y = 0;

/* Big-text layout (all env-tunable). v_printStringRaster: xSize = per-char
 * horizontal scale (bigger = wider), ySize = per-row vertical step (negative;
 * |ySize|>=~9 selects the coarse/LARGE glyph regime), y = top of the glyph.
 * Coords are 8-bit Vectrex space (-128..127). Strings longer than what fits are
 * MARQUEE-scrolled (fixed visible char count => bounded, audio-safe draw cost). */
/* PROVEN big-text tier from shipping PiTrex apps (popup-menu.c / vecho.c).
 * Constants; the glyph size NEVER shrinks with title
 * length. Long titles are handled ONLY by horizontal marquee at this same size.
 *
 * GEOMETRY FACTS (grounded):
 *  - Raster glyphs are ~square and the HEIGHT is hard-capped: yoffset is int8 and
 *    accumulates 6*ySize, so |ySize| must stay <=~21; keep ySize >= -14 or glyphs
 *    garble. "As big as possible" therefore means FILL THE WIDTH, not tall letters.
 *  - Per-char advance = 0.15 * xSize (vecho.c: -(n/2)*6 at xSize=40). So a line
 *    fills the ~115-unit visible width when N ~= 770/xSize (xSize=70 -> ~11 chars).
 *  - The SAFE centered visible area is only x in [-60,+57], y in [-60,+69]
 *    (popup-menu.c). Starting at -110 (fonttest/vecho) OVERSCANS -> clipped.
 * Proven big tier: v_printStringRaster(-59, y, str, 70, -7, 0), line spacing ~16. */
static int title_xs = 70, title_ys = -7, title_y = 40;   /* TEXT ONLY: title high */
static int artist_xs = 70, artist_ys = -7, artist_y = -36; /* TEXT ONLY: artist low (generous gap) */
static int cw_pct = 15;      /* per-char advance (pos-units) = xSize * cw_pct/100
                              * (=0.15, from vecho.c). Drives centering start
                              * x = -(nchar*cw)/2 AND the marquee window; NOT size. */
static int usable_w = 115;   /* PROVEN visible width in pos-units (popup-menu tiers
                              * both span ~-59..+57). maxc = usable_w/cw ~= 770/xSize. */
static int x_off = 0;        /* absolute horizontal nudge (pos-units) if x=0 isn't center */
static int scroll_div = 4;   /* marquee advances 1 char every scroll_div draw bursts */

/* Visualization mode, cycled by button 4 (edge-detected). Order matches the
 * user's favourite flow: plain text, then the big spinning coin WITH scrolling
 * text framing it, then the full-screen 3D coin, then OFF (cleanest audio).
 * Default = TEXT ONLY (the confirmed-good full-screen text). */
enum { VIZ_TEXT = 0, VIZ_LOGO_TEXT = 1, VIZ_LOGO = 2, VIZ_OFF = 3, VIZ_COUNT = 4 };
static volatile int viz_mode = VIZ_LOGO_TEXT;  /* default: coin-upper + title/artist */

/* Spotify 3D EXTRUDED medallion (circle + 3 sound-wave bars, each with front and
 * back faces + connecting edges => real thickness). Minimal vector count to bound
 * the DAC time it steals from audio. Scale AND depth are MODE-DEPENDENT so the
 * LOGO-ONLY coin is big & fuller while the LOGO+TEXT coin is big but COIN-THIN. */
/* Composition (safe CRT area ~ y in [-60,+69], x in [-60,+57]):
 *  TEXT ONLY: title high / artist low, generous gap, title brighter+wider.
 *  LOGO+TEXT: dominant coin in UPPER half, BOTH text lines in a BOTTOM band
 *             so the marquee never collides with the silhouette.
 *  LOGO ONLY: full-screen coin at origin. */
static int logo_x = 0, logo_y = 18;   /* LOGO+TEXT: upper emblem (not dead-centre) */
static int logo_scale_small = 40;     /* LOGO+TEXT radius (dominant but clears bottom band) */
static int logo_scale_full = 56;      /* LOGO-ONLY radius (fills screen) */
static int logo_seg = 12;             /* circle segments (6..24) */
static volatile int logo_spin = 1;    /* VX_LOGO_SPIN: 1=auto-spin, 0=static/hold */
static int logo_spin_deg = 5;         /* auto Y-spin (yaw) degrees per redraw */
static int logo_depth_full = 12;      /* half-thickness in LOGO-ONLY (fuller coin) */
static int logo_depth_small = 3;      /* half-thickness in LOGO+TEXT (COIN-THIN) */
static int logo_tilt = 22;            /* INITIAL X-tilt degrees (seeds g_rot_x) */
static int logo_manual_deg = 6;       /* joystick orient nudge deg/redraw per unit deflection */
static int logo_draw_div = 2;         /* redraw logo every Nth burst (keeps 3D thickness,
                                       * halves heavy full-screen DAC theft; raise to 3 if
                                       * LOGO-ONLY still stutters, or lower VX_LOGO_SEG) */
static int lt_title_y  = -50;         /* LOGO+TEXT: title in BOTTOM band (clears logo) */
static int lt_artist_y = -62;         /* LOGO+TEXT: artist just below title */
static int bright_artist_pct = 72;    /* artist intensity = VX_BRIGHT * pct/100 */
static int artist_xs_pct = 78;        /* artist width = title width * pct/100 (hierarchy) */

/* SHARED PERSISTENT 3D-logo orientation. These survive button-4 mode changes so
 * the coin keeps the angle the user set by hand in LOGO-ONLY mode when it later
 * renders (scaled + coin-thin) in LOGO+TEXT. Only the RT thread touches them
 * (poll_input sets the manual deltas, draw_logo integrates), so plain doubles are
 * safe; telemetry reads them racily (fine for logging). */
static double g_rot_x = 0.0, g_rot_y = 0.0;      /* pitch (X-axis), yaw (Y-axis), radians */
static volatile int g_manual_dx = 0, g_manual_dy = 0; /* joystick deflection (LOGO-ONLY only) */

/* Text sizing. Two looks for SHORT titles, chosen by scroll_enabled (joystick L/R);
 * LONG titles (len > visible window at scroll_xs) always AUTO-MARQUEE:
 *  - scroll OFF (default): SCALE-TO-FILL-WIDTH for short lines (big/wide/static).
 *  - scroll ON: fixed scroll_xs size for short lines (static-centred).
 *  - either mode: if the string is longer than fits at scroll_xs (~11 chars),
 *    it marquee-scrolls at scroll_xs automatically (no toggle needed). */
static int fill_w = 115;   /* target span in pos-units (defaults to usable_w) */
static int xs_max = 120;   /* max per-char width (hard <=127 int8 raster cap) */
static int xs_min = 50;    /* min per-char width (TEXT ONLY: keep text big) */
static int scroll_xs = 85; /* TEXT ONLY bigger (was 70; 95 too aggressive for raster) */
static volatile int scroll_enabled = 1; /* default ON so titles marquee; LEFT=off */
/* computed sizes (published for telemetry so fill-width can be confirmed) */
static volatile int last_txs = 0, last_tys = 0, last_axs = 0, last_ays = 0;
/* marquee runtime proof: title length, whether it marquees, current offset */
static volatile int last_mlen = 0, last_mon = 0, last_moff = 0;

typedef struct { char title[64]; char artist[64]; int playing; } np_t;
static np_t np_buf[2];
static volatile int np_cur = 0;   /* published buffer index (double-buffer) */
static volatile int np_ready = 0; /* sidecar reports ready=1 => go-librespot up/castable */

/* Idle-buzz mute: the DAC is only routed to the amp (mux 0x86) when REAL audio is
 * flowing. Sustained near-zero output (paused stream writing digital silence, or
 * the boot/idle state) parks the mux OFF (0x81) so the speaker is truly silent;
 * the first non-silent sample re-arms instantly (no crackle). */
static int idle_mute = 1;            /* VX_IDLE_MUTE: 1=enable silence auto-mute */
static int silence_thresh = 1;       /* |sample| <= this counts as silence */
static long silence_hold = 1200;     /* consecutive silent samples before muting (set from ms) */
static volatile int amp_on = 0;      /* current mux state: 1=DAC->amp armed */

/* Idle "ready" indicator: a small centred spinning 3D logo shown when the device
 * is READY (np_ready) but no track is loaded (boot-idle / stopped). Signals the
 * user the Vectrex is up and castable. Before ready => blank (unambiguous). */
static int idle_logo = 1;            /* VX_IDLE_LOGO: 1=show ready spinner at idle */
static int idle_logo_r = 22;         /* ready-logo radius (small, few vectors) */
static int idle_logo_d = 2;          /* ready-logo half-depth (thin coin) */
/* Caption under the ready coin. NOTE: the Vectrex ROM raster font is UPPERCASE-
 * only (lowercase p-z render as garbage), so sanitize_font() folds this to caps
 * at startup -> it displays as "SYSTEM READY...". The source keeps the requested
 * mixed-case wording as the intent of record. */
static char idle_caption[32] = "System Ready...";  /* VX_IDLE_CAP */
static int idle_cap_y = -56;         /* caption top-Y: well BELOW the coin (extra separation, in safe area) */

/* ---- controls ---- */
enum { ACT_NONE = 0, ACT_PREV, ACT_PLAYPAUSE, ACT_NEXT, ACT_VOLUP, ACT_VOLDOWN };
static volatile int pending_action = ACT_NONE;
static char api_host[64] = "127.0.0.1";
static int api_port = 3678;
static int vol_step = 10;

static inline size_t ring_count(void) {
  size_t h = __atomic_load_n(&r_head, __ATOMIC_ACQUIRE);
  size_t t = __atomic_load_n(&r_tail, __ATOMIC_ACQUIRE);
  return (h - t) & RING_MASK;
}

static void msleep_us(long us) {
  struct timespec ts = { us / 1000000, (us % 1000000) * 1000 };
  nanosleep(&ts, NULL);
}

static inline void ring_push(signed char v) {
  size_t next = (r_head + 1) & RING_MASK;
  while (running && next == __atomic_load_n(&r_tail, __ATOMIC_ACQUIRE))
    msleep_us(1000);
  ring[r_head] = v;
  __atomic_store_n(&r_head, next, __ATOMIC_RELEASE);
}

/* Reader: FIFO s16le stereo -> mono -> resample -> 8-bit -> ring. Unchanged. */
static void *reader_thread(void *arg) {
  (void)arg;
  if (reader_prio > 0) {
    struct sched_param rp; rp.sched_priority = reader_prio;
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &rp) != 0)
      fprintf(stderr, "WARNING: reader SCHED_FIFO not set\n");
  }
  enum { BUFSZ = 16384 };
  unsigned char buf[BUFSZ];
  long acc = 0, icount = 0, phase = 0;
  while (running) {
    int fd = open(fifo_path, O_RDWR);
    if (fd < 0) { msleep_us(200000); continue; }
    int rem = 0;
    while (running) {
      ssize_t n = read(fd, buf + rem, sizeof(buf) - rem);
      if (n == 0) { msleep_us(2000); continue; }
      if (n < 0) break;
      in_bytes += n;
      int total = rem + (int)n, i = 0;
      while (i + 4 <= total) {
        int16_t l = (int16_t)(buf[i]     | (buf[i + 1] << 8));
        int16_t r = (int16_t)(buf[i + 2] | (buf[i + 3] << 8));
        i += 4;
        acc += ((int)l + (int)r) / 2; icount++;
        phase += OUT_RATE;
        if (phase >= IN_RATE) {
          phase -= IN_RATE;
          long avg = (icount > 0) ? acc / icount : 0;
          avg = (long)(avg * GAIN);
          avg >>= 8;
          if (avg > 127) avg = 127;
          if (avg < -128) avg = -128;
          ring_push((signed char)avg);
          out_samples++;
          acc = 0; icount = 0;
        }
      }
      rem = total - i;
      if (rem > 0) memmove(buf, buf + i, rem);
    }
    close(fd);
  }
  return NULL;
}

static void on_sig(int s) { (void)s; running = 0; }

/* Telemetry: normal-prio, ~1 Hz logging. Unchanged. */
static void *telemetry_thread(void *arg) {
  (void)arg;
  long last_under = -1, last_in = 0, last_out = 0;
  while (running) {
    size_t mn = RING_SIZE;
    for (int k = 0; k < 100 && running; k++) {
      size_t cc = ring_count();
      if (cc < mn) mn = cc;
      msleep_us(10000);
    }
    long u = underruns, ib = in_bytes, os = out_samples;
    if (last_under < 0) { last_under = u; last_in = ib; last_out = os; }
    int rxd = ((int)(g_rot_x * 180.0 / M_PI)) % 360;
    int ryd = ((int)(g_rot_y * 180.0 / M_PI)) % 360;
    fprintf(stderr, "TEL ring=%zu min=%zu(%.2fs) in=%ld fr/s out=%ld/s under_1s=%ld tot=%ld draw_us=%ld bursts=%ld mode=%d scr=%d btn=0x%x joy=%d,%d rot=%d,%d t=%dx%d a=%dx%d MARQ len=%d on=%d off=%d\n",
            ring_count(), mn, (double)mn / OUT_RATE,
            (ib - last_in) / 4, os - last_out, u - last_under, u,
            draw_burst_us, draw_bursts, __atomic_load_n(&viz_mode, __ATOMIC_ACQUIRE),
            __atomic_load_n(&scroll_enabled, __ATOMIC_ACQUIRE),
            last_btn_mask, last_joy_x, last_joy_y, rxd, ryd,
            last_txs, last_tys, last_axs, last_ays,
            last_mlen, last_mon, last_moff);
    fprintf(stderr, "TEL2 amp=%d ready=%d idle_mute=%d\n",
            __atomic_load_n(&amp_on, __ATOMIC_ACQUIRE),
            __atomic_load_n(&np_ready, __ATOMIC_ACQUIRE), idle_mute);
    last_under = u; last_in = ib; last_out = os;
  }
  return NULL;
}

/* Fold a string to the PiTrex default raster font (0x20..0x6f, ONLY UPPERCASE
 * letters supported; lowercase p-z and non-ASCII draw as garbage). Uppercase
 * a-z, clamp to 0x20..0x5F, replace anything else with '?'. Defense in depth:
 * nowplaying_poll.py already sanitizes, but never trust the file blindly. */
static void sanitize_font(char *s) {
  for (; *s; s++) {
    unsigned char ch = (unsigned char)*s;
    if (ch >= 'a' && ch <= 'z') ch = (unsigned char)(ch - 32);
    if (ch < 0x20 || ch > 0x5F) ch = '?';
    *s = (char)ch;
  }
}

/* ---- metadata file -> double buffer (NON-RT) ---- */
static void np_load_file(void) {
  FILE *f = fopen(np_file, "r");
  if (!f) return;
  char line[256];
  char title[64] = "", artist[64] = ""; int playing = 0, ready = 0;
  while (fgets(line, sizeof(line), f)) {
    char *nl = strchr(line, '\n'); if (nl) *nl = '\0';
    if (!strncmp(line, "title=", 6))       { strncpy(title, line + 6, sizeof(title) - 1); title[sizeof(title)-1]='\0'; }
    else if (!strncmp(line, "artist=", 7)) { strncpy(artist, line + 7, sizeof(artist) - 1); artist[sizeof(artist)-1]='\0'; }
    else if (!strncmp(line, "status=", 7)) { playing = !strcmp(line + 7, "playing"); }
    else if (!strncmp(line, "ready=", 6))  { ready = atoi(line + 6); }
  }
  fclose(f);
  sanitize_font(title);
  sanitize_font(artist);
  int back = 1 - __atomic_load_n(&np_cur, __ATOMIC_ACQUIRE);
  strcpy(np_buf[back].title, title);
  strcpy(np_buf[back].artist, artist);
  np_buf[back].playing = playing;
  __atomic_store_n(&np_cur, back, __ATOMIC_RELEASE);  /* publish */
  __atomic_store_n(&np_ready, ready, __ATOMIC_RELEASE);
}

/* ---- minimal HTTP POST (NON-RT). Fire-and-read-then-close. ---- */
static void http_post(const char *path, const char *body) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return;
  struct timeval tv = { 2, 0 };
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  struct sockaddr_in a; memset(&a, 0, sizeof(a));
  a.sin_family = AF_INET;
  a.sin_port = htons((uint16_t)api_port);
  if (inet_pton(AF_INET, api_host, &a.sin_addr) != 1) { close(fd); return; }
  if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
    fprintf(stderr, "CTRL POST %s -> connect failed\n", path);
    close(fd); return;
  }
  char req[512];
  int n = snprintf(req, sizeof(req),
      "POST %s HTTP/1.1\r\nHost: %s:%d\r\nContent-Type: application/json\r\n"
      "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
      path, api_host, api_port, strlen(body), body);
  if (n > 0 && n < (int)sizeof(req)) {           /* write-all: don't assume one write suffices */
    size_t off = 0;
    while (off < (size_t)n) {
      ssize_t w = write(fd, req + off, (size_t)n - off);
      if (w <= 0) break;
      off += (size_t)w;
    }
  }
  char resp[128]; ssize_t g = read(fd, resp, sizeof(resp) - 1);
  if (g > 0) { resp[g] = '\0'; char *e = strchr(resp, '\r'); if (e) *e = '\0';
               fprintf(stderr, "CTRL POST %s -> %s\n", path, resp); }
  else fprintf(stderr, "CTRL POST %s -> (no response)\n", path);
  close(fd);
}

static void do_action(int act) {
  char body[64];
  switch (act) {
    case ACT_PREV:      http_post("/player/prev", ""); break;
    case ACT_PLAYPAUSE: http_post("/player/playpause", ""); break;
    case ACT_NEXT:      http_post("/player/next", ""); break;
    case ACT_VOLUP:
      snprintf(body, sizeof(body), "{\"volume\":%d,\"relative\":true}", vol_step);
      http_post("/player/volume", body); break;
    case ACT_VOLDOWN:
      snprintf(body, sizeof(body), "{\"volume\":%d,\"relative\":true}", -vol_step);
      http_post("/player/volume", body); break;
    default: break;
  }
}

/* Control+metadata thread (NON-RT): consumes button actions (HTTP) fast, and
 * reloads the metadata file ~1 Hz. All blocking I/O lives here, never on RT. */
static void *control_thread(void *arg) {
  (void)arg;
  int tick = 0;
  np_load_file();
  while (running) {
    int act = __atomic_exchange_n(&pending_action, ACT_NONE, __ATOMIC_ACQ_REL);
    if (act != ACT_NONE) do_action(act);
    if (++tick >= 50) { tick = 0; np_load_file(); }  /* 50 * 20ms = 1 s */
    msleep_us(20000);
  }
  return NULL;
}

static void ts_add_ns(struct timespec *t, long ns) {
  t->tv_nsec += ns;
  while (t->tv_nsec >= 1000000000L) { t->tv_nsec -= 1000000000L; t->tv_sec++; }
  while (t->tv_nsec < 0)            { t->tv_nsec += 1000000000L; t->tv_sec--; }
}

static inline int ts_reached(const struct timespec *now, const struct timespec *dl) {
  return now->tv_sec > dl->tv_sec ||
         (now->tv_sec == dl->tv_sec && now->tv_nsec >= dl->tv_nsec);
}

static inline long ts_diff_ns(const struct timespec *a, const struct timespec *b) {
  return (a->tv_sec - b->tv_sec) * 1000000000L + (a->tv_nsec - b->tv_nsec);
}

/* Advance-per-char in pos-units for a given xSize (0.15*xSize by default). */
static inline int char_adv(int xs) {
  int cw = xs * (cw_pct > 0 ? cw_pct : 15) / 100;
  return cw < 1 ? 1 : cw;
}
/* Proportional glyph height for a width, capped at the int8 raster limit (-14). */
static inline int ys_for(int xs) {
  int ys = -(xs / 10);            /* ~0.1*xSize (70 -> -7, matches proven tier) */
  if (ys > -4) ys = -4;
  if (ys < -14) ys = -14;
  return ys;
}

/* Visible char count for a given xSize within fill_w. */
static inline int scroll_max_chars(int xs) {
  int fw = (fill_w > 0) ? fill_w : usable_w;
  int cw = char_adv(xs);
  int maxc = fw / cw;
  if (maxc < 4) maxc = 4;
  if (maxc > 40) maxc = 40;
  return maxc;
}

/* Draw one big text line. `slot` (0=title,1=artist) selects where to publish the
 * computed size for telemetry. `scroll` selects the look (caller decides: the
 * scroll_enabled flag in TEXT-ONLY, or forced-on in LOGO+TEXT):
 *   scroll==0 : SCALE-TO-FILL-WIDTH static for SHORT lines; LONG lines (more
 *               chars than fit at scroll_xs) AUTO-MARQUEE at scroll_xs so titles
 *               scroll without needing the joystick toggle.
 *   scroll==1 : FIXED large size (scroll_xs) + MARQUEE if it doesn't fit; lines
 *               that fit are shown static-centred at scroll_xs.
 * Artist lines are drawn slightly smaller (artist_xs_pct) for hierarchy.
 * `bright` is the per-line intensity (title full, artist dimmed).
 * Joystick RIGHT/LEFT toggles scroll_enabled (short-title look); long titles
 * always marquee regardless. `frame` (burst counter) advances the marquee. */
static void draw_text_line(const char *s, int y, int slot, unsigned frame,
                           int scroll, int bright) {
  int len = (int)strlen(s);
  if (len == 0) return;
  int fw = (fill_w > 0) ? fill_w : usable_w;

  char buf[48];
  const char *draw = s;
  int nshown = len, xs, marquee = 0;

  int xs_scroll = scroll_xs;
  if (xs_scroll > xs_max) xs_scroll = xs_max;
  if (xs_scroll < 8) xs_scroll = 8;
  if (slot == 1 && artist_xs_pct > 0 && artist_xs_pct < 100) {
    xs_scroll = xs_scroll * artist_xs_pct / 100;
    if (xs_scroll < 40) xs_scroll = 40;
  }
  int maxc_scroll = scroll_max_chars(xs_scroll);
  /* LONG titles ALWAYS marquee (scroll flag only affects short-title look). */
  int must_marquee = (len > maxc_scroll);

  if (scroll || must_marquee) {
    xs = xs_scroll;
    if (must_marquee) { marquee = 1; nshown = maxc_scroll; }
  } else {
    int cwp = (cw_pct > 0) ? cw_pct : 15;
    xs = (fw * 100) / (cwp * len);
    if (xs > xs_max) xs = xs_max;
    if (slot == 1 && artist_xs_pct > 0 && artist_xs_pct < 100)
      xs = xs * artist_xs_pct / 100;
    if (xs < xs_min) xs = xs_min;
  }

  int off = 0;
  if (marquee) {
    int gap = 4, period = len + gap;
    off = (int)((frame / (unsigned)(scroll_div > 0 ? scroll_div : 4)) % (unsigned)period);
    for (int i = 0; i < nshown; i++) {
      int idx = (off + i) % period;
      buf[i] = (idx < len) ? s[idx] : ' ';
    }
    buf[nshown] = '\0';
    draw = buf;
  }
  if (slot == 0) { last_mlen = len; last_mon = marquee; last_moff = off; }

  int ys = ys_for(xs);
  int cw = char_adv(xs);
  int total = nshown * cw;
  int x = -total / 2 + x_off;
  if (x < -60) x = -60;
  if (x > 57) x = 57;

  if (slot == 0) { last_txs = xs; last_tys = ys; }
  else           { last_axs = xs; last_ays = ys; }
  if (bright < 0) bright = 0;
  if (bright > 127) bright = 127;
  v_setBrightness(bright);
  v_printStringRaster((int8_t)x, (int8_t)y, (char *)draw, (int8_t)xs, (int8_t)ys, 0);
}

/* GENUINE 3D EXTRUDED Spotify medallion at screen centre (cx,cy), radius R,
 * half-thickness d (mode-dependent: fuller in LOGO-ONLY, coin-thin in LOGO+TEXT).
 * The circle AND all 3 sound-wave bars are extruded: each has a front face (@+d)
 * and a back face (@-d) plus connecting edges, so real thickness shows on every
 * element as it turns. Uses the SHARED PERSISTENT orientation (g_rot_x pitch,
 * g_rot_y yaw): advanced once per redraw here from auto-spin + the joystick
 * deltas (nonzero only in LOGO-ONLY mode) so the angle persists across modes.
 * cube.c approach: rotate X (pitch) then Y (yaw), orthographic project (x256).
 * Vector count = 3*seg (rim) + 3*(2*arc_seg + arcn) (bars) ~= 3*12 + 3*10 = 66. */
#define L3_MAXV 160
static void draw_logo(int cx, int cy, int R, int d) {
  if (R < 4) R = 4; if (R > 58) R = 58;
  int nseg = logo_seg; if (nseg < 6) nseg = 6; if (nseg > 24) nseg = 24;
  if (d < 0) d = 0; if (d > R) d = R;
  const int arc_seg = 3, arcn = arc_seg + 1;

  /* Advance the SHARED orientation once per redraw. Auto-spin (if on) adds to yaw;
   * the joystick deltas (set ONLY in LOGO-ONLY mode) add manual yaw/pitch on top.
   * In other modes the deltas are 0 so the coin simply keeps auto-spinning from
   * wherever the user last left it; if spin is off it holds the exact angle. */
  double spin = __atomic_load_n(&logo_spin, __ATOMIC_ACQUIRE)
              ? (double)logo_spin_deg * (M_PI / 180.0) : 0.0;
  double mrate = (double)logo_manual_deg * (M_PI / 180.0);
  g_rot_y += spin + (double)g_manual_dx * mrate;   /* yaw: auto-spin + joystick X */
  g_rot_x += (double)g_manual_dy * mrate;          /* pitch/tilt: joystick Y (holds) */
  double sinx = sin(g_rot_x), cosx = cos(g_rot_x);
  double siny = sin(g_rot_y), cosy = cos(g_rot_y);

  double lx[L3_MAXV], ly[L3_MAXV], lz[L3_MAXV];
  int n = 0, front0, back0, arcf[3], arcb[3];

  front0 = n;
  for (int i = 0; i < nseg; i++) { double a = 2*M_PI*i/nseg; lx[n]=R*cos(a); ly[n]=R*sin(a); lz[n]=+d; n++; }
  back0 = n;
  for (int i = 0; i < nseg; i++) { double a = 2*M_PI*i/nseg; lx[n]=R*cos(a); ly[n]=R*sin(a); lz[n]=-d; n++; }
  double byk[3] = { R*0.30, -R*0.02, -R*0.30 };  /* arc baselines (top widest) */
  double hwk[3] = { R*0.62,  R*0.48,  R*0.32 };  /* arc half-widths */
  double buk[3] = { R*0.34,  R*0.30,  R*0.24 };  /* arc bulges (upward) */
  for (int k = 0; k < 3; k++) {                  /* front bars @ +d */
    arcf[k] = n;
    for (int j = 0; j < arcn; j++) { double t = (double)j / arc_seg;
      lx[n] = -hwk[k] + 2*hwk[k]*t; ly[n] = byk[k] + buk[k]*4*t*(1-t); lz[n] = +d; n++; }
  }
  for (int k = 0; k < 3; k++) {                  /* back bars @ -d (extrudes the bars) */
    arcb[k] = n;
    for (int j = 0; j < arcn; j++) { double t = (double)j / arc_seg;
      lx[n] = -hwk[k] + 2*hwk[k]*t; ly[n] = byk[k] + buk[k]*4*t*(1-t); lz[n] = -d; n++; }
  }

  int sx[L3_MAXV], sy[L3_MAXV];
  for (int i = 0; i < n; i++) {
    double x = lx[i], y = ly[i], z = lz[i];
    double yt = y*cosx - z*sinx, zt = y*sinx + z*cosx; y = yt; z = zt; /* X pitch */
    double xt = x*cosy - z*siny; x = xt;                              /* Y yaw (ortho: drop z) */
    sx[i] = cx + (int)lround(x);
    sy[i] = cy + (int)lround(y);
  }

  #define L3LINE(a,b) v_directDraw32(sx[a]*256, sy[a]*256, sx[b]*256, sy[b]*256, (uint8_t)brightness)
  for (int i = 0; i < nseg; i++) L3LINE(front0+i, front0+(i+1)%nseg);   /* front rim */
  for (int i = 0; i < nseg; i++) L3LINE(back0+i,  back0+(i+1)%nseg);    /* back rim */
  for (int i = 0; i < nseg; i++) L3LINE(front0+i, back0+i);             /* rim thickness */
  for (int k = 0; k < 3; k++) {
    for (int j = 0; j < arcn-1; j++) L3LINE(arcf[k]+j, arcf[k]+j+1);    /* front bar */
    for (int j = 0; j < arcn-1; j++) L3LINE(arcb[k]+j, arcb[k]+j+1);    /* back bar */
    for (int j = 0; j < arcn;   j++) L3LINE(arcf[k]+j, arcb[k]+j);      /* bar thickness */
  }
  #undef L3LINE
}

/* Edge-detect buttons+joystick, set a pending action (don't overwrite one that
 * hasn't been consumed yet). Called from the RT loop *inside* the VIA window. */
static void poll_input(int read_joy) {
  static int prev_mask = 0, prev_x = 0, prev_y = 0;
  ioDone = 0;                          /* CRITICAL: force fresh read every burst */
  uint8_t mask = v_readButtons() & 0x0f;
  last_btn_mask = mask;
  int x = prev_x, y = prev_y;          /* keep last if not reading joystick */
  if (read_joy) {                      /* joystick read is expensive (settle delays) */
    v_readJoystick1Digital();
    x = currentJoy1X; y = currentJoy1Y;
    last_joy_x = x; last_joy_y = y;
  }
  int act = ACT_NONE;
  int mode = __atomic_load_n(&viz_mode, __ATOMIC_ACQUIRE);

  /* Button 4 = CYCLE visualization mode (LOCAL, not an API action). Works in ALL
   * modes: TEXT -> LOGO+TEXT -> LOGO -> OFF -> wrap. */
  if ((mask & 0x08) && !(prev_mask & 0x08)) {
    __atomic_store_n(&viz_mode, (mode + 1) % VIZ_COUNT, __ATOMIC_RELEASE);
  }

  /* Buttons 1/2/3 = prev / play-pause / next (edge-detected). Work in ALL modes. */
  if ((mask & 0x01) && !(prev_mask & 0x01)) act = ACT_PREV;       /* button 1 */
  else if ((mask & 0x02) && !(prev_mask & 0x02)) act = ACT_PLAYPAUSE; /* button 2 */
  else if ((mask & 0x04) && !(prev_mask & 0x04)) act = ACT_NEXT;  /* button 3 */

  /* Joystick is MODE-DEPENDENT. */
  if (mode == VIZ_LOGO) {
    /* LOGO ONLY (big 3D coin): joystick ORIENTS the logo, NOT volume/scroll.
     * Level-based (continuous while held), not edge: X = yaw (Y-axis), Y = pitch
     * (X-axis). draw_logo integrates these into the SHARED persistent angles each
     * redraw. Centred (0,0) => deltas 0 => auto-spin resumes (yaw), pitch holds. */
    g_manual_dx = (x > 0) ? 1 : (x < 0 ? -1 : 0);
    g_manual_dy = (y > 0) ? 1 : (y < 0 ? -1 : 0);
  } else {
    /* TEXT ONLY / LOGO+TEXT: joystick = volume (up/down) + scroll toggle (L/R).
     * Zero the orient deltas so the logo (LOGO+TEXT) holds its persisted angle
     * and just auto-spins; it is NOT re-oriented in these modes. */
    g_manual_dx = 0; g_manual_dy = 0;
    if (act == ACT_NONE) {
      if (y > 0 && prev_y <= 0) act = ACT_VOLUP;                  /* joy up = vol+ */
      else if (y < 0 && prev_y >= 0) act = ACT_VOLDOWN;          /* joy down = vol- */
    }
    if (x > 0 && prev_x <= 0) __atomic_store_n(&scroll_enabled, 1, __ATOMIC_RELEASE);
    else if (x < 0 && prev_x >= 0) __atomic_store_n(&scroll_enabled, 0, __ATOMIC_RELEASE);
  }

  prev_mask = mask; prev_x = x; prev_y = y;

  if (act != ACT_NONE) {
    int expected = ACT_NONE;
    __atomic_compare_exchange_n(&pending_action, &expected, act, 0,
                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
  }
}

/* One interleave burst: silence DAC, read input, draw, restore the audio mux.
 * `streaming`=1 in the RT audio loop (real samples flowing), 0 in the boot-
 * prebuffer / underrun / paused wait. The DAC->amp mux is driven purely by the
 * global amp_on (set by the streaming silence-detector, forced 0 while idle) so
 * idle NEVER routes beam/joystick activity to the amp -> no idle buzz.
 * Draw target:
 *   - streaming, OR idle-with-a-track (paused persistence): the current viz mode.
 *   - idle with NO track: if READY, a small centred spinning "ready" logo; else
 *     (still booting / go-librespot down) blank. */
static void input_and_draw(int streaming) {
  int c = __atomic_load_n(&np_cur, __ATOMIC_ACQUIRE);
  int playing = np_buf[c].playing;
  int have_track = np_buf[c].title[0] || np_buf[c].artist[0];
  int ready = __atomic_load_n(&np_ready, __ATOMIC_ACQUIRE);
  int mode = __atomic_load_n(&viz_mode, __ATOMIC_ACQUIRE);
  int gate = (draw_mode == DRAW_ALWAYS) || !playing;
  int show_mode = streaming || have_track;    /* normal viz vs idle-ready indicator */
  int want_text = show_mode && gate && (mode == VIZ_TEXT || mode == VIZ_LOGO_TEXT);
  int want_logo = show_mode && gate && (mode == VIZ_LOGO || mode == VIZ_LOGO_TEXT);
  int logo_now = want_logo &&
      (logo_draw_div <= 1 || (draw_bursts % (unsigned)logo_draw_div) == 0);
  /* Idle "ready" spinner: only when idle (no track) AND device is ready. */
  int ready_logo = !show_mode && idle_logo && ready;
  int drawing = want_text || logo_now || ready_logo;

  SET(VIA_port_a, 0);                 /* silence during VIA access (no DC click) */
  int read_joy = (want_text || want_logo) || ((draw_bursts & 7) == 0);
  if (ctrl_enabled) poll_input(read_joy);

  if (drawing) {
    v_WaitRecal();                     /* re-zero beam (also clears ioDone) */
    int bright_art = brightness * bright_artist_pct / 100;
    if (bright_art < 20) bright_art = 20;
    if (bright_art > 127) bright_art = 127;
    if (ready_logo) {                  /* small centred spinning readiness emblem */
      v_setBrightness(brightness);
      draw_logo(0, 0, idle_logo_r, idle_logo_d);
      /* caption centered below the coin: fixed small size, static, no marquee
       * (drawn directly to avoid the fill/marquee sizing path). */
      int clen = (int)strlen(idle_caption);
      if (clen > 0) {
        int cxs = 34, ccw = cxs * (cw_pct > 0 ? cw_pct : 15) / 100;
        int cx = -(clen * ccw) / 2 + x_off;
        if (cx < -60) cx = -60; if (cx > 57) cx = 57;
        v_printStringRaster((int8_t)cx, (int8_t)idle_cap_y, idle_caption,
                            (int8_t)cxs, (int8_t)ys_for(cxs), 0);
      }
    }
    if (logo_now) {
      v_setBrightness(brightness);     /* logo = full intensity (visual anchor) */
      if (mode == VIZ_LOGO)            /* LOGO ONLY: big & fuller, centred, fills screen */
        draw_logo(0, 0, logo_scale_full, logo_depth_full);
      else                             /* LOGO+TEXT: upper emblem, coin-thin */
        draw_logo(logo_x, logo_y, logo_scale_small, logo_depth_small);
    }
    if (want_text) {
      unsigned fr = (unsigned)draw_bursts;
      if (mode == VIZ_LOGO_TEXT) {     /* bottom text band, forced scroll, hierarchy */
        draw_text_line(np_buf[c].title,  lt_title_y,  0, fr, 1, brightness);
        draw_text_line(np_buf[c].artist, lt_artist_y, 1, fr, 1, bright_art);
      } else {                          /* TEXT ONLY: fill-width, scroll togglable */
        int scr = __atomic_load_n(&scroll_enabled, __ATOMIC_ACQUIRE);
        draw_text_line(np_buf[c].title,  title_y,  0, fr, scr, brightness);
        draw_text_line(np_buf[c].artist, artist_y, 1, fr, scr, bright_art);
      }
    }
  }

  /* Mux driven by amp_on ONLY: armed (0x86) when the streaming detector sees real
   * audio; OFF (0x81) whenever silent/idle so no beam/joystick activity reaches
   * the amp. This is the idle-buzz fix. */
  if (__atomic_load_n(&amp_on, __ATOMIC_ACQUIRE)) {
    SET(VIA_port_b, 0x86);
  } else {
    SET(VIA_port_a, 0);
    SET(VIA_port_b, 0x81);
  }
  DELAY_CYCLES(4);
}

int main(int argc, char **argv) {
  if (argc > 1) fifo_path = argv[1];
  const char *e;
  if ((e = getenv("VX_GAIN"))) GAIN = atof(e);
  if ((e = getenv("VX_RATE"))) OUT_RATE = atoi(e);
  if (OUT_RATE < 3000) OUT_RATE = 3000;
  if (OUT_RATE > 48000) OUT_RATE = 48000;   /* clamp: absurd rates starve the CPU */
  long silence_ms = 150;
  if ((e = getenv("VX_IDLE_MUTE"))) idle_mute = atoi(e) ? 1 : 0;
  if ((e = getenv("VX_SILENCE_MS"))) silence_ms = atol(e);
  if ((e = getenv("VX_SILENCE_THRESH"))) silence_thresh = atoi(e);
  if ((e = getenv("VX_IDLE_LOGO"))) idle_logo = atoi(e) ? 1 : 0;
  if ((e = getenv("VX_IDLE_LOGO_R"))) idle_logo_r = atoi(e);
  if ((e = getenv("VX_IDLE_LOGO_D"))) idle_logo_d = atoi(e);
  if ((e = getenv("VX_IDLE_CAP"))) { strncpy(idle_caption, e, sizeof(idle_caption) - 1); idle_caption[sizeof(idle_caption)-1]='\0'; }
  if ((e = getenv("VX_IDLE_CAP_Y"))) idle_cap_y = atoi(e);
  sanitize_font(idle_caption);         /* raster font: uppercase/in-range only */
  long margin_ns = 15000;
  if ((e = getenv("VX_MARGIN_US"))) margin_ns = atol(e) * 1000L;
  int prio = 20;
  if ((e = getenv("VX_PRIO"))) prio = atoi(e);
  if ((e = getenv("VX_READER_PRIO"))) reader_prio = atoi(e);
  if ((e = getenv("VX_DRAW_MODE"))) draw_mode = strcmp(e, "paused") ? DRAW_ALWAYS : DRAW_PAUSED;
  if ((e = getenv("VX_DRAW_HZ"))) draw_hz = atoi(e);
  if (draw_hz < 1) draw_hz = 1; if (draw_hz > 50) draw_hz = 50;
  if ((e = getenv("VX_BRIGHT"))) brightness = atoi(e);
  if ((e = getenv("VX_TITLE_XS"))) title_xs = atoi(e);
  if ((e = getenv("VX_TITLE_YS"))) title_ys = atoi(e);
  if ((e = getenv("VX_TITLE_Y")))  title_y  = atoi(e);
  if ((e = getenv("VX_ARTIST_XS"))) artist_xs = atoi(e);
  if ((e = getenv("VX_ARTIST_YS"))) artist_ys = atoi(e);
  if ((e = getenv("VX_ARTIST_Y")))  artist_y  = atoi(e);
  if ((e = getenv("VX_CW_PCT"))) cw_pct = atoi(e);
  if ((e = getenv("VX_USABLE_W"))) usable_w = atoi(e);
  if ((e = getenv("VX_XOFF"))) x_off = atoi(e);
  if ((e = getenv("VX_SCROLL_DIV"))) scroll_div = atoi(e);
  if ((e = getenv("VX_LOGO_X"))) logo_x = atoi(e);
  if ((e = getenv("VX_LOGO_Y"))) logo_y = atoi(e);
  if ((e = getenv("VX_LOGO_SCALE"))) logo_scale_small = atoi(e);        /* legacy alias */
  if ((e = getenv("VX_LOGO_SCALE_SMALL"))) logo_scale_small = atoi(e);  /* LOGO+TEXT */
  if ((e = getenv("VX_LOGO_SCALE_FULL"))) logo_scale_full = atoi(e);    /* LOGO ONLY */
  if ((e = getenv("VX_LOGO_SEG"))) logo_seg = atoi(e);
  if ((e = getenv("VX_LOGO_SPIN"))) logo_spin = atoi(e) ? 1 : 0;
  if ((e = getenv("VX_LOGO_SPIN_DEG"))) logo_spin_deg = atoi(e);
  if ((e = getenv("VX_LOGO_DEPTH"))) logo_depth_full = atoi(e);         /* legacy alias -> full */
  if ((e = getenv("VX_LOGO_DEPTH_FULL"))) logo_depth_full = atoi(e);    /* LOGO ONLY */
  if ((e = getenv("VX_LOGO_DEPTH_SMALL"))) logo_depth_small = atoi(e);  /* LOGO+TEXT (coin-thin) */
  if ((e = getenv("VX_LOGO_TILT"))) logo_tilt = atoi(e);
  if ((e = getenv("VX_LOGO_MANUAL_DEG"))) logo_manual_deg = atoi(e);
  if ((e = getenv("VX_LT_TITLE_Y"))) lt_title_y = atoi(e);
  if ((e = getenv("VX_LT_ARTIST_Y"))) lt_artist_y = atoi(e);
  if ((e = getenv("VX_BRIGHT_ARTIST_PCT"))) bright_artist_pct = atoi(e);
  if ((e = getenv("VX_ARTIST_XS_PCT"))) artist_xs_pct = atoi(e);
  if (bright_artist_pct < 20) bright_artist_pct = 20;
  if (bright_artist_pct > 100) bright_artist_pct = 100;
  if (artist_xs_pct < 40) artist_xs_pct = 40;
  if (artist_xs_pct > 100) artist_xs_pct = 100;
  if ((e = getenv("VX_LOGO_DRAW_DIV"))) logo_draw_div = atoi(e);
  if (logo_draw_div < 1) logo_draw_div = 1;
  g_rot_x = (double)logo_tilt * (M_PI / 180.0);  /* seed persistent pitch so thickness shows */
  /* wrap into [0,VIZ_COUNT): C '%' keeps the sign, so normalize negatives too */
  if ((e = getenv("VX_VIZ_MODE"))) viz_mode = ((atoi(e) % VIZ_COUNT) + VIZ_COUNT) % VIZ_COUNT;
  if ((e = getenv("VX_FILL_W"))) fill_w = atoi(e);
  if ((e = getenv("VX_XS_MAX"))) xs_max = atoi(e);
  if ((e = getenv("VX_XS_MIN"))) xs_min = atoi(e);
  if ((e = getenv("VX_SCROLL_XS"))) scroll_xs = atoi(e);
  if ((e = getenv("VX_SCROLL"))) scroll_enabled = atoi(e) ? 1 : 0;
  if (xs_max > 127) xs_max = 127;      /* int8 raster hard cap */
  if (xs_min < 6) xs_min = 6;
  if (xs_min > xs_max) xs_min = xs_max;
  if ((e = getenv("VX_NP_FILE"))) np_file = e;
  if ((e = getenv("VX_API_HOST"))) { strncpy(api_host, e, sizeof(api_host) - 1); api_host[sizeof(api_host)-1]='\0'; }
  if ((e = getenv("VX_API_PORT"))) api_port = atoi(e);
  if ((e = getenv("VX_VOL_STEP"))) vol_step = atoi(e);
  if ((e = getenv("VX_CTRL"))) ctrl_enabled = atoi(e);
  if (silence_ms < 20) silence_ms = 20;
  silence_hold = (long)OUT_RATE * silence_ms / 1000;   /* samples of silence -> mute */
  if (silence_hold < 1) silence_hold = 1;
  if (silence_thresh < 0) silence_thresh = 0;

  signal(SIGINT, on_sig);
  signal(SIGTERM, on_sig);

  vectrexinit(1);
  v_setName("spotify");
  v_init();
  v_setRefresh(60);   /* WaitRecal caps at 60 fps; our <=50 Hz cadence never sleeps on it */
  v_noSound();

  long period_ns = 1000000000L / OUT_RATE;
  fprintf(stderr, "vectrex_av: OUT_RATE=%d Hz (period %ld ns), gain=%.2f, margin=%ld us, prio=%d\n",
          OUT_RATE, period_ns, GAIN, margin_ns / 1000, prio);
  fprintf(stderr, "vectrex_av: draw_mode=%s draw_hz=%d bright=%d ctrl=%d api=%s:%d\n",
          draw_mode == DRAW_ALWAYS ? "always" : "paused", draw_hz, brightness,
          ctrl_enabled, api_host, api_port);
  fprintf(stderr, "vectrex_av: idle_mute=%d silence_hold=%ld(%ldms) thresh=%d idle_logo=%d(r=%d d=%d)\n",
          idle_mute, silence_hold, silence_ms, silence_thresh, idle_logo, idle_logo_r, idle_logo_d);
  fprintf(stderr, "vectrex_av: fill_w=%d xs=[%d..%d] scroll_xs=%d scroll=%d cw_pct=%d title_y=%d artist_y=%d xoff=%d scroll_div=%d\n",
          fill_w, xs_min, xs_max, scroll_xs, scroll_enabled, cw_pct, title_y, artist_y, x_off, scroll_div);
  fprintf(stderr, "vectrex_av: viz_mode=%d (0=text 1=biglogo+scrolltext 2=logo-only 3=off) logo3d(xy=%d,%d small=%d/d%d full=%d/d%d seg=%d tilt=%d spin=%d/%ddeg manual=%d div=%d lt_y=%d/%d art=%d%%/%d%%)\n",
          viz_mode, logo_x, logo_y, logo_scale_small, logo_depth_small, logo_scale_full, logo_depth_full,
          logo_seg, logo_tilt, logo_spin, logo_spin_deg, logo_manual_deg, logo_draw_div,
          lt_title_y, lt_artist_y, bright_artist_pct, artist_xs_pct);

  pthread_t rt, tt, ct;
  pthread_create(&rt, NULL, reader_thread, NULL);
  pthread_create(&tt, NULL, telemetry_thread, NULL);
  pthread_create(&ct, NULL, control_thread, NULL);

  mlockall(MCL_CURRENT | MCL_FUTURE);
  if (prio > 0) {
    struct sched_param sp; sp.sched_priority = prio;
    if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0)
      fprintf(stderr, "WARNING: SCHED_FIFO not set (needs root)\n");
  } else {
    fprintf(stderr, "RT disabled (VX_PRIO=0), normal priority\n");
  }

  long prebuf_ms = 3000;
  if ((e = getenv("VX_PREBUF_MS"))) prebuf_ms = atol(e);
  size_t prebuf = (size_t)((long long)OUT_RATE * prebuf_ms / 1000);
  if (prebuf > RING_SIZE * 3 / 4) prebuf = RING_SIZE * 3 / 4;
  /* Boot/idle: keep the amp MUTED (no buzz) and draw the idle screen (small
   * spinning "ready" logo once the sidecar reports ready) instead of a blank
   * tube, while we wait for the first audio to arrive. */
  __atomic_store_n(&amp_on, 0, __ATOMIC_RELEASE);
  SET(VIA_port_a, 0); DELAY_CYCLES(4);
  SET(VIA_port_b, 0x81); DELAY_CYCLES(4);
  while (running && ring_count() < prebuf) {
    input_and_draw(0);                 /* muted; ready-logo or blank */
    draw_bursts++;
    msleep_us(25000);
  }
  fprintf(stderr, "prebuffer ready (%zu samples, %ld ms), playing\n", prebuf, prebuf_ms);

  SET(VIA_port_a, 0);
  DELAY_CYCLES(4);
  __atomic_store_n(&amp_on, 1, __ATOMIC_RELEASE);  /* real audio buffered -> arm amp */
  SET(VIA_port_b, 0x86);
  DELAY_CYCLES(4);

  struct timespec next, now, st, next_draw;
  clock_gettime(CLOCK_MONOTONIC, &next);
  next_draw = next;
  long draw_period_ns = 1000000000L / draw_hz;
  ts_add_ns(&next_draw, draw_period_ns);

  signed char last = 0;
  size_t refill = (size_t)(OUT_RATE / 20);
  if (refill < 64) refill = 64;

  long quiet_run = 0;                   /* consecutive near-silent output samples */

  while (running) {
    if (ring_count() == 0) {
      underruns++;
      /* Paused/stopped: no audio -> MUTE the amp and keep drawing the idle screen
       * (paused track persists its mode; no track -> ready spinner) + polling
       * buttons so the user can un-pause / skip / toggle from the Vectrex. */
      __atomic_store_n(&amp_on, 0, __ATOMIC_RELEASE);
      SET(VIA_port_a, 0);
      SET(VIA_port_b, 0x81);
      while (running && ring_count() < refill) {
        input_and_draw(0);             /* idle: amp muted -> no buzz */
        draw_bursts++;
        msleep_us(25000);
      }
      SET(VIA_port_a, 0);
      __atomic_store_n(&amp_on, 1, __ATOMIC_RELEASE);  /* audio present -> re-arm */
      quiet_run = 0;
      SET(VIA_port_b, 0x86);           /* re-arm DAC->amp mux before samples resume */
      DELAY_CYCLES(4);
      clock_gettime(CLOCK_MONOTONIC, &next);
      clock_gettime(CLOCK_MONOTONIC, &next_draw);
      ts_add_ns(&next_draw, draw_period_ns);
      continue;
    }

    ts_add_ns(&next, period_ns);
    clock_gettime(CLOCK_MONOTONIC, &now);
    long behind = ts_diff_ns(&now, &next);
    if (behind > 2000000L) next = now;

    st = next;
    ts_add_ns(&st, -margin_ns);
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &st, NULL);
    do { clock_gettime(CLOCK_MONOTONIC, &now); }
    while (running && !ts_reached(&now, &next));

    size_t tail = r_tail;
    last = ring[tail];
    __atomic_store_n(&r_tail, (tail + 1) & RING_MASK, __ATOMIC_RELEASE);
    /* Idle-buzz mute: route the DAC to the amp only when REAL (non-silent) audio
     * flows. A paused stream that keeps writing digital silence never empties the
     * ring (so the underrun path above won't fire), so detect it here: sustained
     * ~zero output -> park the mux OFF; the first loud sample re-arms instantly. */
    if (idle_mute) {
      if (last > silence_thresh || last < -silence_thresh) {
        quiet_run = 0;
        if (!amp_on) { __atomic_store_n(&amp_on, 1, __ATOMIC_RELEASE); SET(VIA_port_b, 0x86); }
      } else if (amp_on) {
        if (++quiet_run >= silence_hold) { __atomic_store_n(&amp_on, 0, __ATOMIC_RELEASE); SET(VIA_port_b, 0x81); }
      }
      SET(VIA_port_a, amp_on ? (unsigned char)last : 0);
    } else {
      SET(VIA_port_a, (unsigned char)last);
    }

    /* ---- interleave: input + optional text draw ---- */
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (ts_reached(&now, &next_draw)) {
      struct timespec b0, b1;
      clock_gettime(CLOCK_MONOTONIC, &b0);

      input_and_draw(1);               /* streaming: silence -> input -> (draw) -> re-arm mux */

      clock_gettime(CLOCK_MONOTONIC, &b1);
      /* Drop the samples that elapsed during the mute so we stay time-synced. */
      long burst_ns = ts_diff_ns(&b1, &b0);
      draw_burst_us = burst_ns / 1000; draw_bursts++;
      size_t skip = (size_t)(burst_ns / period_ns);
      size_t avail = ring_count();
      if (skip > avail) skip = avail;
      if (skip) __atomic_store_n(&r_tail, (r_tail + skip) & RING_MASK, __ATOMIC_RELEASE);

      /* schedule next burst; resync audio deadline to now (we spent wall time). */
      ts_add_ns(&next_draw, draw_period_ns);
      clock_gettime(CLOCK_MONOTONIC, &now);
      if (ts_diff_ns(&now, &next_draw) > draw_period_ns) {
        next_draw = now; ts_add_ns(&next_draw, draw_period_ns);
      }
      next = now;
    }
  }

  SET(VIA_port_b, 0x81);
  running = 0;
  pthread_join(rt, NULL);
  v_noSound();
  return 0;
}
