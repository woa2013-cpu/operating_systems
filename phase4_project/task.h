/*
 * task.h
 * ----------------------------------------------------------------------------
 * The task: one client request waiting in, or running from, the scheduler's
 * queue (Phase 4). Shared by server.c (creates tasks and forwards their
 * output), scheduler.c (queues and schedules them) and runner.c (starts,
 * pauses, resumes and kills their processes).
 *
 * LIFE OF A TASK
 *   1. server.c receives a request, mallocs a task_t, fills it in (see the
 *      field comments) and creates its output pipe with
 *      pipe2(t->out_pipe, O_CLOEXEC).
 *   2. server.c calls scheduler_submit(t). The scheduler logs "created" and
 *      puts the task in the waiting queue.
 *   3. The scheduler picks it and calls runner_start(t) on its first turn,
 *      then runner_pause() / runner_resume() for program tasks, until it ends.
 *      It logs "started", "waiting", "running" and "ended".
 *   4. While this happens, the client's thread in server.c reads
 *      t->out_pipe[0] and sends every piece to the client as it arrives.
 *      read() returns 0 (EOF) once the task's process has exited.
 *   5. server.c calls scheduler_wait_done(t), sends the zero-length "finished"
 *      message, logs "<<< N bytes sent", closes t->out_pipe[0] and frees t.
 *
 * OWNERSHIP RULE
 *   server.c allocates and frees every task. The scheduler only uses a task
 *   between scheduler_submit() and the moment it marks it TASK_DONE (or until
 *   scheduler_cancel_client() returns), and never frees it.
 * ----------------------------------------------------------------------------
 */
#ifndef TASK_H
#define TASK_H

#include <pthread.h>
#include <sys/types.h>
#include "protocol.h"   // MAX_CMD_LEN

// Scheduling settings, kept in one place so the code and the report agree
#define QUANTUM_FIRST 3   // Seconds a program task may run on its first turn
#define QUANTUM_NEXT  7   // Seconds a program task may run on every later turn
#define DEFAULT_BURST 5   // Estimated seconds for programs whose run time is unknown

// The two kinds of requests the PDF describes. server.c decides which one a request is:
//   - PROGRAM: the first word starts with "./" or "/" (e.g. "./demo 12", "/bin/sleep 3") AND the
//     line is a single command with no pipe and no redirection. It is started directly with
//     execvp(), so it is exactly one process, which SIGSTOP/SIGCONT can pause and resume.
//   - SHELL: everything else ("ls -l", "pwd", "cat < a.txt | sort > b.txt", syntax errors, ...).
//     It runs through the Phase 1 engine (run_command_line), which prints its own errors.
typedef enum {
    TASK_SHELL,    // Ordinary or composed shell command: highest priority, never preempted
    TASK_PROGRAM   // Program such as "./demo 12": scheduled by SRJF + Round Robin, can be preempted
} task_type_t;

typedef enum {
    TASK_WAITING,  // In the queue (not started yet, or paused)
    TASK_RUNNING,  // Currently the one task using the CPU
    TASK_DONE      // Finished or cancelled; the scheduler no longer uses it
} task_state_t;

typedef struct task {
    // Filled in by server.c before scheduler_submit()
    int client_id;           // Client number, shown as [5] / (5) in the logs
    int client_fd;           // Socket of the client that sent the request
    task_type_t type;        // TASK_SHELL or TASK_PROGRAM
    char cmd[MAX_CMD_LEN];   // The full command line, e.g. "./demo 12" or "ls | wc -l"
    int burst;               // Estimated total seconds: N for "./demo N", DEFAULT_BURST for
                             // other programs, -1 for shell commands (shown as "(-1)")
    int out_pipe[2];         // Output pipe: [0] is read by server.c, [1] becomes the
                             // process's stdout and stderr (created with pipe2 + O_CLOEXEC).
                             // Whoever closes out_pipe[1] (runner_start, or the scheduler when
                             // it cancels a task that never started) sets it to -1.

    // Set and updated by scheduler.c (server.c sets them to 0 before submitting)
    int id;                  // Task ID used in the execution summary
    int remaining;           // Estimated seconds left (starts equal to burst)
    int turns;               // Turns already given: 0 means the next turn uses QUANTUM_FIRST
    task_state_t state;      // Current state
    int cancelled;           // Set by scheduler_cancel_client() when its client leaves
    struct task *next;       // Next task in the waiting queue

    // Set by runner.c
    pid_t pid;               // Process running this task, 0 if not started yet
} task_t;

// All server log lines are printed while holding this mutex, so lines from different
// threads never mix. Defined in server.c, also used by scheduler.c.
extern pthread_mutex_t log_mutex;

#endif /* TASK_H */
