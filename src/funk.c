/* SPDX-License-Identifier: GPL-3.0-only */
/* FUNK KEEPER: hear-it, play-it-back music games for kids on the M-VAVE FM-1.
 *
 *   COPY   a riff that grows by one note a round: play it back (any speed; timing is scored between notes)
 *   BEAT   hear a drum beat once, four clicks, then play it back in time
 *   DUEL   one player makes up a riff, the other copies it, then they swap
 *   JAM    a funk groove to play over: no wrong notes
 *
 * The 27 keys are four zones of four white keys, one for each coloured column on the screen. Every press is
 * timed against the sound in audio frames (key_frame()), kept, scored, and can be played back.
 * audio() owns the voices, the scheduled notes and the groove; loop() owns the game and the screen. */
#include "fm1.h"

#define ZONES 4
#define FR(ms) ((uint32_t)(ms) * 441u / 10u)
#define MS(fr) ((int32_t)(fr) * 10 / 441)
#define BARRIER() __asm__ volatile("" ::: "memory")

/* ---------------------------------------------------------------- the sound */
enum { S_BASS, S_CLAV, S_BRASS, S_WAH, S_KICK, S_SNARE, S_HAT, S_BELL, S_CLICK, S_CLICK2, S_OOPS, S_CHIME, S_COUNT };
enum { K_FM, K_SNARE, K_HAT, K_SQUARE };
typedef struct {
  uint8_t kind, ratio; /* FM: the modulator at ratio / 4 of the note */
  uint16_t peak;       /* Q15 */
  uint16_t attack;     /* steps of 16 frames to the peak */
  uint16_t adec, idec; /* what is left of the level / the FM index after 16 frames, Q16 */
  uint32_t index;      /* FM index at the start: 20860 = 1 radian */
  uint16_t slide;      /* what is left of the pitch bend after 16 frames, Q16 */
  int8_t bend;         /* the bend at the start, in quarters of the note's frequency */
} sound_t;
static const sound_t SOUND[S_COUNT] = {
    [S_BASS] = {K_FM, 4, 13500, 3, 65420, 65100, 46000, 0, 0},
    [S_CLAV] = {K_FM, 12, 8500, 1, 65300, 65050, 40000, 0, 0},
    [S_BRASS] = {K_FM, 4, 4600, 50, 65400, 65440, 36000, 64000, -1},
    [S_WAH] = {K_FM, 8, 8500, 12, 65400, 65330, 60000, 0, 0},
    [S_KICK] = {K_FM, 4, 17000, 2, 65280, 60000, 12000, 64600, 12},
    [S_SNARE] = {K_SNARE, 4, 10500, 1, 65130, 0, 0, 0, 0},
    [S_HAT] = {K_HAT, 4, 6500, 1, 64500, 0, 0, 0, 0},
    [S_BELL] = {K_SQUARE, 6, 5200, 1, 65150, 0, 0, 0, 0},
    [S_CLICK] = {K_FM, 4, 3600, 1, 63800, 60000, 8000, 0, 0},
    [S_CLICK2] = {K_FM, 4, 6500, 1, 64300, 60000, 8000, 0, 0},
    [S_OOPS] = {K_FM, 2, 9000, 8, 65440, 65500, 30000, 65400, 4},
    [S_CHIME] = {K_FM, 14, 5500, 1, 65420, 65200, 16000, 0, 0},
};

#define VOICES 14
typedef struct {
  uint8_t on, snd;
  uint16_t at; /* the frame in this block it starts at, a multiple of 16 */
  uint32_t ph, ph2, inc, inc2;
  int32_t amp, index, bend, step, lp;
  int32_t gl, gr; /* left, right: Q8 */
} voice_t;
static voice_t voice[VOICES];

static void voice_on(int snd, int note, int vel, int pan, uint32_t at) { /* audio() only */
  int pick = 0;
  int32_t least = 0x7FFFFFFF;
  for (int v = 0; v < VOICES; v++) {
    int32_t a = voice[v].on ? voice[v].amp + (voice[v].step ? 40000 : 0) : -1;
    if (a < least) {
      least = a;
      pick = v;
    }
  }
  voice_t *p = &voice[pick];
  const sound_t *s = &SOUND[snd];
  p->snd = (uint8_t)snd;
  p->at = (uint16_t)(at & ~15u);
  p->ph = p->ph2 = 0;
  p->inc = note_inc(note);
  p->inc2 = (p->inc >> 2) * s->ratio;
  p->amp = 0;
  p->step = s->attack;
  p->index = (int32_t)s->index;
  p->bend = 65536;
  p->lp = 0;
  p->gl = (vel * (pan > 0 ? 40 : 128)) >> 6;
  p->gr = (vel * (pan < 0 ? 40 : 128)) >> 6;
  p->on = 1;
}

/* a pad's sound: brass is a chord */
static void pad_sound(int snd, int note, int vel, int pan, uint32_t at) {
  voice_on(snd, note, vel, pan, at);
  if (snd == S_BRASS) {
    voice_on(snd, note + 5, vel, pan, at);
    voice_on(snd, note + 8, vel, pan, at);
  }
}

static uint32_t noise_state = 0x1234567u;
static inline int32_t noise(void) {
  noise_state = noise_state * 1664525u + 1013904223u;
  return (int32_t)noise_state >> 17;
}

