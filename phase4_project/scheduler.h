// The scheduler is a single thread that simulates one CPU and decides
// which task runs, following the combined algorithm
#ifndef SCHEDULER_H
#define SCHEDULER_H

#include "task.h"

// Starts the scheduler thread. Called once by main() in server.c before accepting clients.
void scheduler_start(void);

// Adds a task to the waiting queue: gives it a task ID, sets remaining = burst, logs
// "created" and wakes the scheduler (which may preempt the running task).
void scheduler_submit(task_t *t);

// Blocks the caller until the task is TASK_DONE (finished or cancelled).
void scheduler_wait_done(task_t *t);

// The client left: removes all of its waiting tasks from the queue, kills its running or
// paused programs (runner_kill), closes t->out_pipe[1] of tasks that never started (so
// their readers get EOF), and marks them all TASK_DONE.
// When this returns, the scheduler no longer uses any task of that client.
void scheduler_cancel_client(int client_id);

#endif /* SCHEDULER_H */
