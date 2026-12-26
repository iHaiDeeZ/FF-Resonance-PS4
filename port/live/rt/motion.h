// A controller's motion as a Switch program reads it (HidSixAxisSensorState), made from what the sensors measure.
//
// The controller's axes are Horizon's: x to its right, y away from the player, z up out of its face. `acc` is in g and
// points where gravity pulls: (0, 0, -1) while it lies flat. `gyro` is in turns a second, right-handed about each axis.
#pragma once

typedef struct {
    float q[4];         // w, x, y, z: from the controller's axes to the room's
    float angle[3];     // turns about each axis, added up
    float bias[3];      // what the gyroscope says while nothing moves
    float still;        // seconds that nothing has moved
    int known;          // the first sample gave the tilt
} Motion;               // zeroed: not known yet

typedef struct {
    float acc[3], gyro[3], angle[3];
    float direction[9]; // the controller's x, y and z axis in the room: a turn left leaves x pointing away from the player
} MotionState;

// One sample, dt seconds after the last. quiet: what the program sees stays still (it has not got the controller).
void motion_step(Motion *m, const float acc[3], const float gyro[3], float dt, int quiet, MotionState *out);
// A controller without sensors, lying flat.
void motion_none(Motion *m, MotionState *out);
// Lying still for half a second or more.
int motion_still(const Motion *m);
