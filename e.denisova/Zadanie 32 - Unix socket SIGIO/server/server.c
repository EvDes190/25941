#include <sys/types.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/file.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SOCKET_PATH "socket"
#define BUFFER_SIZE 4096
#define MAX_CLIENTS 64

static volatile sig_atomic_t io_pending = 0;
static volatile sig_atomic_t stop_requested = 0;

static void on_io(int signal_number)
{
    (void)signal_number;
    io_pending = 1;
}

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

static int make_async(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0)
        return -1;
    if (fcntl(fd, F_SETOWN, getpid()) < 0)
        return -1;
    return fcntl(fd, F_SETFL, flags | FNDELAY | FASYNC);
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

static int accept_ready(int listener, int clients[MAX_CLIENTS])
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
        if (make_async(fd) < 0) {
            perror("configure client socket");
            close(fd);
            continue;
        }
        for (i = 0; i < MAX_CLIENTS && clients[i] >= 0; ++i)
            ;
        if (i == MAX_CLIENTS) {
            fprintf(stderr, "Client limit reached, connection closed.\n");
            close(fd);
        } else {
            clients[i] = fd;
        }
    }
}

static int read_ready(int *fd_pointer)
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
    sigset_t io_set;
    sigset_t original_mask;
    sigset_t wait_mask;
    int i;
    int result = EXIT_FAILURE;

    for (i = 0; i < MAX_CLIENTS; ++i)
        clients[i] = -1;

    memset(&action, 0, sizeof(action));
    sigemptyset(&action.sa_mask);
    action.sa_handler = on_io;
    if (sigaction(SIGIO, &action, NULL) < 0) {
        perror("sigaction SIGIO");
        return EXIT_FAILURE;
    }
    action.sa_handler = on_stop;
    if (sigaction(SIGINT, &action, NULL) < 0 ||
        sigaction(SIGTERM, &action, NULL) < 0) {
        perror("sigaction stop");
        return EXIT_FAILURE;
    }

    sigemptyset(&io_set);
    sigaddset(&io_set, SIGIO);
    if (sigprocmask(SIG_BLOCK, &io_set, &original_mask) < 0) {
        perror("sigprocmask");
        return EXIT_FAILURE;
    }
    wait_mask = original_mask;
    sigdelset(&wait_mask, SIGIO);

    listener = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listener < 0) {
        perror("socket");
        goto cleanup;
    }
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    strcpy(address.sun_path, SOCKET_PATH);
    (void)unlink(SOCKET_PATH);
    if (bind(listener, (struct sockaddr *)&address, sizeof(address)) < 0) {
        perror("bind");
        goto cleanup;
    }
    if (listen(listener, MAX_CLIENTS) < 0 || make_async(listener) < 0) {
        perror("listen or configure asynchronous socket");
        goto cleanup;
    }

    printf("SIGIO server is listening for up to %d clients. Press Ctrl+C to stop.\n",
           MAX_CLIENTS);
    fflush(stdout);

    /* Scan once after setup, then wait for signal-driven readiness. */
    io_pending = 1;
    while (!stop_requested) {
        if (!io_pending && !stop_requested)
            (void)sigsuspend(&wait_mask);
        io_pending = 0;
        if (stop_requested)
            break;

        if (accept_ready(listener, clients) < 0) {
            perror("accept");
            goto cleanup;
        }
        for (i = 0; i < MAX_CLIENTS; ++i) {
            if (clients[i] >= 0 && read_ready(&clients[i]) < 0) {
                perror("write stdout");
                goto cleanup;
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
    (void)sigprocmask(SIG_SETMASK, &original_mask, NULL);
    return result;
}
