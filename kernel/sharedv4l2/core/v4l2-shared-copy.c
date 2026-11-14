// SPDX-License-Identifier: GPL-2.0
/* Private-backing materialization and eviction-time selective copy. */

#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/timekeeping.h>

#include "v4l2-shared-copy.h"
#include "v4l2-shared-pool.h"
#include "v4l2-shared-records.h"
#include "v4l2-shared-window.h"

static bool copy_client_valid(const struct shared_v4l2_copy_client *client)
{
	return client && client->history && client->semantics;
}

static bool copy_fixed_client_valid(
				const struct shared_v4l2_copy_client *client)
{
	return copy_client_valid(client) && client->admit &&
	       client->admit_skip_full;
}

static bool copy_bounded(const struct shared_v4l2_copy_client *client)
{
	return copy_client_valid(client) &&
	       shared_v4l2_semantics_bounded(client->semantics);
}

static void copy_fail(struct shared_v4l2_copy_client *client, u32 seq, int error)
{
	if (copy_bounded(client))
		shared_v4l2_semantics_fail(client->semantics, seq, error);
}

static size_t copy_frame_size(const struct shared_v4l2_copy_client *client,
			      const struct v4l2_buffer *meta, size_t nbytes)
{
	size_t frame_size = client ? client->configured_frame_size : 0;

	if (!frame_size && meta)
		frame_size = meta->length;
	if (!frame_size)
		frame_size = nbytes;
	return frame_size;
}

static void copy_invalidate_slot_locked(
		struct shared_v4l2_copy_client *client, int idx)
{
	if (copy_client_valid(client))
		shared_v4l2_history_invalidate_slot_locked(client->history, idx);
}

void shared_v4l2_copy_reclaim_nonlive(
				struct shared_v4l2_copy_client *client)
{
	u32 seqs[SHARED_V4L2_GHOST_MAX_ENTRIES];
	int slots[SHARED_V4L2_GHOST_MAX_ENTRIES];
	unsigned long bit;
	int count = 0;
	int i;

	if (!copy_client_valid(client))
		return;

	mutex_lock(&client->history->lock);
	for_each_set_bit(bit, client->history->pool.valid_slots,
			 SHARED_V4L2_GHOST_MAX_ENTRIES) {
		struct shared_v4l2_private_slot *slot =
			&client->history->pool.slots[bit];

		if (!slot->allocated || !slot->valid || slot->mapped_idx >= 0)
			continue;
		slots[count] = bit;
		seqs[count] = slot->seq;
		count++;
	}
	mutex_unlock(&client->history->lock);

	for (i = 0; i < count; i++) {
		struct shared_v4l2_private_slot *slot;

		if (shared_v4l2_semantics_contains(client->semantics,
				client->semantic_capacity, seqs[i]))
			continue;

		mutex_lock(&client->history->lock);
		slot = &client->history->pool.slots[slots[i]];
		if (slot->allocated && slot->valid && slot->mapped_idx < 0 &&
		    slot->seq == seqs[i]) {
			copy_invalidate_slot_locked(client, slots[i]);
			/* Emergency backing has no policy budget to reclaim later. */
			if (slot->safety_only)
				shared_v4l2_pool_release_locked(
					&client->history->pool, slots[i]);
			shared_v4l2_pool_trim_retired_locked(&client->history->pool);
			if (client->verbose)
				pr_info("[shared_v4l2_pid] event=stale_invalidate fd_id=%d pid=%d comm=%s seq=%u slot=%d cap=%d used=%d\n",
					client->fd_id, client->pid, client->comm,
					seqs[i], slots[i],
					client->history->pool.capacity,
					client->history->pool.used);
		}
		mutex_unlock(&client->history->lock);
	}
}

