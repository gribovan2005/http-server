#ifndef WORKER_H
#define WORKER_H

#include <signal.h>
#include <sys/types.h>

int shared_init(int nworkers);
void shared_reset(int id);
int shared_load(int id);
int shared_total(void);
int shared_owner(void);
void shared_set_pid(int id, pid_t pid);
void shared_pass_owner(int except);
int worker_run(int id, int lfd, const sigset_t *waitmask);

#endif
