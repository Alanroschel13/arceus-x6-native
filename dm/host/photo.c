// Photo mode: a free camera that flies anywhere and turns all the way round (yaw, pitch, roll, zoom), the world paused, the HUD gone, for screenshots.
//   Legends: Arceus 1.1.1 (loader.c arc_photo_patch). Found 12-17 on the phone (photo_probe.c, DM_PHOTO_PROBE=1): the field is drawn from the render camera
//   registered as "Main" (registry *(main+0x42ef5a8), key hash 0x6723799257d05608, the camera at its entry's +0). Its block: near +0x14, far +0x18, vertical
//   field of view in radians +0x1c, aspect +0x20, the camera's world position +0x40, the view matrix +0x50 (row vectors: rows 0-2 hold the camera's right, up
//   and back axes as columns, row 3 the translation -position . axis), the projection +0x90 (reverse Z, infinite: [0] = [5] / aspect, [5] = 1 / tan(fov / 2),
//   row 3 holds near). Each frame the camera's owner refreshes it in its vfunc +0x90 (the field camera's update, then 0xb0 bytes copied in from its own
//   copy), called through one shared thunk, main+0x294d1ac (this - 0x48, then a second call if byte +0x191 is set). loader.c sends that thunk here: the
//   call goes on as the thunk does, and while photo mode is on, right after the game has written the Main camera, the free camera is written over it
//   (position, view, field of view and projection), before anything draws from it. The game's own camera, the one the player steers, is never written:
//   leaving photo mode puts the picture back where it was.
// Controls, while it is on (any controller, or the touch controls' sticks and buttons; the game gets no input meanwhile):
//   left stick: fly forwards / backwards, sideways · right stick: look · ZR / ZL: up / down · R / L: roll · D-pad up / down: zoom in / out ·
//   D-pad left / right: slower / faster · A: pause / play the world · X: HUD · Y: screenshot · stick click: back to the game's view · B: leave
// The world pauses through the game's frame time (main+0x397e8d8, nanoseconds, by which every frame's update moves the world; nvn_frame.c arc_step writes it
//   at 60 fps and holds off while paused): 20 µs a frame while paused, so the Pokémon, the weather and the player stand still while the picture keeps drawing
#include "dm.h"
#include "dm_input.h"
#include <math.h>
#include <stdatomic.h>
#include <sys/uio.h>
#include <sys/mman.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
int dm_zone_indoor(void);   // loader.c: 1 in a sub-area (a village building, ruins, a temple), 0 in a region or the village, -1 not known yet
#include <unistd.h>

uint64_t now_ns(void);
int dm_guest_as_contains(uintptr_t a);                           // hle_svc.c
void dm_input_raw(uint64_t *buttons, int32_t ax[4]);           // hle_hid.c: held buttons and sticks from every source
extern _Atomic int dm_input_mute;                               // hle_hid.c: the game reads an idle controller while set
extern _Atomic uint64_t dm_input_hold;                          // hle_hid.c: buttons kept from the game until let go
extern _Atomic int dm_hide_ui __attribute__((weak));            // touch_menu.c (Android): no ui2d layout drawn
void front_note(const char *key) __attribute__((weak));         // android_main.c: a translated one-line note over the game
void dm_photo_front_shot(void) __attribute__((weak));           // android_main.c: a clean screenshot, as − and Y

_Atomic int dm_photo;               // on / off (the menu's Quick page, − and B)
static _Atomic int g_avail;         // the hook is in (loader.c), so photo mode can be offered
static _Atomic int g_freeze = 1;    // pause the world while on (A toggles; on at each entry)
static _Atomic int g_reinit;        // take the game's camera again at the next frame
static int g_hud_before;            // the HUD's state before photo mode, put back after
static _Atomic int g_ncp;           // the game's other copies of its camera published (0 at each entry; below)
static _Atomic int g_cp_session;    // counts entries: a scan from an earlier one is dropped
static _Atomic int g_cp_want;       // a scan is wanted (set on entry, taken by arc_after)

static uint8_t *g_base;             // main's base
static uint32_t *g_stepw;           // the game's frame time, NULL where the world cannot be paused
static _Atomic uint32_t g_step_saved;   // its value before the pause, 0 while not paused
enum { STEP_PAUSED_NS = 20000 };