bool shared_v4l2_copy_fixed_publish(
				struct shared_v4l2_copy_client *client,
				const struct v4l2_buffer *meta,
				const void *src, size_t nbytes)
{
	struct shared_v4l2_private_slot *slot;
	bool can_admit;
	size_t stored;
	int idx;

	if (!copy_fixed_client_valid(client) || !meta)
		return false;
	if (shared_v4l2_semantics_error(client->semantics))
		return false;

	can_admit = shared_v4l2_semantics_can_admit(client->semantics,
		client->semantic_capacity, meta->sequence);
	if (!can_admit) {
		/* A DQBUF may free FIFO space after can_admit released its lock.
		 * Record this rejected frame without retrying admission: no private
		 * backing has been copied, so a second admit could expose an empty
		 * obligation. The rejection callback also ignores duplicates.
		 */
		client->admit_skip_full(client->owner, meta->sequence);
		return false;
	}
	if (!src || !nbytes) {
		copy_fail(client, meta->sequence, -EIO);
		return false;
	}

	shared_v4l2_copy_reclaim_nonlive(client);
	mutex_lock(&client->history->lock);
	idx = shared_v4l2_pool_find_free_locked(&client->history->pool);
	if (idx < 0) {
		mutex_unlock(&client->history->lock);
		if (copy_bounded(client))
			copy_fail(client, meta->sequence, -ENOSPC);
		else
			client->admit_skip_full(client->owner, meta->sequence);
		return false;
	}
	slot = &client->history->pool.slots[idx];
	if (copy_bounded(client) && slot->size < nbytes) {
		mutex_unlock(&client->history->lock);
		copy_fail(client, meta->sequence, -EMSGSIZE);
		return false;
	}
	stored = shared_v4l2_history_store_locked(client->history, idx, meta,
						 src, nbytes);
	if (copy_bounded(client) && stored != nbytes) {
		mutex_unlock(&client->history->lock);
		copy_fail(client, meta->sequence, -EIO);
		return false;
	}
	nbytes = stored;
	if (!client->admit(client->owner, meta->sequence, false)) {
		if (slot->valid && slot->seq == meta->sequence &&
		    slot->mapped_idx < 0)
			copy_invalidate_slot_locked(client, idx);
		mutex_unlock(&client->history->lock);
		return false;
	}
	adapter_rec_copy(V4L2_SHARED_EV_COPY, meta->sequence, idx,
		client->fd_id, client->pid, V4L2_SHARED_COPY_FIXED_EAGER,
		(u32)nbytes);
	trace_v4l2_shared_frame(V4L2_SHARED_EV_ADMIT, client->fd_id,
		client->pid, meta->sequence, -1, V4L2_SHARED_BACKING_NONE,
		V4L2_SHARED_COPY_NONE, 0, -1, ktime_get_ns());
	mutex_unlock(&client->history->lock);
	return true;
}

