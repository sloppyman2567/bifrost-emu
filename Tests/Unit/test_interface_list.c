// test_interface_list.c — SIOCGIFCONF lists the interfaces that have an IPv4 address (net/core/dev_ioctl.c, dev_ifconf).
//
// Plain C: build it natively as well to compare with the host kernel.
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

static int failures;
#define CHECK(cond, what) do { if (!(cond)) { printf("FAIL %s\n", what); failures++; } } while (0)

int main(void) {
    struct ifreq all[65];
    struct ifconf list = {.ifc_len = 0, .ifc_req = NULL};
    int fd = socket(AF_INET, SOCK_DGRAM, 0), loopback = 0;
    CHECK(ioctl(fd, SIOCGIFCONF, &list) == 0 && list.ifc_len >= (int)sizeof *all, "without an array, the size it takes");
    const int needed = list.ifc_len;
    memset(all, 0x5a, sizeof all);
    list.ifc_len = 64 * sizeof *all;
    list.ifc_req = all;
    CHECK(ioctl(fd, SIOCGIFCONF, &list) == 0 && list.ifc_len == needed, "the same size with the entries");
    for (int i = 0; i < list.ifc_len / (int)sizeof *all; i++) {
        const struct sockaddr_in *address = (const struct sockaddr_in *)&all[i].ifr_addr;
        loopback += !strcmp(all[i].ifr_name, "lo") && address->sin_family == AF_INET && address->sin_addr.s_addr == htonl(INADDR_LOOPBACK);
    }
    CHECK(loopback == 1, "lo is 127.0.0.1");
    CHECK(((unsigned char *)all)[needed] == 0x5a, "nothing is written behind the last entry");
    memset(all, 0x5a, sizeof all);
    list.ifc_len = sizeof *all - 1;
    list.ifc_req = all;
    CHECK(ioctl(fd, SIOCGIFCONF, &list) == 0 && list.ifc_len == 0 && all[0].ifr_name[0] == 0x5a, "an entry that doesn't fit is left out");
    void *gone = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    munmap(gone, 4096);
    CHECK(ioctl(fd, SIOCGIFCONF, gone) == -1 && errno == EFAULT, "a bad pointer is EFAULT");
    close(fd);
    printf(failures ? "test_interface_list: FAILED\n" : "test_interface_list: ALL PASS\n");
    return failures != 0;
}
