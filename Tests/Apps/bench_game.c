// bench_game.c - a frame of a made-up game, over and over: moving objects (scalar float), collisions (integer, branches),
// animation (vector float), a script (bytecode and calls through pointers), building the draw list (memory) and mixing sound
// and pixels (hot vector integer loops). Prints the time of each part, the first frame apart, and a checksum.
//
// The vectors are GCC and Clang vector types, so the same source runs natively, with the same checksum: a fused multiply-add
// would round differently, so it is off. Compare builds of one compiler: GCC 11 takes the pixels apart one by one.
// bench_game [frames]
#ifdef __clang__
#pragma STDC FP_CONTRACT OFF
#else
#pragma GCC optimize("fp-contract=off")
#endif
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))
#define NOINLINE __attribute__((noinline))

typedef float v4 __attribute__((vector_size(16)));
typedef int32_t i4 __attribute__((vector_size(16)));
typedef int16_t s8 __attribute__((vector_size(16)));
typedef int16_t s4 __attribute__((vector_size(8)));
typedef uint8_t b16 __attribute__((vector_size(16)));
typedef uint8_t b8 __attribute__((vector_size(8)));
typedef uint16_t h8 __attribute__((vector_size(16)));

static uint32_t seed = 12345;
static uint32_t next(void) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; }
static float unit(void) { return (float)(next() & 0xffff) / 65536.0f; }

static uint64_t mix(uint64_t sum, const void *data, size_t bytes) {
    const uint8_t *p = data;
    for (size_t i = 0; i + 4 <= bytes; i += 4) {
        uint32_t word;
        memcpy(&word, p + i, 4);
        sum = (sum ^ word) * 0x100000001b3ull;
    }
    return sum;
}

// --- Objects: steer to a place, move, bounce off the walls. ---
enum { OBJECTS = 3000, PLACES = 1024, WORLD = 256 };
typedef struct { float x, y, z, vx, vy, vz, radius, speed; int32_t target, state, timer, health; } Object;
static Object objects[OBJECTS];
static float places[PLACES][3];

static NOINLINE void move_objects(float dt) {
    for (int i = 0; i < OBJECTS; i++) {
        Object *o = &objects[i];
        const float *to = places[o->target];
        const float dx = to[0] - o->x, dy = to[1] - o->y, dz = to[2] - o->z;
        const float distance = sqrtf(dx * dx + dy * dy + dz * dz) + 0.001f;
        if (o->state == 0) {
            const float push = o->speed / distance;
            o->vx += dx * push * dt; o->vy += dy * push * dt; o->vz += dz * push * dt;
            if (distance < 12.0f) { o->state = 1; o->timer = 30; }
        } else if (--o->timer <= 0) {
            o->state = 0;
            o->target = (o->target * 7 + i) % PLACES;
        }
        o->vx *= 0.99f; o->vy = o->vy * 0.99f - 1.5f * dt; o->vz *= 0.99f;
        o->x += o->vx * dt; o->y += o->vy * dt; o->z += o->vz * dt;
        if (o->x < 0) { o->x = 0; o->vx = -o->vx; } else if (o->x > WORLD - 1) { o->x = WORLD - 1; o->vx = -o->vx; }
        if (o->y < 0) { o->y = 0; o->vy = -o->vy * 0.8f; } else if (o->y > 63) { o->y = 63; o->vy = -o->vy; }
        if (o->z < 0) { o->z = 0; o->vz = -o->vz; } else if (o->z > WORLD - 1) { o->z = WORLD - 1; o->vz = -o->vz; }
    }
}

// --- Collisions: a grid of lists, then every pair in neighbouring cells. ---
enum { CELL = 8, SIDE = WORLD / CELL };
static int32_t heads[SIDE * SIDE], links[OBJECTS];
static uint32_t hits;

