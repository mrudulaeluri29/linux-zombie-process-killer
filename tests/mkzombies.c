// SPDX-License-Identifier: GPL-2.0
/*
 * Zombie factory and reaping timer for the zombie-killer module tests.
 *
 * Usage: mkzombies [-r] <count> <uid> <timeout seconds> <load command>
 *
 * With -r the parents stay root and only the zombies run as <uid>; a correct
 * module must then leave them alone, because it only signals parents owned
 * by the target user.
 *
 *  1. Becomes a child subreaper, so orphans are re-parented to it.
 *  2. Starts <count> parent processes running as <uid>. Each parent forks
 *     one child that exits immediately, then sleeps forever without ever
 *     calling wait(): the child stays a zombie.
 *  3. Waits until every child is a zombie, then runs <load command> (for
 *     example "insmod producer_consumer.ko uid=1500 ...") and starts the clock.
 *  4. When the module kills a zombie's parent, the zombie is re-parented to
 *     this process, which reaps it. Stops when every zombie has been reaped
 *     or the timeout expires.
 *
 * Prints "zombies=<n> reaped=<n> elapsed_ms=<ms>" and exits 0 only if every
 * zombie was reaped. Parents that are still alive at the end are killed.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static double now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static int is_zombie(pid_t pid)
{
	char path[64], buf[256], *p;
	FILE *f;
	size_t n;

	snprintf(path, sizeof(path), "/proc/%d/stat", pid);
	f = fopen(path, "r");
	if (!f)
		return 0;
	n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = '\0';
	p = strrchr(buf, ')');
	return p && p[1] == ' ' && p[2] == 'Z';
}

static int find(const pid_t *v, int n, pid_t pid)
{
	int i;

	for (i = 0; i < n; i++)
		if (v[i] == pid)
			return i;
	return -1;
}

int main(int argc, char **argv)
{
	int count, timeout, i, pfd[2], reaped = 0, ready, root_parents = 0;
	pid_t *parents, *zombies, loader, w;
	uid_t uid;
	double t0, t1, deadline;

	if (argc > 1 && !strcmp(argv[1], "-r")) {
		root_parents = 1;
		argv++;
		argc--;
	}
	if (argc != 5) {
		fprintf(stderr, "usage: %s [-r] <count> <uid> <timeout s> <load command>\n",
			argv[0]);
		return 2;
	}
	count = atoi(argv[1]);
	uid = (uid_t)atoi(argv[2]);
	timeout = atoi(argv[3]);
	parents = calloc(count, sizeof(*parents));
	zombies = calloc(count, sizeof(*zombies));
	if (count <= 0 || !uid || !parents || !zombies) {
		fprintf(stderr, "bad arguments\n");
		return 2;
	}
	if (prctl(PR_SET_CHILD_SUBREAPER, 1) || pipe(pfd)) {
		perror("setup");
		return 2;
	}

	for (i = 0; i < count; i++) {
		parents[i] = fork();
		if (parents[i] < 0) {
			perror("fork");
			return 2;
		}
		if (parents[i] == 0) {
			pid_t child;

			close(pfd[0]);
			if (!root_parents && (setgid(uid) || setuid(uid)))
				_exit(3);
			child = fork();
			if (child == 0) {
				if (root_parents && (setgid(uid) || setuid(uid)))
					_exit(3);
				_exit(0);
			}
			if (write(pfd[1], &child, sizeof(child)) != sizeof(child))
				_exit(4);
			for (;;)
				pause(); /* never waits for the child */
		}
	}
	close(pfd[1]);
	for (i = 0; i < count; i++)
		if (read(pfd[0], &zombies[i], sizeof(zombies[i])) !=
		    sizeof(zombies[i])) {
			fprintf(stderr, "lost a parent before it reported\n");
			return 2;
		}

	for (ready = 0; ready < count;) {
		for (ready = 0, i = 0; i < count; i++)
			ready += is_zombie(zombies[i]);
		if (ready < count)
			usleep(1000);
	}
	printf("# %d zombies owned by uid %u are ready\n", count, uid);
	fflush(stdout);

	t0 = now_ms();
	loader = fork();
	if (loader == 0) {
		execl("/bin/sh", "sh", "-c", argv[4], (char *)NULL);
		_exit(127);
	}

	deadline = t0 + timeout * 1e3;
	t1 = t0;
	while (reaped < count && now_ms() < deadline) {
		int st;

		w = waitpid(-1, &st, WNOHANG);
		if (w > 0) {
			if (w == loader && (!WIFEXITED(st) || WEXITSTATUS(st))) {
				fprintf(stderr, "load command failed\n");
				break;
			}
			if (find(zombies, count, w) >= 0) {
				reaped++;
				t1 = now_ms();
			}
			continue;
		}
		usleep(200);
	}

	printf("zombies=%d reaped=%d elapsed_ms=%.1f\n", count, reaped, t1 - t0);

	/* Clean up: kill parents still alive and reap everything left. */
	for (i = 0; i < count; i++)
		kill(parents[i], SIGKILL);
	while ((w = waitpid(-1, NULL, 0)) > 0 || errno == EINTR)
		;
	return reaped == count ? 0 : 1;
}
