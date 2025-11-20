// SPDX-License-Identifier: GPL-2.0
#include <pthread.h>
#include <stdlib.h>

#include <linux/kernel.h>
#include <linux/rcupdate.h>

struct rcu_state {
	pthread_mutex_t lock;
	pthread_cond_t cond;
	struct rcu_head *pending;
	struct rcu_head *tail;
	unsigned long readers;
};

static struct rcu_state rcu_state = {
	.lock = PTHREAD_MUTEX_INITIALIZER,
	.cond = PTHREAD_COND_INITIALIZER,
	.pending = NULL,
	.tail = NULL,
	.readers = 0,
};

static void rcu_process_callbacks_locked(void)
{
	while (!rcu_state.readers && rcu_state.pending) {
		struct rcu_head *head = rcu_state.pending;
		rcu_callback_t func = head->func;

		rcu_state.pending = head->next;
		if (!rcu_state.pending)
			rcu_state.tail = NULL;

		head->next = NULL;

		pthread_mutex_unlock(&rcu_state.lock);
		if (func)
			func(head);
		pthread_mutex_lock(&rcu_state.lock);
	}
}

void rcu_read_lock(void)
{
	pthread_mutex_lock(&rcu_state.lock);
	rcu_state.readers++;
	pthread_mutex_unlock(&rcu_state.lock);
}

void rcu_read_unlock(void)
{
	pthread_mutex_lock(&rcu_state.lock);
	if (rcu_state.readers == 0) {
		pthread_mutex_unlock(&rcu_state.lock);
		return;
	}

	rcu_state.readers--;
	if (!rcu_state.readers) {
		pthread_cond_broadcast(&rcu_state.cond);
		rcu_process_callbacks_locked();
	}
	pthread_mutex_unlock(&rcu_state.lock);
}

void call_rcu(struct rcu_head *head, rcu_callback_t func)
{
	if (!head)
		return;

	head->func = func;
	head->next = NULL;

	pthread_mutex_lock(&rcu_state.lock);

	if (rcu_state.tail)
		rcu_state.tail->next = head;
	else
		rcu_state.pending = head;

	rcu_state.tail = head;
	rcu_process_callbacks_locked();

	pthread_mutex_unlock(&rcu_state.lock);
}

void synchronize_rcu(void)
{
	pthread_mutex_lock(&rcu_state.lock);
	while (rcu_state.readers)
		pthread_cond_wait(&rcu_state.cond, &rcu_state.lock);
	rcu_process_callbacks_locked();
	pthread_mutex_unlock(&rcu_state.lock);
}

void rcu_barrier(void)
{
	synchronize_rcu();
}