static void voice_render(voice_t *p, int32_t *mix, uint32_t frames) {
  const sound_t *s = &SOUND[p->snd];
  uint32_t i = p->at;
  p->at = 0;
  while (i < frames) {
    uint32_t n = frames - i < 16u ? frames - i : 16u, inc = p->inc;
    int32_t a0 = p->amp, a1, da, a;
    if (p->step) {
      a1 = a0 + s->peak / s->attack;
      p->step--;
    } else {
      a1 = (int32_t)(((uint32_t)a0 * s->adec) >> 16);
      if (a1 < 12) {
        a1 = 0;
      }
    }
    da = (a1 - a0) * 16; /* Q8 a frame */
    if (s->bend) {
      p->bend = (int32_t)(((uint32_t)(p->bend >> 1) * s->slide) >> 15);
      inc += (uint32_t)((int32_t)(p->inc >> 10) * s->bend * (p->bend >> 8));
    }
    a = a0 * 256;
    for (uint32_t e = i + n; i < e; i++) {
      int32_t x;
      a += da;
      p->ph += inc;
      p->ph2 += p->inc2;
      if (s->kind == K_FM) {
        x = sine(p->ph + (uint32_t)sine(p->ph2) * (uint32_t)p->index);
      } else if (s->kind == K_SQUARE) {
        x = ((int32_t)p->ph < 0 ? -13000 : 13000) + ((int32_t)p->ph2 < 0 ? -13000 : 13000);
      } else {
        int32_t w = noise();
        p->lp += (w - p->lp) >> 1;
        x = s->kind == K_HAT ? (w - p->lp) * 2 : (w - (p->lp >> 1)) + (sine(p->ph) >> 1);
      }
      x = (x * (a >> 8)) >> 15;
      mix[2 * i] += (x * p->gl) >> 8;
      mix[2 * i + 1] += (x * p->gr) >> 8;
    }
    p->amp = a1;
    if (s->idec) {
      p->index = (int32_t)(((uint32_t)(p->index >> 1) * s->idec) >> 15);
    }
    if (!p->step && !a1) {
      p->on = 0;
      return;
    }
  }
}

/* now: a small queue from loop() */
#define SHOTS 32u
static volatile uint32_t shot[SHOTS]; /* snd | note << 8 | vel << 16 */
static volatile uint32_t shot_w, shot_r;
static void play_now(int snd, int note, int vel) {
  uint32_t w = shot_w;
  if (w - shot_r < SHOTS) {
    shot[w % SHOTS] = (uint32_t)snd | (uint32_t)note << 8 | (uint32_t)vel << 16;
    BARRIER();
    shot_w = w + 1u;
  }
}

/* later: scheduled notes, sorted by frame. loop() fills the list while seq_n is 0 */
typedef struct {
  uint32_t at;
  uint8_t snd, note, vel, zone; /* zone: lights up; 0xFF none */
  int8_t pan;
} ev_t;
#define EVENTS 160
static ev_t ev[EVENTS];
static volatile int seq_n, seq_i;
static volatile uint32_t clk; /* frames rendered: the start of the next block */

/* the groove: 16 steps, layers come in as the rounds go by */
enum { L_DRUMS = 1, L_BASS = 2, L_CLAV = 4, L_BRASS = 8, L_ALL = 15 };
static volatile uint8_t groove_layers;
static volatile uint32_t groove_step = 7000; /* frames a 16th */
static uint32_t groove_pos;
static int32_t groove_left;
#define G_KICK 0x0449u /* bit n: step n */
#define G_SNARE 0x1010u
#define G_HAT 0xD555u
static const uint8_t G_BASS[32] = {40, 0, 0, 40, 0, 0, 43, 0, 45, 0, 43, 0, 0, 38, 0, 39, 40, 0, 0, 40, 0, 0, 43, 0, 47, 0, 45, 0, 43, 0, 38, 0};
static const uint8_t G_CLAV[16] = {0, 0, 64, 0, 0, 62, 0, 64, 0, 0, 67, 0, 0, 64, 0, 0};

static void groove_tick(uint32_t at) {
  uint32_t s = groove_pos & 15u, l = groove_layers;
  if (l & L_DRUMS) {
    if (G_KICK >> s & 1u) {
      voice_on(S_KICK, 33, 90, 0, at);
    }
    if (G_SNARE >> s & 1u) {
      voice_on(S_SNARE, 55, 80, 0, at);
    }
    if (G_HAT >> s & 1u) {
      voice_on(S_HAT, 60, s & 2u ? 70 : 45, 0, at);
    }
  }
  if ((l & L_BASS) && G_BASS[groove_pos]) {
    voice_on(S_BASS, G_BASS[groove_pos], 85, 0, at);
  }
  if ((l & L_CLAV) && G_CLAV[s]) {
    voice_on(S_CLAV, G_CLAV[s], 60, -1, at);
  }
  if ((l & L_BRASS) && (groove_pos == 10u || groove_pos == 28u || groove_pos == 30u)) {
    pad_sound(S_BRASS, 59, 75, 1, at);
  }
  groove_pos = (groove_pos + 1u) & 31u;
}

