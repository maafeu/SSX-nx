/* ssx_rumble.c -- the console versions' rumble, on the Switch's HD rumble.
 *
 * SSX's Android build kept the PS3 / Xbox 360 rumble. The riders' animation
 * data (common/anim/anim_all.cba) has its curves -- PadRumbleMotor0Asset /
 * Motor1Asset: carving by surface and speed, landings, avalanches -- and
 * every frame GameActor::PostUpdate -> GameActorBase::UpdatePadRumble(dt)
 * evaluates them and, while either motor is above zero, calls
 * CoreInput::GameInput::RumbleStart(pad 0, dt, motor0, motor1). On Android
 * that reaches EA::Input's gamepad Feedback, which no device there
 * implements: nothing shook.
 *
 * RumbleStart is hooked (the original still runs): it records the two motors
 * and how long they hold (dt, and a margin for the next frame's call, which
 * renews them). Once a frame ssx_rumble_frame() sends them as HD rumble --
 * motor 0 (a pad's big, low motor) at 160 Hz, motor 1 (the small, high one)
 * at 320 Hz -- to each connected controller, and stops once the game stops
 * asking. RumbleStopAll / RumbleShutdown and the HOME menu (ssx_boot.c's
 * port_focus_lost) stop it at once. The offsets are libgame.so 0.0.8430's.
 * [controls] rumble: off, light (half), normal (the game's own values) or
 * strong (1.5 times; at most full). On the console (rb1) carving asked for
 * 0.16-0.25 on motor 0, a faint hum on HD rumble even unscaled. MIT.
 */
#include <switch.h>

#include "dcr_config.h"
#include "ssx.h"
#include "ssx_hook.h"
#include "util.h"

#define OFF_RumbleStart 0x5e0d78    /* GameInput::RumbleStart(unsigned pad, float seconds, float m0, float m1) */
#define OFF_RumbleStopAll 0x5e0e0c  /* GameInput::RumbleStopAll() */
#define OFF_RumbleShutdown 0x5e0d30 /* GameInput::RumbleShutdown() */

#define MARGIN_MS 60 /* the motors hold this much past the game's dt (frames come late) */
#define NIDS 9       /* players 1-8 and the handheld */

static volatile float g_m0, g_m1; /* what the game asks, 0..1 */
static volatile u64 g_until;      /* the system tick they hold until; 0: none */
static volatile unsigned g_starts;
static float g_scale; /* [controls] rumble */

static void (*o_start)(void *self, unsigned pad, float seconds, float m0, float m1);
static void (*o_stop_all)(void *self);
static void (*o_shutdown)(void *self);

static float clamp01(float v) { return v > 0.0f ? (v < 1.0f ? v : 1.0f) : 0.0f; }

/* the game's threads (the race simulation's) */
static void start(void *self, unsigned pad, float seconds, float m0, float m1) {
  o_start(self, pad, seconds, m0, m1);
  if (pad != 0)
    return;
  const unsigned n = g_starts++;
  if (n < 6)
    debugPrintf("[rumble] RumbleStart %.3f s, motors %.2f %.2f\n", (double)seconds, (double)m0, (double)m1);
  if (!(seconds > 0.0f)) /* NaN too */
    seconds = 0.0f;
  if (seconds > 2.0f)
    seconds = 2.0f;
  g_m0 = clamp01(m0), g_m1 = clamp01(m1);
  g_until = armGetSystemTick() + armNsToTicks((u64)(seconds * 1e9f) + MARGIN_MS * 1000000ull);
}
static void stop_all(void *self) {
  o_stop_all(self);
  g_until = 0;
}
static void shutdown_hook(void *self) {
  o_shutdown(self);
  g_until = 0;
}

static void devs_init(void); /* below */

void ssx_rumble_patch(void) {
  devs_init();
  g_scale = (float)dcr_config()->rumble / 100.0f;
  if (g_scale <= 0.0f) {
    debugPrintf("[rumble] off (config.ini)\n");
    return;
  }
  void *s = ssx_hook(OFF_RumbleStart, 0xe92d40f0, (void *)start, "GameInput::RumbleStart");
  void *a = ssx_hook(OFF_RumbleStopAll, 0xe92d4008, (void *)stop_all, "GameInput::RumbleStopAll");
  void *d = ssx_hook(OFF_RumbleShutdown, 0xe92d4008, (void *)shutdown_hook, "GameInput::RumbleShutdown");
  o_stop_all = (void (*)(void *))a;
  o_shutdown = (void (*)(void *))d;
  o_start = (void (*)(void *, unsigned, float, float, float))s; /* last: ssx_rumble_frame starts with it */
  debugPrintf("[rumble] %s (strength %d%%)\n", s ? "the game's pad rumble on HD rumble" : "NOT hooked: no rumble",
              dcr_config()->rumble);
}

/* ---------------------------------------------------------------- the controllers
 * The main thread only (ssx_rumble_frame, ssx_rumble_stop). */
static const u32 k_tags[5] = {HidNpadStyleTag_NpadHandheld, HidNpadStyleTag_NpadFullKey, HidNpadStyleTag_NpadJoyDual,
                              HidNpadStyleTag_NpadJoyLeft, HidNpadStyleTag_NpadJoyRight};
