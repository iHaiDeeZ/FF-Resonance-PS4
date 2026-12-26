// See motion.h. The gyroscope is added up to a rotation; gravity, where the accelerometer measures little else, pulls its
// tilt back to the truth. Nothing measures the heading, so that one drifts by what is left of the gyroscope's error,
// which is learnt while the controller lies still.
#include <math.h>
#include <string.h>

#include "motion.h"

#define TURN 6.28318530718f
#define PULL 0.6f            // how fast the tilt follows gravity: 1/s
#define STILL_TURNS 0.005f   // turns/s: less than this is no hand (1.8 degrees a second)
#define STILL_G 0.04f        // so far from 1 g
#define STILL_AFTER 0.5f     // s
#define LEARN 1.0f           // s

static float len(const float v[3]) { return sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); }

// The rows are the controller's axes in the room; so its third column is the room's "up" in the controller's axes.
static void matrix(const float q[4], float d[9]) {
    const float w = q[0], x = q[1], y = q[2], z = q[3];
    const float m[9] = {1 - 2 * (y * y + z * z), 2 * (x * y + w * z),     2 * (x * z - w * y),
                        2 * (x * y - w * z),     1 - 2 * (x * x + z * z), 2 * (y * z + w * x),
                        2 * (x * z + w * y),     2 * (y * z - w * x),     1 - 2 * (x * x + y * y)};
    memcpy(d, m, sizeof m);
}

static void norm(float q[4]) {
    const float n = sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    for (int i = 0; i < 4; i++) q[i] /= n;
}

// The tilt that gravity alone says, heading straight on.
static void from_gravity(float q[4], const float acc[3], float g) {
    const float x = -acc[0] / g, y = -acc[1] / g, z = -acc[2] / g;   // the room's "up" in the controller's axes
    if (z > -0.999f) {   // the shortest rotation that brings it to (0, 0, 1)
        q[0] = 1 + z, q[1] = y, q[2] = -x, q[3] = 0;
        norm(q);
    } else q[0] = 0, q[1] = 0, q[2] = 1, q[3] = 0;   // upside down: turned over about y
}

void motion_none(Motion *m, MotionState *out) {
    memset(m, 0, sizeof *m);
    memset(out, 0, sizeof *out);
    out->acc[2] = -1;
    out->direction[0] = out->direction[4] = out->direction[8] = 1;
}

int motion_still(const Motion *m) { return !m->known || m->still >= STILL_AFTER; }

void motion_step(Motion *m, const float acc[3], const float gyro[3], float dt, int quiet, MotionState *out) {
    const float g = len(acc);
    if (dt < 0 || dt > 0.1f) dt = 0;   // (a pause is no turn)
    if (!m->known) {
        if (g < 0.5f || g > 1.5f) {    // held still enough to tell the tilt? else at the next sample
            motion_none(m, out);
            return;
        }
        from_gravity(m->q, acc, g);
        m->known = 1;
    }
    m->still = len(gyro) < STILL_TURNS && fabsf(g - 1) < STILL_G ? m->still + dt : 0;
    if (m->still >= STILL_AFTER)
        for (int i = 0; i < 3; i++) m->bias[i] += (gyro[i] - m->bias[i]) * dt / LEARN;
    float turn[3], w[3], d[9];
    for (int i = 0; i < 3; i++) turn[i] = gyro[i] - m->bias[i], w[i] = turn[i] * TURN;
    if (g > 0.9f && g < 1.1f) {
        matrix(m->q, d);
        const float a[3] = {acc[0] / g, acc[1] / g, acc[2] / g}, v[3] = {-d[2], -d[5], -d[8]};   // measured, believed
        w[0] += PULL * (a[1] * v[2] - a[2] * v[1]);
        w[1] += PULL * (a[2] * v[0] - a[0] * v[2]);
        w[2] += PULL * (a[0] * v[1] - a[1] * v[0]);
    }
    const float rate = len(w), half = rate * dt / 2;
    if (half > 0) {
        const float s = sinf(half) / rate, c = cosf(half), x = w[0] * s, y = w[1] * s, z = w[2] * s;
        float *const q = m->q;
        const float r[4] = {q[0] * c - q[1] * x - q[2] * y - q[3] * z, q[0] * x + q[1] * c + q[2] * z - q[3] * y,
                            q[0] * y - q[1] * z + q[2] * c + q[3] * x, q[0] * z + q[1] * y - q[2] * x + q[3] * c};
        memcpy(q, r, sizeof r);
        norm(q);
    }
    matrix(m->q, out->direction);
    for (int i = 0; i < 3; i++) {
        if (!quiet) m->angle[i] += turn[i] * dt;
        out->acc[i] = quiet ? -out->direction[3 * i + 2] : acc[i];
        out->gyro[i] = quiet ? 0 : turn[i];
        out->angle[i] = m->angle[i];
    }
}
