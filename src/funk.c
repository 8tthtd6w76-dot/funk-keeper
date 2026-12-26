/* SPDX-License-Identifier: GPL-3.0-only */
/* FUNK KEEPER: hear-it, play-it-back music games for kids on the M-VAVE FM-1.
 *
 *   COPY   a riff that grows by one note a round: play it back (any speed; timing is scored between notes)
 *   BEAT   hear a drum beat once, four clicks, then play it back in time
 *   DUEL   one player makes up a riff, the other copies it, then they swap
 *   JAM    a funk groove to play over: no wrong notes; REC loops what is played, layer on layer
 *
 * HOW TO (SEL on the home screen): START, nine lessons done by doing them (by itself the first time); GAMES, a guide
 * to each game; MUSIC, a beat, a bass line and a loop, key by key; TIPS.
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
enum { L_DRUMS = 1, L_BASS = 2, L_CLAV = 4, L_BRASS = 8, L_ALL = 15, L_LOOP = 16 };
static volatile uint8_t groove_layers;
static volatile uint32_t groove_step = 7000; /* frames a 16th */
static uint32_t groove_pos;
static volatile uint8_t groove_arm; /* layers that come in exactly at frame groove_at */
static volatile uint32_t groove_at;
static int32_t groove_left;
#define G_KICK 0x0449u /* bit n: step n */
#define G_SNARE 0x1010u
#define G_HAT 0xD555u
static const uint8_t G_BASS[32] = {40, 0, 0, 40, 0, 0, 43, 0, 45, 0, 43, 0, 0, 38, 0, 39, 40, 0, 0, 40, 0, 0, 43, 0, 47, 0, 45, 0, 43, 0, 38, 0};
static const uint8_t G_CLAV[16] = {0, 0, 64, 0, 0, 62, 0, 64, 0, 0, 67, 0, 0, 64, 0, 0};

/* JAM's loop: two bars, notes on the 16ths. loop() adds at the end, audio() plays */
typedef struct {
  uint32_t born; /* the frame it was played at: not again right after */
  uint8_t step, snd, note;
} loop_t;
#define LOOP_MAX 64
static loop_t looped[LOOP_MAX];
static volatile int loop_n;
static volatile uint32_t tick_frame, tick_pos; /* the last step played */

