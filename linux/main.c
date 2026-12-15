#include "linux.h"
#include "linux_errno.h"

#include <dispatch/dispatch.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

static bool verbose;
static bool raw;
static struct termios cooked;
static struct linux_terminal *session;
static dispatch_semaphore_t session_exited;

static void restore_terminal(void) {
    if (raw) {
        tcsetattr(STDIN_FILENO, TCSANOW, &cooked);
    }
}

static void write_all(int fd, const char *data, size_t size) {
    while (size > 0) {
        ssize_t written = write(fd, data, size);
        if (written < 0) {
            return;
        }
        data += written;
        size -= (size_t)written;
    }
}

static void write_lines(int fd, const char *data, size_t size) {
    while (size > 0) {
        const char *end = memchr(data, '\n', size);
        size_t length = end != NULL ? (size_t)(end - data) : size;
        write_all(fd, data, length);
        if (end == NULL) {
            return;
        }
        write_all(fd, raw ? "\r\n" : "\n", raw ? 2 : 1);
        data += length + 1;
        size -= length + 1;
    }
}

static void log_write(const char *data, size_t size) {
    if (verbose) {
        write_lines(STDERR_FILENO, data, size);
    }
}

static void console_output(void *opaque, const char *data, size_t size) {
    (void)opaque;
    if (verbose) {
        write_all(STDERR_FILENO, data, size);
    }
}

static void ignore_output(void *opaque, const char *data, size_t size) {
    (void)opaque;
    (void)data;
    (void)size;
}

static void panicked(const char *message) {
    restore_terminal();
    fprintf(stderr, "Kernel panic: %s\n", message);
}

static void stopped(bool reboot) {
    (void)reboot;
    restore_terminal();
    exit(1);
}

static size_t pasteboard_read(char *data, size_t size) {
    (void)data;
    (void)size;
    return 0;
}

static void pasteboard_write(const char *data, size_t size) {
    (void)data;
    (void)size;
}

static void ignore(void) {}

static int64_t iosfs_call(struct ish_iosfs_op *op) {
    (void)op;
    return -LINUX_ENOSYS;
}

static size_t terminal_room(void *opaque) {
    (void)opaque;
    return 1 << 16;
}

static void terminal_output(void *opaque, const char *data, size_t size) {
    (void)opaque;
    write_all(STDOUT_FILENO, data, size);
}

static void terminal_exited(void *opaque) {
    (void)opaque;
    dispatch_semaphore_signal(session_exited);
}

static void *read_input(void *argument) {
    (void)argument;
    char buffer[4096];
    for (;;) {
        ssize_t count = read(STDIN_FILENO, buffer, sizeof(buffer));
        if (count <= 0) {
            linux_terminal_input(session, "\x04", 1);
            return NULL;
        }
        linux_terminal_input(session, buffer, (size_t)count);
    }
}

int main(int argc, char **argv) {
    int option;
    while ((option = getopt(argc, argv, "v")) != -1) {
        if (option != 'v') {
            return 2;
        }
        verbose = true;
    }
    if (optind == argc) {
        fprintf(stderr, "usage: %s [-v] <root> [command...]\n", argv[0]);
        return 2;
    }
    const char *root = argv[optind++];
    const char *const login[] = {"/bin/login", "-f", "root", NULL};
    const char *const *command = optind < argc ? (const char *const *)&argv[optind] : login;

    char *jit_error;
    if (!linux_jit_prepare(&jit_error)) {
        if (verbose) {
            fprintf(stderr, "Interpreting, as code cannot be compiled: %s\n", jit_error);
        }
        free(jit_error);
    }

    int err = linux_boot(&(struct linux_config){
        .root = root,
        .init = (const char *const[]){"/sbin/init", NULL},
        .hostname = "ish",
        .consoles =
            {
                {.room = terminal_room, .output = console_output},
                {.room = terminal_room, .output = ignore_output},
                {.room = terminal_room, .output = ignore_output},
                {.room = terminal_room, .output = ignore_output},
                {.room = terminal_room, .output = ignore_output},
                {.room = terminal_room, .output = ignore_output},
            },
        .log = log_write,
        .panic = panicked,
        .stopped = stopped,
        .pasteboard_read = pasteboard_read,
        .pasteboard_write = pasteboard_write,
        .location_start = ignore,
        .location_stop = ignore,
        .iosfs_call = iosfs_call,
    });
    if (err < 0) {
        fprintf(stderr, "%s: cannot boot %s: %s\n", argv[0], root, strerror(-err));
        return 1;
    }

    struct winsize size = {.ws_col = 80, .ws_row = 24};
    if (tcgetattr(STDIN_FILENO, &cooked) == 0) {
        struct termios attributes = cooked;
        cfmakeraw(&attributes);
        tcsetattr(STDIN_FILENO, TCSANOW, &attributes);
        raw = true;
        ioctl(STDIN_FILENO, TIOCGWINSZ, &size);
    }
    session_exited = dispatch_semaphore_create(0);
    const char *const envp[] = {
        "TERM=xterm-256color",
        "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
        "HOME=/root",
        NULL,
    };
    int pid = linux_session_start(command, envp, NULL, size.ws_col, size.ws_row,
                                  &(struct linux_terminal_callbacks){
                                      .room = terminal_room,
                                      .output = terminal_output,
                                      .exited = terminal_exited,
                                  },
                                  &session);
    if (pid < 0) {
        restore_terminal();
        fprintf(stderr, "%s: cannot run %s: %s\n", argv[0], command[0], strerror(-pid));
        return 1;
    }

    signal(SIGWINCH, SIG_IGN);
    dispatch_source_t resized =
        dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGWINCH, 0, dispatch_get_global_queue(0, 0));
    dispatch_source_set_event_handler(resized, ^{
        struct winsize size;
        if (ioctl(STDIN_FILENO, TIOCGWINSZ, &size) == 0) {
            linux_terminal_resize(session, size.ws_col, size.ws_row);
        }
    });
    dispatch_resume(resized);
    pthread_t input;
    pthread_create(&input, NULL, read_input, NULL);

    dispatch_semaphore_wait(session_exited, DISPATCH_TIME_FOREVER);
    restore_terminal();
    linux_sync();
    return 0;
}
