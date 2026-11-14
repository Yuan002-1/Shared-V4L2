// SPDX-License-Identifier: GPL-2.0
/* DQBUF delivery state machine for SharedV4L2 consumers. */

#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/sched.h>
#include <linux/timekeeping.h>
#include <linux/videodev2.h>
#include <trace/events/v4l2_shared.h>

#include "v4l2-shared-delivery.h"
#include "v4l2-shared-records.h"
#include "v4l2-shared-window.h"

static bool delivery_semantic_peek(struct shared_v4l2_delivery_client *client,
				   u32 *seq)
{
	return shared_v4l2_semantics_peek(client->semantics,
		client->semantic_capacity, seq);
}

static u32 delivery_semantic_count(struct shared_v4l2_delivery_client *client)
{
	return shared_v4l2_semantics_count(client->semantics);
}

/*
 * Observe only a final EAGAIN return.  Never alter routing or consume a queue
 * entry here.  Disabled tracing does not take locks, read the clock or copy
 * state; successful DQBUF calls do not call this function at all.
 */
static void delivery_retry_observe(struct shared_v4l2_delivery_client *client,
				 u32 reason, int retval, u32 skipped,
				 u64 request_id)
{
	struct v4l2_shared_dq_retry_record r = { };
	struct shared_v4l2_ghost_queue *ghost;
	unsigned long flags;
	int count, i;

	if (retval != -EAGAIN || !trace_v4l2_shared_dq_retry_enabled())
		return;
	r.fd_id = client->fd_id;
	r.owner_pid = client->pid;
	r.tgid = task_tgid_nr(current);
	r.pid = task_pid_nr(current);
	r.retval = retval;
	r.reason = reason;
	r.skipped = skipped;
	r.request_id = request_id;
	count = clamp_t(int, client->buf_count, 0,
			SHARED_V4L2_GHOST_MAX_ENTRIES);
	spin_lock_irqsave(&client->user_queue->lock, flags);
	for (i = 0; i < count; i++)
		if (client->user_queue->buffers[i].queued &&
		    !client->user_queue->buffers[i].transition)
			r.queued++;
	spin_unlock_irqrestore(&client->user_queue->lock, flags);

	ghost = &client->semantics->ghost;
	spin_lock_irqsave(&ghost->lock, flags);
	if (ghost->valid && ghost->count > 0) {
		r.fifo_depth = ghost->count;
		r.head_valid = 1;
		r.head_seq = ghost->head_seq;
	}
	spin_unlock_irqrestore(&ghost->lock, flags);
	r.ktime_ns = ktime_get_ns();
	trace_v4l2_shared_dq_retry(&r);
}

static void delivery_pop(struct shared_v4l2_delivery_client *client,
			 u8 outcome_event)
{
	struct shared_v4l2_semantic_pop_result result;

	shared_v4l2_semantics_pop(client->semantics, client->semantic_capacity,
				  &result);
	if (result.popped && outcome_event == V4L2_SHARED_EV_HISTORY_EXPIRE)
		shared_v4l2_semantics_account_miss(client->semantics);
	if (result.observed)
		adapter_rec_history_outcome(client->fd_id, client->pid,
					    outcome_event, result.seq);
}

static u32 delivery_pop_account_zero(
				struct shared_v4l2_delivery_client *client,
				u32 bytesused)
{
	struct shared_v4l2_semantic_pop_result result;

	shared_v4l2_semantics_pop_zero(client->semantics,
		client->semantic_capacity, bytesused, &result);
	if (result.observed)
		adapter_rec_history_outcome(client->fd_id, client->pid,
			V4L2_SHARED_EV_HISTORY_DELIVER, result.seq);
	return result.depth_before;
}

static int delivery_fail(struct shared_v4l2_delivery_client *client,
			 u32 seq, int error)
{
	shared_v4l2_semantics_fail(client->semantics, seq, error);
	if (shared_v4l2_semantics_bounded(client->semantics))
		wake_up_all(client->waitq);
	return error;
}

static int delivery_release_history(struct shared_v4l2_delivery_client *client,
				     int user_idx)
{
	if (shared_v4l2_semantics_bounded(client->semantics))
		return client->ops->release_history_mapping_checked(client->owner,
			user_idx);
	client->ops->release_history_mapping(client->owner, user_idx);
	return 0;
}