static NOINLINE void collide(void) {
    memset(heads, 0xff, sizeof(heads));
    for (int i = 0; i < OBJECTS; i++) {
        const int cell = (int)objects[i].z / CELL * SIDE + (int)objects[i].x / CELL;
        links[i] = heads[cell];
        heads[cell] = i;
    }
    for (int row = 0; row < SIDE; row++)
        for (int column = 0; column < SIDE; column++)
            for (int i = heads[row * SIDE + column]; i >= 0; i = links[i])
                for (int step = 0; step < 4; step++) {      // itself, right, below, below right
                    const int r = row + (step >> 1), c = column + (step & 1);
                    if (r >= SIDE || c >= SIDE) continue;
                    for (int j = step ? heads[r * SIDE + c] : links[i]; j >= 0; j = links[j]) {
                        Object *a = &objects[i], *b = &objects[j];
                        const float dx = a->x - b->x, dy = a->y - b->y, dz = a->z - b->z, reach = a->radius + b->radius;
                        if (dx * dx + dy * dy + dz * dz >= reach * reach) continue;
                        const float vx = a->vx, vz = a->vz;
                        a->vx = b->vx; a->vz = b->vz; b->vx = vx; b->vz = vz;
                        a->health -= 1; b->health -= 1;
                        hits++;
                    }
                }
}

// --- Animation: blend two poses, multiply down the skeleton, skin the vertices. ---
enum { BONES = 128, VERTICES = 8000 };
typedef struct { v4 row[4]; } Matrix;
typedef struct { v4 position; uint8_t bone[4]; float weight[4]; } Vertex;
static v4 poses[2][BONES], offsets[BONES], skinned[VERTICES];
static Matrix world[BONES];
static Vertex vertices[VERTICES];

static inline v4 splat(float f) { return (v4){f, f, f, f}; }
static inline Matrix multiply(const Matrix *a, const Matrix *b) {
    Matrix out;
    for (int i = 0; i < 4; i++) {
        const v4 r = a->row[i];
        out.row[i] = splat(r[0]) * b->row[0] + splat(r[1]) * b->row[1] + splat(r[2]) * b->row[2] + splat(r[3]) * b->row[3];
    }
    return out;
}

static NOINLINE void animate(float t) {
    for (int i = 0; i < BONES; i++) {
        v4 q = poses[0][i] * splat(1.0f - t) + poses[1][i] * splat(t);
        const v4 square = q * q;
        q *= splat(1.0f / sqrtf(square[0] + square[1] + square[2] + square[3]));
        const float x = q[0], y = q[1], z = q[2], w = q[3];
        const Matrix local = {{{1 - 2 * (y * y + z * z), 2 * (x * y + w * z), 2 * (x * z - w * y), 0},
                               {2 * (x * y - w * z), 1 - 2 * (x * x + z * z), 2 * (y * z + w * x), 0},
                               {2 * (x * z + w * y), 2 * (y * z - w * x), 1 - 2 * (x * x + y * y), 0}, offsets[i]}};
        world[i] = i ? multiply(&local, &world[(i - 1) / 2]) : local;
    }
    for (int i = 0; i < VERTICES; i++) {
        const Vertex *v = &vertices[i];
        v4 sum = splat(0);
        for (int k = 0; k < 4; k++) {
            const Matrix *m = &world[v->bone[k]];
            const v4 p = v->position;
            sum += (m->row[0] * splat(p[0]) + m->row[1] * splat(p[1]) + m->row[2] * splat(p[2]) + m->row[3]) * splat(v->weight[k]);
        }
        skinned[i] = sum;
    }
}

