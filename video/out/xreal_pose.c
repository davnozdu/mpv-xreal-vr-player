// SPDX-License-Identifier: LGPL-2.1-or-later
// XREAL head tracking: the glasses' dpgdc streams the IMU orientation over UDP 8768
// (see xreal-launcher dp/dpgdc.c, posecast_thread). The VR shader reads it every frame
// through the automatic hook parameters xr_qx/xr_qy/xr_qz/xr_qw (relative to "straight
// ahead", in the shader's frame: X right, Y up, Z forward). Recentering: the glasses'
// recenter gesture (count in every packet) or the player's own R key (xr_recenter).

#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "osdep/threads.h"
#include "osdep/timer.h"
#include "video/out/vo.h"
#include "xreal_pose.h"

struct __attribute__((packed)) pkt {
    char magic[4];
    uint32_t seq;
    uint64_t t_ns;
    float q[4];
    uint64_t send_ns;
    uint32_t recenter;
    float hfov; // field of view of the DP frame as the glasses show it (newer dpgdc)
};

static mp_static_mutex lock = MP_STATIC_MUTEX_INITIALIZER;
static bool started;
static atomic_bool wanted;
static atomic_int local_recenter;
static struct vo *redraw_vo;
// guarded by lock
static double q_cur[4] = {0, 0, 0, 1}, omega[3];
// "Straight ahead" = the gaze at recentering (heading and elevation) with the head's
// roll removed (right stays horizontal, phost's world +Y is up). Stored as a
// quaternion of the frame (right, up, forward) in world coordinates; recentering
// glides from ref_from to ref_to over GLIDE_NS.
static double ref_from[4] = {0, 0, 0, 1}, ref_to[4] = {0, 0, 0, 1};
static int64_t glide_start;
static double last_out[4] = {0, 0, 0, 1};
#define GLIDE_NS MP_TIME_MS_TO_NS(350)
static int64_t rx_time; // mp_time_ns of the last packet
static bool have_ref, valid;
static double pred_ms = 30.0;
static double hfov; // 0 = unknown

static void qmul(const double a[4], const double b[4], double o[4])
{
    double r[4] = {
        a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1],
        a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
        a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3],
        a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2],
    };
    memcpy(o, r, sizeof(r));
}

static void qconj(const double a[4], double o[4])
{
    o[0] = -a[0]; o[1] = -a[1]; o[2] = -a[2]; o[3] = a[3];
}

static void qmat(const double q[4], double R[3][3])
{
    double x = q[0], y = q[1], z = q[2], w = q[3];
    R[0][0] = 1 - 2 * (y * y + z * z); R[0][1] = 2 * (x * y - w * z); R[0][2] = 2 * (x * z + w * y);
    R[1][0] = 2 * (x * y + w * z); R[1][1] = 1 - 2 * (x * x + z * z); R[1][2] = 2 * (y * z - w * x);
    R[2][0] = 2 * (x * z - w * y); R[2][1] = 2 * (y * z + w * x); R[2][2] = 1 - 2 * (x * x + y * y);
}

// The IMU sits pitched in the frame: sitting upright and looking straight, its +Y
// points ~58 deg below the horizon. The gaze is +Y turned up by that angle about +X
// (XREAL_POSE_MOUNT_DEG overrides it).
static double mount_c = 0.5299, mount_s = 0.8480; // cos, sin of 58 deg

// Settle: while the head rests near straight ahead, straight ahead creeps to the gaze
// (yaw, elevation) to take out what the IMU gets wrong over big turns (measured 2-7
// deg per turn and back). Reset on every recenter.
#define SETTLE_RANGE (12.0 * M_PI / 180)
#define SETTLE_RATE (1.5 * M_PI / 180) // rad/s
#define SETTLE_STILL 0.15              // rad/s: head counts as resting below this
#define SETTLE_HOLD_NS MP_TIME_MS_TO_NS(1000)
static double settle[2];
static int64_t still_since, last_get;

// Heading (about world +Y), elevation and roll of the gaze.
static void euler_of(const double q[4], double e[3])
{
    double R[3][3];
    qmat(q, R);
    double f[3], u[3];
    for (int i = 0; i < 3; i++) {
        f[i] = mount_c * R[i][1] + mount_s * R[i][2];
        u[i] = -mount_s * R[i][1] + mount_c * R[i][2];
    }
    e[0] = atan2(f[0], f[2]);
    e[1] = asin(fmax(-1.0, fmin(1.0, f[1])));
    e[2] = atan2(R[1][0], u[1]);
}

