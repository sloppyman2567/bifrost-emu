/* test_linux_audio.c — exercises the audio thunk arms.
 *
 * Front doors covered (all funnel into the shared AudioEngine ring):
 *   1. ALSA subset: snd_pcm_open → hw_params setters → writei → drain/close
 *   2. SDL2 queue and legacy callback paths, including lock and pause
 *   3. /dev/dsp OSS path via the VFS node
 *   4. PulseAudio simple API
 *
 * Headless-safe: the AudioEngine works without a host audio device
 * (WAV-dump backend still counts bytes). Exits 0 = pass, 77 = skip if
 * none of the thunk libs resolve.
 *
 * Build:
 *   make cross SRC=Tests/Apps/test_linux_audio.c OUT=Tests/Apps/test_linux_audio.elf
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <unistd.h>

static int checks = 0, fails = 0;
#define CHECK(cond, msg) do { \
    checks++; \
    if (!(cond)) { fails++; printf("FAIL %d: %s\n", checks, msg); } \
} while (0)

static uint64_t bifrost_dlopen(const char* path, uint64_t mode) {
    register uint64_t x0 __asm__("x0") = (uint64_t)(uintptr_t)path;
    register uint64_t x1 __asm__("x1") = mode;
    register uint64_t x8 __asm__("x8") = 0x1002; /* dlopen */
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
    return x0;
}
static uint64_t bifrost_dlsym(uint64_t h, const char* sym) {
    register uint64_t x0 __asm__("x0") = h;
    register uint64_t x1 __asm__("x1") = (uint64_t)(uintptr_t)sym;
    register uint64_t x8 __asm__("x8") = 0x1003; /* dlsym */
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
    return x0;
}
#define DL(lib) bifrost_dlopen(lib, 2 /*RTLD_NOW*/)
#define SYM(h, n) bifrost_dlsym(h, n)

/* Guest SDL_AudioSpec, including the 64-bit callback and userdata. */
struct SdlSpec {
    int32_t freq;
    uint16_t format;
    uint8_t channels, silence;
    uint16_t samples, padding;
    uint32_t size;
    void (*callback)(void*, uint8_t*, int);
    void* userdata;
};
enum { CALLBACK_FRAMES = 256 };
struct SdlCallbackState {
    atomic_uint calls;
    atomic_int bad_size;
};
static void sdl_callback(void* data, uint8_t* out, int len) {
    struct SdlCallbackState* state = data;
    if (len != CALLBACK_FRAMES * 4) {
        atomic_store(&state->bad_size, len ? len : -1);
        return;
    }
    unsigned calls = atomic_load(&state->calls);
    for (int i = 0; i < len; ++i) out[i] = (uint8_t)(i + calls);
    atomic_fetch_add(&state->calls, 1);
}
static void test_sdl_callback(uint64_t hs) {
    int (*open_audio)(struct SdlSpec*, struct SdlSpec*) =
        (void*)SYM(hs, "SDL_OpenAudio");
    void (*pause_audio)(int) = (void*)SYM(hs, "SDL_PauseAudio");
    void (*lock)(void) = (void*)SYM(hs, "SDL_LockAudio");
    void (*unlock)(void) = (void*)SYM(hs, "SDL_UnlockAudio");
    void (*close_audio)(void) = (void*)SYM(hs, "SDL_CloseAudio");
    CHECK(open_audio && pause_audio && lock && unlock && close_audio,
          "legacy SDL audio callback symbols resolve");
    if (!open_audio || !pause_audio || !lock || !unlock || !close_audio) return;
    struct SdlCallbackState state = {0};
    struct SdlSpec want = {
        .freq = 44100, .format = 0x8010, .channels = 2,
        .samples = CALLBACK_FRAMES, .callback = sdl_callback, .userdata = &state,
    };
    int result = open_audio(&want, NULL);
    CHECK(result == 0, "open legacy SDL callback audio");
    if (result != 0) return;
    pause_audio(0);
    // The lock/unlock calls also let the inline fallback fire a due callback.
    for (int i = 0; i < 100 && atomic_load(&state.calls) < 2; ++i) {
        usleep(10000);
        lock();
        unlock();
    }
    CHECK(atomic_load(&state.calls) >= 2 && !atomic_load(&state.bad_size),
          "legacy SDL callback runs with the requested buffer size");
    lock();
    unsigned calls = atomic_load(&state.calls);
    usleep(25000);
    CHECK(atomic_load(&state.calls) == calls, "SDL holds callbacks while audio is locked");
    unlock();
    pause_audio(1);
    calls = atomic_load(&state.calls);
    usleep(25000);
    CHECK(atomic_load(&state.calls) == calls, "SDL stops callbacks when paused");
    close_audio();
}