void audio(int32_t *out, uint32_t frames) {
  static uint8_t was;
  uint32_t t0 = clk;
  int n = seq_n, i = seq_i;
  while (shot_r != shot_w) {
    uint32_t s = shot[shot_r % SHOTS];
    pad_sound((int)(s & 255u), (int)(s >> 8 & 255u), (int)(s >> 16 & 255u), 0, 0);
    shot_r = shot_r + 1u;
  }
  while (i < n && (int32_t)(ev[i].at - (t0 + frames)) < 0) {
    int32_t at = (int32_t)(ev[i].at - t0);
    pad_sound(ev[i].snd, ev[i].note, ev[i].vel, ev[i].pan, at < 0 ? 0u : (uint32_t)at);
    seq_i = ++i;
  }
  if (groove_layers) {
    if (!was) {
      groove_pos = 0;
      groove_left = 0;
    }
    while (groove_left < (int32_t)frames) { /* a little swing: even 16ths long, odd ones short */
      uint32_t sw = groove_step / 6u, odd = groove_pos & 1u;
      groove_tick((uint32_t)groove_left);
      groove_left += (int32_t)(odd ? groove_step - sw : groove_step + sw);
    }
    groove_left -= (int32_t)frames;
  }
  was = groove_layers != 0;
  for (int v = 0; v < VOICES; v++) {
    if (voice[v].on) {
      voice_render(&voice[v], out, frames);
    }
  }
  for (uint32_t k = 0; k < 2u * frames; k++) { /* a soft ceiling */
    int32_t x = out[k], m = x < 0 ? -x : x;
    if (m > 20000) {
      m = 20000 + (m - 20000) / 3;
      m = m > 31000 ? 31000 : m;
      out[k] = x < 0 ? -m : m;
    }
  }
  clk = t0 + frames;
}

static int quiet(void) {
  if (groove_layers || seq_i < seq_n || shot_r != shot_w) {
    return 0;
  }
  for (int v = 0; v < VOICES; v++) {
    if (voice[v].on) {
      return 0;
    }
  }
  return 1;
}

/* ---------------------------------------------------------------- the game */
enum { M_COPY, M_BEAT, M_DUEL, M_JAM };
enum { ST_HOME, ST_LISTEN, ST_COUNT_IN, ST_TURN, ST_DONE, ST_OOPS, ST_RESULT, ST_HEAR, ST_MAKE, ST_OVER, ST_CAL, ST_JAM };
#define NOTES 32
typedef struct {
  uint32_t at; /* frames from the pattern's start */
  uint32_t zone;
} note_t;

static struct {
  uint32_t magic;
  uint8_t level, best[3][2]; /* best[level][COPY, BEAT]: rounds */
  int16_t lat;               /* frames from a sound's place in audio() to a press made exactly with it */
  int16_t bpm;
} saved;
#define MAGIC 0x464B3031u
#ifndef LAT_DEFAULT
#define LAT_DEFAULT 400 /* ~9 ms: one audio block, and the key's debounce */
#endif

static const int16_t WINDOW[3] = {200, 120, 60}; /* ms */
static const uint8_t BPM[3] = {80, 92, 104};
static const char *const LEVEL[3] = {"LITTLE KID", "REGULAR", "FUNK MASTER"};
static const uint8_t PAD_SND[2][ZONES] = {{S_BASS, S_CLAV, S_BRASS, S_WAH}, {S_KICK, S_SNARE, S_HAT, S_BELL}};
static const uint8_t PAD_NOTE[2][ZONES] = {{40, 55, 59, 74}, {33, 55, 60, 68}};

static int state, mode, round_no, lives, passed, score, avg_ms, wobble_ms, players[2], maker, jam_snd, cal_taps;
static int dirty_save, shown;
static uint32_t state_ms, last_press_ms, turn_at; /* turn_at: the frame the answer's grid starts at (BEAT) */
static note_t pat[NOTES], tap[2 * NOTES], song[NOTES];
static int pat_n, tap_n;
static int16_t err_ms[NOTES]; /* a note's timing; ERR_NONE: missed */
#define ERR_NONE 32767
static uint32_t lit_until[ZONES], down_ms[ZONES];
static int lit_seen; /* events whose light was turned on */

static int kit(void) { return mode == M_BEAT; }
static int absi(int v) { return v < 0 ? -v : v; }
static uint32_t step_frames(void) { return 661500u / (uint32_t)saved.bpm; }
static int zone_of(int k) { return k < 7 ? 0 : k < 13 ? 1 : k < 20 ? 2 : 3; }

/* ---- the screen */
static const uint16_t COL[ZONES] = {RGB(255, 60, 70), RGB(255, 190, 0), RGB(40, 210, 90), RGB(60, 140, 255)};
static const uint16_t COL_DIM[ZONES] = {RGB(88, 20, 26), RGB(84, 62, 0), RGB(12, 70, 30), RGB(20, 46, 92)};
#define GREY RGB(170, 170, 185)
#define BG RGB(14, 10, 24)

static void center(int x, int w, int y, const char *s, uint16_t c, int font) { text(x + (w - text_width(s, font)) / 2, y, s, c, font); }
static void row(int y, const char *s, uint16_t c, int font) { /* a whole line, replaced */
  rect(0, y, SCREEN_W, text_height(font), BG);
  center(0, SCREEN_W, y, s, c, font);
}
static char sbuf[40];
static int slen;
static void ss(const char *s) {
  while (*s && slen < 38) {
    sbuf[slen++] = *s++;
  }
  sbuf[slen] = 0;
}
static void s0(const char *s) {
  slen = 0;
  ss(s);
}
static void si(int v) {
  char b[12];
  format_int(b, v);
  ss(b);
}