static void qslerp(const double a[4], const double b0[4], double t, double o[4])
{
    double b[4] = {b0[0], b0[1], b0[2], b0[3]};
    double d = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
    if (d < 0) {
        d = -d;
        for (int i = 0; i < 4; i++) b[i] = -b[i];
    }
    double ka = 1 - t, kb = t;
    if (d < 0.9995) {
        double th = acos(d), sn = sin(th);
        ka = sin((1 - t) * th) / sn;
        kb = sin(t * th) / sn;
    }
    double n = 0;
    for (int i = 0; i < 4; i++) {
        o[i] = ka * a[i] + kb * b[i];
        n += o[i] * o[i];
    }
    n = 1 / sqrt(n);
    for (int i = 0; i < 4; i++) o[i] *= n;
}

static MP_THREAD_VOID pose_thread(void *arg)
{
    mp_thread_set_name("xreal-pose");
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        MP_THREAD_RETURN();
    struct sockaddr_in dst = {.sin_family = AF_INET, .sin_port = htons(8768)};
    const char *host = getenv("XREAL_POSE_HOST");
    inet_pton(AF_INET, host ? host : "169.254.1.1", &dst.sin_addr);
    const char *pm = getenv("XREAL_POSE_PRED_MS");
    if (pm)
        pred_ms = atof(pm);
    const char *md = getenv("XREAL_POSE_MOUNT_DEG");
    if (md) {
        mount_c = cos(atof(md) * M_PI / 180);
        mount_s = sin(atof(md) * M_PI / 180);
    }
    int64_t last_sub = 0, last_redraw = 0;
    uint64_t prev_t = 0;
    double prev_q[4] = {0, 0, 0, 1};
    uint32_t last_rc = 0;
    bool have_rc = false;
    int seen_local = 0;
    while (1) {
        bool want = atomic_load(&wanted);
        int64_t now = mp_time_ns();
        if (want && now - last_sub > MP_TIME_MS_TO_NS(1000)) {
            sendto(fd, "XRP1SUB", 7, 0, (struct sockaddr *)&dst, sizeof(dst));
            last_sub = now;
        }
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        if (poll(&pfd, 1, want ? 100 : 500) <= 0)
            continue;
        struct pkt p;
        ssize_t n = recv(fd, &p, sizeof(p), 0);
        if (n < 44 || memcmp(p.magic, "XRP1", 4))
            continue;
        if (n < (ssize_t)sizeof(p))
            p.hfov = 0;
        double q[4] = {p.q[0], p.q[1], p.q[2], p.q[3]};
        double norm = sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
        if (norm < 0.5)
            continue;
        for (int i = 0; i < 4; i++)
            q[i] /= norm;

        mp_mutex_lock(&lock);
        // Angular velocity in the head frame from consecutive poses, for prediction.
        if (prev_t && p.t_ns > prev_t) {
            double dt = (p.t_ns - prev_t) * 1e-9;
            if (dt > 0.0005 && dt < 0.05) {
                double pc[4], dq[4];
                qconj(prev_q, pc);
                qmul(pc, q, dq);
                if (dq[3] < 0)
                    for (int i = 0; i < 4; i++) dq[i] = -dq[i];
                for (int i = 0; i < 3; i++)
                    omega[i] += (2.0 * dq[i] / dt - omega[i]) * 0.3;
            }
        }
        prev_t = p.t_ns;
        memcpy(prev_q, q, sizeof(q));
        int lr = atomic_load(&local_recenter);
        if (!have_ref || (have_rc && p.recenter != last_rc) || lr != seen_local) {
            // Straight ahead = the whole current head orientation (phost's world frame
            // is not upright, so a yaw-only reference would tilt or flip the view).
            double nr[4];
            memcpy(nr, q, sizeof(nr));
            if (have_ref) {
                // Start the glide from wherever the reference is shown right now.
                double t = glide_start ? fmin(1.0, (now - glide_start) / (double)GLIDE_NS) : 1.0;
                double shown[4];
                qslerp(ref_from, ref_to, t * t * (3 - 2 * t), shown);
                memcpy(ref_from, shown, sizeof(shown));
                glide_start = now;
            } else {
                memcpy(ref_from, nr, sizeof(nr));
                glide_start = 0;
            }
            memcpy(ref_to, nr, sizeof(nr));
            settle[0] = settle[1] = 0;
            have_ref = true;
            seen_local = lr;
        }
        last_rc = p.recenter;
        have_rc = true;
        memcpy(q_cur, q, sizeof(q));
        rx_time = now;
        if (p.hfov > 10 && p.hfov < 120)
            hfov = p.hfov;
        valid = true;
        struct vo *vo = redraw_vo;
        mp_mutex_unlock(&lock);

        // Re-render at up to ~120 Hz so the view follows the head also while paused
        // or with low frame rate video.
        if (vo && want && now - last_redraw > MP_TIME_MS_TO_NS(8)) {
            vo_redraw(vo);
            last_redraw = now;
        }
    }
    MP_THREAD_RETURN();
}

