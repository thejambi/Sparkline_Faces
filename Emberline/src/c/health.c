#include "health.h"
#include "settings.h"

//#define DEV_FAKE_HEALTH

static Terrain s_terrain;
static bool s_terrain_valid;
static bool s_was_sleeping;

// The health service is not a cheap read, and this face asks it a lot: a
// single frame took nine or ten calls, because hl_sleeping() needs two of them
// on its own and three separate draw paths ask it. Profiling a reveal frame on
// Basalt put that at 35ms of a 55ms frame — two thirds of the frame spent
// re-fetching numbers that change once a minute, which is why the animation
// stayed choppy however much drawing was trimmed out of it.
//
// So they are read once and held. Same discipline as s_terrain_valid, cleared
// in the same two places: a movement event, and the minute rolling over.
static int s_hv[4];
static uint8_t s_hv_have;
enum { HV_STEPS, HV_WALK, HV_SLEEP, HV_BPM };

static void hl_stale(void) { s_hv_have = 0; }

// ---------------------------------------------------------------------------
#if defined(PBL_HEALTH)

static int hl_steps_raw(void) {
#ifdef DEV_FAKE_HEALTH
  return 8842;
#endif
  return (int)health_service_sum_today(HealthMetricStepCount);
}

static int hl_walked_m_raw(void) {
#ifdef DEV_FAKE_HEALTH
  return 6300;
#endif
  return (int)health_service_sum_today(HealthMetricWalkedDistanceMeters);
}

static int hl_sleep_secs_raw(void) {
#ifdef DEV_FAKE_HEALTH
  return 6 * 3600 + 32 * 60;
#endif
  time_t start = time_start_of_today(), end = time(NULL);
  HealthServiceAccessibilityMask m =
      health_service_metric_accessible(HealthMetricSleepSeconds, start, end);
  if (!(m & HealthServiceAccessibilityMaskAvailable)) return 0;
  return (int)health_service_sum_today(HealthMetricSleepSeconds);
}

static int hl_bpm_raw(void) {
#ifdef DEV_FAKE_HEALTH
  return 68;
#endif
// PBL_API_EXISTS is defined by the SDK as `defined(_PBL_API_EXISTS_##x)`, and
// a `defined` arriving from a macro expansion is what -Wexpansion-to-defined
// objects to. The construct is the SDK's, not ours, and it is the documented
// way to ask this question — so the warning is silenced here rather than
// worked around by reaching for the underscore-prefixed name it expands to.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wexpansion-to-defined"
#if PBL_API_EXISTS(health_service_peek_current_value)
#pragma GCC diagnostic pop
  return (int)health_service_peek_current_value(HealthMetricHeartRateBPM);
#else
#pragma GCC diagnostic pop
  return 0;
#endif
}

// --- the past hour ---------------------------------------------------------
// Solfarer's discipline, unchanged: the minute history is read once at boot
// and then exactly once more at the first quarter-hour mark, because that is
// when the watch has filled in the hour it was not running for. After that
// the newest column is kept live from the step delta and never refetches.
static uint8_t s_minsteps[60];
static int s_step_snap = -1;
static bool s_refetch_pending;

static void fetch_hour(void) {
#ifdef DEV_FAKE_HEALTH
  {
    time_t fnow = time(NULL);
    struct tm *ft = localtime(&fnow);
    for (int i = 0; i < 60; i++) {
      int ago = 59 - i, st = 0;
      if (ago >= 40 && ago < 48) st = 55 + (i * 7) % 40;
      else if (ago >= 20 && ago < 26) st = 12 + (i * 5) % 24;
      else if (ago < 6) st = 40 + (i * 11) % 50;
      s_minsteps[((ft->tm_min - ago) % 60 + 60) % 60] = st;
    }
    return;
  }
#endif
  time_t now = time(NULL);
  struct tm *t = localtime(&now);
  int cur = t->tm_min;
  HealthMinuteData *md = malloc(60 * sizeof *md);
  if (!md) return;
  // Whole minutes only. PebbleOS 4.42 and later return nothing at all for a
  // start that falls mid-minute (coredevices/PebbleOS#2771), which left the
  // hour blank on nearly every launch until the quarter-hour refetch, whose
  // tick lands on :00. Each record is then placed by the time it came back
  // with, not by its index: the watch may hold less than the full hour.
  time_t this_min = now - now % SECONDS_PER_MINUTE;
  time_t start = this_min - 59 * SECONDS_PER_MINUTE;
  time_t end = this_min + SECONDS_PER_MINUTE;
  uint32_t n = health_service_get_minute_history(md, 60, &start, &end);
  for (uint32_t i = 0; i < n; i++) {
    int ago = (int)((this_min - start) / SECONDS_PER_MINUTE) - (int)i;
    if (ago < 0 || ago > 59 || md[i].is_invalid) continue;
    s_minsteps[(cur - ago + 60) % 60] = md[i].steps;
  }
  free(md);
}

