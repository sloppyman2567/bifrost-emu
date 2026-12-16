// The realm's media server for an image without /system/bin/mediaserver (the LineageOS GSI): media.player and
// media.resource_manager from the image's own libraries, as AOSP's main_mediaserver.cpp starts them.
// NDK process.h, MediaPlayerService.h and ResourceManagerService.h, android-15.0.0_r1.
#include <stdbool.h>
#include <stdint.h>
extern bool ABinderProcess_setThreadPoolMaxThreadCount(uint32_t);
extern void ABinderProcess_startThreadPool(void);
extern void ABinderProcess_joinThreadPool(void);
extern void instantiate_player(void) __asm__("_ZN7android18MediaPlayerService11instantiateEv");
extern void instantiate_resources(void) __asm__("_ZN7android22ResourceManagerService11instantiateEv");
extern void (*signal(int, void (*)(int)))(int);
#define SIGPIPE 13
#define SIG_IGN ((void (*)(int))1)
int main(void) {
    signal(SIGPIPE, SIG_IGN);
    if (!ABinderProcess_setThreadPoolMaxThreadCount(8)) return 1;
    ABinderProcess_startThreadPool();
    instantiate_player();
    instantiate_resources();
    ABinderProcess_joinThreadPool();
    return 0;
}