int shared_v4l2_copy_snapshot_held(
				struct shared_v4l2_copy_client *client,
				int hw_idx, u32 seq, bool *wake)
{
	struct shared_v4l2_window_frame frame;
	bool copy_needed = true;
	size_t frame_size;
	size_t nbytes;
	int slot_idx;
	int ret = 0;

	if (wake)
		*wake = false;
	if (!copy_client_valid(client) || hw_idx < 0 ||
	    hw_idx >= shared_v4l2_window_count())
		return -EINVAL;
	if (shared_v4l2_semantics_error(client->semantics))
		return shared_v4l2_semantics_error(client->semantics);

	if (!shared_v4l2_window_snapshot_held(hw_idx, seq, &frame)) {
		mutex_lock(&client->history->lock);
		client->history->holder_copy_failures++;
		mutex_unlock(&client->history->lock);
		return -EAGAIN;
	}

	frame_size = copy_frame_size(client, &frame.meta, frame.meta.length);
	if (!frame_size || client->capacity_limit <= 0) {
		mutex_lock(&client->history->lock);
		client->history->holder_copy_failures++;
		mutex_unlock(&client->history->lock);
		copy_fail(client, seq, !frame_size ? -EINVAL : -ENOSPC);
		return !frame_size ? -EINVAL : -ENOSPC;
	}
	nbytes = frame.meta.bytesused;
	if (!nbytes || nbytes > frame.meta.length)
		nbytes = frame.meta.length;
	if (copy_bounded(client) && (!frame.data || !nbytes ||
					 frame_size < nbytes)) {
		copy_fail(client, seq, -EMSGSIZE);
		return -EMSGSIZE;
	}

	shared_v4l2_copy_reclaim_nonlive(client);
	mutex_lock(&client->history->lock);
	client->history->pool.bounded_preservation = copy_bounded(client);
	slot_idx = shared_v4l2_pool_find_seq_locked(&client->history->pool,
						    seq);
	if (slot_idx >= 0 &&
	    client->history->pool.slots[slot_idx].mapped_idx < 0) {
		copy_needed = false;
	} else {
		slot_idx = shared_v4l2_pool_find_free_locked(
						&client->history->pool);
		if (slot_idx < 0)
			slot_idx = shared_v4l2_pool_find_safety_free_locked(
				&client->history->pool, frame_size,
				client->capacity_limit);
		if (slot_idx < 0)
			ret = slot_idx;
		if (ret || slot_idx < 0) {
			client->history->holder_copy_failures++;
			mutex_unlock(&client->history->lock);
			copy_fail(client, seq, ret ? ret : -ENOSPC);
			return ret ? ret : -ENOSPC;
		}
	}

	if (copy_needed) {
		size_t requested = nbytes;

		if (copy_bounded(client) &&
		    client->history->pool.slots[slot_idx].size < nbytes) {
			mutex_unlock(&client->history->lock);
			copy_fail(client, seq, -EMSGSIZE);
			return -EMSGSIZE;
		}
		nbytes = shared_v4l2_history_store_locked(client->history,
				slot_idx, &frame.meta, frame.data, nbytes);
		if (copy_bounded(client) && nbytes != requested) {
			mutex_unlock(&client->history->lock);
			copy_fail(client, seq, -EIO);
			return -EIO;
		}
		adapter_rec_copy(V4L2_SHARED_EV_QBUF, seq, slot_idx,
			client->fd_id, client->pid,
			V4L2_SHARED_COPY_HOLDER_SNAPSHOT, (u32)nbytes);
		client->history->holder_copy_ops++;
		client->history->holder_copy_bytes += nbytes;
	} else {
		nbytes = 0;
	}
	mutex_unlock(&client->history->lock);

	if (client->verbose || client->route_trace)
		pr_info("[shared_v4l2_sem] event=holder_private_materialize fd_id=%d pid=%d comm=%s seq=%u hw_idx=%d private_slot=%d copied=%u bytes=%zu\n",
			client->fd_id, client->pid, client->comm, seq, hw_idx,
			slot_idx, copy_needed, nbytes);
	if (wake)
		*wake = true;
	return 0;
}

