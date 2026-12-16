// Real, compiler-linked glibc startup, TLS and exec replacement. Child images
// are passed as ordinary paths, not represented or special-cased by the emulator.
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/wait.h>
#include <unistd.h>

static _Thread_local int tls = 9;

static void *worker(void *unused) {
    (void)unused;
    if (tls != 9) return (void *)1;
    tls = 12;
    return NULL;
}

static int check_tls(void) {
    pthread_t thread;
    void *result = NULL;
    return !pthread_create(&thread, NULL, worker, NULL) &&
           !pthread_join(thread, &result) && !result && tls == 9;
}

static int replace(const char *path, const char *mode, const char *arg,
                   const char *tail, int guest_ld) {
    char *argv[] = {(char *)path, (char *)mode, (char *)arg, (char *)tail, NULL};
    char *dynamic_env[] = {"MARKER=dynamic", NULL};
    char *static_env[] = {"MARKER=static", NULL};
    execve(path, argv, guest_ld ? dynamic_env : static_env);
    perror("execve");
    return 2;
}

int main(int argc, char **argv) {
    if (argc < 3 || !check_tls()) return 1;
    const int guest_ld = getauxval(AT_BASE) != 0;
    if (!strcmp(argv[1], "verify")) {
        const char *mark = getenv("MARKER");
        if (!mark || strcmp(mark, argv[2]) || guest_ld != (strcmp(mark, "dynamic") == 0) ||
            getenv("UNRELATED") || (guest_ld && !getauxval(AT_EXECFN)))
            return 3;
        printf("verified %s image and TLS\n", mark);
        return 0;
    }
    if (!strcmp(argv[1], "loop")) {
        if (!guest_ld) return 4;
        unsigned n = (unsigned)strtoul(argv[2], NULL, 10);
        if (n) {
            char next[24];
            snprintf(next, sizeof(next), "%u", n - 1);
            return replace(argv[0], n == 1 ? "verify" : "loop",
                           n == 1 ? "dynamic" : next, NULL, 1);
        }
    }
    if (!strcmp(argv[1], "fork") && argc == 4) {
        int dynamic_child = strcmp(argv[3], "dynamic") == 0;
        pid_t pid = fork();
        if (!pid) _exit(replace(argv[2], "verify", argv[3], NULL, dynamic_child));
        int status = 0;
        if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) || tls != 9)
            return 5;
        puts("verified fork parent");
        return 0;
    }
    if (!strcmp(argv[1], "roundtrip") && argc == 4 && guest_ld)
        return replace(argv[2], "back", argv[3], NULL, 0);
    if (!strcmp(argv[1], "back") && !guest_ld)
        return replace(argv[2], "verify", "dynamic", NULL, 1);
    if (!strcmp(argv[1], "missing")) {
        char *args[] = {argv[2], NULL};
        execve(argv[2], args, NULL);
        if (errno != ENOENT || !check_tls()) return 6;
        puts("missing interpreter returned ENOENT to the original caller");
        return 0;
    }
    return 7;
}
