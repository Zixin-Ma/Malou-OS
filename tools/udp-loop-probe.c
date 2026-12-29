#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s (errno %d)\n", __LINE__, #x, errno); return 1; } } while (0)

int main(void) {
    struct sockaddr_in peer = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    struct sockaddr_in any = {.sin_family = AF_INET}, from;
    socklen_t n = sizeof(peer);
    int sender = socket(AF_INET, SOCK_DGRAM, 0);
    int receiver = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(sender >= 0 && receiver >= 0);
    CHECK(bind(sender, (struct sockaddr *)&any, sizeof(any)) == 0);
    CHECK(bind(receiver, (struct sockaddr *)&peer, sizeof(peer)) == 0);
    CHECK(getsockname(receiver, (struct sockaddr *)&peer, &n) == 0);
    any.sin_port = peer.sin_port;
    CHECK(sendto(sender, "x", 1, 0, (struct sockaddr *)&any, sizeof(any)) == 1);
    char c = 0;
    CHECK(recvfrom(receiver, &c, 1, MSG_DONTWAIT, (struct sockaddr *)&from, &n) == 1);
    CHECK(c == 'x' && from.sin_addr.s_addr == htonl(INADDR_LOOPBACK) && from.sin_port);
    CHECK(sendto(receiver, "y", 1, 0, (struct sockaddr *)&from, sizeof(from)) == 1);
    CHECK(recv(sender, &c, 1, MSG_DONTWAIT) == 1 && c == 'y');
    CHECK(close(receiver) == 0);

    int err = -1;
    socklen_t len = sizeof(err);
    CHECK(sendto(sender, "a", 1, 0, (struct sockaddr *)&peer, sizeof(peer)) == 1);
    CHECK(getsockopt(sender, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0);
    CHECK(connect(sender, (struct sockaddr *)&peer, sizeof(peer)) == 0);
    CHECK(send(sender, "b", 1, 0) == 1);
    struct pollfd pfd = {.fd = sender};
    CHECK(poll(&pfd, 1, 1000) == 1 && (pfd.revents & POLLERR));
    CHECK(getsockopt(sender, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == ECONNREFUSED);
    CHECK(getsockopt(sender, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0);
    CHECK(send(sender, "c", 1, 0) == 1);
    CHECK(recv(sender, &c, 1, 0) == -1 && errno == ECONNREFUSED);
    CHECK(close(sender) == 0);
    puts("UDP PROBE PASS");
    return 0;
}