int shared_v4l2_copy_headroom_fallback(
				struct shared_v4l2_copy_client *client,
				int hw_idx, u32 seq, bool *wake)
{
	struct shared_v4l2_window_frame frame;
	size_t frame_size;
	size_t nbytes;
	size_t source_nbytes;
	int slot_idx;
	int ret = 0;
	bool copy_needed = true;
	bool preserved = true;

	if (wake)
		*wake = false;
	if (!copy_client_valid(client) || !client->pre_eviction || hw_idx < 0 ||
	    hw_idx >= shared_v4l2_window_count())
		return -EINVAL;
	if (shared_v4l2_semantics_error(client->semantics))
		return shared_v4l2_semantics_error(client->semantics);
	if (!shared_v4l2_window_snapshot_unheld(hw_idx, seq, &frame))
		return -EAGAIN;

	frame_size = copy_frame_size(client, &frame.meta, frame.meta.length);
	if (!frame_size) {
		copy_fail(client, seq, -EINVAL);
		return -EINVAL;
	}
	if (client->capacity_limit <= 0) {
		copy_fail(client, seq, -ENOSPC);
		return -ENOSPC;
	}
	nbytes = frame.meta.bytesused;
	if (!nbytes || nbytes > frame.meta.length)
		nbytes = frame.meta.length;
	if (copy_bounded(client) && (!frame.data || !nbytes ||
					 frame_size < nbytes)) {
		copy_fail(client, seq, -EMSGSIZE);
		return -EMSGSIZE;
	}

	shared_v4l2_copy_reclaim_nonlive(client);
	mutex_lock(&client->history->lock);
	client->history->pool.bounded_preservation = copy_bounded(client);
	slot_idx = shared_v4l2_pool_find_seq_locked(&client->history->pool,
						    seq);
	if (slot_idx >= 0 &&
	    client->history->pool.slots[slot_idx].mapped_idx < 0) {
		copy_needed = false;
	} else {
		slot_idx = shared_v4l2_pool_find_free_locked(
						&client->history->pool);
		if (slot_idx < 0)
			slot_idx = shared_v4l2_pool_find_safety_free_locked(
				&client->history->pool, frame_size,
				client->capacity_limit);
		if (slot_idx < 0)
			ret = slot_idx;
		if (ret || slot_idx < 0) {
			client->history->headroom_failures++;
			mutex_unlock(&client->history->lock);
			copy_fail(client, seq, ret ? ret : -ENOSPC);
			return ret ? ret : -ENOSPC;
		}
	}
	if (copy_bounded(client) && copy_needed &&
	    client->history->pool.slots[slot_idx].size < nbytes) {
		mutex_unlock(&client->history->lock);
		copy_fail(client, seq, -EMSGSIZE);
		return -EMSGSIZE;
	}

	if (!shared_v4l2_window_begin_unheld_eviction(hw_idx, seq, &frame)) {
		/* A failed claim must not strand an unused emergency allocation. */
		if (client->history->pool.slots[slot_idx].safety_only &&
		    !client->history->pool.slots[slot_idx].valid &&
		    client->history->pool.slots[slot_idx].mapped_idx < 0)
			shared_v4l2_pool_release_locked(
				&client->history->pool, slot_idx);
		client->history->headroom_retries++;
		mutex_unlock(&client->history->lock);
		if (client->verbose || client->route_trace)
			pr_info("[shared_v4l2_sem] event=headroom_retry fd_id=%d pid=%d comm=%s seq=%u hw_idx=%d reason=generation_changed\n",
				client->fd_id, client->pid, client->comm, seq,
				hw_idx);
		return -EAGAIN;
	}
	nbytes = frame.meta.bytesused;
	if (!nbytes || nbytes > frame.meta.length)
		nbytes = frame.meta.length;
	source_nbytes = nbytes;
	if (copy_needed) {
		nbytes = shared_v4l2_history_store_locked(client->history,
				slot_idx, &frame.meta, frame.data, nbytes);
		if (copy_bounded(client) && nbytes != source_nbytes) {
			preserved = false;
			copy_fail(client, seq, -EIO);
		}
		if (preserved) {
			client->history->headroom_copy_ops++;
			client->history->headroom_copy_bytes += nbytes;
		}
	}
	client->history->headroom_fallbacks++;
	mutex_unlock(&client->history->lock);

	/* Preserve every admitted consumer before the source can be reused.
	 * Re-entering our own history is safe only after dropping its mutex.
	 */
	client->pre_eviction(&frame.meta, frame.data, source_nbytes,
			     frame.headroom_pressure);
	ret = shared_v4l2_window_finish_eviction(hw_idx);
	if (ret) {
		client->history->headroom_failures++;
		copy_fail(client, seq, ret);
	}
	if (!ret) {
		adapter_rec_producer(V4L2_SHARED_EV_EVICT, seq, hw_idx,
				     ktime_get_ns());
		if (copy_needed && preserved)
			adapter_rec_copy(V4L2_SHARED_EV_EVICT, seq, hw_idx,
				client->fd_id, client->pid,
				V4L2_SHARED_COPY_HEADROOM_FALLBACK,
				(u32)nbytes);
	}
	if (!ret && (client->verbose || client->route_trace))
		pr_info("[shared_v4l2_sem] event=hw_evict seq=%u idx=%d lifecycle=evict_pending reason=headroom_fallback\n",
			seq, hw_idx);
	if (client->verbose || client->route_trace)
		pr_info("[shared_v4l2_sem] event=headroom_private fd_id=%d pid=%d comm=%s seq=%u hw_idx=%d private_slot=%d copied=%d bytes=%zu headroom=%d\n",
			client->fd_id, client->pid, client->comm, seq, hw_idx,
			slot_idx, copy_needed, copy_needed ? nbytes : 0,
			shared_v4l2_window_headroom());
	if (wake)
		*wake = true;
	if (copy_bounded(client) && shared_v4l2_semantics_error(client->semantics))
		return shared_v4l2_semantics_error(client->semantics);
	return ret;
}

/* Accepted history is a storage obligation even before PI has reacted.  The
 * safety allocator shares the same Ki slot namespace with policy allocation;
 * it cannot add an unbounded second pool or overwrite held/private payloads.
 */