// the free camera (game thread only)
static struct { int init; float pos[3], yaw, pitch, roll, fov, fov0, near, fly, aspect_k, speed_mul, start[3], range; uint64_t t, armed, prev;
                float v[16], rt[3], up[3], bk[3], sx, sy; } C;   // (v .. sy: what cam_step wrote last, for the game's other copies)

int dm_photo_available(void) { return atomic_load(&g_avail); }
int dm_photo_can_pause(void) { return g_stepw != NULL; }

static void step_pause(int on) {
    if (!g_stepw) return;
    if (on) {
        uint32_t cur = __atomic_load_n(g_stepw, __ATOMIC_RELAXED);
        if (cur == STEP_PAUSED_NS) return;
        atomic_store(&g_step_saved, cur);
        dm_guest_write_prepare(g_stepw, 4); __atomic_store_n(g_stepw, STEP_PAUSED_NS, __ATOMIC_RELAXED);
    } else {
        uint32_t s = atomic_exchange(&g_step_saved, 0);
        if (!s) return;
        dm_guest_write_prepare(g_stepw, 4); __atomic_store_n(g_stepw, s, __ATOMIC_RELAXED);
    }
}
// nvn_frame.c arc_step: while the world is paused the frame time is ours; it writes its own again after
int dm_photo_step_hold(void) { return atomic_load(&g_step_saved) != 0; }

void dm_photo_set(int on) {
    on = on ? 1 : 0;
    if (on && !atomic_load(&g_avail)) { if (front_note) front_note("photo-none"); return; }
    if (atomic_exchange(&dm_photo, on) == on) return;
    if (on) {
        atomic_store(&g_reinit, 1); atomic_store(&g_freeze, 1);
        atomic_store(&g_ncp, 0); atomic_fetch_add(&g_cp_session, 1); atomic_store(&g_cp_want, 1);
        if (&dm_hide_ui) { g_hud_before = atomic_load(&dm_hide_ui); atomic_store(&dm_hide_ui, 1); }
        atomic_store(&dm_input_mute, 1);
        if (front_note) front_note(g_stepw ? "photo-on" : "photo-on-moving");
        LOG("[photo] on%s", g_stepw ? "" : " (the world keeps moving: the game's frame time is not writable here)");
    } else {
        step_pause(0);
        { uint64_t b; int32_t a[4]; dm_input_raw(&b, a); atomic_store(&dm_input_hold, b); }   // (the B that left, still held, does not reach the game)
        atomic_store(&dm_input_mute, 0);
        if (&dm_hide_ui) atomic_store(&dm_hide_ui, g_hud_before);
        if (front_note) front_note("photo-off");
        LOG("[photo] off");
    }
}
int dm_photo_get(void) { return atomic_load(&dm_photo); }

// ---- quaternions (x y z w) ----
static void q_mul(const float a[4], const float b[4], float o[4]) {
    float x = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1], y = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
          z = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3], w = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
    o[0] = x; o[1] = y; o[2] = z; o[3] = w;
}
static void q_axis(float ax, float ay, float az, float ang, float o[4]) { float s = sinf(ang * 0.5f); o[0] = ax * s; o[1] = ay * s; o[2] = az * s; o[3] = cosf(ang * 0.5f); }
static void q_rot(const float q[4], const float v[3], float o[3]) {   // v rotated by q
    float t[3] = { 2 * (q[1] * v[2] - q[2] * v[1]), 2 * (q[2] * v[0] - q[0] * v[2]), 2 * (q[0] * v[1] - q[1] * v[0]) };
    o[0] = v[0] + q[3] * t[0] + (q[1] * t[2] - q[2] * t[1]); o[1] = v[1] + q[3] * t[1] + (q[2] * t[0] - q[0] * t[2]); o[2] = v[2] + q[3] * t[2] + (q[0] * t[1] - q[1] * t[0]);
}
// the camera's rotation: yaw about the world's up (Y), then pitch about the camera's right (X), then roll about its view axis (Z); it looks down -Z, Y up
static void cam_quat(float o[4]) {
    float qy[4], qp[4], qr[4], t[4];
    q_axis(0, 1, 0, C.yaw, qy); q_axis(1, 0, 0, C.pitch, qp); q_axis(0, 0, 1, C.roll, qr);
    q_mul(qy, qp, t); q_mul(t, qr, o);
}
static float stick(int32_t v) { float f = v / 32767.0f; float a = fabsf(f); if (a < 0.12f) return 0; f = (a - 0.12f) / 0.88f * (f < 0 ? -1.0f : 1.0f); return f * fabsf(f); }   // dead zone, then a curve for fine moves
static float rdf(const uint8_t *p, int off) { float f; memcpy(&f, p + off, 4); return f; }

