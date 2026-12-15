/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef PIE_FRAME_QUEUE_H
#define PIE_FRAME_QUEUE_H

#include <stdbool.h>
#include <stddef.h>

struct pie_frame;
struct pie_frame_queue {
	struct pie_frame *current, *pending, *proposed;
};

enum pie_frame_path { PIE_FRAME_WAIT, PIE_FRAME_DIRECT, PIE_FRAME_COMPOSE };

static inline enum pie_frame_path
pie_frame_choose(const struct pie_frame_queue *queue, bool candidate, bool unavailable)
{
	if (queue->pending || (candidate && unavailable))
		return PIE_FRAME_WAIT;
	return candidate ? PIE_FRAME_DIRECT : PIE_FRAME_COMPOSE;
}

static inline bool
pie_frame_submit(struct pie_frame_queue *queue, struct pie_frame *frame)
{
	if (!frame || queue->pending)
		return false;
	queue->pending = frame;
	if (queue->proposed == frame)
		queue->proposed = NULL;
	return true;
}

static inline struct pie_frame *
pie_frame_present(struct pie_frame_queue *queue)
{
	struct pie_frame *previous = queue->current;
	if (!queue->pending)
		return NULL;
	queue->current = queue->pending;
	queue->pending = NULL;
	return previous;
}

static inline struct pie_frame_queue
pie_frame_take(struct pie_frame_queue *queue)
{
	struct pie_frame_queue previous = *queue;
	*queue = (struct pie_frame_queue){0};
	return previous;
}

#endif