static void tiles(const char *const *label, int y, int h) { /* four coloured columns, like the keys' zones */
  for (int z = 0; z < ZONES; z++) {
    rect(z * 60 + 2, y, 56, h, label ? COL[z] : COL_DIM[z]);
    if (label) {
      center(z * 60, 60, y + h / 2 - 8, label[z], BLACK, FONT_SMALL);
    }
  }
}
#define PAD_Y 104
#define PAD_H 124
#define BAND_Y (PAD_Y + 8)
#define BAND_H 28
static uint32_t band_lit;
static void band(int z, int on) { /* only a strip lights up: quick to send, so the next press isn't kept waiting */
  rect(z * 60 + 8, BAND_Y, 44, BAND_H, on ? WHITE : COL_DIM[z]);
  if (on) {
    rect(z * 60 + 12, BAND_Y + 4, 36, BAND_H - 8, COL[z]);
  }
}
static void title(const char *s, uint16_t c) { row(30, s, c, FONT_BIG); }
static void judge(const char *s, uint16_t c) { row(68, s, c, FONT_BIG); }
static void score_line(int y) {
  if (mode == M_DUEL) {
    s0("P1 "), si(players[0]), ss("    P2 "), si(players[1]);
  } else {
    s0("ROUND "), si(round_no);
    if (saved.level) {
      ss("   TRIES "), si(lives);
    }
  }
  row(y, sbuf, GREY, FONT_SMALL);
}
static void play_screen(const char *t, uint16_t c) {
  clear(BG);
  score_line(6);
  title(t, c);
  tiles(0, PAD_Y, PAD_H);
  band_lit = 0;
}

static void go(int st) {
  state = st;
  state_ms = millis();
}

/* ---- playing patterns */
static void light(int z, uint32_t ms) { lit_until[z] = millis() + ms; }
static void seq_stop(void) {
  seq_n = 0;
  BARRIER();
  seq_i = 0;
  lit_seen = 0;
}
static int ev_n;
static void ev_add(uint32_t at, int snd, int note, int vel, int zone, int pan) { /* kept sorted */
  int i;
  if (ev_n >= EVENTS) {
    return;
  }
  for (i = ev_n++; i > 0 && (int32_t)(ev[i - 1].at - at) > 0; i--) {
    ev[i] = ev[i - 1];
  }
  ev[i].at = at;
  ev[i].snd = (uint8_t)snd;
  ev[i].note = (uint8_t)note;
  ev[i].vel = (uint8_t)vel;
  ev[i].zone = (uint8_t)zone;
  ev[i].pan = (int8_t)pan;
}
static void seq_go(void) {
  BARRIER();
  seq_n = ev_n;
}
static void ev_pattern(uint32_t base, const note_t *p, int n, int pan, int lights) {
  for (int i = 0; i < n; i++) {
    ev_add(base + p[i].at, PAD_SND[kit()][p[i].zone], PAD_NOTE[kit()][p[i].zone], 100, lights ? (int)p[i].zone : 0xFF, pan);
  }
}

static void start_listen(void) {
  uint32_t base, st = step_frames();
  groove_layers = 0;
  seq_stop();
  ev_n = 0;
  tap_n = 0;
  play_screen("LISTEN", WHITE);
  base = clk + FR(900);
  ev_pattern(base, pat, pat_n, 0, 1);
  if (mode == M_BEAT) { /* a bar to hear, a bar of clicks, a bar to play */
    turn_at = base + 32u * st;
    for (uint32_t b = 0; b < 12u; b++) {
      int in = b >= 4u && b < 8u;
      ev_add(base + b * 4u * st, in ? S_CLICK2 : S_CLICK, b == 7u ? 88 : 83, 100, 0xFF, 0);
    }
  }
  seq_go();
  go(ST_LISTEN);
}

/* a COPY song: gaps of a funky riff, no zone three times in a row; the little ones start with two zones */
static void make_song(void) {
  uint32_t at = 0, st = step_frames();
  for (int i = 0; i < NOTES; i++) {
    uint32_t zones = saved.level ? 4u : i < 4 ? 2u : i < 7 ? 3u : 4u, z, r, gap = 4;
    do {
      z = random32() % zones;
    } while (i > 1 && song[i - 1].zone == z && song[i - 2].zone == z);
    song[i].zone = z;
    song[i].at = at;
    r = random32() % 8u;
    if (saved.level == 0) {
      gap = i > 3 && r < 2u ? 2u : 4u;
    } else if (r >= 4u) {
      gap = r < 6u ? 2u : r < 7u ? 3u : saved.level == 2 ? 2u : 4u;
    }
    at += gap * st;
  }
}
/* a BEAT: one bar, kick and snare where they live, more notes and smaller steps as it goes on */
static void make_beat(void) {
  uint32_t used = 1, st = step_frames();
  int n = 3 + round_no / 2, hard = round_no + saved.level * 3, max = saved.level ? 9 : 6, c = 1;
  uint32_t grid = hard < 4 ? 0x1111u : hard < 9 ? 0x5555u : 0xFDD5u;
  n = n > max ? max : n;
  n = hard < 4 && n > 4 ? 4 : n;
  while (c < n) {
    uint32_t s = random32() % 16u;
    if ((grid >> s & 1u) && !(used >> s & 1u)) {
      used |= 1u << s;
      c++;
    }
  }
  pat_n = 0;
  for (uint32_t s = 0; s < 16u; s++) {
    uint32_t r = random32() % 4u;
    if (used >> s & 1u) {
      pat[pat_n].at = s * st;
      pat[pat_n++].zone = s % 8u == 0u ? 0u : s % 8u == 4u ? 1u : r == 0u ? 0u : saved.level && r == 1u ? 3u : 2u;
    }
  }
}