static struct {
  HidVibrationDeviceHandle h[5][2]; /* by style (k_tags) */
  signed char ok[5];                /* 1 ready, -1 refused, 0 not tried */
  int tag;                          /* the style last sent to, -1 none */
  float a0, a1;                     /* what it was sent */
} g_dev[NIDS];
static unsigned g_sends;

static void devs_init(void) {
  for (int i = 0; i < NIDS; i++)
    g_dev[i].tag = -1;
}

static HidNpadIdType id_of(int i) { return i < 8 ? (HidNpadIdType)(HidNpadIdType_No1 + i) : HidNpadIdType_Handheld; }

static void send(int i, int k, float a0, float a1) {
  const int n = k >= 3 ? 1 : 2; /* a lone Joy-Con: one device */
  if (!g_dev[i].ok[k]) {
    const Result rc = hidInitializeVibrationDevices(g_dev[i].h[k], n, id_of(i), (HidNpadStyleTag)k_tags[k]);
    g_dev[i].ok[k] = R_SUCCEEDED(rc) ? 1 : -1;
    debugPrintf("[rumble] controller %d (style 0x%x): %s\n", i < 8 ? i + 1 : 0, (unsigned)k_tags[k],
                R_SUCCEEDED(rc) ? "vibration ready" : "no vibration");
  }
  if (g_dev[i].ok[k] < 0)
    return;
  const HidVibrationValue v = {.amp_low = a0, .freq_low = 160.0f, .amp_high = a1, .freq_high = 320.0f};
  const HidVibrationValue vv[2] = {v, v};
  hidSendVibrationValues(g_dev[i].h[k], vv, n);
  g_dev[i].tag = k, g_dev[i].a0 = a0, g_dev[i].a1 = a1;
  if (g_sends++ < 4)
    debugPrintf("[rumble] controller %d: %.2f at 160 Hz, %.2f at 320 Hz\n", i < 8 ? i + 1 : 0, (double)a0,
                (double)a1);
}

static float diff(float a, float b) { return a > b ? a - b : b - a; }

/* one rumble from start to stop, in the log (for tuning the strengths) */
static u64 g_ep_start;
static float g_ep_peak0, g_ep_peak1;
static unsigned g_episodes;
static void episode(int on, float m0, float m1) {
  if (on) {
    if (!g_ep_start)
      g_ep_start = armGetSystemTick(), g_ep_peak0 = g_ep_peak1 = 0.0f;
    if (m0 > g_ep_peak0)
      g_ep_peak0 = m0;
    if (m1 > g_ep_peak1)
      g_ep_peak1 = m1;
  } else if (g_ep_start) {
    const unsigned ms = (unsigned)(armTicksToNs(armGetSystemTick() - g_ep_start) / 1000000ull);
    if (g_episodes++ < 60)
      debugPrintf("[rumble] #%u: %u ms, the game's peak %.2f (160 Hz) %.2f (320 Hz)\n", g_episodes, ms,
                  (double)g_ep_peak0, (double)g_ep_peak1);
    g_ep_start = 0;
  }
}

void ssx_rumble_frame(void) {
  if (!o_start)
    return;
  float a0 = 0.0f, a1 = 0.0f;
  const u64 until = g_until;
  if (until && armGetSystemTick() < until) {
    const float m0 = g_m0, m1 = g_m1;
    a0 = clamp01(m0 * g_scale), a1 = clamp01(m1 * g_scale);
    episode(1, m0, m1);
  } else {
    episode(0, 0.0f, 0.0f);
  }
  for (int i = 0; i < NIDS; i++) {
    const u32 style = hidGetNpadStyleSet(id_of(i));
    int k = -1;
    for (int t = 0; t < 5 && k < 0; t++)
      if (style & k_tags[t])
        k = t;
    if (k < 0) {
      g_dev[i].tag = -1, g_dev[i].a0 = g_dev[i].a1 = 0.0f; /* gone: it stopped with it */
      continue;
    }
    const int zero = a0 == 0.0f && a1 == 0.0f;
    if (g_dev[i].tag < 0 && zero)
      continue; /* never rumbled: nothing to stop */
    if (k == g_dev[i].tag &&
        (zero ? g_dev[i].a0 == 0.0f && g_dev[i].a1 == 0.0f /* a stop is sent exactly */
              : diff(a0, g_dev[i].a0) < 0.01f && diff(a1, g_dev[i].a1) < 0.01f))
      continue;
    send(i, k, a0, a1);
  }
}

/* the HOME menu, sleep: the frames stop, so the motors stop now */
void ssx_rumble_stop(void) {
  if (!o_start)
    return;
  g_until = 0;
  episode(0, 0.0f, 0.0f);
  for (int i = 0; i < NIDS; i++)
    if (g_dev[i].tag >= 0 && (g_dev[i].a0 > 0.0f || g_dev[i].a1 > 0.0f))
      send(i, g_dev[i].tag, 0.0f, 0.0f);
}