static bool copy_bounded_on_eviction(
				struct shared_v4l2_copy_client *client,
				const struct shared_v4l2_copy_eviction_config *config,
				const struct v4l2_buffer *meta,
				const void *src, size_t nbytes)
{
	size_t frame_size;
	size_t stored;
	bool safety;
	int idx;
	int error;

	if (shared_v4l2_semantics_error(client->semantics) ||
	    !shared_v4l2_semantics_contains(client->semantics,
			client->semantic_capacity, meta->sequence))
		return false;
	frame_size = copy_frame_size(client, meta, nbytes);
	if (!src || !nbytes || !frame_size || frame_size < nbytes ||
	    client->capacity_limit <= 0) {
		shared_v4l2_semantics_fail_pending(client->semantics,
			client->semantic_capacity, meta->sequence,
			!src || !nbytes ? -EIO :
			frame_size < nbytes ? -EMSGSIZE : -ENOSPC);
		return false;
	}

	shared_v4l2_copy_reclaim_nonlive(client);
	mutex_lock(&client->history->lock);
	client->history->pool.bounded_preservation = true;
	/* An in-flight shared delivery may have resolved this pending frame
	 * while GC ran. A held shared mapping retains its own hardware ref.
	 */
	if (!shared_v4l2_semantics_contains(client->semantics,
			client->semantic_capacity, meta->sequence) ||
	    shared_v4l2_pool_find_seq_locked(&client->history->pool,
					     meta->sequence) >= 0) {
		mutex_unlock(&client->history->lock);
		return false;
	}
	idx = shared_v4l2_pool_find_free_locked(&client->history->pool);
	if (idx < 0)
		idx = shared_v4l2_pool_find_safety_free_locked(
			&client->history->pool, frame_size, client->capacity_limit);
	if (idx < 0) {
		shared_v4l2_history_note_slot_full_locked(client->history);
		client->history->raw_deficit++;
		mutex_unlock(&client->history->lock);
		shared_v4l2_semantics_fail_pending(client->semantics,
			client->semantic_capacity, meta->sequence, idx);
		return false;
	}
	if (client->history->pool.slots[idx].size < nbytes) {
		mutex_unlock(&client->history->lock);
		shared_v4l2_semantics_fail_pending(client->semantics,
			client->semantic_capacity, meta->sequence, -EMSGSIZE);
		return false;
	}
	safety = client->history->pool.slots[idx].safety_only;
	stored = shared_v4l2_history_store_locked(client->history, idx, meta,
						 src, nbytes);
	error = stored != nbytes ? -EIO : 0;
	if (!error) {
		adapter_rec_copy(V4L2_SHARED_EV_EVICT, meta->sequence, idx,
			client->fd_id, client->pid,
			V4L2_SHARED_COPY_POLICY_HISTORY, (u32)stored);

		if (config->headroom_pressure && safety) {
			client->history->headroom_copy_ops++;
			client->history->headroom_copy_bytes += stored;
			client->history->headroom_fallbacks++;
		}
	}
	mutex_unlock(&client->history->lock);
	if (error)
		shared_v4l2_semantics_fail_pending(client->semantics,
			client->semantic_capacity, meta->sequence, error);
	return !error;
}

static bool copy_safety_on_eviction(
				struct shared_v4l2_copy_client *client,
				const struct shared_v4l2_copy_eviction_config *config,
				const struct v4l2_buffer *meta,
				const void *src, size_t nbytes)
{
	size_t frame_size;
	int idx;

	if (!config->headroom_pressure ||
	    !shared_v4l2_semantics_contains(client->semantics,
			client->semantic_capacity, meta->sequence))
		return false;

	frame_size = copy_frame_size(client, meta, nbytes);
	if (client->capacity_limit <= 0 || !src || !nbytes || !frame_size)
		return false;

	shared_v4l2_copy_reclaim_nonlive(client);
	mutex_lock(&client->history->lock);
	if (shared_v4l2_pool_find_seq_locked(&client->history->pool,
						     meta->sequence) >= 0) {
		mutex_unlock(&client->history->lock);
		return false;
	}
	idx = shared_v4l2_pool_find_safety_free_locked(&client->history->pool,
						       frame_size,
						       client->capacity_limit);
	if (idx < 0) {
		client->history->headroom_failures++;
		mutex_unlock(&client->history->lock);
		return false;
	}

	nbytes = shared_v4l2_history_store_locked(client->history, idx, meta,
						    src, nbytes);
	client->history->headroom_copy_ops++;
	client->history->headroom_copy_bytes += nbytes;
	client->history->headroom_fallbacks++;
	adapter_rec_copy(V4L2_SHARED_EV_EVICT, meta->sequence, idx,
		client->fd_id, client->pid,
		V4L2_SHARED_COPY_HEADROOM_FALLBACK, (u32)nbytes);
	mutex_unlock(&client->history->lock);
	return true;
}

