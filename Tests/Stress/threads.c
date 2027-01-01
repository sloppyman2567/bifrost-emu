// threads: many threads at once. Nothing here has one right order, so each step checks itself: every count adds up, no
// wake or signal is lost, nobody else's memory changes, and the step ends (the runner stops one that hangs).
#define _GNU_SOURCE
#include "stress.h"
#include <fcntl.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { MOST = 12 };
static int threads, rounds;
static _Atomic int failures;
#define HOLDS(x) do { if (!(x) && !atomic_fetch_add(&failures, 1)) say(" FAILED line %d: %s (errno %d)", __LINE__, #x, errno); } while (0)

static void run(void *(*work)(void *)) {
    pthread_t id[MOST];
    for (long i = 0; i < threads; ++i) NEED(!pthread_create(&id[i], NULL, work, (void *)i));
    for (int i = 0; i < threads; ++i) pthread_join(id[i], NULL);
}
static uint32_t mix(uint32_t x) { x ^= x << 13; x ^= x >> 17; return x ^ (x << 5); }

// One counter behind a mutex of each type; the recursive one is taken twice, the error-checking one refuses that.
static pthread_mutex_t mutex;
static int mutex_type;
static long counter;
static void *count_locked(void *arg) {
    for (int i = 0; i < rounds; ++i) {
        if (i % 7 == 3) while (pthread_mutex_trylock(&mutex)) sched_yield(); else HOLDS(!pthread_mutex_lock(&mutex));
        if (mutex_type == PTHREAD_MUTEX_RECURSIVE) HOLDS(!pthread_mutex_lock(&mutex));
        if (mutex_type == PTHREAD_MUTEX_ERRORCHECK) HOLDS(pthread_mutex_lock(&mutex) == EDEADLK);
        const long was = counter;
        if (i % 64 == (long)arg) sched_yield();
        counter = was + 1;
        if (mutex_type == PTHREAD_MUTEX_RECURSIVE) HOLDS(!pthread_mutex_unlock(&mutex));
        HOLDS(!pthread_mutex_unlock(&mutex));
    }
    return NULL;
}
static void mutexes(void) {
    static const int types[] = {PTHREAD_MUTEX_NORMAL, PTHREAD_MUTEX_RECURSIVE, PTHREAD_MUTEX_ERRORCHECK};
    pthread_mutexattr_t attribute;
    mutex_type = types[pick(3)];
    pthread_mutexattr_init(&attribute);
    pthread_mutexattr_settype(&attribute, mutex_type);
    if (chance(40)) pthread_mutexattr_setpshared(&attribute, PTHREAD_PROCESS_SHARED);
    pthread_mutex_init(&mutex, &attribute);
    counter = 0;
    run(count_locked);
    HOLDS(counter == (long)threads * rounds);
    pthread_mutex_destroy(&mutex);
}

// A short queue: half the threads put numbers in, half take them out, and the sums must match.
static pthread_mutex_t queue_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t not_empty = PTHREAD_COND_INITIALIZER, not_full = PTHREAD_COND_INITIALIZER;
static int queue[5], queued, first;
static _Atomic long put_sum, got_sum;
static void *move_numbers(void *arg) {
    for (int i = 0; i < rounds; ++i) {
        pthread_mutex_lock(&queue_lock);
        if ((long)arg % 2) {
            while (queued == (int)COUNT(queue)) pthread_cond_wait(&not_full, &queue_lock);
            queue[(first + queued++) % (int)COUNT(queue)] = i + 1;
            atomic_fetch_add(&put_sum, i + 1);
            pthread_cond_signal(&not_empty);
        } else {
            while (!queued) pthread_cond_wait(&not_empty, &queue_lock);
            atomic_fetch_add(&got_sum, queue[first]);
            first = (first + 1) % (int)COUNT(queue);
            --queued;
            if (i % 2) pthread_cond_signal(&not_full); else pthread_cond_broadcast(&not_full);
        }
        pthread_mutex_unlock(&queue_lock);
    }
    return NULL;
}
static void conditions(void) {
    threads &= ~1;
    put_sum = got_sum = 0;
    run(move_numbers);
    HOLDS(put_sum == got_sum && !queued && put_sum == (long)threads / 2 * rounds * (rounds + 1) / 2);
}