// --- Script: a small bytecode loop that also calls methods through a table, as a script engine does. ---
enum { PUSH, LOAD, STORE, ADD, SUB, MUL, AND, LESS, JUMP, UNLESS, CALL, END };
typedef struct { int32_t values[16]; } Actor;
typedef int32_t (*Method)(Actor *, int32_t);
static Actor actors[64];
static int32_t heal(Actor *a, int32_t n) { a->values[1] = (a->values[1] + n) & 1023; return a->values[1]; }
static int32_t strike(Actor *a, int32_t n) { a->values[1] -= n & 7; return a->values[1] < 0 ? (a->values[1] = 500) : a->values[1]; }
static int32_t score(Actor *a, int32_t n) { a->values[2] += n ^ (a->values[2] >> 3); return a->values[2] & 255; }
static int32_t turn(Actor *a, int32_t n) { a->values[3] = (int32_t)((uint32_t)a->values[3] * 31u + (uint32_t)n); return a->values[3] & 3; }
static Method methods[4] = {heal, strike, score, turn};
static const int16_t program[] = {
    /*  0 */ PUSH, 0, STORE, 4, PUSH, 0, STORE, 5,              // i = 0; sum = 0;
    /*  8 */ LOAD, 4, PUSH, 24, LESS, UNLESS, 56,               // while (i < 24) {
    /* 15 */ LOAD, 4, PUSH, 3, AND, CALL, LOAD, 5, ADD, STORE, 5,       // sum += methods[i & 3](i);
    /* 26 */ LOAD, 5, PUSH, 1, AND, UNLESS, 40,                 // if (sum & 1)
    /* 33 */ LOAD, 5, PUSH, 3, MUL, JUMP, 45,                   //     sum = sum * 3;
    /* 40 */ LOAD, 5, PUSH, 7, SUB,                             // else sum = sum - 7;
    /* 45 */ STORE, 5, LOAD, 4, PUSH, 1, ADD, STORE, 4, JUMP, 8, // i = i + 1; }
    /* 56 */ END};

static NOINLINE void run_script(Actor *self) {
    int32_t stack[16], *top = stack;
    for (const int16_t *pc = program;;) {
        switch (*pc++) {
        case PUSH: *top++ = *pc++; break;
        case LOAD: *top++ = self->values[*pc++]; break;
        case STORE: self->values[*pc++] = *--top; break;
        case ADD: top--; top[-1] = (int32_t)((uint32_t)top[-1] + (uint32_t)top[0]); break;
        case SUB: top--; top[-1] = (int32_t)((uint32_t)top[-1] - (uint32_t)top[0]); break;
        case MUL: top--; top[-1] = (int32_t)((uint32_t)top[-1] * (uint32_t)top[0]); break;
        case AND: top--; top[-1] &= top[0]; break;
        case LESS: top--; top[-1] = top[-1] < top[0]; break;
        case JUMP: pc = program + *pc; break;
        case UNLESS: if (*--top) pc++; else pc = program + *pc; break;
        case CALL: top[-1] = methods[top[-1]](self, self->values[4]); break;
        default: return;
        }
    }
}

// --- Draw list: look materials up by name, follow a list spread over memory, copy commands, sort them. ---
enum { MATERIALS = 512, SLOTS = 1024, NODES = 1 << 15, DRAWS = 1500 };
typedef struct Node { struct Node *next; uint32_t object; float bounds[12]; } Node;      // 64 bytes, a cache line
typedef struct { uint32_t key, object; uint8_t constants[56]; } Draw;
static char names[MATERIALS][24];
static int32_t slots[SLOTS];
static Node nodes[NODES];
static Draw draws[DRAWS];
static uint32_t order[DRAWS], spare[DRAWS];

static uint32_t hash(const char *s) { uint32_t h = 2166136261u; while (*s) h = (h ^ (uint8_t)*s++) * 16777619u; return h; }
static int material(const char *name) {
    uint32_t at = hash(name) & (SLOTS - 1);
    while (strcmp(names[slots[at]], name)) at = (at + 1) & (SLOTS - 1);
    return slots[at];
}