static int delivery_transfer(struct shared_v4l2_delivery_client *client,
			      int user_idx, u32 seq, u32 bytes,
			      enum shared_v4l2_semantic_delivery kind,
			      u32 *depth_before)
{
	struct shared_v4l2_semantic_pop_result result;
	int ret = shared_v4l2_semantics_transfer(client->semantics,
		client->semantic_capacity, user_idx, seq, kind, bytes, &result);

	if (ret)
		return delivery_fail(client, seq, ret);
	*depth_before = result.depth_before;
	if (result.observed)
		adapter_rec_history_outcome(client->fd_id, client->pid,
			V4L2_SHARED_EV_HISTORY_DELIVER, result.seq);
	return 0;
}

static int delivery_user_buffer_claim(
				struct shared_v4l2_delivery_client *client,
				int preferred, bool prefer_private)
{
	return shared_v4l2_user_queue_claim(client->user_queue,
		client->buf_count, client->hardware_count, preferred,
		prefer_private);
}

static void delivery_user_buffer_commit(
				struct shared_v4l2_delivery_client *client,
				int idx,
				enum shared_v4l2_user_backing_kind kind,
				int backing_idx)
{
	shared_v4l2_user_queue_commit(client->user_queue, idx, kind,
				      backing_idx);
}

static void delivery_user_buffer_rollback(
				struct shared_v4l2_delivery_client *client,
				int idx)
{
	if (shared_v4l2_user_queue_rollback(client->user_queue,
					   client->buf_count, idx))
		wake_up_all(client->waitq);
}

static int delivery_wait_ready(struct shared_v4l2_delivery_client *client,
			       u32 *head_seq, u32 *retry_reason)
{
	bool unlock_wait = client->ops->wait_prepare && client->ops->wait_finish;
	int ret;

	ret = shared_v4l2_semantics_error(client->semantics);
	if (ret)
		return ret;
	if (!READ_ONCE(*client->streaming) ||
	    atomic_read(client->streaming_count) == 0)
		return -EIO;
	if (READ_ONCE(client->file->f_flags) & O_NONBLOCK) {
		if (!shared_v4l2_user_queue_available(client->user_queue,
						      client->buf_count)) {
			*retry_reason = V4L2_SHARED_DQ_RETRY_WAIT_NO_USER_SLOT;
			return -EAGAIN;
		}
		if (!delivery_semantic_peek(client, head_seq)) {
			*retry_reason = V4L2_SHARED_DQ_RETRY_WAIT_EMPTY;
			return -EAGAIN;
		}
		return 0;
	}

	/* Like vb2's wait_prepare/wait_finish, let the producer take its lock. */
	if (unlock_wait)
		client->ops->wait_prepare(client->owner);
	ret = wait_event_interruptible(*client->waitq,
		(shared_v4l2_user_queue_available(client->user_queue,
						 client->buf_count) &&
		 delivery_semantic_peek(client, head_seq)) ||
		!READ_ONCE(*client->streaming) ||
		atomic_read(client->streaming_count) == 0 ||
		shared_v4l2_semantics_error(client->semantics));
	if (unlock_wait)
		client->ops->wait_finish(client->owner);
	if (ret)
		return -EINTR;
	ret = shared_v4l2_semantics_error(client->semantics);
	if (ret)
		return ret;
	if (!READ_ONCE(*client->streaming) ||
	    atomic_read(client->streaming_count) == 0)
		return -EIO;
	return 0;
}

static int delivery_snapshot_held(struct shared_v4l2_delivery_client *client,
				 int hw_idx, u32 seq)
{
	bool wake = false;
	int ret = shared_v4l2_copy_snapshot_held(&client->copy, hw_idx, seq,
						 &wake);

	if (wake)
		wake_up_all(client->waitq);
	return ret;
}

static int delivery_headroom_fallback(
				struct shared_v4l2_delivery_client *client,
				enum shared_v4l2_window_holder_result result,
				int hw_idx, u32 seq)
{
	bool wake = false;
	int ret;

	if (result != SHARED_V4L2_WINDOW_HOLDER_HEADROOM)
		return -EAGAIN;
	ret = shared_v4l2_copy_headroom_fallback(&client->copy, hw_idx, seq,
						  &wake);
	if (wake)
		wake_up_all(client->waitq);
	return ret;
}