// the game's camera as it is this frame (the render camera's block, layout above)
static void cam_from_game(const uint8_t *cam) {
    float v[16]; memcpy(v, cam + 0x50, 64);
    float f[3] = { -v[2], -v[6], -v[10] };   // (forward = -back; back is column 2 of the view's rotation)
    float n = sqrtf(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]); if (!(n > 0.5f && n < 2.0f)) { f[0] = f[1] = 0; f[2] = -1; n = 1; }
    for (int i = 0; i < 3; i++) f[i] /= n;
    C.yaw = atan2f(-f[0], -f[2]); C.pitch = asinf(f[1] < -1 ? -1 : f[1] > 1 ? 1 : f[1]); C.roll = 0;
    memcpy(C.pos, cam + 0x40, 12); memcpy(C.start, C.pos, 12);
    C.fov0 = rdf(cam, 0x1c); if (!(C.fov0 > 0.05f && C.fov0 < 3.0f)) C.fov0 = 0.87f;
    C.fov = C.fov0;
    float p0 = rdf(cam, 0x90), p5 = rdf(cam, 0xa4); C.aspect_k = p5 > 0.01f && p0 > 0.01f ? p0 / p5 : 9.0f / 16.0f;   // (the projection's x scale over its y scale)
    // the world's scale from the near plane (0.1 here, in metres): 40 near planes a second at full stick outdoors, and at most 1500 from where photo mode began (about the
    //   area the game has loaded around the player; past it the ground is not there to look at)
    C.near = rdf(cam, 0x14); if (!(C.near > 1e-4f && C.near < 1e3f)) C.near = 0.1f;
    //   Indoors (a sub-area: dm_zone_indoor) 12.5 near planes a second, 1.25 m/s, as in Sword / Shield (where 40 went through a lobby's wall in 2 s, 12-17)
    C.fly = dm_zone_indoor() == 1 ? 12.5f : 40.0f;
    C.range = 1500.0f * C.near; C.speed_mul = 1.0f;
    C.init = 1;
    LOG("[photo] camera taken from the game: at (%.2f, %.2f, %.2f), yaw %.1f°, pitch %.1f°, field of view %.1f°, near %.3f (speed %.2f a second, range %.0f)",
        (double)C.pos[0], (double)C.pos[1], (double)C.pos[2], (double)(C.yaw * 57.29578f), (double)(C.pitch * 57.29578f), (double)(C.fov0 * 57.29578f), (double)C.near,
        (double)(C.fly * C.near), (double)C.range);
}

