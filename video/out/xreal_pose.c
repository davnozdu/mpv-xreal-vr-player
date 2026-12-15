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
};

static mp_static_mutex lock = MP_STATIC_MUTEX_INITIALIZER;
static bool started;
static atomic_bool wanted;
static atomic_int local_recenter;
static struct vo *redraw_vo;
// guarded by lock
static double q_ref[4] = {0, 0, 0, 1}, q_cur[4] = {0, 0, 0, 1}, omega[3];
static int64_t rx_time; // mp_time_ns of the last packet
static bool have_ref, valid;
static double pred_ms = 30.0;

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
        if (n < (ssize_t)sizeof(p) || memcmp(p.magic, "XRP1", 4))
            continue;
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
            memcpy(q_ref, q, sizeof(q));
            have_ref = true;
            seen_local = lr;
        }
        last_rc = p.recenter;
        have_rc = true;
        memcpy(q_cur, q, sizeof(q));
        rx_time = now;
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

bool xreal_pose_get(double out[4])
{
    mp_mutex_lock(&lock);
    bool ok = valid && atomic_load(&wanted) && mp_time_ns() - rx_time < MP_TIME_MS_TO_NS(500);
    double q[4] = {0, 0, 0, 1};
    if (ok) {
        // Predict to the moment the frame reaches the eyes.
        double age = (mp_time_ns() - rx_time) * 1e-9;
        double t = fmin(age, 0.05) + pred_ms * 1e-3;
        double h[3] = {0.5 * omega[0] * t, 0.5 * omega[1] * t, 0.5 * omega[2] * t};
        double a = sqrt(h[0] * h[0] + h[1] * h[1] + h[2] * h[2]);
        double qp[4];
        memcpy(qp, q_cur, sizeof(qp));
        if (a > 1e-7 && a < 0.4) {
            double s = sin(a) / a, d[4] = {h[0] * s, h[1] * s, h[2] * s, cos(a)};
            qmul(q_cur, d, qp);
        }
        // Relative to straight ahead, in the head frame of the reference.
        // phost gives world->head: the head rotation since the reference, in head
        // axes, is q_now * q_ref^-1 (the other order would use phost's tilted world axes).
        double rc[4];
        qconj(q_ref, rc);
        qmul(qp, rc, q);
        // Pilot frame (Z back) -> shader frame (Z forward): reflect Z.
        q[0] = -q[0];
        q[1] = -q[1];
    }
    mp_mutex_unlock(&lock);
    memcpy(out, q, sizeof(q));
    return ok;
}