static bool delivery_client_valid(
				const struct shared_v4l2_delivery_client *client)
{
	const struct shared_v4l2_delivery_ops *ops;

	if (!client || !client->file || !client->waitq ||
	    !client->streaming || !client->streaming_count ||
	    !client->stats || !client->semantics || !client->user_queue ||
	    !client->history || !client->ops)
		return false;
	ops = client->ops;
	if (shared_v4l2_semantics_bounded(client->semantics) &&
	    !ops->release_history_mapping_checked)
		return false;
	return ops->release_history_mapping && ops->unbind && ops->remap_to_hw &&
	       ops->remap_to_private && ops->holder_put &&
	       ops->holder_note_qbuf &&
	       ops->evict_to_target && ops->holder_control_decide &&
	       ops->history_observe_success &&
	       ops->history_control_after_dq && ops->holder_note_dq &&
	       ops->resync_to_hw_window;
}

static u8 delivery_backing_to_trace(
				enum shared_v4l2_user_backing_kind kind)
{
	switch (kind) {
	case SHARED_V4L2_USER_BACKING_HW:
		return V4L2_SHARED_BACKING_HW;
	case SHARED_V4L2_USER_BACKING_PRIVATE:
		return V4L2_SHARED_BACKING_HISTORY;
	case SHARED_V4L2_USER_BACKING_NONE:
	default:
		return V4L2_SHARED_BACKING_NONE;
	}
}

int shared_v4l2_delivery_qbuf(struct shared_v4l2_delivery_client *client,
			      struct v4l2_buffer *buffer)
{
	enum shared_v4l2_user_backing_kind kind;
	bool became_available;
	unsigned long flags;
	int backing_idx;
	int ret;

	if (!buffer || !delivery_client_valid(client))
		return -EINVAL;
	ret = shared_v4l2_user_queue_begin_return(client->user_queue,
		client->buf_count, buffer->index, &kind, &backing_idx);
	if (ret)
		return ret;

	/* Synthetic indices must not retain hardware PTEs after returning a frame. */
	if (kind != SHARED_V4L2_USER_BACKING_PRIVATE &&
	    buffer->index >= client->hardware_count) {
		ret = client->ops->unbind(client->owner, buffer->index);
		if (ret) {
			shared_v4l2_user_queue_cancel_return(client->user_queue,
								 buffer->index);
			return delivery_fail(client, 0, ret);
		}
	}

	if (shared_v4l2_semantics_bounded(client->semantics)) {
		/* Do not publish a return or release its credit before backing release. */
		if (kind == SHARED_V4L2_USER_BACKING_PRIVATE) {
			ret = delivery_release_history(client, buffer->index);
			if (ret <= 0) {
				shared_v4l2_user_queue_cancel_return(client->user_queue,
					buffer->index);
				return delivery_fail(client, 0, ret < 0 ? ret : -EIO);
			}
		} else if (kind == SHARED_V4L2_USER_BACKING_HW) {
			client->ops->holder_put(client->owner, backing_idx);
		}
		if (kind != SHARED_V4L2_USER_BACKING_NONE) {
			ret = shared_v4l2_semantics_release(client->semantics,
				buffer->index);
			if (ret) {
				shared_v4l2_user_queue_cancel_return(client->user_queue,
					buffer->index);
				return delivery_fail(client, 0, ret);
			}
		}
		adapter_rec_user_return(V4L2_SHARED_EV_USER_RETURN, client->fd_id,
			client->pid, 0, backing_idx, delivery_backing_to_trace(kind),
			buffer->index, ktime_get_ns());
		client->ops->holder_note_qbuf(client->owner, buffer->index);
	} else {
		/* Preserve the original mode's callback and event ordering. */
		adapter_rec_user_return(V4L2_SHARED_EV_USER_RETURN, client->fd_id,
			client->pid, 0, backing_idx, delivery_backing_to_trace(kind),
			buffer->index, ktime_get_ns());
		client->ops->holder_note_qbuf(client->owner, buffer->index);
		if (kind == SHARED_V4L2_USER_BACKING_PRIVATE)
			client->ops->release_history_mapping(client->owner,
				buffer->index);
		else if (kind == SHARED_V4L2_USER_BACKING_HW)
			client->ops->holder_put(client->owner, backing_idx);
	}

