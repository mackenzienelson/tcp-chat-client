/*
 * client.c — terminal client for the mycord chat service
 *
 * Author: Mackenzie Nelson
 *
 * Connects to a mycord server over TCP, logs in with $USER, and then runs
 * two threads:
 *   - The main thread reads lines from stdin, validates them, and sends them.
 *   - A receiver thread reads messages from the server and prints them,
 *     highlighting @mentions of this user in red with a terminal bell.
 *
 * Every message on the wire is a fixed 1064-byte packed struct (see message_t)
 * with integers in network byte order, so reads and writes always move one
 * whole struct at a time.
 *
 * Shutdown: Ctrl-D (EOF), Ctrl-C, or SIGTERM sends a LOGOUT and exits. If the
 * server sends DISCONNECT or closes the connection, the receiver thread wakes
 * the main thread so the client exits right away without sending a LOGOUT,
 * since the server has already closed the socket.
 */

#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netdb.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define USERNAME_SIZE 32
#define MESSAGE_SIZE  1024
#define DEFAULT_PORT  8080

static const char *COLOR_RED   = "\033[31m";
static const char *COLOR_GRAY  = "\033[90m";
static const char *COLOR_RESET = "\033[0m";

typedef enum {
    LOGIN        = 0,  /* outbound */
    LOGOUT       = 1,  /* outbound */
    MESSAGE_SEND = 2,  /* outbound */
    MESSAGE_RECV = 10, /* inbound  */
    DISCONNECT   = 12, /* inbound  */
    SYSTEM       = 13, /* inbound  */
} message_type_t;

/* Wire format: 4 + 4 + 32 + 1024 = 1064 bytes, no padding. */
typedef struct __attribute__((packed)) {
    uint32_t type;
    uint32_t timestamp;
    char     username[USERNAME_SIZE];
    char     message[MESSAGE_SIZE];
} message_t;

_Static_assert(sizeof(message_t) == 1064, "message_t must match the wire format");

typedef struct {
    struct sockaddr_in server;
    bool               quiet;     /* --quiet: no mention highlighting or bell */
    int                socket_fd;
    char               username[USERNAME_SIZE];
    pthread_t          main_thread;
} settings_t;

static settings_t settings = { .socket_fd = -1 };

/* Shared between threads and signal handlers. */
static volatile sig_atomic_t running = 1;
static volatile sig_atomic_t server_closed = 0; /* server sent DISCONNECT or hung up */

/* ── Setup ─────────────────────────────────────────────────────────────── */

static void print_help(int exit_code)
{
    FILE *out = (exit_code == 0) ? stdout : stderr;
    fprintf(out,
        "usage: ./client [-h] [--port PORT] [--ip IP] [--domain DOMAIN] [--quiet]\n"
        "\n"
        "mycord client\n"
        "\n"
        "options:\n"
        "  -h, --help            show this help message and exit\n"
        "  --port PORT           port to connect to (default: 8080)\n"
        "  --ip IP               IP to connect to (default: \"127.0.0.1\")\n"
        "  --domain DOMAIN       domain name to connect to (if a domain is given, IP must not be)\n"
        "  --quiet               do not perform alerts or mention highlighting\n"
        "\n"
        "examples:\n"
        "  ./client --port 1738          connect to a mycord server at 127.0.0.1:1738\n"
        "  ./client --domain example.com connect to a mycord server at example.com:8080\n");
    exit(exit_code);
}

/* Ctrl-C / SIGTERM: stop the main loop. Only async-signal-safe calls here. */
static void handle_termination(int sig)
{
    (void)sig;
    static const char msg[] = "\nReceived termination signal, shutting down.\n";
    ssize_t ignored = write(STDERR_FILENO, msg, sizeof msg - 1);
    (void)ignored;
    running = 0;
}

/* SIGUSR1 is sent by the receiver thread only to interrupt a blocking getline. */
static void handle_wakeup(int sig)
{
    (void)sig;
}

/* Installs handlers without SA_RESTART, so a blocked getline returns EINTR. */
static void install_signal_handlers(void)
{
    struct sigaction sa = {0};
    sigemptyset(&sa.sa_mask);

    sa.sa_handler = handle_termination;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    sa.sa_handler = handle_wakeup;
    sigaction(SIGUSR1, &sa, NULL);
}

/* Resolves a domain name to its first IPv4 address. */
static int resolve_domain(const char *domain, struct in_addr *out)
{
    struct addrinfo hints = {0};
    struct addrinfo *result = NULL;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    int rc = getaddrinfo(domain, NULL, &hints, &result);
    if (rc != 0) {
        fprintf(stderr, "Error: DNS resolution failed for %s: %s\n", domain, gai_strerror(rc));
        return -1;
    }

    *out = ((struct sockaddr_in *)result->ai_addr)->sin_addr;
    freeaddrinfo(result);
    return 0;
}

