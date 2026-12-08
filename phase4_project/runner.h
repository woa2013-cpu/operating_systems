/*
 * runner.h
 * ----------------------------------------------------------------------------
 * Controls the process behind a task (Phase 4). The scheduler decides WHEN a
 * task runs; these functions do the actual work with fork(), exec, signals and
 * waitpid(). Pausing uses SIGSTOP and resuming uses SIGCONT, so a program
 * continues from the point where it stopped instead of restarting.
 *
 * OWNERSHIP: implemented in runner.c. Called only by scheduler.c.
 * ----------------------------------------------------------------------------
 */
#ifndef RUNNER_H
#define RUNNER_H

#include "task.h"

// Starts the task's process with fork(). In the child: it becomes the leader of its own
// process group, stdout and stderr go to t->out_pipe[1], stdin comes from /dev/null, every
// other inherited descriptor is closed, then a shell task runs its line with
// run_command_line() and a program task is started with execvp().
// In the parent: sets t->pid and closes t->out_pipe[1] (only the child writes to it).
// Returns 0 on success, -1 if the process could not be started (an error message has then
// been written to t->out_pipe[1], which is closed, so the reader still gets EOF).
//
// Pause, resume and kill signal the whole process group, so a shell task's pipeline
// ("ls | sort | wc") is stopped or killed together, not just its first process.
int runner_start(task_t *t);

// Pauses the running process (SIGSTOP). It keeps its state and does not use the CPU.
void runner_pause(task_t *t);

// Continues a paused process from where it stopped (SIGCONT).
void runner_resume(task_t *t);

// Sends SIGKILL to the process (works on a paused process too). It does NOT wait for it:
// the process is collected later by the scheduler thread with runner_is_done() or
// runner_wait(). Used when a client disconnects.
void runner_kill(task_t *t);

// Checks without waiting whether the process has exited (waitpid with WNOHANG).
// Returns 1 if it has exited (and was collected), 0 if it is still running or paused.
// RULE: only the scheduler thread calls runner_is_done() and runner_wait(). If two threads
// waited for the same process, one of them would fail, and a scheduler waiting for a
// process that was already collected elsewhere would wait forever.
int runner_is_done(task_t *t);

// Waits until the process exits. Used for shell tasks, which always run to completion.
// Same rule: scheduler thread only.
void runner_wait(task_t *t);

#endif /* RUNNER_H */
