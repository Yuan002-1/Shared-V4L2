/* SPDX-License-Identifier: GPL-2.0 */
#ifndef V4L2_SHARED_CADENCE_H
#define V4L2_SHARED_CADENCE_H

/* Outstanding application frames and their peak within a control window. */
struct shared_v4l2_cadence {
	int in_flight;
	int window_max_in_flight;
};

void shared_v4l2_cadence_reset(struct shared_v4l2_cadence *cadence);

#endif /* V4L2_SHARED_CADENCE_H */
