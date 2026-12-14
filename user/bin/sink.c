// sink: bind a UDP port and never read from it, so that what arrives for it
// piles up in the socket's queue, until a key is pressed; then show memory
// use (the kernel's `mem`) and exit. make test-net floods the port and checks
// that the kernel heap grows only as far as the queue limit allows.
//
//   sink port

#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

int main(int argc, char **argv) {
    long port = argc == 2 ? strtol(argv[1], NULL, 10) : 0;
    if (port < 1 || port > 65535) {
        dprintf(2, "usage: sink port\n");
        return 2;
    }
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    if (fd < 0 || bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
        dprintf(2, "sink: %s\n", strerror(errno));
        return 1;
    }
    char *mem[] = {"mem", NULL};
    kernel_command(mem);
    printf("sink: UDP port %ld bound; press a key to stop\n", port);
    char c;
    read(0, &c, 1);
    kernel_command(mem);
    return 0;
}
