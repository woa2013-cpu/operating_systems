#define _GNU_SOURCE // Needed for accept4() and pipe2(), which are Linux extensions

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>       // O_CLOEXEC for pipe2()
#include <poll.h>        // poll(): wait for the task's output OR the client leaving
#include <unistd.h>
#include <pthread.h>     // pthread_create, pthread_detach, pthread_mutex_*
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "protocol.h"
#include "task.h"
#include "scheduler.h"


// Everything a client thread needs to know about its client. pthread_create() can only pass ONE
// pointer to the new thread, so all of it is bundled in this struct. main() allocates one per client
// and the thread frees it when the client's session ends.
typedef struct {
    int fd;  // Connected socket for this client (returned by accept4)
    int id;  // Client number, shown as [N] in the server's log and as (N) in the scheduler's log
} client_info_t;


// All threads (client threads, the scheduler thread and main) print to the SAME stdout. Every
// log line is printed while holding this mutex, so lines from different threads never mix.
// Not static: scheduler.c uses it too (declared extern in task.h).
pthread_mutex_t log_mutex = PTHREAD_MUTEX_INITIALIZER;


// The most output one task may send to its client. A shell command never gets preempted, so a
// command with endless output such as "yes" would otherwise keep the single CPU forever.
// When a task reaches this limit it is stopped and the client is told why.
#define MAX_TASK_OUTPUT MAX_MSG_SIZE


// Prints one log line while holding log_mutex (printf-style arguments)
#define LOG(...) do { \
    pthread_mutex_lock(&log_mutex); \
    printf(__VA_ARGS__); \
    pthread_mutex_unlock(&log_mutex); \
} while (0)


// Returns 1 if the command is "exit", 0 in other cases
// Only the first word is checked (spaces around it are ignored)
static int is_exit_command(const char *cmd){
    char first_word[MAX_CMD_LEN];

    // sscanf with %s skips leading spaces and copies the first word, %1023s so no overflow
    if (sscanf(cmd, "%1023s", first_word) != 1){
        return 0; // The command was empty or only spaces
    }

    return strcmp(first_word, EXIT_COMMAND) == 0;
}


// Decides whether a request is a program task or a shell task (the rule is written in task.h)
// and fills in t->type and t->burst.
//   - A program is a single command whose first word starts with "./" or "/" and that has no
//     pipe or redirection: it can then be started directly with execvp() as ONE process, which
//     the scheduler can pause and resume.
//   - "./demo N" with a valid N gets burst N (it runs N seconds). Other programs have an unknown
//     run time and get DEFAULT_BURST, as the PDF allows.
//   - Everything else is a shell task with burst -1, shown as "(-1)" in the log.
// The check for '|', '<' and '>' is done on the raw text on purpose (instead of calling the
// Phase 1 parser): the parser prints syntax errors, and those must go to the client, which
// happens when the line runs as a shell task. A '|' inside quotes therefore also makes a line a
// shell task; it still runs correctly, it just cannot be preempted.
static void classify_request(task_t *t){
    char first[MAX_CMD_LEN], second[MAX_CMD_LEN], third[MAX_CMD_LEN];
    int words = sscanf(t->cmd, "%1023s %1023s %1023s", first, second, third);

    int starts_like_program = words >= 1 && (strncmp(first, "./", 2) == 0 || first[0] == '/');
    int has_operator = strpbrk(t->cmd, "|<>") != NULL;

    if (!starts_like_program || has_operator){
        t->type = TASK_SHELL;
        t->burst = -1;
        return;
    }

    t->type = TASK_PROGRAM;
    t->burst = DEFAULT_BURST;

    // Is it the demo program with exactly one argument? Compare the program's file name
    // (the part after the last '/'), so both "./demo 12" and "/home/user/demo 12" count.
    const char *name = strrchr(first, '/');
    name = (name != NULL) ? name + 1 : first;

    if (strcmp(name, "demo") == 0 && words == 2){
        char *end;
        long n = strtol(second, &end, 10);
        if (*end == '\0' && n > 0 && n <= 100000){
            t->burst = (int)n; // ./demo N works for exactly N seconds
        }
    }
}