// one frame of the free camera: input, then the camera written into the game's render camera
static void cam_step(uint8_t *cam) {
    uint64_t t = now_ns();
    if (atomic_exchange(&g_reinit, 0) || !C.init) {
        cam_from_game(cam); C.t = t; uint64_t b; int32_t a[4]; dm_input_raw(&b, a); C.prev = b; C.armed = 0;   // (buttons held on entry count only once let go)
    }
    float dt = (t - C.t) / 1e9f; C.t = t; if (dt < 0 || dt > 0.1f) dt = 0.1f;
    uint64_t b; int32_t a[4]; dm_input_raw(&b, a);
    C.armed |= ~b; uint64_t down = b & ~C.prev & C.armed; C.prev = b;
    if (down & DM_BTN_B) { dm_photo_set(0); return; }
    if (down & (DM_BTN_LS | DM_BTN_RS)) { cam_from_game(cam); }
    if (down & DM_BTN_A) { int f = !atomic_load(&g_freeze); atomic_store(&g_freeze, f); if (front_note && g_stepw) front_note(f ? "photo-paused" : "photo-playing"); }
    if ((down & DM_BTN_X) && &dm_hide_ui) atomic_store(&dm_hide_ui, !atomic_load(&dm_hide_ui));
    if ((down & DM_BTN_Y) && dm_photo_front_shot) dm_photo_front_shot();
    if (down & DM_BTN_LEFT) C.speed_mul = fmaxf(C.speed_mul * 0.5f, 1.0f / 16);
    if (down & DM_BTN_RIGHT) C.speed_mul = fminf(C.speed_mul * 2.0f, 16.0f);
    step_pause(atomic_load(&g_freeze));

    // zoom: the field of view from 5° to 120°, slower turns while zoomed in
    if (b & DM_BTN_UP) C.fov *= expf(-1.2f * dt);
    if (b & DM_BTN_DOWN) C.fov *= expf(1.2f * dt);
    C.fov = fminf(fmaxf(C.fov, 0.0873f), 2.094f);
    float look = 2.2f * fminf(1.0f, C.fov / C.fov0 + 0.15f);
    C.yaw -= stick(a[2]) * look * dt;
    C.pitch += stick(a[3]) * look * dt; C.pitch = fminf(fmaxf(C.pitch, -1.55f), 1.55f);
    if (b & DM_BTN_R) C.roll -= 1.0f * dt;
    if (b & DM_BTN_L) C.roll += 1.0f * dt;
    if (C.roll > 3.14159f) C.roll -= 6.28318f;
    if (C.roll < -3.14159f) C.roll += 6.28318f;

    float q[4]; cam_quat(q);
    const float xv[3] = { 1, 0, 0 }, yv[3] = { 0, 1, 0 }, zv[3] = { 0, 0, 1 }; float rt[3], up[3], bk[3]; q_rot(q, xv, rt); q_rot(q, yv, up); q_rot(q, zv, bk);
    float sp = C.fly * C.near * C.speed_mul * dt, mf = stick(a[1]), ms = stick(a[0]), mu = ((b & DM_BTN_ZR) ? 1.0f : 0) - ((b & DM_BTN_ZL) ? 1.0f : 0);
    for (int i = 0; i < 3; i++) C.pos[i] += (-bk[i] * mf + rt[i] * ms) * sp;
    C.pos[1] += mu * sp;
    {   float d[3] = { C.pos[0] - C.start[0], C.pos[1] - C.start[1], C.pos[2] - C.start[2] }, l = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        if (l > C.range) for (int i = 0; i < 3; i++) C.pos[i] = C.start[i] + d[i] * (C.range / l); }

    // the view: the inverse of the camera's transform, in the game's row-vector layout
    const float *p = C.pos; float v[16];
    for (int r = 0; r < 3; r++) { v[r * 4 + 0] = rt[r]; v[r * 4 + 1] = up[r]; v[r * 4 + 2] = bk[r]; v[r * 4 + 3] = 0; }
    v[12] = -(p[0] * rt[0] + p[1] * rt[1] + p[2] * rt[2]); v[13] = -(p[0] * up[0] + p[1] * up[1] + p[2] * up[2]); v[14] = -(p[0] * bk[0] + p[1] * bk[1] + p[2] * bk[2]); v[15] = 1;
    memcpy(cam + 0x40, C.pos, 12);
    memcpy(cam + 0x50, v, 64);
    float sy = 1.0f / tanf(C.fov * 0.5f), sx = sy * C.aspect_k;
    memcpy(cam + 0x1c, &C.fov, 4); memcpy(cam + 0x90, &sx, 4); memcpy(cam + 0xa4, &sy, 4);
    memcpy(C.v, v, sizeof v); memcpy(C.rt, rt, 12); memcpy(C.up, up, 12); memcpy(C.bk, bk, 12); C.sx = sx; C.sy = sy;
}