static NOINLINE Node *build_draws(Node *node, int frame) {
    for (int i = 0; i < DRAWS; i++, node = node->next) {
        Draw *d = &draws[i];
        const int m = material(names[(node->object * 13u + (uint32_t)frame) % MATERIALS]);
        d->object = node->object;
        d->key = (uint32_t)m << 16 | ((uint32_t)(node->bounds[3] * 65535.0f) & 0xffff);
        memcpy(d->constants, node->bounds, sizeof(node->bounds));
        order[i] = (uint32_t)i;
    }
    for (int shift = 0; shift < 32; shift += 8) {           // radix sort of the keys
        uint32_t counts[257] = {0};
        for (int i = 0; i < DRAWS; i++) counts[(draws[order[i]].key >> shift & 255) + 1]++;
        for (int i = 0; i < 256; i++) counts[i + 1] += counts[i];
        for (int i = 0; i < DRAWS; i++) spare[counts[draws[order[i]].key >> shift & 255]++] = order[i];
        memcpy(order, spare, sizeof(order));
    }
    return node;
}

// --- Hot loops: sixteen voices into a sound buffer, and a see-through picture over the screen. ---
enum { VOICES = 16, SAMPLES = 800, PIXELS = 1 << 16 };
static s8 voices[VOICES][SAMPLES / 8], sound[SAMPLES / 8];
static b16 screen[PIXELS / 4], overlay[PIXELS / 4];

static inline i4 clamp(i4 v) {
    const i4 most = {32767, 32767, 32767, 32767}, least = ~most, over = v > most, under = v < least;
    v = (most & over) | (v & ~over);
    return (least & under) | (v & ~under);
}

static NOINLINE void mix_sound(int frame) {
    for (int i = 0; i < SAMPLES / 8; i++) {
        i4 low = {0}, high = {0};
        for (int v = 0; v < VOICES; v++) {
            const int32_t gain = 40 + (v * 29 + frame) % 200;
            const s8 in = voices[v][i];
            s4 half[2];
            memcpy(half, &in, sizeof(in));
            low += __builtin_convertvector(half[0], i4) * gain;
            high += __builtin_convertvector(half[1], i4) * gain;
        }
        low >>= 9; high >>= 9;
        low = clamp(low); high = clamp(high);
        const s4 out[2] = {__builtin_convertvector(low, s4), __builtin_convertvector(high, s4)};
        memcpy(&sound[i], out, sizeof(out));
    }
}

static NOINLINE void blend(int alpha) {
    const h8 a = (h8){0} + (uint16_t)alpha, rest = (h8){0} + (uint16_t)(256 - alpha);
    for (int i = 0; i < PIXELS / 4; i++) {
        b8 over[2], under[2], out[2];
        memcpy(over, &overlay[i], 16); memcpy(under, &screen[i], 16);
        for (int k = 0; k < 2; k++)
            out[k] = __builtin_convertvector((__builtin_convertvector(over[k], h8) * a + __builtin_convertvector(under[k], h8) * rest) >> 8, b8);
        memcpy(&screen[i], out, 16);
    }
}