// Waits for the task's output and forwards each piece to the client as soon as it arrives, so
// the client sees "Demo 0/12", "Demo 1/12", ... one per second instead of all at the end.
// At the same time it watches the client's socket: if the client leaves while its task is
// still waiting in the queue (or paused), the task must be cancelled right away, not when it
// finally runs. poll() lets one thread wait for whichever of the two happens first.
// Sets *bytes_sent to the number of output bytes sent and *limit_reached to 1 if the task was
// stopped for producing more than MAX_TASK_OUTPUT bytes.
// Returns 0 when the task's output ended (EOF), -1 if the client is gone.
static int stream_task_output(int client_fd, task_t *t, size_t *bytes_sent, int *limit_reached){
    char buf[4096];
    int watch_client = 1; // Set to 0 if the client sends data while its task runs (see below)

    *bytes_sent = 0;
    *limit_reached = 0;

    while (1){
        struct pollfd fds[2];
        fds[0].fd = t->out_pipe[0]; // The task's output
        fds[0].events = POLLIN;
        fds[1].fd = client_fd;      // The client: readable here means it left (or sent data)
        fds[1].events = POLLIN;

        // -1: no timeout, sleep until one of the two descriptors has something to report
        if (poll(fds, watch_client ? 2 : 1, -1) == -1){
            if (errno == EINTR){
                continue; // Interrupted by a signal, nothing happened: wait again
            }
            return 0; // Unexpected poll failure: stop forwarding, the task still ends normally
        }

        // Something happened on the client's socket
        if (watch_client && (fds[1].revents & (POLLIN | POLLHUP | POLLERR))){
            // Peek without removing anything: 0 bytes means the client closed the connection
            char c;
            ssize_t n = recv(client_fd, &c, 1, MSG_PEEK | MSG_DONTWAIT);
            if (n == 0 || (n == -1 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)){
                return -1; // The client disconnected (or the connection broke)
            }
            // Real data: the client sent its next command early (our client never does this).
            // It stays in the socket and is read after this task. Stop watching the socket until
            // then, or poll() would keep reporting the same data in a busy loop.
            if (n > 0){
                watch_client = 0;
            }
        }

        // The task's process wrote something, or closed its end of the pipe
        if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)){
            ssize_t n = read(t->out_pipe[0], buf, sizeof(buf));

            if (n == 0){
                return 0; // EOF: the task's process, and every process it started, has exited
            }
            if (n == -1){
                if (errno == EINTR){
                    continue;
                }
                return 0; // Read error: treat it like the end of the output
            }

            // Send this piece to the client right away
            if (send_msg(client_fd, buf, (uint32_t)n) == -1){
                return -1; // The client is gone (EPIPE / ECONNRESET)
            }
            *bytes_sent += (size_t)n;

            // Too much output (e.g. "yes"): stop the task so it does not keep the CPU forever
            if (*bytes_sent >= MAX_TASK_OUTPUT){
                *limit_reached = 1;
                return 0;
            }
        }
    }
}


