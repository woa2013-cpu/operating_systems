#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <pthread.h>
#include "scheduler.h"
#include "runner.h"

// Shared scheduler state: every variable is only read or changed while holding sched_mutex
static pthread_mutex_t sched_mutex = PTHREAD_MUTEX_INITIALIZER;

// Signalled when the scheduler thread should wake up: a task was added, or a task was cancelled
static pthread_cond_t sched_cond = PTHREAD_COND_INITIALIZER;

// Signalled every time a task becomes TASK_DONE, for scheduler_wait_done and scheduler_cancel_client
static pthread_cond_t done_cond = PTHREAD_COND_INITIALIZER;

// The scheduler's waiting queue is a linked list of tasks, in arrival order
static task_t *queue_head = NULL;
static task_t *queue_tail = NULL;
static task_t *running = NULL;
static int next_task_id = 1;      
static int last_program_id = 0; // ID of the last program task that had a turn (0 = none yet)
static int preempt_requested = 0;  

static char summary[8192];
static struct timespec batch_start; // When the first task of the current batch started

// Logging
// Prints one scheduler log line, the task's remaining time in brackets
static void log_event(const task_t *t, const char *event){
    // The mutex is held by the caller, so the log line is printed without other threads in between
    pthread_mutex_lock(&log_mutex);
    printf("(%d)--- %s (%d)\n", t->client_id, event, t->remaining);
    pthread_mutex_unlock(&log_mutex);
}

// Milliseconds between two clock readings
static long ms_between(const struct timespec *a, const struct timespec *b){
    return (b->tv_sec - a->tv_sec) * 1000L + (b->tv_nsec - a->tv_nsec) / 1000000L;
}

// Seconds since the current batch of tasks started, rounded to the nearest second
static int elapsed(void){
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    return (int)((ms_between(&batch_start, &now) + 500) / 1000);
}

static void summary_turn_start(const task_t *t){
    size_t used = strlen(summary);
    // If this is the first task of a new batch, add the elapsed time at which it started
    if (used == 0){
        clock_gettime(CLOCK_REALTIME, &batch_start); // A new batch starts: the clock starts at 0
        used += snprintf(summary + used, sizeof(summary) - used, "(0)");
    }
    // Add the task's ID to the summary
    if (used < sizeof(summary)){
        snprintf(summary + used, sizeof(summary) - used, "-P%d-", t->id);
    }
}

// Adds the elapsed time at which the current turn ended
static void summary_turn_end(void){
    size_t used = strlen(summary);
    if (used < sizeof(summary)){
        snprintf(summary + used, sizeof(summary) - used, "(%d)", elapsed());
    }
}

// Prints the summary once all submitted tasks have completed, then clears it for the next batch
static void print_summary(void){
    if (summary[0] == '\0'){
        return; // Nothing ran since the last summary
    }
    pthread_mutex_lock(&log_mutex);
    printf("%s\n", summary);
    pthread_mutex_unlock(&log_mutex);
    summary[0] = '\0';
}


// Adds a task at the end of the queue (arrival order)
static void queue_push(task_t *t){
    t->next = NULL;
    if (queue_tail == NULL){
        queue_head = t;
    }
    else{
        queue_tail->next = t;
    }
    queue_tail = t;
}

// Takes a task out of the queue, wherever it is
static void queue_remove(task_t *t){
    task_t *prev = NULL;
    task_t *cur = queue_head;

    // Find the task in the queue
    while (cur != NULL && cur != t){
        prev = cur;
        cur = cur->next;
    }

    // If the task is not in the queue, do nothing
    if (cur == NULL){ return;}

    // If it was the first task in the queue
    if (prev == NULL){ queue_head = cur->next;}

    // If it was in the middle or at the end of the queue
    else{ prev->next = cur->next;}

    // It was the last task in the queue
    if (queue_tail == cur){ queue_tail = prev;}

    cur->next = NULL;
}

// Picks the next task to run, or NULL if none is ready. The queue is not changed
static task_t *pick_next(void){
    // If a shell task is waiting, it runs next (shell tasks are never preempted)
    for (task_t *t = queue_head; t != NULL; t = t->next){
        if (t->type == TASK_SHELL){
            return t;
        }
    }

    // No shell task is waiting, so every task in the queue is a program
    int programs = 0;
    // Count how many program tasks are waiting, so the one that just ran is skipped if preempted
    for (task_t *t = queue_head; t != NULL; t = t->next){
        programs++;
    }

    // The program with the shortest remaining time
    task_t *best = NULL;
    for (task_t *t = queue_head; t != NULL; t = t->next){
        if (programs > 1 && t->id == last_program_id){
            continue; // It just had a turn and another program is ready
        }
        if (best == NULL || t->remaining < best->remaining){
            best = t; // Strictly smaller; on a tie the longer-waiting task is kept
        }
    }
    return best;
}