static void next_round(void) {
  if (mode == M_COPY) {
    pat_n = round_no + (saved.level ? 1 : 0);
    pat_n = pat_n > NOTES ? NOTES : pat_n;
    for (int i = 0; i < pat_n; i++) {
      pat[i] = song[i];
    }
  } else {
    make_beat();
  }
  start_listen();
}
static void start_make(void) {
  groove_layers = 0;
  seq_stop();
  tap_n = 0;
  play_screen(maker ? "P2 MAKE IT" : "P1 MAKE IT", maker ? COL[3] : COL[0]);
  row(76, "PLAY UP TO 8 NOTES", GREY, FONT_SMALL);
  go(ST_MAKE);
}
static void start_mode(int m) {
  static const char *const J[4] = {"JAM", "JAM", "JAM", "JAM"};
  mode = m;
  round_no = 1;
  lives = 3;
  passed = 0;
  groove_layers = 0;
  if (m == M_JAM) {
    clear(BG);
    row(14, "FUNK JAM", COL[2], FONT_BIG);
    row(52, "EVERY KEY SOUNDS GOOD", WHITE, FONT_SMALL);
    row(74, "KNOB 3: SOUND", GREY, FONT_SMALL);
    row(92, "PLAY: BAND ON / OFF", GREY, FONT_SMALL);
    row(122, "BASS", COL[0], FONT_BIG);
    tiles(J, 170, 64);
    jam_snd = 0;
    groove_step = step_frames();
    groove_layers = L_DRUMS | L_CLAV;
    go(ST_JAM);
  } else if (m == M_DUEL) {
    maker = 0;
    players[0] = players[1] = 0;
    start_make();
  } else {
    if (m == M_COPY) {
      make_song();
    }
    next_round();
  }
}

static void home_lines(void) {
  s0("LEVEL: "), ss(LEVEL[saved.level]);
  row(80, sbuf, WHITE, FONT_SMALL);
  s0("SPEED: "), si(saved.bpm);
  row(98, sbuf, WHITE, FONT_SMALL);
  s0("BEST: COPY "), si(saved.best[saved.level][0]), ss("  BEAT "), si(saved.best[saved.level][1]);
  row(120, sbuf, GREY, FONT_SMALL);
}
static void home(void) {
  static const char *const T[4] = {"COPY", "BEAT", "DUEL", "JAM"};
  groove_layers = 0;
  seq_stop();
  clear(BG);
  row(6, "FUNK", COL[1], FONT_BIG);
  row(38, "KEEPER", COL[1], FONT_BIG);
  home_lines();
  tiles(T, 146, 72);
  row(222, "PRESS A COLOR TO PLAY", GREY, FONT_SMALL);
  go(ST_HOME);
}

/* ---- scoring */
static int points(int e) { /* 100 within half the window, down to 0 at twice the window */
  int w = WINDOW[saved.level], a = absi(e);
  return a <= w / 2 ? 100 : a >= 2 * w ? 0 : 100 - (a - w / 2) * 100 / (2 * w - w / 2);
}
static void say(int e) {
  int w = WINDOW[saved.level], a = absi(e);
  if (a <= w / 2) {
    judge("FUNKY!", COL[2]);
  } else if (a <= w) {
    judge("GOOD", COL[1]);
  } else {
    judge(e < 0 ? "EARLY" : "LATE", COL[3]);
  }
}

static void timeline(int y, const note_t *p, int n, uint32_t span, const char *label) {
  text(2, y, label, GREY, FONT_SMALL);
  rect(44, y + 7, 192, 2, RGB(60, 56, 80));
  for (int i = 0; i < n; i++) {
    uint32_t at = (int32_t)p[i].at < 0 ? 0u : p[i].at;
    int x = 46 + (int)(at / 64u * 182u / (span / 64u + 1u));
    rect(x > 230 ? 230 : x, y, 6, 16, COL[p[i].zone]);
  }
}
static void result_screen(void) {
  static const char *const T[4] = {"ME", "SONG", "BOTH", "NEXT"}, *const R[4] = {"ME", "SONG", "BOTH", "RETRY"};
  uint32_t span = 1;
  clear(BG);
  score_line(4);
  row(22, passed ? (score >= 85 ? "SO FUNKY!" : score >= 60 ? "GROOVY!" : "YOU GOT IT") : "SO CLOSE!", passed ? COL[2] : COL[1], FONT_BIG);
  s0("TIMING "), si(score), ss("%");
  row(56, sbuf, WHITE, FONT_BIG);
  if (avg_ms == ERR_NONE) {
    s0("LISTEN AND TRY AGAIN");
  } else {
    if (absi(avg_ms) < 10) {
      s0("RIGHT ON");
    } else {
      s0("");
      si(absi(avg_ms));
      ss(avg_ms < 0 ? " MS EARLY" : " MS LATE");
    }
    ss("  WOBBLE "), si(wobble_ms);
  }
  row(92, sbuf, GREY, FONT_SMALL);
  if (pat_n && pat[pat_n - 1].at > span) {
    span = pat[pat_n - 1].at;
  }
  if (tap_n && (int32_t)tap[tap_n - 1].at > (int32_t)span) {
    span = tap[tap_n - 1].at;
  }
  timeline(116, pat, pat_n, span, "SONG");
  timeline(138, tap, tap_n, span, "ME");
  tiles(passed || mode == M_DUEL ? T : R, 164, 72);
}