// Runs one command for one client: creates its task, gives it to the scheduler, forwards its
// output and finally sends the zero-length "finished" message.
// Returns 0 if the client can send its next command, -1 if the client is gone.
static int handle_request(client_info_t *info, const char *cmd){
    // calloc: every field starts at 0 / NULL, which is what scheduler_submit() expects for the
    // fields the scheduler fills in (id, remaining, turns, state, cancelled, next, pid)
    task_t *t = calloc(1, sizeof(task_t));
    if (t == NULL){
        const char *msg = "Server error: out of memory.\n";
        if (send_msg(info->fd, msg, (uint32_t)strlen(msg)) == -1 || send_msg(info->fd, NULL, 0) == -1){
            return -1;
        }
        return 0;
    }

    t->client_id = info->id;
    t->client_fd = info->fd;
    strncpy(t->cmd, cmd, sizeof(t->cmd) - 1); // cmd is shorter than MAX_CMD_LEN (checked by the caller)
    t->state = TASK_WAITING;
    classify_request(t);

    // The pipe that carries the task's output from its process to this thread.
    // O_CLOEXEC is set atomically when the pipe is created: another thread could fork at any
    // moment, and every program it then execs drops these descriptors automatically.
    if (pipe2(t->out_pipe, O_CLOEXEC) == -1){
        char msg[160];
        snprintf(msg, sizeof(msg), "Server error: could not create a pipe: %s\n", strerror(errno));
        free(t);
        if (send_msg(info->fd, msg, (uint32_t)strlen(msg)) == -1 || send_msg(info->fd, NULL, 0) == -1){
            return -1;
        }
        return 0;
    }

    // From here on the scheduler owns the task until it marks it TASK_DONE (see task.h).
    // It logs "created", then "started", "waiting", "running" and "ended" as it goes.
    scheduler_submit(t);

    size_t bytes_sent;
    int limit_reached;
    int status = stream_task_output(info->fd, t, &bytes_sent, &limit_reached);

    if (status == -1){
        // The client left: remove or kill its task. When this returns the scheduler no longer
        // uses the task, so it can be freed.
        scheduler_cancel_client(info->id);
        close(t->out_pipe[0]);
        free(t);
        return -1;
    }

    if (limit_reached){
        // Stop only this task: the client is still connected and may send more commands
        scheduler_cancel_client(info->id);
    }

    LOG("[%d]<<< %zu bytes sent\n", info->id, bytes_sent);

    // EOF arrived, so the process has exited; wait until the scheduler has also finished with
    // the task (logged "ended" and updated its queue) before freeing it
    scheduler_wait_done(t);
    close(t->out_pipe[0]);
    free(t);

    if (limit_reached){
        const char *msg = "\n[Output limit reached: the command was stopped.]\n";
        if (send_msg(info->fd, msg, (uint32_t)strlen(msg)) == -1){
            return -1;
        }
    }

    // Zero-length message: "your command has finished", the client shows its prompt again
    if (send_msg(info->fd, NULL, 0) == -1){
        return -1;
    }
    return 0;
}


// Creates the server's listening socket on the given port
static int create_server_socket(int port){
    // Create a TCP socket (SOCK_STREAM) that uses IPv4 addresses (AF_INET).
    int server_fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (server_fd == -1){
        perror("socket");
        return -1;
    }

    // Allows the port to be reused right away when the server is restarted
    int opt = 1;
    if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) == -1){
        perror("setsockopt");
        close(server_fd);
        return -1;
    }

    // Fill in the address the server listens on
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));            // Start with every field set to 0
    addr.sin_family = AF_INET;                 // IPv4 address
    addr.sin_addr.s_addr = htonl(INADDR_ANY);  // Accept connections on any of this machine's addresses
    addr.sin_port = htons(port);               // Port number, converted to network byte order

    // Attach the socket to that address and port
    if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) == -1){
        perror("bind");
        close(server_fd);
        return -1;
    }

    // Start listening. SOMAXCONN (the system maximum) is the size of the queue of clients that
    // have connected but not been accept()ed yet, so several clients can connect at once.
    if (listen(server_fd, SOMAXCONN) == -1){
        perror("listen");
        close(server_fd);
        return -1;
    }

    return server_fd;
}


// Thread function: serves ONE client from connection until exit/disconnect.
// Each command becomes a task in the scheduler's queue; this thread then waits for that task's
// output and forwards it. Only one command per client is in the queue at a time, because the
// client waits for the "finished" message before it sends its next command.
static void *client_thread(void *arg){
    client_info_t *info = (client_info_t *)arg;  // pthread passes the argument as void *

    while (1){
        char *cmd = NULL;     // Will point to the received command (malloc'd by recv_msg)
        uint32_t cmd_len = 0; // Will hold the command's length in bytes

        // Wait for the next command. Only this thread waits here: the other threads, and the
        // scheduler, keep working at the same time.
        int result = recv_msg(info->fd, &cmd, &cmd_len);

        // 0: the client closed the connection (CTRL C); -1: the connection broke
        if (result <= 0){
            break;
        }

        // Reject commands longer than a client is allowed to send (MAX_CMD_LEN - 1 characters).
        // Our client never sends one, but a different program could. Reply and keep serving.
        if (cmd_len >= MAX_CMD_LEN){
            LOG("[%d]>>> (command of %u bytes rejected: longer than %d)\n", info->id, cmd_len, MAX_CMD_LEN - 1);
            const char *msg = "Command too long.\n";
            int send_result = send_msg(info->fd, msg, (uint32_t)strlen(msg));
            if (send_result != -1){
                send_result = send_msg(info->fd, NULL, 0); // "finished"
            }
            free(cmd);
            if (send_result == -1){
                break;
            }
            continue;
        }

        LOG("[%d]>>> %s\n", info->id, cmd);

        // "exit" ends THIS client's session; the server keeps serving everyone else
        if (is_exit_command(cmd)){
            free(cmd);
            break;
        }

        int status = handle_request(info, cmd);
        free(cmd); // recv_msg allocated it

        if (status == -1){
            break; // The client is gone; its task has already been cancelled
        }
    }

    close(info->fd); // Close the connection to this client only
    LOG("[%d]<<< client disconnected\n", info->id);

    free(info); // main() allocated it for this thread, and nothing else uses it any more
    return NULL;
}