// Readers never see half a write, and a barrier lets nobody through early.
static pthread_rwlock_t table_lock = PTHREAD_RWLOCK_INITIALIZER;
static pthread_barrier_t barrier;
static long table[8];
static _Atomic int arrived;
static void *read_and_write(void *arg) {
    for (int i = 0; i < rounds; ++i) {
        if (((long)arg + i) % 5 == 0) {
            pthread_rwlock_wrlock(&table_lock);
            for (size_t k = 0; k < COUNT(table); ++k) ++table[k];
            pthread_rwlock_unlock(&table_lock);
        } else {
            pthread_rwlock_rdlock(&table_lock);
            for (size_t k = 1; k < COUNT(table); ++k) HOLDS(table[k] == table[0]);
            pthread_rwlock_unlock(&table_lock);
        }
        if (i % 50 == 0) {
            atomic_fetch_add(&arrived, 1);
            pthread_barrier_wait(&barrier);
            HOLDS(atomic_load(&arrived) % threads == 0);
            pthread_barrier_wait(&barrier);
        }
    }
    return NULL;
}
static void readers(void) {
    arrived = 0;
    pthread_barrier_init(&barrier, NULL, (unsigned)threads);
    run(read_and_write);
    pthread_barrier_destroy(&barrier);
}

// Every queued real-time signal reaches the thread it was sent to, while that thread computes, sleeps and maps memory.
static _Atomic int received[MOST], ready_count;
static _Atomic int ids[MOST];
static __thread int me;
static _Atomic int sending;
static void on_signal(int signal, siginfo_t *info, void *context) {
    (void)signal; (void)context;
    if (info->si_value.sival_int != me) atomic_fetch_add(&failures, 1);
    atomic_fetch_add(&received[me], 1);
}
static void *take_signals(void *arg) {
    me = (int)(long)arg;
    atomic_store(&ids[me], (int)syscall(SYS_gettid));
    atomic_fetch_add(&ready_count, 1);
    uint32_t value = (uint32_t)me + 1;
    for (int i = 0; atomic_load(&sending) || atomic_load(&received[me]) < rounds; ++i) {
        for (int k = 0; k < 200; ++k) value = mix(value);
        if (i % 3 == 0) { const struct timespec nap = {0, 20000}; nanosleep(&nap, NULL); }
        if (i % 5 == 0) { void *p = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); HOLDS(p != MAP_FAILED); *(char *)p = 1; munmap(p, 8192); }
    }
    return (void *)(uintptr_t)(value & 1);
}
static void signalled(void) {
    struct sigaction action = {.sa_sigaction = on_signal, .sa_flags = SA_SIGINFO | SA_RESTART};
    sigaction(43, &action, NULL);
    if (rounds > 300) rounds = 300;
    pthread_t id[MOST];
    ready_count = 0; sending = 1;
    for (long i = 0; i < threads; ++i) { received[i] = 0; NEED(!pthread_create(&id[i], NULL, take_signals, (void *)i)); }
    while (atomic_load(&ready_count) < threads) sched_yield();
    for (int i = 0; i < rounds; ++i)
        for (int k = 0; k < threads; ++k) {
            siginfo_t info;
            memset(&info, 0, sizeof(info));
            info.si_signo = 43; info.si_code = SI_QUEUE; info.si_value.sival_int = k;
            while (syscall(SYS_rt_tgsigqueueinfo, getpid(), ids[k], 43, &info)) { HOLDS(errno == EAGAIN); sched_yield(); }
        }
    atomic_store(&sending, 0);
    for (int i = 0; i < threads; ++i) { pthread_join(id[i], NULL); HOLDS(received[i] == rounds); }
}

// Threads that start and end all the time, each with its own variables and a destructor for its key.
static pthread_key_t key;
static _Atomic int destroyed;
static __thread long own[16] = {1, 2, 3};
static void destroy(void *value) { if (*(int *)value == 77) atomic_fetch_add(&destroyed, 1); free(value); }
static void *short_life(void *arg) {
    HOLDS(own[0] == 1 && own[2] == 3 && own[15] == 0);
    own[0] = own[15] = (long)arg;
    int *value = malloc(sizeof(int));
    *value = 77;
    pthread_setspecific(key, value);
    sched_yield();
    HOLDS(own[15] == (long)arg);
    return arg;
}
static void *start_threads(void *arg) {
    for (int i = 0; i < rounds / 20 + 1; ++i) {
        pthread_t id;
        void *result = NULL;
        HOLDS(!pthread_create(&id, NULL, short_life, (void *)((long)arg * 1000 + i + 5)));
        HOLDS(!pthread_join(id, &result) && result == (void *)((long)arg * 1000 + i + 5));
    }
    return NULL;
}
static void churn(void) {
    destroyed = 0;
    NEED(!pthread_key_create(&key, destroy));
    run(start_threads);
    HOLDS(destroyed == threads * (rounds / 20 + 1));
    pthread_key_delete(key);
}