static void groove_tick(uint32_t at, uint32_t frame) {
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
  if (l & L_LOOP) {
    for (int i = 0, n = loop_n; i < n; i++) {
      if (looped[i].step == groove_pos && frame - looped[i].born > 2u * groove_step) {
        pad_sound(looped[i].snd, looped[i].note, 90, 0, at);
      }
    }
  }
  tick_pos = groove_pos;
  tick_frame = frame;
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
  if (groove_arm && (int32_t)(groove_at - (t0 + frames)) < 0) {
    int32_t at = (int32_t)(groove_at - t0);
    groove_pos = 0;
    groove_left = at < 0 ? 0 : at;
    groove_layers = groove_arm;
    groove_arm = 0;
    was = 1;
  }
  if (groove_layers) {
    if (!was) {
      groove_pos = 0;
      groove_left = 0;
    }
    while (groove_left < (int32_t)frames) { /* a little swing: even 16ths long, odd ones short */
      uint32_t sw = groove_step / 6u, odd = groove_pos & 1u;
      groove_tick((uint32_t)groove_left, t0 + (uint32_t)groove_left);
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
enum { ST_HOME, ST_LISTEN, ST_COUNT_IN, ST_TURN, ST_DONE, ST_OOPS, ST_RESULT, ST_HEAR, ST_MAKE, ST_OVER, ST_CAL, ST_JAM, ST_TOUR, ST_MENU, ST_CARDS, ST_FOLLOW };
#define NOTES 32
typedef struct {
  uint32_t at; /* frames from the pattern's start */
  uint32_t zone;
} note_t;

static struct {
  uint32_t magic;
  uint8_t level, best[3][2]; /* best[level][COPY, BEAT]: rounds */
  uint8_t toured;            /* HOW TO was seen (this byte was padding in 0.1: its settings still load) */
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
    int on = label && label[z][0]; /* an empty label: nothing to press here */
    rect(z * 60 + 2, y, 56, h, on ? COL[z] : COL_DIM[z]);
    if (on) {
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
  groove_arm = 0;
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

/* ---- JAM, its loop, and the coach that shows how to make one */
#define JAM_SOUNDS 5
#define JAM_DRUMS 4
static int recording, coach, coach_n, beat_shown; /* coach: 0 none, 1.. the step it waits for */
static uint32_t coach_ms;
static void coach_say(int step) {
  static const char *const C1[8] = {"", "PRESS REC", "NOW PLAY SOME KEYS", "GOOD! PRESS REC TO STOP", "THAT'S YOUR LOOP!", "PRESS REC AND ADD MORE", "PRESS REC TO STOP", "YOU MADE A SONG!"};
  static const char *const C2[8] = {"", "THE LOOP STARTS LISTENING", "THEY COME ROUND AGAIN", "OR KEEP ADDING NOTES", "TURN KNOB 3: NEW SOUND", "IT GOES ON TOP", "WHEN YOU LIKE IT", "KEEP GOING. SEL ERASES IT."};
  coach = step;
  coach_n = 0;
  coach_ms = millis();
  row(116, C1[step], COL[1], FONT_SMALL);
  row(134, C2[step], WHITE, FONT_SMALL);
}
static void jam_lines(void) {
  static const char *const N[JAM_SOUNDS] = {"BASS", "CLAV", "BRASS", "WAH", "DRUMS"};
  static const char *const D[4] = {"BOOM", "SNAP", "TICK", "DING"}, *const K[4] = {"LOW", "-", "-", "HIGH"};
  row(44, N[jam_snd], jam_snd < ZONES ? COL[jam_snd] : WHITE, FONT_BIG);
  tiles(jam_snd == JAM_DRUMS ? D : K, 166, 70);
}
static void loop_line(void) {
  s0(recording ? "RECORDING  " : "LOOP: "), si(loop_n), ss(loop_n == LOOP_MAX ? " NOTES, FULL" : " NOTES");
  row(80, sbuf, recording ? COL[0] : GREY, FONT_SMALL);
}
static void start_jam(int with_coach) {
  mode = M_JAM;
  seq_stop();
  groove_layers = 0;
  recording = 0;
  loop_n = 0;
  jam_snd = with_coach ? 1 : 0;
  beat_shown = -1;
  coach = 0;
  clear(BG);
  row(4, "KNOB 3: SOUND  PLAY: BAND", GREY, FONT_SMALL);
  row(22, "REC: LOOP  SEL: ERASE", GREY, FONT_SMALL);
  jam_lines();
  loop_line();
  if (with_coach) {
    coach_say(1);
  }
  groove_step = step_frames();
  groove_layers = with_coach ? L_LOOP | L_DRUMS | L_BASS : L_LOOP | L_DRUMS | L_CLAV;
  go(ST_JAM);
}
static int white_of(int key) { /* the white key it is, or is next to: 0..15 */
  static const uint8_t W[12] = {0, 0, 1, 1, 2, 2, 3, 4, 4, 5, 5, 6}; /* from F */
  return W[key % 12] + 7 * (key / 12);
}
static int jam_note(int snd, int key) { /* white keys walk up a pentatonic scale */
  static const uint8_t PENT[5] = {0, 3, 5, 7, 10};
  int w = white_of(key);
  return (snd ? 52 : 40) + PENT[w % 5] + 12 * (w / 5);
}
static uint32_t nearest_step(uint32_t f) { /* the 16th nearest to a press at frame f */
  uint32_t a, p;
  int32_t d, st = (int32_t)groove_step;
  do { /* audio() may play a step in between */
    a = tick_frame;
    p = tick_pos;
    BARRIER();
  } while (a != tick_frame);
  d = (int32_t)(f - a) - saved.lat + st / 2;
  while (d < 0) {
    d += st;
    p--;
  }
  return (p + (uint32_t)(d / st)) & 31u;
}
static void jam_press(int key, uint32_t f) {
  int z = zone_of(key), dr = jam_snd == JAM_DRUMS;
  int snd = dr ? PAD_SND[1][z] : PAD_SND[0][jam_snd], note = dr ? PAD_NOTE[1][z] : jam_note(jam_snd, key);
  play_now(snd, note, 100);
  if (recording && loop_n < LOOP_MAX) { /* to the nearest 16th */
    uint32_t q = nearest_step(f);
    int n = loop_n;
    looped[n].born = f;
    looped[n].step = (uint8_t)q;
    looped[n].snd = (uint8_t)snd;
    looped[n].note = (uint8_t)note;
    BARRIER();
    loop_n = n + 1;
    loop_line();
  }
  coach_n++;
  if (coach == 2 && coach_n >= 4) {
    coach_say(3);
  }
}
static void jam_buttons(int32_t k3) {
  if (button_pressed(BTN_REC)) {
    recording = !recording;
    loop_line();
    if (coach == 1 || coach == 5) {
      coach_say(coach + 1);
    } else if (coach == 2 || coach == 3) {
      coach_say(loop_n ? 4 : 1);
    } else if (coach == 6) {
      coach_say(7);
    }
  }
  if (button_pressed(BTN_SEL)) {
    loop_n = 0;
    loop_line();
  }
  if (button_pressed(BTN_PLAY)) {
    groove_layers = groove_layers == L_LOOP ? L_LOOP | L_DRUMS | L_CLAV : L_LOOP;
  }
  if (k3) {
    jam_snd = (jam_snd + (k3 > 0 ? 1 : JAM_SOUNDS - 1)) % JAM_SOUNDS;
    jam_lines();
    if (coach == 4) {
      coach_say(5);
    }
  }
  if (coach == 7 && millis() - coach_ms > 9000u) {
    coach_say(0);
  }
  if ((int)(tick_pos / 4u) != beat_shown) { /* where in the two bars it is */
    beat_shown = (int)(tick_pos / 4u);
    for (int i = 0; i < 8; i++) {
      rect(22 + i * 25, 102, 20, 6, i == beat_shown ? (recording ? COL[0] : WHITE) : RGB(60, 56, 80));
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
  mode = m;
  round_no = 1;
  lives = 3;
  passed = 0;
  groove_layers = 0;
  if (m == M_JAM) {
    start_jam(0);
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
  row(222, "COLOR: PLAY   SEL: HOW TO", GREY, FONT_SMALL);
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

/* ---------------------------------------------------------------- HOW TO: the lessons
 * 0-3 the zones and their games, 4 copy a riff, 5 the result screen, 6 level, 7 speed, 8 timing setup and HOME */
#define LESSONS 9
static int tour, tour_sub, tour_hint; /* tour_hint: the zone that blinks; ZONES: none */
static uint32_t tour_ms;              /* a wait: the next thing happens then; 0: none */
static void tour_wait(uint32_t ms) { tour_ms = (millis() + ms) | 1u; }

static void tour_listen(void) { /* red, yellow, to be copied */
  uint32_t base;
  mode = M_COPY;
  pat_n = 2;
  tap_n = 0;
  pat[0].at = 0;
  pat[0].zone = 0;
  pat[1].at = FR(700);
  pat[1].zone = 1;
  tour_sub = 0;
  tour_hint = ZONES;
  title("LISTEN", WHITE);
  judge("", WHITE);
  seq_stop();
  ev_n = 0;
  base = clk + FR(900);
  ev_pattern(base, pat, pat_n, 0, 1);
  seq_go();
}
static void tour_show(void) {
  static const char *const PRESS[4] = {"PRESS RED", "PRESS YELLOW", "PRESS GREEN", "PRESS BLUE"};
  static const char *const T[4] = {"ME", "SONG", "BOTH", "NEXT"}, *const N[4] = {"", "", "", "NEXT"};
  groove_layers = 0;
  seq_stop();
  tour_ms = 0;
  tour_sub = 0;
  tour_hint = ZONES;
  clear(BG);
  s0("HOW TO "), si(tour + 1), ss(" OF "), si(LESSONS), ss(saved.toured ? "   HOME: STOP" : "   HOME: SKIP");
  row(6, sbuf, GREY, FONT_SMALL);
  if (tour < 4) {
    title(PRESS[tour], COL[tour]);
    row(72, "ANY KEY THAT LIGHTS UP", WHITE, FONT_SMALL);
    tiles(0, PAD_Y, PAD_H);
    band_lit = 0;
    tour_hint = tour;
  } else if (tour == 4) {
    tiles(0, PAD_Y, PAD_H);
    band_lit = 0;
    tour_listen();
  } else if (tour == 5) {
    title("AFTER A ROUND", COL[1]);
    row(72, "RED PLAYS BACK WHAT", WHITE, FONT_SMALL);
    row(90, "YOU JUST PLAYED. TRY IT!", WHITE, FONT_SMALL);
    timeline(116, pat, pat_n, pat[1].at > tap[1].at ? pat[1].at : tap[1].at, "SONG");
    timeline(138, tap, tap_n, pat[1].at > tap[1].at ? pat[1].at : tap[1].at, "ME");
    tiles(T, 164, 72);
    tour_hint = 0;
  } else if (tour == 6) {
    title("TURN KNOB 1", COL[1]);
    row(72, "IT SETS HOW HARD IT IS", WHITE, FONT_SMALL);
    row(120, LEVEL[saved.level], GREY, FONT_SMALL);
  } else if (tour == 7) {
    title("TURN KNOB 2", COL[1]);
    row(72, "IT SETS THE SPEED", WHITE, FONT_SMALL);
    s0("SPEED "), si(saved.bpm);
    row(112, sbuf, GREY, FONT_BIG);
  } else if (!tour_sub) {
    title("EARLY? LATE?", COL[1]);
    row(72, "IF IT SAYS SO TOO OFTEN,", WHITE, FONT_SMALL);
    row(90, "PRESS EDIT ON THE HOME", WHITE, FONT_SMALL);
    row(108, "SCREEN AND TAP ALONG.", WHITE, FONT_SMALL);
    tiles(N, 164, 72);
    tour_hint = 3;
  }
  go(ST_TOUR);
}
static void tour_start(void) {
  tour = 0;
  tour_show();
}
static void tour_last(void) {
  clear(BG);
  s0("HOW TO "), si(LESSONS), ss(" OF "), si(LESSONS);
  row(6, sbuf, GREY, FONT_SMALL);
  row(40, "LOST?", COL[1], FONT_BIG);
  row(84, "PRESS HOME", COL[2], FONT_BIG);
  row(136, "IT ALWAYS BRINGS YOU BACK.", WHITE, FONT_SMALL);
  row(160, "SEL THERE: MORE LESSONS", WHITE, FONT_SMALL);
  row(196, "PRESS HOME NOW TO START!", COL[1], FONT_SMALL);
  tour_sub = 1;
  tour_hint = ZONES;
}
static void tour_next(void) {
  tour++;
  tour_show();
}
static void tour_press(int z, uint32_t f) {
  static const char *const G[4] = {"COPY", "BEAT", "DUEL", "JAM"};
  static const char *const W1[4] = {"HEAR A TUNE,", "HEAR A DRUM BEAT,", "TWO PLAYERS:", "PLAY WITH THE BAND."};
  static const char *const W2[4] = {"THEN PLAY IT BACK", "THEN TAP IT IN TIME", "ONE MAKES, ONE COPIES", "EVERY KEY SOUNDS GOOD"};
  if (tour_ms || (tour == 8 && tour_sub)) {
    return; /* reading time */
  }
  if (tour < 4) {
    play_now(PAD_SND[0][z], PAD_NOTE[0][z], 110);
    light(z, 300);
    if (z == tour) { /* the zone, and the game it opens on the home screen */
      tour_hint = ZONES;
      title(G[z], COL[z]);
      rect(0, 64, SCREEN_W, 38, BG);
      row(66, W1[z], WHITE, FONT_SMALL);
      row(84, W2[z], WHITE, FONT_SMALL);
      tour_wait(3200);
    }
  } else if (tour == 4) {
    if (!tour_sub) {
      return; /* still listening */
    }
    light(z, 140);
    if (z != (int)pat[tap_n].zone) {
      play_now(S_OOPS, 48, 90);
      judge("OOPS! AGAIN", COL[0]);
      tour_wait(1500);
      return;
    }
    play_now(PAD_SND[0][z], PAD_NOTE[0][z], 110);
    tap[tap_n].at = f;
    tap[tap_n++].zone = (uint32_t)z;
    tour_hint = tap_n < pat_n ? (int)pat[tap_n].zone : ZONES;
    if (tap_n >= pat_n) {
      tap[1].at -= tap[0].at;
      tap[1].at = tap[1].at > FR(4000) ? FR(4000) : tap[1].at; /* (a long think is not worth hearing again) */
      tap[0].at = 0;
      judge("YOU DID IT!", COL[2]);
      tour_wait(1600);
    }
  } else if (tour == 5) {
    if (!tour_sub && z == 0) {
      hear(0);
      go(ST_TOUR);
      tour_sub = 1;
      tour_hint = 3;
      row(72, "YELLOW: THE SONG AGAIN", WHITE, FONT_SMALL);
      row(90, "BLUE: GO ON. PRESS BLUE!", WHITE, FONT_SMALL);
    } else if (tour_sub && z < 3) {
      hear(z);
      go(ST_TOUR);
    } else if (tour_sub) {
      tour_next();
    }
  } else if (tour == 8 && z == 3) {
    play_now(S_CHIME, 71, 80);
    tour_last();
  }
}
static void tour_knobs(int32_t k1, int32_t k2) {
  if (tour == 6 && k1) {
    int l = saved.level + (k1 > 0 ? 1 : -1);
    l = l < 0 ? 0 : l > 2 ? 2 : l;
    saved.level = (uint8_t)l;
    saved.bpm = BPM[l];
    row(120, LEVEL[l], COL[2], FONT_SMALL);
  } else if (tour == 7 && k2) {
    int b = saved.bpm + 2 * k2;
    saved.bpm = (int16_t)(b < 60 ? 60 : b > 140 ? 140 : b);
    s0("SPEED "), si(saved.bpm);
    row(112, sbuf, COL[2], FONT_BIG);
  } else {
    return;
  }
  row(180, "THAT'S IT!", COL[2], FONT_BIG);
  tour_wait(2200); /* after the last turn */
}
static void tour_run(void) {
  if (tour_ms && (int32_t)(millis() - tour_ms) >= 0) {
    tour_ms = 0;
    if (tour == 4 && tap_n < pat_n) {
      tour_listen();
    } else {
      tour_next();
    }
  } else if (tour == 4 && !tour_sub && seq_i >= seq_n && (int32_t)(clk - ev[seq_n - 1].at) > (int32_t)FR(450)) {
    tour_sub = 1;
    tour_hint = (int)pat[0].zone;
    title("NOW COPY IT", COL[2]);
  }
}

/* ---------------------------------------------------------------- HOW TO: the menus and the cards */
typedef struct {
  const char *title, *line[4];
} card_t;
#define CARDS(a) (int)(sizeof(a) / sizeof((a)[0]))
static const card_t C_COPY[] = {
    {"HOW TO COPY", {"COLORS LIGHT UP", "WHILE A TUNE PLAYS.", "WATCH AND LISTEN.", "THE KEYS LIGHT UP TOO."}},
    {"YOUR TURN", {"PRESS THE SAME COLORS", "IN THE SAME ORDER.", "NO RUSH: WAIT 7 SECONDS", "AND YOU HEAR IT AGAIN."}},
    {"IT GROWS", {"EVERY ROUND ADDS A NOTE.", "FROM REGULAR UP", "YOU HAVE 3 TRIES.", "LITTLE KID: NO LIMIT!"}},
    {"FUNKY POINTS", {"KEEP THE SAME GAPS", "BETWEEN YOUR NOTES", "AND THE TIMING SCORE", "GOES UP. READY?"}},
};
static const card_t C_BEAT[] = {
    {"HOW TO BEAT", {"YOU HEAR A DRUM BEAT", "ONCE. LISTEN HARD!", "RED BOOM  YELLOW SNAP", "GREEN TICK  BLUE DING"}},
    {"COUNT 4", {"THEN COME 4 CLICKS.", "READY 4, 3, 2, 1...", "DON'T PLAY YET:", "NOD ALONG."}},
    {"GO!", {"ON GO! PLAY THE BEAT", "WITH THE CLICKS.", "FUNKY! MEANS RIGHT ON.", "EARLY: WAIT A BIT MORE."}},
    {"ONE MORE TIP", {"EXTRA TAPS COST POINTS.", "BETTER ONE CLEAN HIT", "THAN THREE WILD ONES.", "READY?"}},
};
static const card_t C_DUEL[] = {
    {"HOW TO DUEL", {"FOR TWO PLAYERS.", "PLAYER 1 MAKES UP", "A TUNE OF UP TO", "8 NOTES."}},
    {"DONE? STOP", {"STOP PLAYING FOR", "2 SECONDS AND THE", "TUNE IS READY.", "BOTH HEAR IT AGAIN."}},
    {"COPY IT", {"PLAYER 2 PLAYS IT BACK.", "HALF THE POINTS: NOTES.", "HALF: TIMING.", ""}},
    {"THEN SWAP", {"PRESS BLUE (NEXT) AND", "PLAYER 2 MAKES ONE.", "PLAY AS LONG AS YOU LIKE:", "HOME ENDS IT. READY?"}},
};
static const card_t C_JAM[] = {
    {"HOW TO JAM", {"THE BAND PLAYS.", "PRESS ANY KEYS:", "THEY ALL FIT.", "LOW LEFT, HIGH RIGHT."}},
    {"NEW SOUNDS", {"KNOB 3: BASS, CLAV,", "BRASS, WAH, DRUMS.", "PLAY TURNS THE BAND", "OFF AND ON."}},
    {"LOOP IT", {"PRESS REC AND PLAY:", "YOUR NOTES COME ROUND", "AGAIN AND AGAIN.", "REC STOPS RECORDING."}},
    {"PILE IT UP", {"CHANGE THE SOUND, PRESS", "REC, ADD A LAYER.", "SEL ERASES THE LOOP.", "READY?"}},
};
static const card_t C_TIPS[] = {
    {"SAY IT FIRST", {"SAY THE BEAT OUT LOUD:", "BOOM - TICK - SNAP.", "IF YOU CAN SAY IT,", "YOU CAN PLAY IT."}},
    {"MOVE!", {"TAP YOUR FOOT OR NOD", "WITH THE CLICKS.", "YOUR HANDS FOLLOW", "YOUR BODY."}},
    {"SLOW IS SMART", {"TURN KNOB 2 DOWN,", "GET IT RIGHT,", "THEN SPEED UP", "A LITTLE."}},
    {"ONE HAND EACH", {"LEFT HAND: RED, YELLOW.", "RIGHT HAND: GREEN, BLUE.", "NO MORE LONG JUMPS.", ""}},
    {"LISTEN BACK", {"AFTER A ROUND PRESS", "GREEN: BOTH TOGETHER.", "HEAR TWO HITS? THAT IS", "THE GAP TO CLOSE."}},
    {"LEAVE SPACE", {"FUNK IS THE NOTES YOU", "DON'T PLAY.", "PLAY 3, THEN REST.", "THEN DO IT AGAIN."}},
    {"REPEAT IT", {"A SMALL TUNE PLAYED", "TWICE IS A HOOK.", "CHANGE ONLY THE LAST", "NOTE THE THIRD TIME."}},
    {"BUILD A SONG", {"DRUMS FIRST, THEN BASS,", "THEN CLAV. WAH LAST.", "FEWER NOTES ON TOP", "SOUND BIGGER."}},
    {"ALWAYS LATE?", {"ON THE HOME SCREEN", "PRESS EDIT AND TAP", "ALONG. A BLUETOOTH", "SPEAKER ADDS DELAY."}},
};
static const struct {
  const card_t *card;
  int n;
} DECK[5] = {{C_COPY, CARDS(C_COPY)}, {C_BEAT, CARDS(C_BEAT)}, {C_DUEL, CARDS(C_DUEL)}, {C_JAM, CARDS(C_JAM)}, {C_TIPS, CARDS(C_TIPS)}};
static int menu, deck, card;

static void menu_show(int which) { /* 0 HOW TO, 1 which game */
  static const char *const A[4] = {"START", "GAMES", "MUSIC", "TIPS"}, *const B[4] = {"COPY", "BEAT", "DUEL", "JAM"};
  menu = which;
  groove_layers = 0;
  seq_stop();
  clear(BG);
  row(10, which ? "WHICH GAME?" : "HOW TO", COL[1], FONT_BIG);
  if (which) {
    row(64, "PRESS ITS COLOR FOR", WHITE, FONT_SMALL);
    row(82, "A SHORT GUIDE.", WHITE, FONT_SMALL);
  } else {
    row(52, "RED: HOW IT ALL WORKS", COL[0], FONT_SMALL);
    row(72, "YELLOW: EACH GAME", COL[1], FONT_SMALL);
    row(92, "GREEN: MAKE MUSIC", COL[2], FONT_SMALL);
    row(112, "BLUE: TIPS AND TRICKS", COL[3], FONT_SMALL);
  }
  tiles(which ? B : A, 146, 72);
  row(222, "HOME: BACK", GREY, FONT_SMALL);
  go(ST_MENU);
}
static void card_show(void) {
  const card_t *c = &DECK[deck].card[card];
  int last = card == DECK[deck].n - 1;
  const char *t[4];
  t[0] = card ? "BACK" : "";
  t[1] = t[2] = "";
  t[3] = !last ? "NEXT" : deck < 4 ? "PLAY!" : "DONE";
  clear(BG);
  s0(deck < 4 ? "GUIDE " : "TIP "), si(card + 1), ss(" OF "), si(DECK[deck].n);
  row(6, sbuf, GREY, FONT_SMALL);
  title(c->title, deck < 4 ? COL[deck] : COL[3]);
  for (int i = 0; i < 4; i++) {
    row(72 + 20 * i, c->line[i], WHITE, FONT_SMALL);
  }
  tiles(t, 164, 72);
  go(ST_CARDS);
}
static void cards_open(int d) {
  deck = d;
  card = 0;
  card_show();
}
static void card_press(int z) {
  if (z == 0 && card) {
    card--;
    card_show();
  } else if (z == 3 && card < DECK[deck].n - 1) {
    card++;
    card_show();
  } else if (z == 3) {
    if (deck < 4) {
      start_mode(deck);
    } else {
      menu_show(0);
    }
  }
}

/* ---- MUSIC: follow the light, note by note at any speed, then hear it in time with the band */
#define FOLLOW_MAX 8
static const struct {
  const char *title, *l1, *l2;
  uint8_t keys, n, band; /* keys: the light is one key and the sound is JAM's bass; else a zone and the drums */
  uint8_t step[FOLLOW_MAX], who[FOLLOW_MAX];
} FOLLOW[3] = {
    {"BOOM SNAP", "RED IS THE KICK DRUM.", "YELLOW IS THE SNARE.", 0, 4, L_BASS, {0, 4, 8, 12}, {0, 1, 0, 1}},
    {"ADD THE TICK", "GREEN IS THE HI-HAT.", "IT GOES IN BETWEEN.", 0, 8, L_BASS | L_CLAV, {0, 2, 4, 6, 8, 10, 12, 14}, {0, 2, 1, 2, 0, 2, 1, 2}},
    {"A BASS LINE", "3 LOW KEYS ARE ENOUGH.", "FOLLOW THE LIGHT.", 1, 6, L_DRUMS, {0, 4, 6, 8, 12, 14}, {0, 0, 2, 0, 4, 2}},
};
static int follow, follow_i;
static uint32_t follow_ms, follow_off; /* the band has played it until; the light is off until */
static void follow_head(void) {
  s0("MUSIC "), si(follow + 1), ss(" OF 4   ");
  for (int i = 0; i < FOLLOW[follow].n; i++) {
    ss(i < follow_i ? "O" : ".");
  }
  row(6, sbuf, GREY, FONT_SMALL);
}
static void follow_show(int which) {
  follow = which;
  follow_i = 0;
  follow_ms = 0;
  follow_off = millis();
  groove_layers = 0;
  seq_stop();
  clear(BG);
  follow_head();
  title(FOLLOW[which].title, COL[2]);
  row(66, FOLLOW[which].l1, WHITE, FONT_SMALL);
  row(84, FOLLOW[which].l2, WHITE, FONT_SMALL);
  tiles(0, PAD_Y, PAD_H);
  band_lit = 0;
  go(ST_FOLLOW);
}
static void follow_note(int i, int *snd, int *note) {
  int w = FOLLOW[follow].who[i], k = FOLLOW[follow].keys;
  *snd = k ? S_BASS : PAD_SND[1][w];
  *note = k ? jam_note(0, w) : PAD_NOTE[1][w];
}
static void follow_press(int z, int key) {
  int snd, note, keys = FOLLOW[follow].keys, want;
  if (follow_ms) {
    return; /* the band's turn */
  }
  play_now(keys ? S_BASS : PAD_SND[1][z], keys ? jam_note(0, key) : PAD_NOTE[1][z], 110);
  light(z, 140);
  want = FOLLOW[follow].who[follow_i];
  if (keys ? white_of(key) != white_of(want) : z != want) {
    return; /* it sounds, and the light waits */
  }
  follow_off = millis() + 180u;
  follow_i++;
  follow_head();
  if (follow_i >= FOLLOW[follow].n) { /* the whole thing, two bars, with the band */
    uint32_t st = step_frames(), base;
    rect(0, 64, SCREEN_W, 38, BG);
    title("WITH THE BAND", COL[1]);
    row(74, "THAT IS WHAT YOU PLAYED!", WHITE, FONT_SMALL);
    seq_stop();
    ev_n = 0;
    groove_step = st;
    base = clk + FR(700);
    for (int b = 0; b < 2; b++) {
      for (int i = 0; i < FOLLOW[follow].n; i++) {
        follow_note(i, &snd, &note);
        ev_add(base + ((uint32_t)b * 16u + FOLLOW[follow].step[i]) * st, snd, note, 110, keys ? 0 : FOLLOW[follow].who[i], 0);
      }
    }
    groove_at = base;
    BARRIER();
    groove_arm = FOLLOW[follow].band;
    seq_go();
    follow_ms = millis() + 700u + (uint32_t)MS(32u * st) + 300u;
  }
}
static void follow_run(void) {
  if (!follow_ms) {
    return;
  }
  if ((int32_t)(millis() - follow_ms) >= 0) {
    groove_layers = 0;
    if (follow < 2) {
      follow_show(follow + 1);
    } else {
      start_jam(1); /* 4 of 4: record it */
    }
  }
}
static void menu_press(int z) {
  if (menu) {
    cards_open(z);
  } else if (z == 0) {
    tour_start();
  } else if (z == 1) {
    menu_show(1);
  } else if (z == 2) {
    follow_show(0);
  } else {
    cards_open(4);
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
    jam_press(key, f);
    return;
  }
  if (state == ST_FOLLOW) {
    follow_press(z, key);
    return;
  }
  if (now - down_ms[z] < 60u) {
    return; /* a flat hand in one zone is one press */
  }
  down_ms[z] = now;
  last_press_ms = now;
  if (state == ST_TOUR) {
    tour_press(z, f);
    return;
  }
  switch (state) {
    case ST_HOME:
      if (idle) {
        start_mode(z);
      }
      break;
    case ST_MENU:
      if (idle) {
        menu_press(z);
      }
      break;
    case ST_CARDS:
      if (now - state_ms > 250u) {
        card_press(z);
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
  if (saved.toured) {
    home();
  } else {
    tour_start();
  }
}

static void lights(void) {
  uint32_t now = millis(), on = 0, heard = frame_now() - (uint32_t)LAT_DEFAULT;
  int one = -1, keys_only = state == ST_FOLLOW && FOLLOW[follow].keys;
  int pads = state == ST_LISTEN || state == ST_COUNT_IN || state == ST_TURN || state == ST_DONE || state == ST_MAKE || state == ST_OOPS || (state == ST_TOUR && tour < 5) || (state == ST_FOLLOW && !FOLLOW[follow].keys);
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
  if (state == ST_TOUR && tour_hint < ZONES && (now / 300u & 1u)) {
    on |= 1u << tour_hint;
  }
  if (state == ST_MENU) {
    on = 1u << (now / 350u % 4u);
  }
  if (state == ST_CARDS && (now / 300u & 1u)) {
    on |= 8u;
  }
  if (state == ST_FOLLOW && !follow_ms && (int32_t)(now - follow_off) >= 0 && (now / 250u & 1u)) {
    if (FOLLOW[follow].keys) {
      one = FOLLOW[follow].who[follow_i];
    } else {
      on |= 1u << FOLLOW[follow].who[follow_i];
    }
  }
  if (state == ST_HOME) {
    on = 1u << (now / 350u % 4u); /* a chase that says: press me */
  }
  if ((state == ST_RESULT || state == ST_OVER) && (now / 300u & 1u)) {
    on |= 8u;
  }
  for (int k = 0; k < KEY_COUNT; k++) {
    led_key(k, state == ST_JAM ? key_held(k) : keys_only ? k == one || key_held(k) : (int)(on >> zone_of(k) & 1u));
  }
  led_button(BTN_HOME, state == ST_TOUR && tour == 8 && tour_sub ? (int)(now / 300u & 1u) : state != ST_HOME);
  led_button(BTN_SEL, state == ST_HOME || (state == ST_JAM && loop_n));
  led_button(BTN_REC, state == ST_JAM && (recording || ((coach == 1 || coach == 5) && (now / 300u & 1u))));
  led_button(BTN_EDIT, state == ST_HOME);
  led_button(BTN_PLAY, state == ST_RESULT || state == ST_CARDS || state == ST_JAM);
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
    if (state == ST_TOUR && !saved.toured) { /* seen or skipped: not by itself again */
      saved.toured = 1;
      dirty_save = 1;
    }
    home();
  }
  if (button_pressed(BTN_SEL) && state == ST_HOME) {
    menu_show(0);
  }
  if (button_pressed(BTN_EDIT) && state == ST_HOME) {
    start_cal();
  }
  if (button_pressed(BTN_PLAY)) {
    if (state == ST_RESULT || state == ST_HEAR || state == ST_OVER) {
      press(3, frame_now(), 26);
    } else if (state == ST_CARDS) {
      press(3, frame_now(), 26);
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
  if (state == ST_TOUR) {
    tour_knobs(k1, k2);
    tour_run();
  }
  if (state == ST_JAM) {
    jam_buttons(k3);
  }
  if (state == ST_FOLLOW) {
    follow_run();
  }
  run(now);
  now = millis();
  if (dirty_save && (state == ST_HOME || state == ST_OVER || (state == ST_CAL && cal_taps < 0)) && now - state_ms > 1500u && quiet()) {
    settings_save(&saved, sizeof saved); /* (it stops the sound for a moment: only when nothing plays) */
    dirty_save = 0;
  }
  lights();
}
