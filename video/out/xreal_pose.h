// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <stdbool.h>

struct vo;

// Start (or keep) streaming the head pose from the glasses while want is true.
void xreal_pose_set_wanted(bool want);
// Player-side recenter: a new seq takes the current direction as straight ahead.
void xreal_pose_recenter(int seq);
void xreal_pose_attach(struct vo *vo);
void xreal_pose_detach(struct vo *vo);
// Predicted head rotation relative to straight ahead (x y z w, X right, Y up,
// Z forward). Identity and false when there is no fresh pose.
bool xreal_pose_get(double q[4]);
// Horizontal field of view of the picture on the glasses, degrees (0 = unknown).
double xreal_pose_hfov(void);