// Marks a task as finished or cancelled so scheduler never touches and client thread frees it
static void mark_done(task_t *t){
    t->state = TASK_DONE;
    if (running == t){
        running = NULL;
    }
    pthread_cond_broadcast(&done_cond);
}


// Starts a task by creating a new process for it, returns 0 on success, -1 on failure
static int start_task(task_t *t){
    if (runner_start(t) == 0){
        return 0;
    }

    const char *msg = "Server error: the task could not be started.\n";
    if (write(t->out_pipe[1], msg, strlen(msg)) == -1){
        // Nothing more can be done: the client still gets the "finished" message
    }
    close(t->out_pipe[1]); // The client thread's read() now ends with EOF
    log_event(t, "ended");
    mark_done(t);
    return -1;
}

// Runs a shell task until it finishes or is cancelled, called with sched_mutex held
static void run_shell_task(task_t *t){
    log_event(t, "started");
    if (start_task(t) == -1){
        return;
    }

    pthread_mutex_unlock(&sched_mutex);
    runner_wait(t); // Blocks until the command finishes (or is killed by a cancel)
    pthread_mutex_lock(&sched_mutex);

    log_event(t, t->cancelled ? "cancelled" : "ended");
    mark_done(t);
}

// Runs a program task for one turn, called with sched_mutex held
static long run_for(task_t *t, long max_ms){
    struct timespec start, deadline, now;
    clock_gettime(CLOCK_REALTIME, &start);
    deadline = start;
    deadline.tv_sec += max_ms / 1000;
    deadline.tv_nsec += (max_ms % 1000) * 1000000L;
    // If the nanoseconds overflow, add one second and subtract 1 billion nanoseconds
    if (deadline.tv_nsec >= 1000000000L){
        deadline.tv_sec++;
        deadline.tv_nsec -= 1000000000L;
    }

    // Wait until the program finishes, is cancelled, or the deadline passes (preemption)
    while (!t->cancelled && !preempt_requested){
        if (pthread_cond_timedwait(&sched_cond, &sched_mutex, &deadline) != 0){
            break;
        }
    }

    clock_gettime(CLOCK_REALTIME, &now);
    return ms_between(&start, &now);
}

// Checks whether a program task has finished, called with sched_mutex held
static int program_finished(task_t *t){
    if (runner_is_done(t)){ // Already finished
        return 1;
    }
    if (t->remaining > 0){ // Still has time left, so it is still running
        return 0;
    }

    pthread_mutex_unlock(&sched_mutex);
    int done = 0;
    // Wait a short time for the program to finish, in case it is still running but has no time
    for (int i = 0; i < 10 && !done; i++){
        usleep(50000); // 50 ms
        done = runner_is_done(t);
    }
    pthread_mutex_lock(&sched_mutex);

    if (!done){
        t->remaining = 1; // Ran longer than estimated; keep it going
    }
    return done;
}

// Runs a program task for one turn, called with sched_mutex held
static void run_program_turn(task_t *t){
    // Start it the first time, or continue it from where it was paused
    if (t->pid == 0){
        log_event(t, "started");
        if (start_task(t) == -1){
            summary_turn_end();
            return;
        }
    }
    else{ // It was paused so resume 
        log_event(t, "running");
        runner_resume(t);
    }

    long quantum_ms = ((t->turns == 0) ? QUANTUM_FIRST : QUANTUM_NEXT) * 1000L;
    long turn_ms = 0; // Time this program has run during this turn, in ms
    int remaining_at_start = t->remaining; // Remaining time when this turn began

    while (1){
        // Run in steps of at most one second, so the program's progress is checked every second
        long step = quantum_ms - turn_ms;
        if (step > 1000){
            step = 1000;
        }
        long ms = run_for(t, step);

        // The client disconnected so programmed is stopped for good
        if (t->cancelled){
            runner_kill(t);
            runner_wait(t); // Collecting so no zombie is left
            summary_turn_end();
            log_event(t, "cancelled");
            mark_done(t);
            return;
        }

        // Count the time this program has run in this turn and update its remaining time
        turn_ms += ms;
        // Round to the nearest second so the remaining time is always an integer
        int used_s = (int)((turn_ms + 500) / 1000);
        t->remaining = (remaining_at_start > used_s) ? remaining_at_start - used_s : 0;

        // Finished: the program has exited
        if (program_finished(t)){
            t->remaining = 0;
            summary_turn_end();
            log_event(t, "ended");
            mark_done(t);
            return;
        }

        // Quantum used up, or a new task should run now: pause and go back to the queue
        if (turn_ms >= quantum_ms || preempt_requested){
            runner_pause(t);
            t->turns++; // A first turn cut short still counts, so the next turn uses QUANTUM_NEXT
            t->state = TASK_WAITING;
            running = NULL;
            summary_turn_end();
            log_event(t, "waiting");
            queue_push(t);
            return;
        }
    }
}