int main(int argc, char *argv[]){
    int port = DEFAULT_PORT; // Use the default port defined unless the user gives one

    // The server accepts at most one argument: ./server [port]
    if (argc > 2){
        fprintf(stderr, "Usage: %s [port]\n", argv[0]);
        return 1;
    }

    // If a port was given, convert it from text to a number and check it is valid
    if (argc == 2){
        port = atoi(argv[1]);
        if (port <= 0 || port > 65535){
            fprintf(stderr, "Invalid port: %s\n", argv[1]);
            return 1;
        }
    }

    // Make stdout unbuffered. The scheduler forks task processes, and fork() copies stdout's
    // buffer into the child. If another thread were in the middle of printing a log line at that
    // moment, the half-line could be flushed by the child into a task's output and reach a
    // client. With no buffer, there is never anything to copy.
    setvbuf(stdout, NULL, _IONBF, 0);

    // Create the listening socket; stop if anything in the setup failed
    int server_fd = create_server_socket(port);
    if (server_fd == -1){
        return 1;
    }

    printf("------------------------\n");
    printf("| Hello, Server Started |\n");
    printf("------------------------\n");

    // The scheduler thread runs for the whole life of the server, choosing which task uses the CPU
    scheduler_start();

    int client_count = 0; // Number of clients accepted so far, used to number them 1, 2, ...

    // Accept clients forever. Each client gets its own thread, and the main thread goes straight
    // back to accept() so that new clients can connect while others are being served.
    // The server runs until it is stopped with CTRL C.
    while (1){
        // Wait until a client connects; accept4 returns a NEW socket that is used only for this client
        int client_fd = accept4(server_fd, NULL, NULL, SOCK_CLOEXEC);
        if (client_fd == -1){
            int accept_error = errno; // Saved: the calls below may change errno
            if (accept_error != EINTR){
                pthread_mutex_lock(&log_mutex);
                fprintf(stderr, "[ERROR] accept: %s\n", strerror(accept_error));
                pthread_mutex_unlock(&log_mutex);
            }

            // Out of file descriptors or memory (too many clients at once): retrying right away
            // would fail again immediately, in a loop that floods the log and uses 100% CPU.
            // Wait a second so that clients can leave and free resources.
            if (accept_error == EMFILE || accept_error == ENFILE || accept_error == ENOBUFS || accept_error == ENOMEM){
                sleep(1);
            }
            continue;
        }

        // Bundle everything the thread needs into one struct (pthread_create passes one pointer)
        client_info_t *info = malloc(sizeof(client_info_t));
        if (info == NULL){
            close(client_fd); // Cannot serve this client without memory, so drop the connection
            continue;
        }

        // Only the main thread changes client_count, so it needs no lock
        client_count++;
        info->fd = client_fd;
        info->id = client_count;

        // Printed before the thread starts, so it always appears before that client's own logs
        LOG("[%d]<<< client connected\n", info->id);

        // Start a new thread that runs client_thread(info)
        pthread_t tid;
        int rc = pthread_create(&tid, NULL, client_thread, info);
        if (rc != 0){
            // pthread functions return the error number instead of setting errno
            pthread_mutex_lock(&log_mutex);
            fprintf(stderr, "[ERROR] Could not create a thread for client %d: %s\n", info->id, strerror(rc));
            pthread_mutex_unlock(&log_mutex);
            close(client_fd);
            free(info);
            continue;
        }

        // Nobody waits for (joins) client threads, so detach it: its resources are released
        // automatically when it returns. Without this, every finished client would leak a thread.
        pthread_detach(tid);
    }

    // Not reached: the loop above only ends when the server is killed
    close(server_fd);
    return 0;
}
