// SPDX-License-Identifier: GPL-2.0
/*
 * Zombie process killer.
 *
 * Producer threads scan the process list for zombies owned by one user and
 * put them in a bounded buffer. Consumer threads take them out and kill each
 * zombie's parent, so the zombie is re-parented and reaped.
 *
 * Every task in the buffer holds a reference (get_task_struct) that the
 * consumer drops. The process list is only walked under rcu_read_lock();
 * candidates are collected first and queued after the RCU section, because
 * queueing may sleep. A zombie is queued at most once.
 */
#include <linux/cred.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uidgid.h>
#include <linux/wait.h>
#include <linux/xarray.h>

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Mrudula Eluri");
MODULE_DESCRIPTION("Kills the parents of a user's zombie processes with a producer-consumer buffer");

static int prod = 1;
static int cons;
static int size;
static int uid;

module_param(prod, int, 0444);
MODULE_PARM_DESC(prod, "Number of producer threads (at least 1)");
module_param(cons, int, 0444);
MODULE_PARM_DESC(cons, "Number of consumer threads (at least 1)");
module_param(size, int, 0444);
MODULE_PARM_DESC(size, "Number of slots in the buffer (at least 1)");
module_param(uid, int, 0444);
MODULE_PARM_DESC(uid, "User ID whose zombies are cleaned up");

/* Candidates collected per pass over the process list. */
#define SCAN_BATCH 256
#define SCAN_INTERVAL_MS 250

/* The bounded buffer. */
static struct task_struct **slots;
static int head, tail, count;
static DEFINE_SPINLOCK(buf_lock);
static DECLARE_WAIT_QUEUE_HEAD(not_full);
static DECLARE_WAIT_QUEUE_HEAD(not_empty);

/*
 * PIDs already queued, mapped to their task (with a reference). An entry
 * stays until the task has been released, so a zombie is never queued
 * twice. Producer i only handles PIDs with pid % prod == i.
 */
static DEFINE_XARRAY(queued);

static struct task_struct **producers;
static struct task_struct **consumers;

static bool target_task(struct task_struct *t)
{
	return from_kuid(&init_user_ns, task_uid(t)) == (uid_t)uid;
}

/* Wait for a free slot; returns false if the thread must stop instead. */
static bool buffer_put(struct task_struct *t)
{
	for (;;) {
		spin_lock(&buf_lock);
		if (count < size) {
			slots[tail] = t;
			tail = (tail + 1) % size;
			count++;
			spin_unlock(&buf_lock);
			wake_up(&not_empty);
			return true;
		}
		spin_unlock(&buf_lock);
		wait_event_interruptible(not_full, READ_ONCE(count) < size ||
					 kthread_should_stop());
		if (kthread_should_stop())
			return false;
	}
}

/* Wait for a task; returns NULL if the thread must stop instead. */
static struct task_struct *buffer_get(void)
{
	struct task_struct *t;

	for (;;) {
		spin_lock(&buf_lock);
		if (count > 0) {
			t = slots[head];
			slots[head] = NULL;
			head = (head + 1) % size;
			count--;
			spin_unlock(&buf_lock);
			wake_up(&not_full);
			return t;
		}
		spin_unlock(&buf_lock);
		wait_event_interruptible(not_empty, READ_ONCE(count) > 0 ||
					 kthread_should_stop());
		if (kthread_should_stop())
			return NULL;
	}
}

/* Forget queued tasks of this producer that have been reaped. */
static void prune_queued(long id)
{
	struct task_struct *t;
	unsigned long pid;

	xa_for_each(&queued, pid, t) {
		if (pid % prod != id || pid_alive(t))
			continue;
		xa_erase(&queued, pid);
		put_task_struct(t);
	}
}

/* Record @t as queued; returns false if it already is. */
static bool mark_queued(struct task_struct *t)
{
	unsigned long pid = task_pid_nr(t);
	struct task_struct *old;

	get_task_struct(t);
	old = xa_store(&queued, pid, t, GFP_KERNEL);
	if (xa_is_err(old)) {
		put_task_struct(t);
		return false;
	}
	if (old)
		put_task_struct(old); /* earlier task with a recycled PID */
	return true;
}