static void set_up(void) {
    for (int i = 0; i < PLACES; i++) { places[i][0] = unit() * (WORLD - 1); places[i][1] = unit() * 60; places[i][2] = unit() * (WORLD - 1); }
    for (int i = 0; i < OBJECTS; i++)
        objects[i] = (Object){unit() * (WORLD - 1), unit() * 60, unit() * (WORLD - 1), unit() * 8 - 4, unit() * 2, unit() * 8 - 4,
                              0.5f + unit(), 4 + unit() * 8, (int32_t)(next() % PLACES), 0, 0, 1000};
    for (int i = 0; i < BONES; i++) {
        for (int p = 0; p < 2; p++) poses[p][i] = (v4){unit() - 0.5f, unit() - 0.5f, unit() - 0.5f, 1.0f};
        offsets[i] = (v4){unit(), unit(), unit(), 1.0f};
    }
    for (int i = 0; i < VERTICES; i++) {
        Vertex *v = &vertices[i];
        v->position = (v4){unit(), unit(), unit(), 1.0f};
        for (int k = 0; k < 4; k++) { v->bone[k] = (uint8_t)(next() % BONES); v->weight[k] = 0.25f; }
    }
    memset(slots, 0, sizeof(slots));
    static uint8_t used[SLOTS];
    for (int i = 0; i < MATERIALS; i++) {
        snprintf(names[i], sizeof(names[i]), "material/%08x/%d", next(), i);
        uint32_t at = hash(names[i]) & (SLOTS - 1);
        while (used[at]) at = (at + 1) & (SLOTS - 1);
        used[at] = 1; slots[at] = i;
    }
    static uint32_t path[NODES];
    for (uint32_t i = 0; i < NODES; i++) path[i] = i;
    for (uint32_t i = NODES - 1; i > 0; i--) { const uint32_t j = next() % (i + 1), t = path[i]; path[i] = path[j]; path[j] = t; }
    for (uint32_t i = 0; i < NODES; i++) {
        Node *n = &nodes[path[i]];
        n->next = &nodes[path[(i + 1) % NODES]]; n->object = i;
        for (int k = 0; k < 12; k++) n->bounds[k] = unit();
    }
    for (int v = 0; v < VOICES; v++)
        for (int i = 0; i < SAMPLES / 8; i++) for (int k = 0; k < 8; k++) voices[v][i][k] = (int16_t)next();
    for (int i = 0; i < PIXELS / 4; i++) for (int k = 0; k < 16; k++) { screen[i][k] = (uint8_t)next(); overlay[i][k] = (uint8_t)next(); }
    for (int i = 0; i < COUNT(actors); i++) actors[i].values[1] = 500 + i;
}

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

int main(int argc, char **argv) {
    static const char *const parts[] = {"objects", "collisions", "animation", "script", "draw list", "sound and pixels"};
    const int frames = argc > 1 ? atoi(argv[1]) : 1000;
    double total[COUNT(parts)] = {0}, first = 0, warm = 0;
    if (frames < 2) { fprintf(stderr, "usage: bench_game [frames, at least 2]\n"); return 2; }
    set_up();
    Node *node = nodes;
    for (int frame = 0; frame < frames; frame++) {
        double at[COUNT(parts) + 1];
        at[0] = now(); move_objects(1.0f / 60.0f);
        at[1] = now(); collide();
        at[2] = now(); animate((float)(frame % 60) / 60.0f);
        at[3] = now(); for (int i = 0; i < COUNT(actors); i++) run_script(&actors[i]);
        at[4] = now(); node = build_draws(node, frame);
        at[5] = now(); mix_sound(frame); blend(64 + frame % 128);
        at[6] = now();
        if (frame == 0) { first = at[6] - at[0]; continue; }
        for (int i = 0; i < COUNT(parts); i++) total[i] += at[i + 1] - at[i];
        warm += at[6] - at[0];
    }
    uint64_t sum = 0xcbf29ce484222325ull;
    sum = mix(sum, objects, sizeof(objects)); sum = mix(sum, &hits, sizeof(hits)); sum = mix(sum, skinned, sizeof(skinned));
    sum = mix(sum, actors, sizeof(actors)); sum = mix(sum, draws, sizeof(draws)); sum = mix(sum, order, sizeof(order));
    sum = mix(sum, sound, sizeof(sound)); sum = mix(sum, screen, sizeof(screen));
    for (int i = 0; i < COUNT(parts); i++) printf("%-17s %8.2f us a frame\n", parts[i], total[i] * 1e3 / (frames - 1));
    printf("%-17s %8.2f us a frame\n%-17s %8.2f us\n", "all", warm * 1e3 / (frames - 1), "first frame", first * 1e3);
    printf("collisions: %u\nchecksum after %d frames: 0x%016llx\n", hits, frames, (unsigned long long)sum);
    return 0;
}