// ---- Legends: Arceus 1.1.1 ----
static int peek(uint64_t a, void *o, size_t n) { struct iovec l = { o, n }, r = { (void *)(uintptr_t)a, n }; return a && process_vm_readv(getpid(), &l, 1, &r, 1, 0) == (ssize_t)n; }
// the "Main" render camera: the registry's lookup (main+0x2a11e64) done here, every read checked; 0 if not there
static uint64_t arc_main_cam(void) {
    const uint64_t key = 0x6723799257d05608ull; uint64_t reg, n, bk, p, arr, cam; uint8_t en;
    if (!peek((uint64_t)(uintptr_t)(g_base + 0x42ef5a8), &reg, 8) || !peek(reg + 0xa0, &n, 8) || !n || n > (1u << 24) || !peek(reg + 0x98, &bk, 8)) return 0;
    uint64_t idx = __builtin_popcountll(n) < 2 ? (key & (n - 1)) : (key % n);
    if (!peek(bk + idx * 8, &p, 8) || !peek(p, &p, 8)) return 0;
    for (int guard = 0; p && guard < 64; guard++) {
        uint64_t node[7]; if (!peek(p, node, sizeof node)) return 0;
        if (node[1] == key && node[2] == key) {
            int64_t i = (int64_t)(int32_t)node[6];
            if (i < 0 || !peek(reg + 0x60, &arr, 8) || !peek(arr + (uint64_t)i * 0x20, &cam, 8) || !peek(cam + 0xd0, &en, 1)) return 0;
            return en ? cam : 0;
        }
        p = node[0];
    }
    return 0;
}
uint8_t dm_photo_game_cam[0x80]; _Atomic uint64_t dm_photo_game_at;   // the game's camera block from +0x40, as the game wrote it before the free camera went over it
// ---- the game's other copies of its camera ----
// Found 12-17 on the phone (photo_probe.c DM_PHOTO_PROBE=2, a screenshot from high up): passes besides the main view, the low-resolution sky / haze and the
//   shadow cascades, read copies of the camera that the free camera did not reach, so high above the ground the horizon showed pink blocks (the haze drawn
//   with the horizon of a camera down by the player) and the far ground dark blocks (shadows fitted to that camera). At each entry a thread looks through the
//   game's memory in use for exact copies of the game's camera, of three kinds (env.txt DM_PHOTO_COPIES, a bit each, default 1; 0 for none):
//     1  the whole block, laid out as the Main camera's (the block the game copies into Main each frame is one)
//     2  the camera-to-world matrix: rows right, up, back (w 0), then the position
//     4  the position, then back and up (w 0)
//   From then on, each frame, a copy still holding the game's camera (this frame's or the last one's) or the free camera gets the free camera; a copy
//   holding anything else has been reused by the game and is let go. Nothing is kept past photo mode: the game rewrites its copies every frame.
enum { CP_MAX = 32 };
static int g_cp_kinds = 1;
static struct { uint64_t a; int kind, writes; } g_cp[CP_MAX];   // a: the copy's position (game thread after publication); writes: frames written
static uint8_t g_game[0xd0], g_game_prev[0xd0];   // the game's Main block as the game wrote it, this frame and the one before (game thread)
static float g_free_prev_pos[3], g_free_prev_v[16], g_free_prev_ax[9];   // the free camera as written the frame before (a copy can still hold it)
static uint8_t g_snap[0xd0]; static _Atomic uint32_t g_snap_seq;   // the same for the scan thread (sequence odd while written)