// Each thread maps, fills, protects, moves and unmaps memory of its own; a stale page or a neighbour's shows up.
static void *map_memory(void *arg) {
    uint32_t value = (uint32_t)(long)arg * 7919 + 1;
    for (int i = 0; i < rounds / 4 + 1; ++i) {
        value = mix(value);
        const size_t size = (1 + value % 20) * 4096;
        uint32_t *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        HOLDS(p != MAP_FAILED);
        if (p == MAP_FAILED) return NULL;
        for (size_t k = 0; k < size / 4; k += 64) { HOLDS(p[k] == 0); p[k] = value + (uint32_t)k; }
        if (value & 256) HOLDS(!mprotect(p, size, PROT_READ));
        size_t now = size;
        if (value & 512) {
            uint32_t *moved = mremap(p, size, size * 2, MREMAP_MAYMOVE);
            HOLDS(moved != MAP_FAILED);
            if (moved != MAP_FAILED) { p = moved; now = size * 2; }
        }
        if (value & 1024) sched_yield();
        for (size_t k = 0; k < size / 4; k += 64) HOLDS(p[k] == value + (uint32_t)k);
        HOLDS(!munmap(p, now));
    }
    return NULL;
}
static void mappings(void) { run(map_memory); }

// fork beside threads that allocate: the child can still allocate, start a thread and end.
static void *small_work(void *arg) { free(malloc(100)); return arg; }
static _Atomic int forking;
static void *allocate(void *arg) {
    uint32_t value = (uint32_t)(long)arg + 1;
    while (atomic_load(&forking)) { value = mix(value); char *p = malloc(value % 5000 + 1); *p = 1; free(p); }
    return NULL;
}
static void forks(void) {
    pthread_t id[MOST];
    forking = 1;
    for (long i = 0; i < threads; ++i) NEED(!pthread_create(&id[i], NULL, allocate, (void *)i));
    for (int i = 0; i < rounds / 50 + 2; ++i) {
        const pid_t child = fork();
        if (!child) {
            pthread_t inner;
            for (int k = 0; k < 50; ++k) { char *p = malloc((size_t)k * 50 + 1); if (!p) _exit(1); free(p); }
            if (pthread_create(&inner, NULL, small_work, NULL) || pthread_join(inner, NULL)) _exit(2);
            _exit(0);
        }
        int status = -1;
        HOLDS(child > 0 && waitpid(child, &status, 0) == child && status == 0);
    }
    atomic_store(&forking, 0);
    for (int i = 0; i < threads; ++i) pthread_join(id[i], NULL);
}

// A robust lock in shared memory whose owners are killed while they hold it: the next one is told, and the count stays right.
struct shared { pthread_mutex_t lock; volatile long begun, done; _Atomic int owner_died; };
static void robust(void) {
    struct shared *shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    NEED(shared != MAP_FAILED);
    pthread_mutexattr_t attribute;
    pthread_mutexattr_init(&attribute);
    pthread_mutexattr_setrobust(&attribute, PTHREAD_MUTEX_ROBUST);
    pthread_mutexattr_setpshared(&attribute, PTHREAD_PROCESS_SHARED);
    pthread_mutex_init(&shared->lock, &attribute);
    pid_t child[MOST];
    const int each = rounds / 10 + 3;
    for (int i = 0; i < threads; ++i) {
        child[i] = fork();
        NEED(child[i] >= 0);
        if (child[i]) continue;
        for (int k = 0; k < each; ++k) {
            const int got = pthread_mutex_lock(&shared->lock);
            if (got == EOWNERDEAD) { atomic_fetch_add(&shared->owner_died, 1); shared->begun = shared->done; pthread_mutex_consistent(&shared->lock); }
            else if (got) _exit(3);
            if (shared->begun != shared->done) _exit(4);
            ++shared->begun;
            if (i % 2 && k == each - 1) kill(getpid(), SIGKILL);  // in the middle of its turn
            ++shared->done;
            pthread_mutex_unlock(&shared->lock);
        }
        _exit(0);
    }
    for (int i = 0; i < threads; ++i) {
        int status = -1;
        waitpid(child[i], &status, 0);
        HOLDS(i % 2 ? WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL : status == 0);
    }
    const int last = pthread_mutex_lock(&shared->lock);
    HOLDS(last == 0 || last == EOWNERDEAD);
    HOLDS(atomic_load(&shared->owner_died) + (last == EOWNERDEAD) == threads / 2);
    HOLDS(shared->done == (long)threads * each - threads / 2);
    munmap(shared, 4096);
}

