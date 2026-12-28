#include <sys/types.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SOCKET_PATH "socket"
#define BUFFER_SIZE 4096
#define MAX_CLIENTS 64

static volatile sig_atomic_t stop_requested = 0;

static void on_stop(int signal_number)
{
    (void)signal_number;
    stop_requested = 1;
}

static int write_all(int fd, const char *data, size_t length)
{
    while (length > 0) {
        ssize_t written = write(fd, data, length);
        if (written < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (written == 0)
            return -1;
        data += written;
        length -= (size_t)written;
    }
    return 0;
}

static int set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0)
        return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static int print_uppercase_chunk(char *buffer, size_t length)
{
    size_t i;
    for (i = 0; i < length; ++i) {
        unsigned char ch = (unsigned char)buffer[i];
        buffer[i] = (ch == '\0') ? '\n' : (char)toupper(ch);
    }
    return write_all(STDOUT_FILENO, buffer, length);
}

static int accept_clients(int listener, int clients[MAX_CLIENTS])
{
    for (;;) {
        int fd = accept(listener, NULL, NULL);
        int i;
        if (fd < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return 0;
            return -1;
        }

        if (set_nonblocking(fd) < 0) {
            perror("fcntl client");
            close(fd);
            continue;
        }
        for (i = 0; i < MAX_CLIENTS && clients[i] >= 0; ++i)
            ;
        if (i == MAX_CLIENTS) {
            fprintf(stderr, "Client limit reached, connection refused.\n");
            close(fd);
        } else {
            clients[i] = fd;
        }
    }
}

static int read_client(int *fd_pointer)
{
    char buffer[BUFFER_SIZE];
    for (;;) {
        ssize_t count = read(*fd_pointer, buffer, sizeof(buffer));
        if (count > 0) {
            if (print_uppercase_chunk(buffer, (size_t)count) < 0)
                return -1;
            continue;
        }
        if (count == 0) {
            close(*fd_pointer);
            *fd_pointer = -1;
            return 0;
        }
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return 0;
        perror("read client");
        close(*fd_pointer);
        *fd_pointer = -1;
        return 0;
    }
}

int main(void)
{
    int listener = -1;
    int clients[MAX_CLIENTS];
    struct sockaddr_un address;
    struct sigaction action;
    int i;
    int result = EXIT_FAILURE;

    for (i = 0; i < MAX_CLIENTS; ++i)
        clients[i] = -1;

    memset(&action, 0, sizeof(action));
    action.sa_handler = on_stop;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) < 0 ||
        sigaction(SIGTERM, &action, NULL) < 0) {
        perror("sigaction");
        return EXIT_FAILURE;
    }

    listener = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listener < 0) {
        perror("socket");
        return EXIT_FAILURE;
    }
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    strcpy(address.sun_path, SOCKET_PATH);
    (void)unlink(SOCKET_PATH);
    if (bind(listener, (struct sockaddr *)&address, sizeof(address)) < 0) {
        perror("bind");
        goto cleanup;
    }
    if (listen(listener, MAX_CLIENTS) < 0 || set_nonblocking(listener) < 0) {
        perror("listen or fcntl");
        goto cleanup;
    }

    printf("Server is listening for up to %d clients. Press Ctrl+C to stop.\n",
           MAX_CLIENTS);
    fflush(stdout);

    while (!stop_requested) {
        struct pollfd poll_fds[MAX_CLIENTS + 1];
        int slot_for_poll[MAX_CLIENTS + 1];
        nfds_t used = 1;
        int ready;

        poll_fds[0].fd = listener;
        poll_fds[0].events = POLLIN;
        poll_fds[0].revents = 0;
        slot_for_poll[0] = -1;
        for (i = 0; i < MAX_CLIENTS; ++i) {
            if (clients[i] >= 0) {
                poll_fds[used].fd = clients[i];
                poll_fds[used].events = POLLIN;
                poll_fds[used].revents = 0;
                slot_for_poll[used] = i;
                ++used;
            }
        }

        ready = poll(poll_fds, used, -1);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            perror("poll");
            goto cleanup;
        }
        if (poll_fds[0].revents & POLLIN) {
            if (accept_clients(listener, clients) < 0) {
                perror("accept");
                goto cleanup;
            }
        }
        for (i = 1; i < (int)used; ++i) {
            int slot = slot_for_poll[i];
            if (slot >= 0 && clients[slot] >= 0 &&
                (poll_fds[i].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
                if (read_client(&clients[slot]) < 0) {
                    perror("write stdout");
                    goto cleanup;
                }
            }
        }
    }
    result = EXIT_SUCCESS;

cleanup:
    for (i = 0; i < MAX_CLIENTS; ++i) {
        if (clients[i] >= 0)
            close(clients[i]);
    }
    if (listener >= 0)
        close(listener);
    (void)unlink(SOCKET_PATH);
    return result;
}