static void axes_of(const uint8_t *blk, float rt[3], float up[3], float bk[3]) {   // from a Main-layout block's view
    float v[16]; memcpy(v, blk + 0x50, 64);
    for (int i = 0; i < 3; i++) { rt[i] = v[i * 4 + 0]; up[i] = v[i * 4 + 1]; bk[i] = v[i * 4 + 2]; }
}
static int near3(const float *a, const float *b) {
    for (int i = 0; i < 3; i++) if (!(fabsf(a[i] - b[i]) <= 1e-3f * (1.0f + fabsf(b[i])))) return 0;
    return 1;
}
// does this copy (read from a - 0x40 .. a + 0x90, a = its position) hold the camera blk (a Main-layout block)?
static int cp_holds(int kind, const uint8_t *buf, const uint8_t *blk) {
    const uint8_t *at = buf + 0x40; float rt[3], up[3], bk[3], f[12];
    if (kind == 1) {   // its parameters (near, far, aspect, viewport: the same bits), position and view (the same within a millimetre or so: the game's camera
                       //   still settles by a hair each frame with the world paused, and a copy can be a frame ahead of or behind Main)
        if (memcmp(at - 0x2c, blk + 0x14, 8) || memcmp(at - 0x20, blk + 0x20, 0x20)) return 0;
        const float *c = (const float *)at, *g = (const float *)(blk + 0x40);
        if (!near3(c, g)) return 0;
        for (int r = 0; r < 4; r++) if (!near3(c + 4 + r * 4, g + 4 + r * 4)) return 0;
        return 1;
    }
    axes_of(blk, rt, up, bk);
    if (!near3((const float *)at, (const float *)(blk + 0x40))) return 0;
    if (kind == 2) { memcpy(f, at - 0x30, 48); return near3(f, rt) && f[3] == 0 && near3(f + 4, up) && f[7] == 0 && near3(f + 8, bk) && f[11] == 0; }
    memcpy(f, at + 0x10, 32); return near3(f, bk) && f[3] == 0 && near3(f + 4, up) && f[7] == 0;
}
static int cp_holds_cam(int kind, const uint8_t *buf, const float pos[3], const float rt[3], const float up[3], const float bk[3]) {
    const uint8_t *at = buf + 0x40; float f[12];
    if (!near3((const float *)at, pos)) return 0;
    if (kind == 2) { memcpy(f, at - 0x30, 48); return near3(f, rt) && near3(f + 4, up) && near3(f + 8, bk); }
    memcpy(f, at + 0x10, 32); return near3(f, bk) && near3(f + 4, up);
}
static int cp_holds_free(int kind, const uint8_t *buf) {   // (kinds 2 and 4: the free camera of this frame or the last)
    return cp_holds_cam(kind, buf, C.pos, C.rt, C.up, C.bk) || cp_holds_cam(kind, buf, g_free_prev_pos, g_free_prev_ax, g_free_prev_ax + 3, g_free_prev_ax + 6);
}
// a whole-block copy, each frame: the game rewrites some of it and not the rest (on the phone 12-17 its view each frame, its position not), so the parameters
//   must be the game's and the position and the view each the game's (this frame's or the last) or the free camera's
static int cp_block_ok(const uint8_t *buf) {
    const uint8_t *at = buf + 0x40; const float *c = (const float *)at;
    if (memcmp(at - 0x2c, g_game + 0x14, 8) || memcmp(at - 0x20, g_game + 0x20, 0x20)) return 0;
    const float *g1 = (const float *)(g_game + 0x40), *g0 = (const float *)(g_game_prev + 0x40);
    if (!near3(c, g1) && !near3(c, g0) && !near3(c, C.pos) && !near3(c, g_free_prev_pos)) return 0;
    int vg1 = 1, vg0 = 1, vf = 1, vf0 = 1;
    for (int r = 0; r < 4; r++) { const float *w = c + 4 + r * 4;
        vg1 &= near3(w, g1 + 4 + r * 4); vg0 &= near3(w, g0 + 4 + r * 4); vf &= near3(w, C.v + r * 4); vf0 &= near3(w, g_free_prev_v + r * 4); }
    return vg1 || vg0 || vf || vf0;
}
static void cp_write(int kind, uint8_t *at) {
    dm_guest_write_prepare(at - 0x40, 0xd0);
    memcpy(at, C.pos, 12);
    if (kind == 1) { uint8_t *b = at - 0x40; memcpy(b + 0x1c, &C.fov, 4); memcpy(b + 0x50, C.v, 64); memcpy(b + 0x90, &C.sx, 4); memcpy(b + 0xa4, &C.sy, 4); }
    else if (kind == 2) { memcpy(at - 0x30, C.rt, 12); memcpy(at - 0x20, C.up, 12); memcpy(at - 0x10, C.bk, 12); }
    else { memcpy(at + 0x10, C.bk, 12); memcpy(at + 0x20, C.up, 12); }
}
// each frame, after the free camera went into Main (game thread)
static void cp_apply(uint64_t cam) {
    int n = atomic_load_explicit(&g_ncp, memory_order_acquire); uint8_t buf[0xd0];
    for (int i = 0; i < n; i++) {
        if (!g_cp[i].a) continue;
        if (g_cp[i].a - 0x40 < cam + 0xd0 && g_cp[i].a + 0x90 > cam) { g_cp[i].a = 0; continue; }
        if (!peek(g_cp[i].a - 0x40, buf, sizeof buf) ||
            !(g_cp[i].kind == 1 ? cp_block_ok(buf) : (cp_holds(g_cp[i].kind, buf, g_game) || cp_holds(g_cp[i].kind, buf, g_game_prev) || cp_holds_free(g_cp[i].kind, buf)))) {
            const float *h = (const float *)(buf + 0x40), *g = (const float *)(g_game + 0x40);
            LOG("[photo] copy %d (kind %d) let go: the game uses it for something else now (it holds %.3f %.3f %.3f | %.4f %.4f %.4f, the game's camera %.3f %.3f %.3f | %.4f %.4f %.4f, the free camera %.3f %.3f %.3f)",
                i, g_cp[i].kind, h[0], h[1], h[2], h[4], h[5], h[6], g[0], g[1], g[2], g[4], g[5], g[6], C.pos[0], C.pos[1], C.pos[2]);
            g_cp[i].a = 0; continue;
        }
        cp_write(g_cp[i].kind, (uint8_t *)(uintptr_t)g_cp[i].a);
        if (++g_cp[i].writes == 1 || g_cp[i].writes == 600) LOG("[photo] copy %d (kind %d): the free camera written, %d frames", i, g_cp[i].kind, g_cp[i].writes);
    }
}
static void *cp_scan(void *arg) {
    int session = (int)(intptr_t)arg; uint64_t t0 = now_ns();
    struct timespec ts = { 1, 500000000L }; nanosleep(&ts, 0);   // (the world paused and the game's camera settled)
    uint8_t g[0xd0]; uint32_t q;
    for (int tries = 0; ; tries++) {
        q = atomic_load(&g_snap_seq);
        if (!(q & 1)) { memcpy(g, g_snap, sizeof g); atomic_thread_fence(memory_order_acquire); if (atomic_load(&g_snap_seq) == q && q) break; }
        if (tries > 200) { LOG("[photo] no camera to look for: copies left alone"); return 0; }
        struct timespec w = { 0, 5000000L }; nanosleep(&w, 0);
    }
    uint64_t cam = atomic_load(&dm_photo_game_at); uint32_t w0; memcpy(&w0, g + 0x40, 4);
    static uint8_t pg[16 * 16384]; static unsigned char vec[16384]; uintptr_t ps = (uintptr_t)getpagesize();
    static struct { uint64_t a; int kind; } found[CP_MAX]; int nf = 0; uint64_t scanned = 0;
    FILE *f = fopen("/proc/self/maps", "r"); char ln[512];
    while (f && fgets(ln, sizeof ln, f) && nf < CP_MAX) {
        unsigned long lo, hi; char pm[8];
        if (sscanf(ln, "%lx-%lx %7s", &lo, &hi, pm) != 3 || pm[0] != 'r' || pm[1] != 'w' || !dm_guest_as_contains(lo)) continue;
        for (uintptr_t c = lo; c < hi && nf < CP_MAX; c += sizeof vec * ps) {
            size_t len = hi - c < sizeof vec * ps ? hi - c : sizeof vec * ps;
            if (mincore((void *)c, len, vec)) continue;
            for (size_t i = 0; i < len / ps && nf < CP_MAX; ) {   // (runs of up to 16 resident pages, read through process_vm_readv: a page let go meanwhile is no fault)
                if (!(vec[i] & 1)) { i++; continue; }
                size_t k = 1; while (k < 16 && i + k < len / ps && (vec[i + k] & 1) && k * ps < sizeof pg) k++;
                uintptr_t pa = c + i * ps; i += k;
                if (!peek(pa, pg, k * ps)) continue;
                scanned += k * ps;
                for (size_t o = 0; o + 12 <= k * ps && nf < CP_MAX; o += 4) {
                    uint32_t v; memcpy(&v, pg + o, 4); if (v != w0 || memcmp(pg + o, g + 0x40, 12)) continue;
                    uint64_t a = pa + o; uint8_t buf[0xd0];
                    if (a - 0x40 < cam + 0xd0 && a + 0x90 > cam) continue;   // (Main itself)
                    if (!peek(a - 0x40, buf, sizeof buf)) continue;
                    for (int kind = 1; kind <= 4; kind <<= 1)
                        if ((g_cp_kinds & kind) && cp_holds(kind, buf, g)) { found[nf].a = a; found[nf].kind = kind; nf++; break; }
                }
            }
        }
    }
    if (f) fclose(f);
    if (atomic_load(&g_cp_session) != session || !atomic_load(&dm_photo)) return 0;
    for (int i = 0; i < nf; i++) {
        g_cp[i].a = found[i].a; g_cp[i].kind = found[i].kind; g_cp[i].writes = 0;
        LOG("[photo] copy %d of the game's camera: kind %d at %#llx (Main %+lld)", i, found[i].kind, (unsigned long long)found[i].a, (long long)(found[i].a - (cam + 0x40)));
    }
    atomic_store_explicit(&g_ncp, nf, memory_order_release);
    LOG("[photo] %d copies of the game's camera (kinds %d) in %.0f MB, %.2f s", nf, g_cp_kinds, scanned / 1048576.0, (now_ns() - t0) / 1e9 - 1.5);
    return 0;
}
// the free camera goes over the Main camera right after the game has refreshed it: told by its block differing from what was written last
static uint8_t g_last[0x80]; static uint64_t g_last_cam;
static void arc_after(void) {
    uint64_t cam = arc_main_cam(); uint8_t now[0x80];
    if (!cam || !peek(cam + 0x40, now, sizeof now)) return;
    if (cam == g_last_cam && !memcmp(now, g_last, sizeof now)) return;   // (not this call's: the game has not written it since)
    memcpy(dm_photo_game_cam, now, sizeof now); atomic_store(&dm_photo_game_at, cam);   // (photo_probe.c DM_PHOTO_PROBE=2: the game's own camera this frame)
    memcpy(g_game_prev, g_game, sizeof g_game);
    if (!peek(cam, g_game, sizeof g_game)) return;
    atomic_fetch_add(&g_snap_seq, 1); memcpy(g_snap, g_game, sizeof g_snap); atomic_fetch_add(&g_snap_seq, 1);
    dm_guest_write_prepare((void *)(uintptr_t)cam, 0xd0);   // (a page the host watches for texture data is opened first)
    if (C.init) { memcpy(g_free_prev_pos, C.pos, 12); memcpy(g_free_prev_v, C.v, 64); memcpy(g_free_prev_ax, C.rt, 12); memcpy(g_free_prev_ax + 3, C.up, 12); memcpy(g_free_prev_ax + 6, C.bk, 12); }
    cam_step((uint8_t *)(uintptr_t)cam);
    if (!atomic_load(&dm_photo)) { g_last_cam = 0; return; }   // (B left photo mode in this step: the game's own values stay)
    memcpy(g_last, (void *)(uintptr_t)(cam + 0x40), sizeof g_last); g_last_cam = cam;
    cp_apply(cam);
    if (g_cp_kinds && atomic_exchange(&g_cp_want, 0)) {
        pthread_t t; if (!pthread_create(&t, 0, cp_scan, (void *)(intptr_t)atomic_load(&g_cp_session))) pthread_detach(t);
    }
}
typedef uint64_t (*arc_fn)(void *, void *);
static arc_fn g_tail;   // main+0x294e5f4
// called from the game in place of the thunk main+0x294d1ac (loader.c arc_photo_patch), on the game's thread: the thunk's own work, then photo mode's
uint64_t dm_photo_arc_update(void *self, void *arg) {
    uint8_t *obj = (uint8_t *)self - 0x48;
    arc_fn f = *(arc_fn *)(*(uint8_t **)obj + 0x90);
    uint64_t r = f(obj, arg);
    if (atomic_load(&dm_photo)) arc_after();
    else g_last_cam = 0;
    if (obj[0x191]) return g_tail(obj + 0x70, arg);
    return r;
}
void dm_photo_arc_install(uint8_t *base, uint32_t *frame_time) {
    g_base = base; g_tail = (arc_fn)(void *)(base + 0x294e5f4); g_stepw = frame_time; atomic_store(&g_avail, 1);
    const char *e = getenv("DM_PHOTO_COPIES"); if (e && *e) g_cp_kinds = atoi(e) & 7;
}