// Scheduler thread: runs forever, picking tasks from the queue and running them
static void *scheduler_thread(void *arg){
    (void)arg; 

    pthread_mutex_lock(&sched_mutex);
    while (1){
        // Nothing to run: print the summary of the finished batch, then sleep until a task arrives
        while (queue_head == NULL){
            print_summary();
            pthread_cond_wait(&sched_cond, &sched_mutex);
        }
        // Pick the next task to run, remove it from the queue
        task_t *t = pick_next();
        queue_remove(t);
        running = t;
        t->state = TASK_RUNNING;
        preempt_requested = 0;

        if (t->type == TASK_SHELL){
            run_shell_task(t);
        }
        else{
            last_program_id = t->id;
            summary_turn_start(t);
            run_program_turn(t);
        }
    }
    return NULL; 
}

// Starts the scheduler thread, which runs until the server exits
void scheduler_start(void){
    pthread_t tid;
    int rc = pthread_create(&tid, NULL, scheduler_thread, NULL);
    if (rc != 0){
        fprintf(stderr, "Could not start the scheduler thread: %s\n", strerror(rc));
        return;
    }
    pthread_detach(tid); // It runs for as long as the server runs
}

// Submits a task to the scheduler, which will run it when its turn comes
void scheduler_submit(task_t *t){
    pthread_mutex_lock(&sched_mutex);

    t->id = next_task_id++;
    t->remaining = t->burst;
    t->turns = 0;
    t->state = TASK_WAITING;
    t->cancelled = 0;
    t->pid = 0;
    queue_push(t);
    log_event(t, "created");

   // If a program is running, check if it should be preempted by this new task
   if (running != NULL && running->type == TASK_PROGRAM){
        if (t->type == TASK_SHELL || t->burst < running->remaining){
            preempt_requested = 1;
        }
    }

    pthread_cond_signal(&sched_cond); // Wake the scheduler if it is waiting for work
    pthread_mutex_unlock(&sched_mutex);
}

// Waits until a task is finished or cancelled, called by the client thread
void scheduler_wait_done(task_t *t){
    pthread_mutex_lock(&sched_mutex);
    while (t->state != TASK_DONE){
        pthread_cond_wait(&done_cond, &sched_mutex);
    }
    pthread_mutex_unlock(&sched_mutex);
}

// Cancels all tasks of a client, called by the client thread when it disconnects
void scheduler_cancel_client(int client_id){
    pthread_mutex_lock(&sched_mutex);

    task_t *t = queue_head;
    while (t != NULL){
        task_t *next = t->next; // Saved now, because queue_remove() clears t->next
        if (t->client_id == client_id){
            queue_remove(t);
            if (t->pid != 0){
                runner_kill(t); // Paused program: kill it (SIGKILL also ends a stopped process)
                runner_wait(t); // Collect it, so no zombie is left
            }
            else{
                close(t->out_pipe[1]); // Never started: close the pipe so its reader gets EOF
            }
            log_event(t, "cancelled");
            t->state = TASK_DONE;
        }
        t = next;
    }
    pthread_cond_broadcast(&done_cond);

    // If the currently running task belongs to this client, cancel it too
    task_t *r = running;
    if (r != NULL && r->client_id == client_id){
        r->cancelled = 1;
        if (r->type == TASK_SHELL && r->pid > 0){
            runner_kill(r); // Kills the command's whole process group, so runner_wait() returns
        }
        // If it is a program, the scheduler thread will notice the cancelled flag and stop it
        pthread_cond_broadcast(&sched_cond);
        while (r->state != TASK_DONE){
            pthread_cond_wait(&done_cond, &sched_mutex);
        }
    }

    pthread_mutex_unlock(&sched_mutex);
}