/* the turn is over: err_ms[] is filled in, the presses are in tap[] */
static void finish(int extras) {
  int sum = 0, hits = 0, total = 0, k = 0, first = mode == M_BEAT ? 0 : 1; /* (the first note of a free answer starts its clock) */
  avg_ms = ERR_NONE;
  wobble_ms = 0;
  for (int i = first; i < pat_n; i++) {
    k++;
    if (err_ms[i] != ERR_NONE) {
      hits++;
      sum += err_ms[i];
      total += points(err_ms[i]);
    }
  }
  if (hits) {
    avg_ms = sum / hits;
    for (int i = first; i < pat_n; i++) {
      wobble_ms += err_ms[i] != ERR_NONE ? absi(err_ms[i] - avg_ms) : 0;
    }
    wobble_ms /= hits;
  }
  if (!k) {
    avg_ms = 0;
  }
  score = k ? total / k : 100;
  if (mode == M_BEAT) {
    score -= extras * 10;
    score = score < 0 ? 0 : score;
    passed = score >= (saved.level ? 50 : 35);
    if (!passed && saved.level) {
      lives--;
    }
  } else if (mode == M_COPY) {
    passed = 1;
  } else {
    int right = 0;
    for (int i = 0; i < pat_n; i++) {
      right += tap[i].zone == pat[i].zone;
    }
    score = (score + right * 100 / pat_n) / 2; /* half the notes, half the timing */
    passed = right == pat_n;
    players[!maker] += score;
  }
  if (passed && mode <= M_BEAT && round_no > saved.best[saved.level][mode]) {
    saved.best[saved.level][mode] = (uint8_t)(round_no > 250 ? 250 : round_no);
    dirty_save = 1;
  }
  result_screen();
  if (passed) {
    int r = mode == M_DUEL ? 9 : round_no;
    groove_step = step_frames();
    groove_layers = (uint8_t)(r >= 6 ? L_ALL : r >= 4 ? L_DRUMS | L_BASS | L_CLAV : r >= 2 ? L_DRUMS | L_BASS : L_DRUMS);
  } else {
    play_now(S_OOPS, 48, 90);
  }
  go(ST_RESULT);
}
static void game_over(void) {
  static const char *const T[4] = {"HOME", "", "", "AGAIN"};
  static const uint8_t CH[4] = {64, 67, 71, 74};
  groove_layers = 0;
  clear(BG);
  row(20, "NICE JAM!", COL[1], FONT_BIG);
  s0("ROUND "), si(round_no);
  row(64, sbuf, WHITE, FONT_BIG);
  s0("YOUR BEST: "), si(saved.best[saved.level][mode]);
  row(110, sbuf, GREY, FONT_SMALL);
  tiles(T, 164, 72);
  for (int i = 0; i < 4; i++) {
    play_now(S_CHIME, CH[i], 80);
  }
  go(ST_OVER);
}

static void hear(int what) { /* 0 me, 1 the song, 2 both: the song left, me right */
  uint32_t base = clk + FR(250);
  groove_layers = 0;
  seq_stop();
  ev_n = 0;
  if (what) {
    ev_pattern(base, pat, pat_n, what == 2 ? -1 : 0, 1);
  }
  if (what != 1) {
    ev_pattern(base, tap, tap_n, what == 2 ? 1 : 0, what == 0);
  }
  seq_go();
  go(ST_HEAR);
}

/* ---- timing setup: tap along with 12 clicks; the middle one of the answers to the last eight is the delay */
static int32_t cal[16];
static void start_cal(void) {
  uint32_t base;
  seq_stop();
  ev_n = 0;
  cal_taps = 0;
  clear(BG);
  row(16, "TAP ALONG", COL[1], FONT_BIG);
  row(60, "PRESS ANY KEY WITH", WHITE, FONT_SMALL);
  row(78, "EVERY CLICK", WHITE, FONT_SMALL);
  base = clk + FR(1200);
  for (uint32_t i = 0; i < 12u; i++) {
    ev_add(base + i * FR(600), S_CLICK2, 84, 120, 0xFF, 0);
  }
  turn_at = base;
  seq_go();
  go(ST_CAL);
}
static void end_cal(void) {
  int n = cal_taps, ok = n >= 5;
  for (int i = 1; i < n; i++) { /* sort */
    int32_t v = cal[i];
    int j = i;
    for (; j > 0 && cal[j - 1] > v; j--) {
      cal[j] = cal[j - 1];
    }
    cal[j] = v;
  }
  if (ok) {
    int32_t m = cal[n / 2], top = (int32_t)FR(180);
    saved.lat = (int16_t)(m < 0 ? 0 : m > top ? top : m);
    dirty_save = 1;
    s0("DELAY "), si(MS(saved.lat)), ss(" MS");
    row(160, sbuf, GREY, FONT_SMALL);
  }
  row(120, ok ? "GOT IT!" : "TRY AGAIN", ok ? COL[2] : COL[0], FONT_BIG);
  row(200, "HOME TO GO BACK", GREY, FONT_SMALL);
  cal_taps = -1;
  go(ST_CAL);
}

/* ---- the answer */
static void answer_beat(int z, uint32_t f) { /* against the grid */
  int32_t at = (int32_t)(f - turn_at) - saved.lat;
  int found = -1, d = 100000;
  if (at < -(int32_t)(2u * step_frames())) {
    return; /* playing along with the clicks */
  }
  if (tap_n < 2 * NOTES) {
    tap[tap_n].at = (uint32_t)at;
    tap[tap_n++].zone = (uint32_t)z;
  }
  for (int i = 0; i < pat_n; i++) {
    int e = absi(MS(at - (int32_t)pat[i].at));
    if (err_ms[i] == ERR_NONE && (int)pat[i].zone == z && e < d) {
      d = e;
      found = i;
    }
  }
  if (found >= 0 && d <= 2 * WINDOW[saved.level]) {
    err_ms[found] = (int16_t)MS(at - (int32_t)pat[found].at);
    say(err_ms[found]);
  } else {
    judge("EXTRA", COL[0]);
  }
}
static void answer_free(int z, uint32_t f) { /* note by note: each gap against the song's gap, so one slow note is one late note */
  int i = tap_n, e = 0;
  if (mode == M_COPY && z != (int)pat[i].zone) {
    play_now(S_OOPS, 48, 90);
    judge("OOPS!", COL[0]);
    if (saved.level) {
      lives--;
    }
    go(ST_OOPS);
    return;
  }
  tap[i].at = f;
  tap[i].zone = (uint32_t)z;
  tap_n = i + 1;
  if (i) {
    e = MS(f - tap[i - 1].at) - MS(pat[i].at - pat[i - 1].at);
    e = e > 9999 ? 9999 : e;
  }
  if (z == (int)pat[i].zone) {
    err_ms[i] = (int16_t)e;
    say(e);
  } else {
    judge("NOT THAT", COL[0]);
  }
  if (tap_n >= pat_n) {
    for (int j = tap_n - 1; j >= 0; j--) {
      tap[j].at -= tap[0].at;
    }
    go(ST_DONE); /* let the last note ring before the result */
  }
}