void xreal_pose_set_wanted(bool want)
{
    atomic_store(&wanted, want);
    if (!want)
        return;
    mp_mutex_lock(&lock);
    if (!started) {
        mp_thread th;
        if (!mp_thread_create(&th, pose_thread, NULL))
            started = true;
    }
    mp_mutex_unlock(&lock);
}

void xreal_pose_recenter(int seq)
{
    atomic_store(&local_recenter, seq);
}

void xreal_pose_attach(struct vo *vo)
{
    mp_mutex_lock(&lock);
    redraw_vo = vo;
    mp_mutex_unlock(&lock);
}

void xreal_pose_detach(struct vo *vo)
{
    mp_mutex_lock(&lock);
    if (redraw_vo == vo)
        redraw_vo = NULL;
    mp_mutex_unlock(&lock);
}

double xreal_pose_hfov(void)
{
    // Matching the glasses' field of view is off until verified on the glasses:
    // the verified version rendered with the player's own 70 degrees.
    if (!getenv("XREAL_POSE_MATCH_FOV"))
        return 0;
    mp_mutex_lock(&lock);
    double v = hfov;
    mp_mutex_unlock(&lock);
    return v;
}

bool xreal_pose_get(double out[4])
{
    mp_mutex_lock(&lock);
    bool on = valid && atomic_load(&wanted);
    // A short gap in the stream holds the last view instead of snapping to
    // straight ahead; only a long silence (glasses gone) releases it.
    bool ok = on && mp_time_ns() - rx_time < MP_TIME_MS_TO_NS(5000);
    bool fresh = ok && mp_time_ns() - rx_time < MP_TIME_MS_TO_NS(100);
    double q[4] = {0, 0, 0, 1};
    if (ok) {
        // Predict to the moment the frame reaches the eyes.
        double age = (mp_time_ns() - rx_time) * 1e-9;
        double t = fmin(age, 0.05) + pred_ms * 1e-3;
        double h[3] = {0.5 * omega[0] * t, 0.5 * omega[1] * t, 0.5 * omega[2] * t};
        double a = sqrt(h[0] * h[0] + h[1] * h[1] + h[2] * h[2]);
        double qp[4];
        memcpy(qp, q_cur, sizeof(qp));
        if (fresh && a > 1e-7 && a < 0.4) {
            double s = sin(a) / a, d[4] = {h[0] * s, h[1] * s, h[2] * s, cos(a)};
            qmul(q_cur, d, qp);
        }
        // Relative to straight ahead, in the head frame of the reference.
        double gt = glide_start ? (mp_time_ns() - glide_start) / (double)GLIDE_NS : 1.0;
        double e = gt >= 1.0 ? 1.0 : gt * gt * (3 - 2 * gt); // ease in and out
        double rq[4], r[4];
        qslerp(ref_from, ref_to, e, rq);
        // Heading about gravity, elevation and roll (phost's world +Y is up; head axes
        // measured on a One Pro: +X right, +Y forward, +Z up), each relative to the
        // reference. Turning the head is then a pure turn of the view however far the
        // head is tilted down or back (the head-axes difference tilted the horizon by
        // ~24 deg on a 30 deg turn with the head 54 deg down). Signs match the version
        // verified on the glasses for small motions.
        double ec[3], er[3];
        euler_of(qp, ec);
        euler_of(rq, er);
        double dpsi = remainder(ec[0] - er[0] - settle[0], 2 * M_PI);
        double dth = ec[1] - er[1] - settle[1];
        // Horizon locked to gravity: the roll is absolute, not relative to the head's
        // roll at recentering, so a tilted head while recentering does not tilt the film.
        double dphi = ec[2];
        int64_t now = mp_time_ns();
        double w = sqrt(omega[0] * omega[0] + omega[1] * omega[1] + omega[2] * omega[2]);
        if (w > SETTLE_STILL || !fresh || gt < 1.0)
            still_since = now;
        if (last_get && now - still_since > SETTLE_HOLD_NS &&
            fabs(dpsi) < SETTLE_RANGE && fabs(dth) < SETTLE_RANGE) {
            double step = SETTLE_RATE * fmin((now - last_get) * 1e-9, 0.1);
            settle[0] += fmax(-step, fmin(step, dpsi));
            settle[1] += fmax(-step, fmin(step, dth));
        }
        last_get = now;
        double qy[4] = {0, sin(-dpsi / 2), 0, cos(-dpsi / 2)};
        double qx[4] = {sin(-dth / 2), 0, 0, cos(-dth / 2)};
        double qz[4] = {0, 0, sin(-dphi / 2), cos(-dphi / 2)};
        qmul(qy, qx, r);
        qmul(r, qz, q);
        memcpy(last_out, q, sizeof(q));
    } else if (on) {
        memcpy(q, last_out, sizeof(q));
    }
    mp_mutex_unlock(&lock);
    memcpy(out, q, sizeof(q));
    return ok;
}