bool shared_v4l2_copy_on_eviction(
				struct shared_v4l2_copy_client *client,
				const struct shared_v4l2_copy_eviction_config *config,
				const struct v4l2_buffer *meta,
				const void *src, size_t nbytes)
{
	struct shared_v4l2_private_slot *slot;
	bool pressure_seen;
	int idx;

	if (!copy_client_valid(client) || !config || !meta)
		return false;
	if (copy_bounded(client))
		return copy_bounded_on_eviction(client, config, meta, src, nbytes);
	if (!src || !nbytes)
		return false;
	if (!shared_v4l2_semantics_contains(client->semantics,
			client->semantic_capacity, meta->sequence) ||
	    client->capacity_limit <= 0)
		return false;

	shared_v4l2_copy_reclaim_nonlive(client);
	mutex_lock(&client->history->lock);
	if (shared_v4l2_pool_find_seq_locked(&client->history->pool,
						     meta->sequence) >= 0) {
		mutex_unlock(&client->history->lock);
		return false;
	}
	idx = shared_v4l2_pool_find_free_locked(&client->history->pool);
	if (idx < 0) {
		mutex_unlock(&client->history->lock);
		if (copy_safety_on_eviction(client, config, meta, src, nbytes))
			return true;

		mutex_lock(&client->history->lock);
		if (shared_v4l2_pool_find_seq_locked(&client->history->pool,
						     meta->sequence) >= 0) {
			mutex_unlock(&client->history->lock);
			return false;
		}
		idx = shared_v4l2_pool_find_free_locked(&client->history->pool);
	}
	if (idx < 0) {
		shared_v4l2_history_note_slot_full_locked(client->history);
		pressure_seen = client->history->pressure_input > 0 ||
			client->history->period_ordered_skips > 0 ||
			client->history->controller.integral_x1000 > 0 ||
			client->history->pool.capacity > 0;
		if (pressure_seen)
			client->history->raw_deficit++;
		if (client->verbose && pressure_seen)
			pr_info("[shared_v4l2_pid] event=raw_deficit fd_id=%d pid=%d comm=%s seq=%u cap=%d used=%d limit=%d pressure=%llu period_S=%u integral=%d memory_x1000=%d counted=1\n",
				client->fd_id, client->pid, client->comm,
				meta->sequence, client->history->pool.capacity,
				client->history->pool.used, client->capacity_limit,
				client->history->pressure_input,
				client->history->period_ordered_skips,
				client->history->controller.integral_x1000,
				client->history->memory_x1000);
		mutex_unlock(&client->history->lock);
		return false;
	}
	slot = &client->history->pool.slots[idx];
	nbytes = min_t(size_t, nbytes, slot->size);
	adapter_rec_copy(V4L2_SHARED_EV_EVICT, meta->sequence, idx,
		client->fd_id, client->pid, V4L2_SHARED_COPY_POLICY_HISTORY,
		(u32)nbytes);
	nbytes = shared_v4l2_history_store_locked(client->history, idx, meta,
						    src, nbytes);

	if (client->verbose)
		pr_info("[shared_v4l2_pid] event=private_copy fd_id=%d pid=%d comm=%s seq=%u slot=%d cap=%d used=%d limit=%d copy_bytes=%zu slot_size=%zu\n",
			client->fd_id, client->pid, client->comm, meta->sequence,
			idx, client->history->pool.capacity,
			client->history->pool.used, client->capacity_limit,
			nbytes, slot->size);
	mutex_unlock(&client->history->lock);
	return true;
}
