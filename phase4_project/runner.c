#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include "runner.h"
#include "pipeline.h"   // run_command_line(): the Phase 1 engine, used for shell tasks
#include "parser.h"     // parse_line(): splits a program task's arguments (quotes included)


// Sends a signal to the task's whole process group (the negative PID means "the group").
// runner_start() makes every task the leader of its own group, so for a shell task this also
// reaches every process of its pipeline, e.g. all three processes of "ls | sort | wc".
// If the group does not exist (setpgid failed, very rare), signal the single process instead.
static void signal_task(task_t *t, int sig){
    if (t->pid <= 0){
        return; // Not started, nothing to signal
    }
    if (kill(-t->pid, sig) == -1){
        kill(t->pid, sig);
    }
}


// Runs in the child created by runner_start(): connects the standard streams, then becomes the
// task's program or runs its shell line. Never returns.
static void run_child(task_t *t){
    // Own process group: the scheduler can then pause or kill this task and all of its children
    // with one signal, without touching the server or other tasks
    setpgid(0, 0);

    // stdout AND stderr go into the task's pipe, which the client's thread in server.c reads
    if (dup2(t->out_pipe[1], STDOUT_FILENO) == -1 || dup2(t->out_pipe[1], STDERR_FILENO) == -1){
        _exit(1);
    }

    // Commands must not read from the server's keyboard: /dev/null gives them EOF right away
    int devnull = open("/dev/null", O_RDONLY);
    if (devnull != -1){
        dup2(devnull, STDIN_FILENO);
        close(devnull);
    }

    // Close every other descriptor inherited from the server: the listening socket, all client
    // sockets and the pipes of other tasks. Program tasks lose them at execvp() anyway (they are
    // close-on-exec), but a shell task does not exec at this level, and if it kept another task's
    // pipe open, that task's reader could not see EOF until this command ended.
    long max_fd = sysconf(_SC_OPEN_MAX);
    if (max_fd < 0 || max_fd > 4096){
        max_fd = 4096; // Unknown or huge limit: the server never has this many open
    }
    for (int fd = STDERR_FILENO + 1; fd < max_fd; fd++){
        close(fd);
    }

    if (t->type == TASK_SHELL){
        // The Phase 1 engine changes the string it parses, so give it a copy of the line
        char line[MAX_CMD_LEN];
        strncpy(line, t->cmd, sizeof(line) - 1);
        line[sizeof(line) - 1] = '\0';

        // run_command_line() returns 1 when a command was not found (127 = bash's convention)
        int result = run_command_line(line);
        fflush(NULL);
        _exit(result == 1 ? 127 : 0);
    }

    // Program task: split the line into arguments with the Phase 1 parser, so quoted arguments
    // such as ./demo "two words" work the same way as in the shell. server.c only classifies a
    // line as a program if it parses as one command with no redirection, so this cannot fail;
    // the check is kept so a wrong classification is reported instead of crashing.
    Command cmds[MAX_CMDS];
    char words[MAX_CMD_LEN];
    if (parse_line(t->cmd, cmds, words) != 1 || cmds[0].num_args == 0){
        fprintf(stderr, "Invalid program command: %s\n", t->cmd);
        _exit(1);
    }

    // Replace this child with the program. It keeps the same PID, so the scheduler's
    // SIGSTOP/SIGCONT/SIGKILL reach the program itself.
    execvp(cmds[0].args[0], cmds[0].args);

    // execvp() only returns if it failed
    if (errno == ENOENT){
        fprintf(stderr, "Command not found: %s\n", cmds[0].args[0]);
        _exit(127);
    }
    perror(cmds[0].args[0]); // e.g. "Permission denied" for a file that is not executable
    _exit(126);
}


// Starts the task's process. See runner.h.
int runner_start(task_t *t){
    pid_t pid = fork();

    if (pid == -1){
        // Tell the client why, through the same pipe the output would have used
        char msg[160];
        int len = snprintf(msg, sizeof(msg), "Server error: could not start the task: %s\n", strerror(errno));
        if (write(t->out_pipe[1], msg, (size_t)len) == -1){
            // Nothing more can be done: the reader still gets EOF when the pipe is closed below
        }
        close(t->out_pipe[1]);
        t->out_pipe[1] = -1;
        return -1;
    }

    if (pid == 0){
        run_child(t); // Never returns
    }

    // Parent (the scheduler thread). Also set the child's group from here: whichever of the two
    // setpgid() calls runs first wins, so the group exists before any signal is sent to it.
    setpgid(pid, pid);
    t->pid = pid;

    // Only the child writes to the pipe. Once the server's copy is closed, the reader gets EOF
    // exactly when the task's process (and every process it started) has exited.
    close(t->out_pipe[1]);
    t->out_pipe[1] = -1;
    return 0;
}


// Pauses the task: SIGSTOP cannot be caught or ignored, and the process keeps its whole state.
void runner_pause(task_t *t){
    signal_task(t, SIGSTOP);
}

// Resumes the task from the exact point where it was stopped (not from the beginning).
void runner_resume(task_t *t){
    signal_task(t, SIGCONT);
}

// Kills the task, even while it is paused (SIGKILL also ends stopped processes). Does not wait:
// the scheduler thread collects it with runner_is_done() / runner_wait().
void runner_kill(task_t *t){
    signal_task(t, SIGKILL);
}


// Non-blocking check: has the task's process exited? See runner.h.
int runner_is_done(task_t *t){
    if (t->pid <= 0){
        return 1; // Never started (or start failed), so there is nothing to wait for
    }

    int status;
    pid_t r = waitpid(t->pid, &status, WNOHANG); // WNOHANG: return 0 right away if still running

    if (r == t->pid){
        return 1; // Exited and collected, so no zombie is left
    }
    if (r == -1 && errno == ECHILD){
        return 1; // Already collected: treat it as finished instead of waiting forever
    }
    return 0; // Still running or paused (waitpid does not report stopped children without WUNTRACED)
}

// Blocks until the task's process exits.
void runner_wait(task_t *t){
    if (t->pid <= 0){
        return;
    }
    int status;
    while (waitpid(t->pid, &status, 0) == -1 && errno == EINTR){
        // Interrupted by a signal before the child changed state: wait again
    }
}