static int live_minute_steps(void) {
  if (s_step_snap < 0) return 0;
  int d = hl_steps() - s_step_snap;
  return d > 0 ? d : 0;
}

// --- last night ------------------------------------------------------------
// The face shows a sleep duration for the first stretch of every morning. If
// the terrain kept showing the past hour it would be sixty empty columns —
// the signature element blank exactly when the alternate state is up. So in
// sleep state the window becomes the night itself, and the columns carry
// movement instead of steps.
typedef struct { time_t start, end; } SleepWindow;

static bool sleep_cb(HealthActivity activity, time_t start, time_t end,
                     void *ctx) {
  SleepWindow *w = (SleepWindow *)ctx;
  if (w->start == 0 || start < w->start) w->start = start;
  if (end > w->end) w->end = end;
  return true;
}

static bool last_night(SleepWindow *w) {
  w->start = w->end = 0;
  time_t now = time(NULL);
  health_service_activities_iterate(
      HealthActivitySleep | HealthActivityRestfulSleep,
      now - 20 * SECONDS_PER_HOUR, now, HealthIterationDirectionPast,
      sleep_cb, w);
  return w->end > w->start && (w->end - w->start) > 30 * SECONDS_PER_MINUTE;
}

// Movement per column. vmc is the watch's own restlessness measure, which is
// what makes a night legible: steps during sleep are all zero.
static bool build_night(Terrain *t, const SleepWindow *win) {
#ifdef DEV_FAKE_HEALTH
  {
    static const uint8_t N[COLS] = {
      0,0,30,8,0,0,0,52,14,0,0,0,0,0,80,34,0,0,0,0,
      0,18,0,0,0,0,66,110,44,0,0,0,0,0,0,26,0,0,0,0,
      40,10,0,0,0,0,0,96,150,55,0,0,0,22,0,0,70,160,230,140 };
    memcpy(t->col, N, sizeof N);
    t->cap = 255; t->live = false;
    return true;
  }
#endif
  SleepWindow w = *win;
  uint32_t span = (uint32_t)(w.end - w.start);
  uint32_t acc[COLS];
  memset(acc, 0, sizeof acc);

  HealthMinuteData *md = malloc(60 * sizeof *md);
  if (!md) return false;
  // on a whole minute, for the same reason fetch_hour is
  time_t cur = w.start - w.start % SECONDS_PER_MINUTE;
  int guard = 0;
  while (cur < w.end && guard++ < 20) {
    time_t s = cur, e = w.end;
    uint32_t n = health_service_get_minute_history(md, 60, &s, &e);
    if (n == 0) break;
    for (uint32_t i = 0; i < n; i++) {
      if (md[i].is_invalid) continue;
      time_t mt = s + (time_t)i * SECONDS_PER_MINUTE;
      if (mt < w.start || mt >= w.end) continue;
      uint32_t b = (uint32_t)(mt - w.start) * COLS / span;
      if (b < COLS) acc[b] += md[i].vmc;
    }
    cur = e > cur ? e : cur + 60 * SECONDS_PER_MINUTE;
  }
  free(md);

  uint32_t peak = 0;
  for (int i = 0; i < COLS; i++) if (acc[i] > peak) peak = acc[i];
  if (peak == 0) return false;
  for (int i = 0; i < COLS; i++)
    t->col[i] = (uint8_t)(acc[i] * 255u / peak);
  t->cap = 255;
  t->live = false;
  return true;
}

// --- the night is built once, not once a minute ----------------------------
// hl_terrain rebuilt the night whenever its cache was cold, and health_minute
// clears that cache every minute. So all night, every minute, the face
// iterated twenty hours of activities and then walked the sleep window in
// eight to ten flash-backed minute-history reads — on the order of four
// thousand reads a night, for a plot that cannot change faster than one
// column per span/60 minutes. That is the load hitch, and it is a plausible
// way to take an old watch past its watchdog.
//
// Two changes. The night is cached against the window that produced it: while
// sleep is ongoing that window keeps growing, so a refresh floor bounds how
// often a rebuild can cost anything, and once sleep ends the window stops
// moving and every later check is free.
//
// And it is built on a timer rather than inside the layer update, so the
// render path never touches flash at all. The first frame shows the live hour
// and the night arrives a moment later, which is the trade Solfarer already
// makes for the hour refetch.
#define NIGHT_REFRESH_S (20 * SECONDS_PER_MINUTE)
static Terrain s_night;
static bool s_night_ok, s_night_pending;
static time_t s_night_start, s_night_end, s_night_at;