	became_available = shared_v4l2_user_queue_finish_return(
		client->user_queue, client->buf_count, buffer->index);
	if (became_available)
		wake_up_all(client->waitq);
	spin_lock_irqsave(&client->user_queue->lock, flags);
	if (kind != SHARED_V4L2_USER_BACKING_NONE &&
	    client->stats->in_flight > 0)
		client->stats->in_flight--;
	spin_unlock_irqrestore(&client->user_queue->lock, flags);
	return 0;
}

int shared_v4l2_delivery_dqbuf(struct shared_v4l2_delivery_client *a,
			       struct v4l2_buffer *b)
{
	void *history_data = NULL;
	size_t history_size = 0;
	u32 head_seq = 0;
	u32 last_missed_seq = 0;
	u32 retry_reason = 0;
	u64 dq_request_id;
	u64 dq_return_ns = 0;
	u32 holder_control_seq = 0;
	int resident_idx = -1;
	int private_slot = -1;
	int skipped = 0;
	int ret;
	unsigned long flags;
	bool holder_control_pending = false;
	bool request_head_checked = false;
	bool request_head_active = false;
	u32 request_head_seq = 0;

	if (!b || !delivery_client_valid(a))
		return -EINVAL;
	dq_request_id = shared_v4l2_semantics_begin_request(a->semantics);

