// demo.c - test program for the scheduler (Phase 4)
//
// Usage: ./demo N
// Simulates N seconds of work: it prints "Demo i/N" for i = 0, 1, ..., N, one line per second,
// like the screenshots in the Phase 4 PDF. The first line appears immediately and the last one
// after N seconds, so the run takes N seconds, which is the burst time the server gives it.
//
// When the scheduler pauses it (SIGSTOP) and later resumes it (SIGCONT), it continues from the
// line where it stopped: the loop variable is simply kept in the paused process's memory.

#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <unistd.h>

int main(int argc, char *argv[]){
    if (argc != 2){
        fprintf(stderr, "Usage: %s N\n", argv[0]);
        return 1;
    }

    // strtol instead of atoi so that "abc", "5x" or a negative number are rejected
    char *end;
    errno = 0;
    long n = strtol(argv[1], &end, 10);
    if (errno != 0 || *end != '\0' || end == argv[1] || n <= 0 || n > 100000){
        fprintf(stderr, "Invalid N: %s (must be a positive whole number)\n", argv[1]);
        return 1;
    }

    for (long i = 0; i <= n; i++){
        if (i > 0){
            sleep(1); // One second of simulated work between two lines
        }

        printf("Demo %ld/%ld\n", i, n);

        // stdout is a pipe here (the server captures it), and pipes are fully buffered: without
        // this flush, all the lines would arrive together at the end instead of once per second
        fflush(stdout);
    }

    return 0;
}