static void night_build(void *unused) {
  (void)unused;
  s_night_pending = false;
  // Stamped before anything can fail. The floor governs *attempts*, not
  // successes: a watch with no sleep recorded can never build one, and the
  // first cut of this retried that on every draw — which is worse than the
  // problem it was fixing, and on exactly the watches that can least afford it.
  s_night_at = time(NULL);
  SleepWindow w;
  if (!last_night(&w)) return;
  if (s_night_ok && w.start == s_night_start && w.end == s_night_end) return;
  Terrain t;
  if (!build_night(&t, &w)) return;
  s_night = t;
  s_night_ok = true;
  s_night_start = w.start;
  s_night_end = w.end;
  s_terrain_valid = false;
  face_poke();
}

// Never blocks: it either declines, or asks for the work to happen later.
static void night_want(void) {
  if (s_night_pending) return;
  if (s_night_at && time(NULL) - s_night_at < NIGHT_REFRESH_S) return;
  s_night_pending = true;
  app_timer_register(50, night_build, NULL);
}

static void health_evt(HealthEventType e, void *ctx) {
  if (e == HealthEventMovementUpdate) {
    s_terrain_valid = false;
    hl_stale();
    face_poke();
  }
}

void health_init(void) {
  fetch_hour();
  s_refetch_pending = true;
  s_step_snap = hl_steps();
  health_service_events_subscribe(health_evt, NULL);
}

void health_deinit(void) { health_service_events_unsubscribe(); }

void health_minute(struct tm *t) {
  s_minsteps[t->tm_min] = 0;
  hl_stale();                      // a new minute: whatever was held is old
  s_step_snap = hl_steps();
  if (s_refetch_pending && t->tm_min % 15 == 1) {
    fetch_hour();
    s_refetch_pending = false;
  }
  s_terrain_valid = false;
  hl_stale();
}

#else   // no health on this platform
static int hl_steps_raw(void) { return 0; }
static int hl_walked_m_raw(void) { return 0; }
static int hl_sleep_secs_raw(void) { return 0; }
static int hl_bpm_raw(void) { return 0; }
static uint8_t s_minsteps[60];
static int live_minute_steps(void) { return 0; }
static bool build_night(Terrain *t, const void *win) { (void)t; (void)win; return false; }
void health_init(void) {}
void health_deinit(void) {}
void health_minute(struct tm *t) { (void)t; s_terrain_valid = false; hl_stale(); }
#endif

// ---------------------------------------------------------------------------
#define HL_CACHED(name, slot)                        \
  int name(void) {                                   \
    if (!(s_hv_have & (1u << (slot)))) {              \
      s_hv[slot] = name##_raw();                     \
      s_hv_have |= 1u << (slot);                     \
    }                                                \
    return s_hv[slot];                               \
  }
HL_CACHED(hl_steps, HV_STEPS)
HL_CACHED(hl_walked_m, HV_WALK)
HL_CACHED(hl_sleep_secs, HV_SLEEP)
HL_CACHED(hl_bpm, HV_BPM)

bool hl_sleeping(void) {
  return g_cfg.show_sleep && hl_steps() <= (int)g_cfg.wake_threshold &&
         hl_sleep_secs() > 0;
}

const Terrain *hl_terrain(void) {
  bool sleeping = hl_sleeping();
  if (s_terrain_valid && sleeping == s_was_sleeping) return &s_terrain;
  s_was_sleeping = sleeping;
  s_terrain_valid = true;

  if (sleeping && g_cfg.sleep_terrain) {
    night_want();
    if (s_night_ok) { s_terrain = s_night; return &s_terrain; }
    // nothing built yet: this frame gets the live hour and the timer will poke
  }

  time_t now = time(NULL);
  struct tm *t = localtime(&now);
  int live = live_minute_steps();
  s_minsteps[t->tm_min] = live > 255 ? 255 : (uint8_t)live;
  for (int i = 0; i < COLS; i++)
    s_terrain.col[i] = s_minsteps[(t->tm_min + 1 + i) % 60];
  s_terrain.cap = STEP_CAP;
  s_terrain.live = true;
  return &s_terrain;
}