/* ---- a press in zone z that went down at audio frame f */
static void press(int z, uint32_t f, int key) {
  uint32_t now = millis();
  int idle = now - state_ms > 500u; /* (a last mashed key must not pick from a menu that just came up) */
  for (uint32_t i = f % 61u; i; i--) { /* random32() starts the same at every power-on: when keys go down is the luck */
    random32();
  }
  if (state == ST_JAM) {
    static const uint8_t PENT[5] = {0, 3, 5, 7, 10}, WHITES[12] = {0, 0, 1, 1, 2, 2, 3, 4, 4, 5, 5, 6}; /* from F */
    int w = WHITES[key % 12] + 7 * (key / 12);
    play_now(PAD_SND[0][jam_snd], (jam_snd ? 52 : 40) + PENT[w % 5] + 12 * (w / 5), 100);
    return;
  }
  if (now - down_ms[z] < 60u) {
    return; /* a flat hand in one zone is one press */
  }
  down_ms[z] = now;
  last_press_ms = now;
  switch (state) {
    case ST_HOME:
      if (idle) {
        start_mode(z);
      }
      break;
    case ST_COUNT_IN:
    case ST_TURN:
      play_now(PAD_SND[kit()][z], PAD_NOTE[kit()][z], 110);
      midi_send(0x90, PAD_NOTE[kit()][z], 100); /* a computer can record the answer too */
      midi_send(0x80, PAD_NOTE[kit()][z], 0);
      light(z, 140);
      if (mode == M_BEAT) {
        answer_beat(z, f);
      } else {
        answer_free(z, f);
      }
      break;
    case ST_MAKE:
      if (tap_n < 8) {
        play_now(PAD_SND[0][z], PAD_NOTE[0][z], 110);
        light(z, 140);
        tap[tap_n].at = f;
        tap[tap_n++].zone = (uint32_t)z;
        s0("");
        for (int i = 0; i < 8; i++) {
          ss(i < tap_n ? "O " : ". ");
        }
        row(76, sbuf, WHITE, FONT_SMALL);
      }
      break;
    case ST_RESULT:
    case ST_HEAR:
      if (!idle && state == ST_RESULT) {
        break;
      }
      if (z < 3) {
        hear(z);
      } else if (mode == M_DUEL) {
        maker = !maker;
        start_make();
      } else if (passed) {
        round_no++;
        next_round();
      } else if (lives <= 0) {
        game_over();
      } else {
        start_listen();
      }
      break;
    case ST_OVER:
      if (idle && z == 0) {
        home();
      } else if (idle && z == 3) {
        start_mode(mode);
      }
      break;
    case ST_CAL:
      if (cal_taps >= 0) {
        int32_t st = (int32_t)FR(600), d = (int32_t)(f - turn_at), i = (d + st / 3) / st;
        play_now(S_HAT, 60, 60);
        light(z, 100);
        if (d > -st / 3 && i >= 4 && i < 12 && cal_taps < 16) {
          cal[cal_taps++] = d - i * st;
        }
      }
      break;
    default: /* listening: its turn comes */
      break;
  }
}

/* ---------------------------------------------------------------- setup and loop */
void setup(void) {
  if (settings_load(&saved, sizeof saved) || saved.magic != MAGIC || saved.level > 2 || saved.bpm < 60 || saved.bpm > 140) {
    uint8_t *p = (uint8_t *)&saved;
    for (uint32_t i = 0; i < sizeof saved; i++) {
      p[i] = 0;
    }
    saved.magic = MAGIC;
    saved.lat = LAT_DEFAULT;
    saved.bpm = BPM[0];
  }
  led_backlight(1);
  home();
}

static void lights(void) {
  uint32_t now = millis(), on = 0, heard = frame_now() - (uint32_t)LAT_DEFAULT;
  int pads = state == ST_LISTEN || state == ST_COUNT_IN || state == ST_TURN || state == ST_DONE || state == ST_MAKE || state == ST_OOPS;
  while (lit_seen < seq_n && (int32_t)(ev[lit_seen].at - heard) <= 0) { /* scheduled notes light up when they are heard */
    int z = ev[lit_seen].zone, k = lit_seen + 1;
    if (z < ZONES) {
      uint32_t gap = 220;
      while (k < seq_n && ev[k].zone >= ZONES) {
        k++;
      }
      if (k < seq_n) { /* dark before the next one, so two in a row are two */
        uint32_t g = (uint32_t)MS(ev[k].at - ev[lit_seen].at);
        gap = g < 300u ? g * 2u / 3u : 220u;
      }
      light(z, gap);
    }
    lit_seen++;
  }
  for (int z = 0; z < ZONES; z++) {
    on |= (uint32_t)((int32_t)(lit_until[z] - now) > 0) << z;
  }
  if (pads && on != band_lit) {
    for (int z = 0; z < ZONES; z++) {
      if ((on ^ band_lit) >> z & 1u) {
        band(z, (int)(on >> z & 1u));
      }
    }
    band_lit = on;
  }
  if (state == ST_HOME) {
    on = 1u << (now / 350u % 4u); /* a chase that says: press me */
  }
  if ((state == ST_RESULT || state == ST_OVER) && (now / 300u & 1u)) {
    on |= 8u;
  }
  for (int k = 0; k < KEY_COUNT; k++) {
    led_key(k, state == ST_JAM ? key_held(k) : (int)(on >> zone_of(k) & 1u));
  }
  led_button(BTN_HOME, state != ST_HOME);
  led_button(BTN_EDIT, state == ST_HOME);
  led_button(BTN_PLAY, state == ST_RESULT || state == ST_JAM);
}