static int parse_port(const char *text, uint16_t *port)
{
    char *end = NULL;
    errno = 0;
    long value = strtol(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || value < 1 || value > 65535) {
        fprintf(stderr, "Error: Invalid port: %s\n", text);
        return -1;
    }
    *port = (uint16_t)value;
    return 0;
}

static int process_args(int argc, char *argv[])
{
    uint16_t port = DEFAULT_PORT;
    const char *ip_address = NULL;
    const char *domain = NULL;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];

        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            print_help(0);
        } else if (strcmp(arg, "--quiet") == 0) {
            settings.quiet = true;
        } else if (strcmp(arg, "--port") == 0 || strcmp(arg, "--ip") == 0 || strcmp(arg, "--domain") == 0) {
            if (++i >= argc) {
                fprintf(stderr, "Error: %s requires an argument.\n", arg);
                return -1;
            }
            if (strcmp(arg, "--port") == 0) {
                if (parse_port(argv[i], &port) != 0) return -1;
            } else if (strcmp(arg, "--ip") == 0) {
                ip_address = argv[i];
            } else {
                domain = argv[i];
            }
        } else {
            fprintf(stderr, "Error: Unknown argument %s\n", arg);
            print_help(1);
        }
    }

    if (ip_address && domain) {
        fprintf(stderr, "Error: Cannot specify both --ip and --domain\n");
        return -1;
    }

    settings.server.sin_family = AF_INET;
    settings.server.sin_port = htons(port);

    if (domain) {
        return resolve_domain(domain, &settings.server.sin_addr);
    }

    if (!ip_address) {
        ip_address = "127.0.0.1";
    }
    if (inet_pton(AF_INET, ip_address, &settings.server.sin_addr) != 1) {
        fprintf(stderr, "Error: Invalid IP address: %s\n", ip_address);
        return -1;
    }
    return 0;
}

static bool is_printable(const char *s)
{
    for (; *s != '\0'; s++) {
        if (!isprint((unsigned char)*s)) return false;
    }
    return true;
}

/* The username comes from $USER and must fit in the 32-byte field. */
static int load_username(void)
{
    const char *user = getenv("USER");
    if (!user || user[0] == '\0' || !is_printable(user)) {
        fprintf(stderr, "Error: Could not get a valid username from $USER.\n");
        return -1;
    }
    if (strlen(user) >= USERNAME_SIZE) {
        fprintf(stderr, "Error: Username is longer than %d characters.\n", USERNAME_SIZE - 1);
        return -1;
    }
    strcpy(settings.username, user);
    return 0;
}

/* ── Socket I/O ────────────────────────────────────────────────────────── */

/* read() and write() may move fewer bytes than asked, so loop until a whole
 * message is transferred. Returns n on success, 0 on EOF, -1 on error. */
static ssize_t read_full(int fd, void *buf, size_t n)
{
    size_t total = 0;
    while (total < n) {
        ssize_t r = read(fd, (char *)buf + total, n - total);
        if (r == 0) return 0;
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        total += (size_t)r;
    }
    return (ssize_t)total;
}

static int write_full(int fd, const void *buf, size_t n)
{
    size_t total = 0;
    while (total < n) {
        ssize_t w = write(fd, (const char *)buf + total, n - total);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        total += (size_t)w;
    }
    return 0;
}

/* Builds a message with only the given fields set and sends it. */
static int send_message(message_type_t type, const char *username, const char *text)
{
    message_t msg = {0};
    msg.type = htonl(type);
    if (username) strncpy(msg.username, username, USERNAME_SIZE - 1);
    if (text)     strncpy(msg.message, text, MESSAGE_SIZE - 1);
    return write_full(settings.socket_fd, &msg, sizeof msg);
}

/* ── Receiving ─────────────────────────────────────────────────────────── */

/* Prints text, wrapping every "@username" in a bell + red highlight. */
static void print_with_mentions(const char *text)
{
    char mention[USERNAME_SIZE + 1];
    snprintf(mention, sizeof mention, "@%s", settings.username);
    size_t mention_len = strlen(mention);

    const char *pos = text;
    const char *found;
    while ((found = strstr(pos, mention)) != NULL) {
        fwrite(pos, 1, (size_t)(found - pos), stdout);
        printf("\a%s%s%s", COLOR_RED, mention, COLOR_RESET);
        pos = found + mention_len;
    }
    printf("%s\n", pos);
}