int main(void) {
    /* ── 16-bit stereo sine burst ─────────────────────────────────── */
    enum { N = 4800 };
    static int16_t buf[N * 2];
    for (int i = 0; i < N; i++) {
        int16_t v = (int16_t)(3000.0 * __builtin_sin(i * 0.05));
        buf[i * 2] = v;
        buf[i * 2 + 1] = v;
    }

    /* ── 1. ALSA subset ───────────────────────────────────────────── */
    uint64_t ha = DL("libasound.so.2");
    CHECK(ha != 0, "libasound.so.2 resolves");
    if (ha) {
        typedef int (*open_t)(void**, const char*, int, int);
        typedef int (*hpm_t)(void**);
        typedef int (*set2_t)(void*, void*);
        typedef int (*setru_t)(void*, void*, unsigned, int*);
        typedef long (*writei_t)(void*, const void*, unsigned long);
        typedef int (*close_t)(void*);
        open_t pcm_open = (open_t)SYM(ha, "snd_pcm_open");
        hpm_t hp_malloc = (hpm_t)SYM(ha, "snd_pcm_hw_params_malloc");
        set2_t hp_any = (set2_t)SYM(ha, "snd_pcm_hw_params_any");
        typedef int (*setf_t)(void*, void*, unsigned);
        setf_t hp_fmt = (setf_t)SYM(ha, "snd_pcm_hw_params_set_format");
        setf_t hp_ch = (setf_t)SYM(ha, "snd_pcm_hw_params_set_channels");
        setru_t hp_rate = (setru_t)SYM(ha, "snd_pcm_hw_params_set_rate");
        set2_t hp_params = (set2_t)SYM(ha, "snd_pcm_hw_params");
        writei_t wr = (writei_t)SYM(ha, "snd_pcm_writei");
        close_t cl = (close_t)SYM(ha, "snd_pcm_close");
        CHECK(pcm_open && hp_malloc && hp_any && hp_fmt && hp_ch && hp_rate &&
              hp_params && wr && cl, "ALSA symbols resolve");
        if (pcm_open && hp_malloc && wr && cl) {
            void* pcm = NULL; void* hp = NULL; int dir = 0;
            CHECK(pcm_open(&pcm, "default", 0 /*playback*/, 0) == 0,
                  "snd_pcm_open(default)");
            CHECK(pcm != NULL, "pcm handle nonzero");
            CHECK(hp_malloc(&hp) == 0 && hp != NULL, "hw_params_malloc");
            if (hp_any) (void)hp_any(pcm, hp);
            if (hp_fmt) (void)hp_fmt(pcm, hp, 2 /*S16_LE*/);
            if (hp_ch) (void)hp_ch(pcm, hp, 2);
            if (hp_rate) (void)hp_rate(pcm, hp, 44100, &dir);
            if (hp_params) (void)hp_params(pcm, hp);
            long r = wr(pcm, buf, N);
            CHECK(r == N, "snd_pcm_writei returns frames");
            typedef int (*delay_t)(void*, long*);
            typedef int (*drain_t)(void*);
            delay_t delay = (delay_t)SYM(ha, "snd_pcm_delay");
            drain_t drain = (drain_t)SYM(ha, "snd_pcm_drain");
            CHECK(delay && drain, "ALSA delay and drain resolve");
            if (delay && drain) {
                long left = -1;
                CHECK(delay(pcm, &left) == 0 && left > 0, "snd_pcm_delay reports unplayed frames");
                CHECK(drain(pcm) == 0, "snd_pcm_drain");
                CHECK(delay(pcm, &left) == 0 && left == 0, "snd_pcm_drain returns when all is played");
            }
            (void)cl(pcm);
        }
    }

    /* ── 2. SDL2 queue path ───────────────────────────────────────── */
    uint64_t hs = DL("libSDL2-2.0.so.0");
    if (!hs) hs = DL("libSDL2.so");
    CHECK(hs != 0, "libSDL2 resolves");
    if (hs) {
        typedef void* (*opendev_t)(const char*, int, struct SdlSpec*, struct SdlSpec*, int);
        typedef int (*queue_t)(void*, const void*, uint32_t);
        typedef uint32_t (*qsize_t)(void*);
        opendev_t od = (opendev_t)SYM(hs, "SDL_OpenAudioDevice");
        queue_t qa = (queue_t)SYM(hs, "SDL_QueueAudio");
        qsize_t qs = (qsize_t)SYM(hs, "SDL_GetQueuedAudioSize");
        CHECK(od && qa && qs, "SDL audio symbols resolve");
        if (od && qa && qs) {
            struct SdlSpec want;
            memset(&want, 0, sizeof(want));
            want.freq = 22050;
            want.format = 0x8010;   /* AUDIO_S16LSB */
            want.channels = 2;
            want.samples = 1024;
            void* dev = od(NULL, 0, &want, NULL, 0);
            CHECK(dev != NULL, "SDL_OpenAudioDevice returns handle");
            int rc = qa(dev, buf, sizeof(buf));
            CHECK(rc == 0, "SDL_QueueAudio succeeds");
            uint32_t sz = qs(dev);
            (void)sz;   /* drained asynchronously by the device thread */
        }
        test_sdl_callback(hs);
    }

    /* ── 3. Pulse simple ──────────────────────────────────────────── */
    uint64_t hp = DL("libpulse.so.0");
    CHECK(hp != 0, "libpulse.so.0 resolves");
    if (hp) {
        typedef struct { uint32_t fmt; uint32_t rate; uint8_t ch; } spec_t;
        typedef void* (*new_t)(void*, void*, int, void*, spec_t*, void*, void*, int**);
        typedef int (*wr_t)(void*, const void*, size_t, int**);
        new_t pn = (new_t)SYM(hp, "pa_simple_new");
        wr_t pw = (wr_t)SYM(hp, "pa_simple_write");
        CHECK(pn && pw, "pa_simple symbols resolve");
        if (pn && pw) {
            spec_t sp = {3 /*S16LE*/, 8000, 1};
            void* pa = pn(NULL, NULL, 0, "t", &sp, NULL, NULL, NULL);
            CHECK(pa != NULL, "pa_simple_new returns handle");
            if (pa) {
                static int16_t mono[400];
                for (int i = 0; i < 400; i++)
                    mono[i] = (int16_t)(1000 * __builtin_sin(i * 0.1));
                CHECK(pw(pa, mono, sizeof(mono), NULL) == 0,
                      "pa_simple_write succeeds");
                typedef uint64_t (*latency_t)(void*, int*);
                typedef int (*pdrain_t)(void*, int*);
                latency_t latency = (latency_t)SYM(hp, "pa_simple_get_latency");
                pdrain_t pdrain = (pdrain_t)SYM(hp, "pa_simple_drain");
                CHECK(latency && pdrain, "pa_simple latency and drain resolve");
                if (latency && pdrain) {
                    CHECK(latency(pa, NULL) > 0, "pa_simple_get_latency reports unplayed time");
                    CHECK(pdrain(pa, NULL) == 0 && latency(pa, NULL) == 0,
                          "pa_simple_drain returns when all is played");
                }
            }
        }
    }

    /* ── 4. /dev/dsp OSS node ─────────────────────────────────────── */
    int fd = open("/dev/dsp", O_WRONLY);
    CHECK(fd >= 0, "/dev/dsp opens");
    if (fd >= 0) {
        ssize_t w = write(fd, buf, 4096);
        CHECK(w == 4096, "/dev/dsp write accepted");
        close(fd);
    }

    printf("%d/%d checks passed\n", checks - fails, checks);
    if (fails == 0) printf("ALL PASS\n");
    return fails ? 1 : 0;
}
