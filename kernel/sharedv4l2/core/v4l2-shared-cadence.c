// SPDX-License-Identifier: GPL-2.0
#include <linux/string.h>

#include "v4l2-shared-cadence.h"

void shared_v4l2_cadence_reset(struct shared_v4l2_cadence *cadence)
{
	if (cadence)
		memset(cadence, 0, sizeof(*cadence));
}