static int producer_fn(void *data)
{
	long id = (long)data;
	struct task_struct **batch;
	struct task_struct *p;
	int n, i;

	batch = kmalloc_array(SCAN_BATCH, sizeof(*batch), GFP_KERNEL);
	if (!batch) {
		/* The allocator has already logged the failure. */
		while (!kthread_should_stop())
			schedule_timeout_interruptible(HZ);
		return -ENOMEM;
	}

	while (!kthread_should_stop()) {
		prune_queued(id);

		n = 0;
		rcu_read_lock();
		for_each_process(p) {
			if (task_pid_nr(p) % prod != id)
				continue;
			if (!(READ_ONCE(p->exit_state) & EXIT_ZOMBIE))
				continue;
			if (!target_task(p) || xa_load(&queued, task_pid_nr(p)) == p)
				continue;
			get_task_struct(p);
			batch[n++] = p;
			if (n == SCAN_BATCH)
				break;
		}
		rcu_read_unlock();

		/* Outside the RCU section: queueing may sleep. */
		for (i = 0; i < n; i++) {
			p = batch[i];
			if (!mark_queued(p)) {
				put_task_struct(p);
				continue;
			}
			rcu_read_lock();
			pr_info("[Producer-%ld] has produced a zombie process with pid %d and parent pid %d\n",
				id + 1, task_pid_nr(p), task_ppid_nr(p));
			rcu_read_unlock();
			if (!buffer_put(p)) {
				/* Stopping: drop this and the remaining references. */
				for (; i < n; i++)
					put_task_struct(batch[i]);
				break;
			}
		}

		/* A full batch means there may be more: scan again at once. */
		if (n < SCAN_BATCH && !kthread_should_stop())
			schedule_timeout_interruptible(msecs_to_jiffies(SCAN_INTERVAL_MS));
	}
	kfree(batch);
	return 0;
}

/* Kill the parent of zombie @z, unless that parent must not be signalled. */
static void kill_parent(struct task_struct *z, long id)
{
	struct task_struct *parent;
	pid_t zpid, ppid;

	rcu_read_lock();
	if (!pid_alive(z) || !(READ_ONCE(z->exit_state) & EXIT_ZOMBIE)) {
		rcu_read_unlock();
		return;
	}
	parent = rcu_dereference(z->real_parent);
	/*
	 * Never signal init or a kernel thread, and only signal parents
	 * owned by the target user.
	 */
	if (is_global_init(parent) || task_tgid_nr(parent) == 1 ||
	    (parent->flags & PF_KTHREAD) || !target_task(parent)) {
		rcu_read_unlock();
		return;
	}
	get_task_struct(parent);
	zpid = task_pid_nr(z);
	ppid = task_pid_nr(parent);
	rcu_read_unlock();

	send_sig(SIGKILL, parent, 1);
	pr_info("[Consumer-%ld] has consumed a zombie process with pid %d and parent pid %d\n",
		id + 1, zpid, ppid);
	put_task_struct(parent);
}

static int consumer_fn(void *data)
{
	long id = (long)data;
	struct task_struct *z;

	while ((z = buffer_get())) {
		kill_parent(z, id);
		put_task_struct(z);
	}
	return 0;
}

static void stop_threads(struct task_struct **threads, int n)
{
	int i;

	for (i = 0; threads && i < n; i++)
		if (!IS_ERR_OR_NULL(threads[i]))
			kthread_stop(threads[i]);
}

static void release_all(void)
{
	struct task_struct *t;
	unsigned long pid;

	/* Tasks still in the buffer were never consumed. */
	while (count > 0) {
		put_task_struct(slots[head]);
		head = (head + 1) % size;
		count--;
	}
	xa_for_each(&queued, pid, t) {
		xa_erase(&queued, pid);
		put_task_struct(t);
	}
	xa_destroy(&queued);
	kfree(slots);
	kfree(producers);
	kfree(consumers);
}

static int __init zombie_killer_init(void)
{
	long i;
	int ret;

	if (prod < 1 || cons < 1 || size < 1 || uid < 0) {
		pr_err("zombie killer: need prod >= 1, cons >= 1, size >= 1 and uid >= 0 (got prod=%d cons=%d size=%d uid=%d)\n",
		       prod, cons, size, uid);
		return -EINVAL;
	}

	slots = kcalloc(size, sizeof(*slots), GFP_KERNEL);
	producers = kcalloc(prod, sizeof(*producers), GFP_KERNEL);
	consumers = kcalloc(cons, sizeof(*consumers), GFP_KERNEL);
	if (!slots || !producers || !consumers) {
		ret = -ENOMEM;
		goto fail;
	}

	for (i = 0; i < cons; i++) {
		consumers[i] = kthread_run(consumer_fn, (void *)i, "Consumer-%ld", i + 1);
		if (IS_ERR(consumers[i])) {
			ret = PTR_ERR(consumers[i]);
			goto fail;
		}
	}
	for (i = 0; i < prod; i++) {
		producers[i] = kthread_run(producer_fn, (void *)i, "Producer-%ld", i + 1);
		if (IS_ERR(producers[i])) {
			ret = PTR_ERR(producers[i]);
			goto fail;
		}
	}
	return 0;

fail:
	pr_err("zombie killer: initialisation failed: %d\n", ret);
	stop_threads(producers, prod);
	stop_threads(consumers, cons);
	release_all();
	return ret;
}

static void __exit zombie_killer_exit(void)
{
	/* Producers first, so nothing new is queued while consumers stop. */
	stop_threads(producers, prod);
	stop_threads(consumers, cons);
	release_all();
}

module_init(zombie_killer_init);
module_exit(zombie_killer_exit);