static void print_chat_message(const message_t *msg)
{
    char timebuf[32];
    time_t t = (time_t)msg->timestamp;
    struct tm local;
    localtime_r(&t, &local);
    strftime(timebuf, sizeof timebuf, "%Y-%m-%d %H:%M:%S", &local);

    printf("[%s] %s: ", timebuf, msg->username);
    if (settings.quiet) {
        printf("%s\n", msg->message);
    } else {
        print_with_mentions(msg->message);
    }
}

static void *receive_thread(void *arg)
{
    (void)arg;
    message_t msg;

    while (running) {
        if (read_full(settings.socket_fd, &msg, sizeof msg) <= 0) {
            /* Hung up or errored. If we were shutting down anyway, this is expected. */
            if (running) {
                fprintf(stderr, "Error: Lost connection to the server.\n");
                server_closed = 1;
            }
            break;
        }

        /* The server may not null-terminate a full-length field. */
        msg.username[USERNAME_SIZE - 1] = '\0';
        msg.message[MESSAGE_SIZE - 1] = '\0';
        msg.timestamp = ntohl(msg.timestamp);

        switch (ntohl(msg.type)) {
        case MESSAGE_RECV:
            print_chat_message(&msg);
            break;
        case SYSTEM:
            printf("%s[SYSTEM] %s%s\n", COLOR_GRAY, msg.message, COLOR_RESET);
            break;
        case DISCONNECT:
            printf("%s[DISCONNECT] %s%s\n", COLOR_RED, msg.message, COLOR_RESET);
            server_closed = 1;
            break;
        default:
            fprintf(stderr, "Error: Unknown message type %u\n", ntohl(msg.type));
            break;
        }
        fflush(stdout);

        if (server_closed) break;
    }

    /* Wake the main thread if it is blocked waiting for input. */
    running = 0;
    pthread_kill(settings.main_thread, SIGUSR1);
    return NULL;
}

/* ── Sending ───────────────────────────────────────────────────────────── */

/* Reads stdin until EOF, a signal, or the server closing. Returns the exit code. */
static int input_loop(void)
{
    char *line = NULL;
    size_t cap = 0;
    int exit_code = 0;

    while (running) {
        ssize_t len = getline(&line, &cap, stdin);
        if (len < 0) {
            break; /* EOF (Ctrl-D), or EINTR from a signal / receiver wakeup */
        }

        line[strcspn(line, "\n")] = '\0';
        size_t msg_len = strlen(line);

        if (msg_len == 0) {
            continue;
        }
        if (msg_len > MESSAGE_SIZE - 1) {
            fprintf(stderr, "Error: Message is longer than %d characters.\n", MESSAGE_SIZE - 1);
            continue;
        }
        if (!is_printable(line)) {
            fprintf(stderr, "Error: Message contains non-printable characters.\n");
            continue;
        }

        if (send_message(MESSAGE_SEND, NULL, line) != 0) {
            fprintf(stderr, "Error: Failed to send message.\n");
            exit_code = 1;
            break;
        }
    }

    free(line);
    return exit_code;
}

/* ── Main ──────────────────────────────────────────────────────────────── */

int main(int argc, char *argv[])
{
    install_signal_handlers();
    settings.main_thread = pthread_self();

    if (process_args(argc, argv) != 0) return 1;
    if (load_username() != 0) return 1;

    settings.socket_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (settings.socket_fd < 0) {
        perror("socket");
        return 1;
    }
    if (connect(settings.socket_fd, (struct sockaddr *)&settings.server, sizeof settings.server) < 0) {
        perror("connect");
        close(settings.socket_fd);
        return 1;
    }

    if (send_message(LOGIN, settings.username, NULL) != 0) {
        fprintf(stderr, "Error: Failed to send LOGIN.\n");
        close(settings.socket_fd);
        return 1;
    }

    pthread_t receiver;
    if (pthread_create(&receiver, NULL, receive_thread, NULL) != 0) {
        fprintf(stderr, "Error: Failed to create receiver thread.\n");
        close(settings.socket_fd);
        return 1;
    }

    int exit_code = input_loop();
    running = 0;

    /* A server that already disconnected us must not get any more data. */
    if (!server_closed) {
        send_message(LOGOUT, NULL, NULL);
    }

    /* Unblock the receiver's read() so it can exit, then clean up. */
    shutdown(settings.socket_fd, SHUT_RDWR);
    pthread_join(receiver, NULL);
    close(settings.socket_fd);

    return server_closed ? 1 : exit_code;
}