	for (;;) {
		ret = delivery_wait_ready(a, &head_seq, &retry_reason);
		if (ret) {
			if (retry_reason == V4L2_SHARED_DQ_RETRY_WAIT_EMPTY && skipped)
				retry_reason = V4L2_SHARED_DQ_RETRY_WAIT_EMPTY_AFTER_EXPIRY;
			delivery_retry_observe(a, retry_reason, ret, skipped,
					       dq_request_id);
			return ret;
		}

process_fifo:
		while (delivery_semantic_peek(a, &head_seq)) {
			bool force_holder_private = holder_control_pending &&
				head_seq == holder_control_seq;
			struct shared_v4l2_holder_lease_decision lease_decision;
			enum shared_v4l2_holder_control_action control_action;
			enum shared_v4l2_window_holder_result holder_result =
				SHARED_V4L2_WINDOW_HOLDER_NOT_RESIDENT;
			bool new_hw_pin = false;

			ret = shared_v4l2_semantics_error(a->semantics);
			if (ret) {
				return ret;
			}

			/*
			 * Classify the first FIFO head exposed to this
			 * DQBUF before any arm-specific lookup, skip, copy, or routing.
			 */
			if (!request_head_checked) {
				request_head_checked = true;
				if (!shared_v4l2_window_seq_resident(head_seq, NULL)) {
					request_head_active = true;
					request_head_seq = head_seq;
					adapter_rec_request_head(a->fd_id,
						a->pid,
						V4L2_SHARED_EV_REQUEST_HEAD_CONFIRM,
						head_seq);
				}
			}

			if (holder_control_pending && !force_holder_private)
				holder_control_pending = false;
			if (!force_holder_private &&
			    !a->fixed_private_copy) {
				holder_result = shared_v4l2_window_holder_get(head_seq,
								 &resident_idx,
								 &new_hw_pin);
			}
			if (!force_holder_private &&
			    holder_result != SHARED_V4L2_WINDOW_HOLDER_NOT_RESIDENT) {
				u32 fifo_before = 0;
				int user_idx;

				if (resident_idx < 0 ||
				    resident_idx >= shared_v4l2_window_count()) {
					return delivery_fail(a, head_seq, -EIO);
				}

				if (holder_result != SHARED_V4L2_WINDOW_HOLDER_OK) {
					ret = delivery_headroom_fallback(a, holder_result, resident_idx, head_seq);
					if (ret && ret != -EAGAIN) {
						if (shared_v4l2_semantics_bounded(a->semantics))
							return delivery_fail(a, head_seq, ret);
						delivery_retry_observe(a,
							V4L2_SHARED_DQ_RETRY_HEADROOM_NO_PRIVATE_SLOT,
							ret == -ENOSPC ? -EAGAIN : ret,
							skipped, dq_request_id);
						return ret == -ENOSPC ? -EAGAIN : ret;
					}
					a->ops->evict_to_target(a->owner);
					continue;
				}
				user_idx = delivery_user_buffer_claim(a, resident_idx,
							       false);
				if (user_idx < 0) {
					a->ops->holder_put(a->owner, resident_idx);
					delivery_retry_observe(a,
						V4L2_SHARED_DQ_RETRY_CLAIM_HW_NO_SLOT,
						user_idx, skipped, dq_request_id);
					return user_idx;
				}
				control_action = a->ops->holder_control_decide(a->owner,
					new_hw_pin, &lease_decision);
				if (control_action ==
				    SHARED_V4L2_HOLDER_CONTROL_SNAPSHOT) {
					ret = delivery_snapshot_held(a,
						resident_idx, head_seq);
					if (!ret) {
						a->ops->holder_put(a->owner, resident_idx);
						delivery_user_buffer_rollback(a, user_idx);
						holder_control_seq = head_seq;
						holder_control_pending = true;
						continue;
					}
					if (a->verbose ||
					    a->route_trace)
						pr_info("[shared_v4l2_sem] event=holder_private_failed fd_id=%d pid=%d comm=%s seq=%u hw_idx=%d error=%d action=zero_copy\n",
							a->fd_id, a->pid,
							a->comm, head_seq,
							resident_idx, ret);
				}
				/*
				 * A queued user index cannot gain a history mapping while
				 * claimed by this transition.  Avoid two per-fd locks in the
				 * normal hardware-only case; take the full release path when a
				 * previous private/shared-history DQ actually changed backing.
				 */
				if (READ_ONCE(a->history->private_slot[user_idx]) >= 0) {
					ret = delivery_release_history(a, user_idx);
					if (ret < 0) {
						a->ops->holder_put(a->owner, resident_idx);
						delivery_user_buffer_rollback(a, user_idx);
						return delivery_fail(a, head_seq, ret);
					}
				}
				ret = a->ops->remap_to_hw(a->owner, user_idx,
							  resident_idx);
				if (ret) {
					a->ops->unbind(a->owner, user_idx);
					a->ops->holder_put(a->owner, resident_idx);
					delivery_user_buffer_rollback(a, user_idx);
					delivery_retry_observe(a,
						V4L2_SHARED_DQ_RETRY_REMAP_HW_ERROR,
						ret, skipped, dq_request_id);
					return delivery_fail(a, head_seq, ret);
				}
				if (!shared_v4l2_window_get_held_delivery(
						resident_idx, head_seq, b)) {
					a->ops->unbind(a->owner, user_idx);
					a->ops->holder_put(a->owner, resident_idx);
					delivery_user_buffer_rollback(a, user_idx);
					delivery_retry_observe(a,
						V4L2_SHARED_DQ_RETRY_HELD_DELIVERY_CHANGED,
						-EAGAIN, skipped, dq_request_id);
					return -EAGAIN;
				}
				b->index = user_idx;
				if (user_idx >= a->hardware_count)
					b->m.offset = (a->shadow_pgoff_base +
							 user_idx) << PAGE_SHIFT;
				else if (user_idx != resident_idx)
					shared_v4l2_window_apply_offset(user_idx, b);
				if (shared_v4l2_semantics_bounded(a->semantics)) {
					ret = delivery_transfer(a, user_idx, head_seq,
						b->bytesused, SHARED_V4L2_SEMANTIC_ZERO,
						&fifo_before);
					if (ret) {
						a->ops->unbind(a->owner, user_idx);
						a->ops->holder_put(a->owner, resident_idx);
						delivery_user_buffer_rollback(a, user_idx);
						return ret;
					}
				}
				delivery_user_buffer_commit(a, user_idx,
							   SHARED_V4L2_USER_BACKING_HW,
							   resident_idx);
				if (!shared_v4l2_semantics_bounded(a->semantics))
					fifo_before = delivery_pop_account_zero(a, b->bytesused);
				if (request_head_active && request_head_seq == head_seq) {
					adapter_rec_request_head(a->fd_id, a->pid,
						V4L2_SHARED_EV_REQUEST_HEAD_DELIVER,
						head_seq);
					request_head_active = false;
				}
				spin_lock_irqsave(&a->user_queue->lock, flags);
				a->stats->in_flight++;
				if (a->stats->in_flight > a->stats->window_max_in_flight)
					a->stats->window_max_in_flight =
						a->stats->in_flight;
				spin_unlock_irqrestore(&a->user_queue->lock, flags);
				a->ops->history_observe_success(a->owner, 0, (u32)skipped);
				a->ops->history_control_after_dq(a->owner, b);
				a->ops->holder_note_dq(a->owner, b);

				dq_return_ns = ktime_get_ns();
				adapter_rec_dq_return(a->fd_id, a->pid,
					head_seq, resident_idx,
					V4L2_SHARED_BACKING_HW, b->index,
					b->bytesused, dq_return_ns);
				if (a->verbose ||
				    a->route_trace)
					pr_info("[shared_v4l2_sem] event=dq fd_id=%d pid=%d comm=%s request=%llu route=zero_copy ghost=%u returned=%u idx=%u slot=-1 fifo_before=%u skipped=%d bytesused=%u\n",
						a->fd_id, a->pid, a->comm,
						dq_request_id, head_seq, b->sequence,
						b->index, fifo_before, skipped,
						b->bytesused);
				return 0;
			}

			private_slot = shared_v4l2_history_lookup(a->history,
							  head_seq, b,
							  &history_data,
							  &history_size);
			if (private_slot >= 0) {
				u32 fifo_before = delivery_semantic_count(a);
				u32 history_used = force_holder_private ? 0 : 1;
				int user_idx;

				user_idx = delivery_user_buffer_claim(a, -1, true);
				if (user_idx < 0 ||
				    user_idx >= SHARED_V4L2_GHOST_MAX_ENTRIES) {
					delivery_retry_observe(a,
						V4L2_SHARED_DQ_RETRY_CLAIM_PRIVATE_NO_SLOT,
						user_idx < 0 ? user_idx : -EIO,
						skipped, dq_request_id);
					return user_idx < 0 ? user_idx : -EIO;
				}

				ret = delivery_release_history(a, user_idx);
				if (ret < 0) {
					delivery_user_buffer_rollback(a, user_idx);
					return delivery_fail(a, head_seq, ret);
				}
				ret = a->ops->remap_to_private(a->owner, user_idx,
							      history_data,
							      history_size);
				if (ret) {
					a->ops->unbind(a->owner, user_idx);
					delivery_user_buffer_rollback(a, user_idx);
					delivery_retry_observe(a,
						V4L2_SHARED_DQ_RETRY_REMAP_PRIVATE_ERROR,
						ret, skipped, dq_request_id);
					return delivery_fail(a, head_seq, ret);
				}
				ret = shared_v4l2_history_mark_mapped(a->history,
							      private_slot,
							      user_idx);
				if (ret) {
					a->ops->unbind(a->owner, user_idx);
					delivery_user_buffer_rollback(a, user_idx);
					return delivery_fail(a, head_seq, ret);
				}
				if (shared_v4l2_semantics_bounded(a->semantics)) {
					ret = delivery_transfer(a, user_idx, head_seq,
						b->bytesused, force_holder_private ?
						SHARED_V4L2_SEMANTIC_HOLDER : SHARED_V4L2_SEMANTIC_HISTORY,
						&fifo_before);
					if (ret) {
						delivery_release_history(a, user_idx);
						a->ops->unbind(a->owner, user_idx);
						delivery_user_buffer_rollback(a, user_idx);
						return ret;
					}
				}
				delivery_user_buffer_commit(a, user_idx,
					SHARED_V4L2_USER_BACKING_PRIVATE,
					private_slot);

				if (!shared_v4l2_semantics_bounded(a->semantics))
					shared_v4l2_semantics_account_delivery(a->semantics,
						force_holder_private ?
							SHARED_V4L2_SEMANTIC_HOLDER :
							SHARED_V4L2_SEMANTIC_HISTORY,
						b->bytesused);

				b->index = user_idx;
				b->length = history_size;
				if (user_idx >= a->hardware_count)
					b->m.offset =
						(a->shadow_pgoff_base +
						 user_idx) << PAGE_SHIFT;
				else
					shared_v4l2_window_apply_offset(user_idx, b);
				if (!shared_v4l2_semantics_bounded(a->semantics))
					delivery_pop(a, V4L2_SHARED_EV_HISTORY_DELIVER);
				if (request_head_active && request_head_seq == head_seq) {
					adapter_rec_request_head(a->fd_id, a->pid,
						V4L2_SHARED_EV_REQUEST_HEAD_DELIVER,
						head_seq);
					request_head_active = false;
				}
				a->ops->history_observe_success(a->owner, history_used, (u32)skipped);
				a->ops->history_control_after_dq(a->owner, b);

				spin_lock_irqsave(&a->user_queue->lock, flags);
				a->stats->in_flight++;
				if (a->stats->in_flight > a->stats->window_max_in_flight)
					a->stats->window_max_in_flight =
						a->stats->in_flight;
				spin_unlock_irqrestore(&a->user_queue->lock, flags);
				a->ops->holder_note_dq(a->owner, b);

				dq_return_ns = ktime_get_ns();
				adapter_rec_dq_return(a->fd_id, a->pid,
					head_seq, -1,
					force_holder_private ?
						V4L2_SHARED_BACKING_HOLDER :
						V4L2_SHARED_BACKING_HISTORY,
					b->index, b->bytesused, dq_return_ns);
				if (a->verbose ||
				    a->route_trace)
					pr_info("[shared_v4l2_sem] event=dq fd_id=%d pid=%d comm=%s request=%llu route=%s ghost=%u returned=%u idx=%u slot=%d fifo_before=%u skipped=%d bytesused=%u holder_control=%u\n",
						a->fd_id, a->pid, a->comm,
						dq_request_id,
						force_holder_private ? "holder_private" :
							"private_history",
						head_seq, b->sequence,
						b->index, private_slot, fifo_before,
						skipped, b->bytesused,
						force_holder_private);
				return 0;
			}
			if (force_holder_private) {
				holder_control_pending = false;
				continue;
			}
			/*
			 * Do not expire a head while the recycle worker is
			 * materializing its eviction-time safety backing.
			 */
			if (shared_v4l2_window_seq_eviction_in_progress(head_seq)) {
				cond_resched();
				continue;
			}
			if (shared_v4l2_semantics_bounded(a->semantics)) {
				/* Accepted history is never silently discarded in this mode. */
				return delivery_fail(a, head_seq, -EIO);
			}

			/*
			 * Ordered zero-copy fallback: the exact FIFO head is no
			 * longer resident and was not protected by PID-opened
			 * history coverage.  Drop it and try the next head.
			 */
			delivery_pop(a,
				V4L2_SHARED_EV_HISTORY_EXPIRE);
			if (request_head_active && request_head_seq == head_seq) {
				adapter_rec_request_head(a->fd_id, a->pid,
					V4L2_SHARED_EV_REQUEST_HEAD_EXPIRE,
					head_seq);
				request_head_active = false;
			}
			trace_v4l2_shared_frame(V4L2_SHARED_EV_DQ_SKIP,
				a->fd_id, a->pid, head_seq, -1,
				V4L2_SHARED_BACKING_NONE, V4L2_SHARED_COPY_NONE, 0,
				V4L2_SHARED_SKIP_EXPIRED, ktime_get_ns());
			last_missed_seq = head_seq;
			skipped++;
			if (a->verbose)
				pr_info("[shared_v4l2_sem] event=dq_skip fd_id=%d pid=%d comm=%s request=%llu ghost=%u skipped=%d\n",
					a->fd_id, a->pid, a->comm,
					dq_request_id, head_seq, skipped);
		}

		if (skipped > 0 &&
		    !a->fixed_private_copy) {
			u32 oldest_seq = 0;
			u32 newest_seq = 0;
			u32 admitted = 0;

			if (a->ops->resync_to_hw_window(a->owner, last_missed_seq, &oldest_seq,
					&newest_seq, &admitted)) {
				if (a->verbose)
					pr_info("[shared_v4l2_sem] event=dq_resync fd_id=%d pid=%d comm=%s request=%llu last_missed=%u hw_oldest=%u hw_newest=%u admitted=%u skipped=%d\n",
						a->fd_id, a->pid,
						a->comm, dq_request_id,
						last_missed_seq, oldest_seq,
						newest_seq, admitted, skipped);
				goto process_fifo;
			}
		}
	}
}