// Raw futexes: a token goes round the threads, each asleep until its own word changes.
static _Atomic int words[MOST];
static long futex(_Atomic int *word, int what, int value) { return syscall(SYS_futex, word, what | FUTEX_PRIVATE_FLAG, value, NULL, NULL, 0); }
static void *pass_token(void *arg) {
    const int i = (int)(long)arg, to = (i + 1) % threads;
    for (int k = 1; k <= rounds; ++k) {
        for (int now; (now = atomic_load(&words[i])) < k;) HOLDS(!futex(&words[i], FUTEX_WAIT, now) || errno == EAGAIN || errno == EINTR);
        atomic_fetch_add(&words[to], 1);
        futex(&words[to], FUTEX_WAKE, 1);
    }
    return NULL;
}
static void tokens(void) {
    for (int i = 0; i < threads; ++i) words[i] = i == 0;
    run(pass_token);
    for (int i = 0; i < threads; ++i) HOLDS(words[i] == rounds + (i == 0));
}

// Records appended to one file by all threads stay whole, and a pipe's short writes too.
static int record_file, record_pipe[2];
static void *append(void *arg) {
    char record[64];
    memset(record, 'a' + (int)(long)arg, sizeof(record));
    for (int i = 0; i < rounds; ++i) {
        HOLDS(write(record_file, record, sizeof(record)) == (ssize_t)sizeof(record));
        if (i < 100) HOLDS(write(record_pipe[1], record, sizeof(record)) == (ssize_t)sizeof(record));
    }
    return NULL;
}
static void *check_pipe(void *arg) {
    (void)arg;
    char record[64];
    long count = 0;
    for (ssize_t n; (n = read(record_pipe[0], record, sizeof(record))) > 0; ++count)
        for (size_t i = 0; i < sizeof(record); ++i) HOLDS(n == (ssize_t)sizeof(record) && record[i] == record[0]);
    return (void *)count;
}
static void records(void) {
    char name[] = "records.XXXXXX", record[64];
    record_file = mkostemp(name, O_APPEND);
    NEED(record_file >= 0 && !pipe(record_pipe));
    pthread_t reader;
    void *count = NULL;
    NEED(!pthread_create(&reader, NULL, check_pipe, NULL));
    run(append);
    close(record_pipe[1]);
    pthread_join(reader, &count);
    HOLDS((long)count == (long)threads * (rounds < 100 ? rounds : 100));
    close(record_pipe[0]);
    long whole = 0;
    lseek(record_file, 0, SEEK_SET);
    for (; read(record_file, record, sizeof(record)) == (ssize_t)sizeof(record); ++whole)
        for (size_t i = 0; i < sizeof(record); ++i) HOLDS(record[i] == record[0]);
    HOLDS(whole == (long)threads * rounds);
    close(record_file);
    unlink(name);
}

// Sleepers in epoll_wait are woken by a counter: every unit is taken once.
static int event_set, event_counter;
static _Atomic long taken;
static _Atomic int finished;
static void *take_events(void *arg) {
    (void)arg;
    while (!atomic_load(&finished)) {
        struct epoll_event event;
        uint64_t value;
        if (epoll_wait(event_set, &event, 1, 20) == 1 && read(event_counter, &value, 8) == 8) atomic_fetch_add(&taken, (long)value);
    }
    return NULL;
}
static void events(void) {
    event_set = epoll_create1(0);
    event_counter = eventfd(0, EFD_NONBLOCK | (chance(50) ? EFD_SEMAPHORE : 0));
    struct epoll_event event = {.events = EPOLLIN | (chance(50) ? EPOLLEXCLUSIVE : 0)};
    NEED(!epoll_ctl(event_set, EPOLL_CTL_ADD, event_counter, &event));
    pthread_t id[MOST];
    taken = 0; finished = 0;
    for (long i = 0; i < threads; ++i) NEED(!pthread_create(&id[i], NULL, take_events, (void *)i));
    for (int i = 0; i < rounds; ++i) { const uint64_t one = 1; HOLDS(write(event_counter, &one, 8) == 8); if (i % 16 == 0) sched_yield(); }
    while (atomic_load(&taken) < rounds) sched_yield();
    atomic_store(&finished, 1);
    for (int i = 0; i < threads; ++i) pthread_join(id[i], NULL);
    HOLDS(taken == rounds);
    close(event_counter);
    close(event_set);
}

static void begin(void) {}
static void step(void) {
    static const struct { const char *name; void (*run)(void); } kinds[] = {
        {"mutexes", mutexes}, {"conditions", conditions}, {"readers", readers}, {"signalled", signalled}, {"churn", churn},
        {"mappings", mappings}, {"forks", forks}, {"robust", robust}, {"tokens", tokens}, {"records", records}, {"events", events}};
    const int kind = (int)pick(COUNT(kinds));
    threads = 2 + (int)pick(MOST - 1);
    rounds = 50 + (int)pick(1000);
    say(" %s %d %d", kinds[kind].name, threads, rounds);
    flush_line();  // a hang shows where
    failures = 0;
    kinds[kind].run();
    say("  %s", failures ? "" : "ok");
}
static void end(void) {}
const struct pattern threads_pattern = {"threads", begin, step, end};