static void run(uint32_t now) { /* what happens by itself */
  switch (state) {
    case ST_LISTEN:
      if (mode == M_BEAT ? (int32_t)(clk - (turn_at - 16u * step_frames())) >= 0 : seq_i >= seq_n && (int32_t)(clk - ev[seq_n - 1].at) > (int32_t)FR(450)) {
        for (int i = 0; i < NOTES; i++) {
          err_ms[i] = ERR_NONE;
        }
        shown = -1;
        last_press_ms = now;
        if (mode == M_BEAT) {
          go(ST_COUNT_IN);
        } else {
          title(mode == M_DUEL ? (maker ? "P1 COPY IT" : "P2 COPY IT") : "YOUR TURN", COL[2]);
          go(ST_TURN);
        }
      }
      break;
    case ST_COUNT_IN: {
      static const char *const C[5] = {"GO!", "READY 1", "READY 2", "READY 3", "READY 4"};
      int left = 4 - (int)((clk - (turn_at - 16u * step_frames())) / (4u * step_frames()));
      left = left < 0 ? 0 : left > 4 ? 4 : left;
      if (left != shown) {
        shown = left;
        title(C[left], left ? COL[1] : COL[2]);
        if (!left) {
          go(ST_TURN);
        }
      }
      break;
    }
    case ST_TURN:
      if (mode == M_BEAT) {
        if ((int32_t)(clk - (turn_at + 16u * step_frames() + FR(250))) > 0) {
          int used = 0;
          for (int i = 0; i < pat_n; i++) {
            used += err_ms[i] != ERR_NONE;
          }
          finish(tap_n - used);
        }
      } else if (now - last_press_ms > 7000u) { /* stuck: hear it again, it costs nothing */
        start_listen();
      }
      break;
    case ST_DONE:
      if (now - state_ms > 650u) {
        finish(0);
      }
      break;
    case ST_OOPS:
      if (now - state_ms > 1500u) {
        if (lives <= 0) {
          game_over();
        } else {
          start_listen();
        }
      }
      break;
    case ST_MAKE:
      if (tap_n && now - last_press_ms > (tap_n >= 8 ? 500u : 1800u)) {
        pat_n = tap_n;
        for (int i = 0; i < pat_n; i++) {
          pat[i].zone = tap[i].zone;
          pat[i].at = tap[i].at - tap[0].at;
        }
        start_listen();
      }
      break;
    case ST_CAL:
      if (cal_taps >= 0 && seq_i >= seq_n && (int32_t)(clk - ev[seq_n - 1].at) > (int32_t)FR(500)) {
        end_cal();
      }
      break;
    default:
      break;
  }
}

void loop(void) {
  uint32_t now = millis(), todo = 0;
  int32_t k1 = encoder(ENC_KNOB1), k2 = encoder(ENC_KNOB2), k3 = encoder(ENC_KNOB3);
  for (int k = 0; k < KEY_COUNT; k++) {
    todo |= key_pressed(k) ? 1u << k : 0u;
  }
  while (todo) { /* in the order they went down */
    int first = -1;
    for (int k = 0; k < KEY_COUNT; k++) {
      if ((todo >> k & 1u) && (first < 0 || (int32_t)(key_frame(k) - key_frame(first)) < 0)) {
        first = k;
      }
    }
    todo &= ~(1u << first);
    press(zone_of(first), key_frame(first), first);
  }
  if (button_pressed(BTN_HOME) && state != ST_HOME) {
    home();
  }
  if (button_pressed(BTN_EDIT) && state == ST_HOME) {
    start_cal();
  }
  if (button_pressed(BTN_PLAY)) {
    if (state == ST_RESULT || state == ST_HEAR || state == ST_OVER) {
      press(3, frame_now(), 26);
    } else if (state == ST_JAM) {
      groove_layers = groove_layers ? 0 : L_DRUMS | L_CLAV;
    }
  }
  if (state == ST_HOME && (k1 || k2)) {
    int l = saved.level + (k1 > 0) - (k1 < 0), b = saved.bpm + 2 * k2;
    if (k1 && l >= 0 && l <= 2) {
      saved.level = (uint8_t)l;
      b = BPM[l];
    }
    saved.bpm = (int16_t)(b < 60 ? 60 : b > 140 ? 140 : b);
    dirty_save = 1;
    home_lines();
    state_ms = now;
  }
  if (state == ST_JAM && k3) {
    static const char *const N[4] = {"BASS", "CLAV", "BRASS", "WAH"};
    jam_snd = (jam_snd + (k3 > 0 ? 1 : 3)) & 3;
    row(122, N[jam_snd], COL[jam_snd], FONT_BIG);
  }
  run(now);
  now = millis();
  if (dirty_save && (state == ST_HOME || state == ST_OVER || (state == ST_CAL && cal_taps < 0)) && now - state_ms > 1500u && quiet()) {
    settings_save(&saved, sizeof saved); /* (it stops the sound for a moment: only when nothing plays) */
    dirty_save = 0;
  }
  lights();
}
