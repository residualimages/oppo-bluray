#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define PLUGIN_VERSION "1.2.0"
#define DEFAULT_SOCK_PATH "/tmp/plugins/oppo-bluray.sock"
#define KEEPALIVE_INTERVAL_SEC 15
#define CONNECT_TIMEOUT_MS 2000
#define INITIAL_SETTLE_MS 150
#define MAX_CMD_LEN 160
#define MAX_STR_LEN 128
#define RECV_BUF_SIZE 1024

typedef struct {
    const char *name;
    const char *oppo_code;
} CommandEntry;

static const CommandEntry COMMAND_TABLE[] = {
    {"PowerOn",        "PON"},
    {"PowerOff",       "POF"},
    {"PowerToggle",    "POW"},
    {"Play",           "PLA"},
    {"Pause",          "PAU"},
    {"Stop",           "STP"},
    {"Next",           "NXT"},
    {"Previous",       "PRE"},
    {"FastForward",    "FWD"},
    {"Rewind",         "REV"},
    {"Eject",          "EJT"},
    {"Home",           "HOM"},
    {"TopMenu",        "TTL"},
    {"PopUpMenu",      "MNU"},
    {"DirectionUp",    "NUP"},
    {"DirectionDown",  "NDN"},
    {"DirectionLeft",  "NLT"},
    {"DirectionRight", "NRT"},
    {"Select",         "SEL"},
    {"Return",         "RET"},
    {"Info",           "OSD"},
    {"Subtitle",       "SUB"},
    {"Audio",          "AUD"},
    {"Source",         "SRC"},
    {"Resolution",     "HDM"},
    {"HDR",            "HDR"},
    {"PureAudio",      "PUR"},
    {"Dimmer",         "DIM"},
    {"Setup",          "SET"},
    {"Red",            "RED"},
    {"Green",          "GRN"},
    {"Blue",           "BLU"},
    {"Yellow",         "YEL"},
    {"VolumeUp",       "VUP"},
    {"VolumeDown",     "VDN"},
    {"Mute",           "MUT"},
    {"Number0",        "NU0"},
    {"Number1",        "NU1"},
    {"Number2",        "NU2"},
    {"Number3",        "NU3"},
    {"Number4",        "NU4"},
    {"Number5",        "NU5"},
    {"Number6",        "NU6"},
    {"Number7",        "NU7"},
    {"Number8",        "NU8"},
    {"Number9",        "NU9"}
};

#define COMMAND_COUNT (sizeof(COMMAND_TABLE) / sizeof(COMMAND_TABLE[0]))

typedef struct {
    char device_id[MAX_STR_LEN];
    char ip_address[MAX_STR_LEN];
    int port;
    int tcp_fd;
    char rx_buf[RECV_BUF_SIZE];
    size_t rx_len;
    time_t last_activity;
    char power_state[32];
    char playback_state[32];
} DeviceSession;

static volatile sig_atomic_t g_running = 1;
static DeviceSession g_session;

static void handle_signal(int sig) {
    (void)sig;
    g_running = 0;
}

static void sleep_ms(int ms) {
    if (ms <= 0) return;
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
    }
}

static const char *lookup_oppo_code(const char *cmd_name) {
    if (!cmd_name || !cmd_name[0]) return NULL;
    const char *p = cmd_name;
    if (strncmp(p, "PLUGIN:", 7) == 0) {
        const char *second_colon = strchr(p + 7, ':');
        if (second_colon && second_colon[1]) {
            p = second_colon + 1;
        }
    }
    for (size_t i = 0; i < COMMAND_COUNT; i++) {
        if (strcmp(COMMAND_TABLE[i].name, p) == 0) {
            return COMMAND_TABLE[i].oppo_code;
        }
    }
    if (strlen(p) == 3 && isupper((unsigned char)p[0]) &&
        isupper((unsigned char)p[1]) && isalnum((unsigned char)p[2])) {
        return p;
    }
    return NULL;
}

static bool json_get_string(const char *json, const char *key, char *out, size_t out_sz) {
    if (!json || !key || !out || out_sz == 0) return false;
    char pattern[MAX_STR_LEN];
    int n = snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    if (n <= 0 || (size_t)n >= sizeof(pattern)) return false;

    const char *pos = json;
    while ((pos = strstr(pos, pattern)) != NULL) {
        const char *after_key = pos + n;
        while (*after_key == ' ' || *after_key == '\t' || *after_key == '\r' || *after_key == '\n') {
            after_key++;
        }
        if (*after_key == ':') {
            const char *val = after_key + 1;
            while (*val == ' ' || *val == '\t' || *val == '\r' || *val == '\n') {
                val++;
            }
            if (*val == '"') {
                val++;
                size_t idx = 0;
                while (*val && *val != '"' && idx + 1 < out_sz) {
                    if (*val == '\\' && val[1]) {
                        val++;
                    }
                    out[idx++] = *val++;
                }
                out[idx] = '\0';
                return true;
            }
            return false;
        }
        pos = after_key;
    }
    return false;
}

static bool json_get_int(const char *json, const char *key, int *out_val) {
    if (!json || !key || !out_val) return false;
    char pattern[MAX_STR_LEN];
    int n = snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    if (n <= 0 || (size_t)n >= sizeof(pattern)) return false;

    const char *pos = json;
    while ((pos = strstr(pos, pattern)) != NULL) {
        const char *after_key = pos + n;
        while (*after_key == ' ' || *after_key == '\t' || *after_key == '\r' || *after_key == '\n') {
            after_key++;
        }
        if (*after_key == ':') {
            const char *val = after_key + 1;
            while (*val == ' ' || *val == '\t' || *val == '\r' || *val == '\n') {
                val++;
            }
            if (*val == '"') val++;
            char *endptr = NULL;
            long parsed = strtol(val, &endptr, 10);
            if (endptr != val) {
                *out_val = (int)parsed;
                return true;
            }
            return false;
        }
        pos = after_key;
    }
    return false;
}

static void session_close_tcp(DeviceSession *s) {
    if (s->tcp_fd >= 0) {
        close(s->tcp_fd);
        s->tcp_fd = -1;
    }
    s->rx_len = 0;
}

static bool session_connect_tcp(DeviceSession *s, bool is_fresh_connect) {
    if (!s->ip_address[0]) return false;
    if (s->port <= 0) s->port = 23;

    if (s->tcp_fd >= 0) {
        struct pollfd pfd;
        pfd.fd = s->tcp_fd;
        pfd.events = POLLIN | POLLERR | POLLHUP;
        pfd.revents = 0;
        int rc = poll(&pfd, 1, 0);
        if (rc > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
            session_close_tcp(s);
        } else if (rc > 0 && (pfd.revents & POLLIN)) {
            char probe;
            ssize_t r = recv(s->tcp_fd, &probe, 1, MSG_PEEK | MSG_DONTWAIT);
            if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                session_close_tcp(s);
            }
        }
    }

    if (s->tcp_fd >= 0) {
        return true;
    }

    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", s->port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    if (getaddrinfo(s->ip_address, port_str, &hints, &res) != 0 || !res) {
        return false;
    }

    int fd = -1;
    for (struct addrinfo *rp = res; rp != NULL; rp = rp->ai_next) {
        fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) continue;

        int flags = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);

        int rc = connect(fd, rp->ai_addr, rp->ai_addrlen);
        if (rc == 0) {
            fcntl(fd, F_SETFL, flags);
            break;
        }
        if (errno == EINPROGRESS) {
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            if (poll(&pfd, 1, CONNECT_TIMEOUT_MS) > 0 && (pfd.revents & POLLOUT)) {
                int so_err = 0;
                socklen_t len = sizeof(so_err);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len) == 0 && so_err == 0) {
                    fcntl(fd, F_SETFL, flags);
                    break;
                }
            }
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);

    if (fd < 0) {
        return false;
    }

    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));

    s->tcp_fd = fd;
    s->rx_len = 0;
    s->last_activity = time(NULL);

    if (is_fresh_connect) {
        sleep_ms(INITIAL_SETTLE_MS);
    }

    return true;
}

static bool session_send_raw(DeviceSession *s, const char *wire_cmd) {
    size_t len = strlen(wire_cmd);
    for (int attempt = 0; attempt < 2; attempt++) {
        bool was_closed = (s->tcp_fd < 0);
        if (!session_connect_tcp(s, was_closed)) {
            return false;
        }
        size_t sent = 0;
        bool failed = false;
        while (sent < len) {
            ssize_t w = send(s->tcp_fd, wire_cmd + sent, len - sent, MSG_NOSIGNAL);
            if (w <= 0) {
                if (w < 0 && errno == EINTR) continue;
                failed = true;
                break;
            }
            sent += (size_t)w;
        }
        if (!failed && sent == len) {
            s->last_activity = time(NULL);
            return true;
        }
        session_close_tcp(s);
    }
    return false;
}

static void parse_oppo_line(DeviceSession *s, const char *line) {
    while (*line == ' ' || *line == '\t' || *line == '\r' || *line == '\n') {
        line++;
    }
    if (*line != '@') return;
    line++;

    if (strncmp(line, "QPW", 3) == 0 || strncmp(line, "UPW", 3) == 0) {
        if (strstr(line, "ON")) {
            snprintf(s->power_state, sizeof(s->power_state), "on");
        } else if (strstr(line, "OFF")) {
            snprintf(s->power_state, sizeof(s->power_state), "off");
        }
    } else if (strncmp(line, "QPL", 3) == 0 || strncmp(line, "UPL", 3) == 0) {
        if (strstr(line, "PLAY")) {
            snprintf(s->playback_state, sizeof(s->playback_state), "playing");
        } else if (strstr(line, "PAUSE")) {
            snprintf(s->playback_state, sizeof(s->playback_state), "paused");
        } else if (strstr(line, "STOP")) {
            snprintf(s->playback_state, sizeof(s->playback_state), "stopped");
        } else if (strstr(line, "OPEN")) {
            snprintf(s->playback_state, sizeof(s->playback_state), "tray_open");
        } else if (strstr(line, "CLOSE")) {
            snprintf(s->playback_state, sizeof(s->playback_state), "tray_closed");
        } else if (strstr(line, "NO DISC")) {
            snprintf(s->playback_state, sizeof(s->playback_state), "no_disc");
        } else if (strstr(line, "LOADING")) {
            snprintf(s->playback_state, sizeof(s->playback_state), "loading");
        } else if (strstr(line, "HOME")) {
            snprintf(s->playback_state, sizeof(s->playback_state), "home");
        } else if (strstr(line, "SETUP")) {
            snprintf(s->playback_state, sizeof(s->playback_state), "setup");
        }
    }
}

static void session_drain_tcp(DeviceSession *s) {
    if (s->tcp_fd < 0) return;
    char tmp[256];
    for (;;) {
        ssize_t r = recv(s->tcp_fd, tmp, sizeof(tmp), MSG_DONTWAIT);
        if (r == 0) {
            session_close_tcp(s);
            return;
        }
        if (r < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            session_close_tcp(s);
            return;
        }
        s->last_activity = time(NULL);
        for (ssize_t i = 0; i < r; i++) {
            char c = tmp[i];
            if (c == '\r' || c == '\n') {
                if (s->rx_len > 0) {
                    s->rx_buf[s->rx_len] = '\0';
                    parse_oppo_line(s, s->rx_buf);
                    s->rx_len = 0;
                }
            } else if (s->rx_len + 1 < sizeof(s->rx_buf)) {
                s->rx_buf[s->rx_len++] = c;
            } else {
                s->rx_len = 0;
            }
        }
    }
}

static void handle_ipc_datagram(DeviceSession *s, const char *payload) {
    char cmd[MAX_STR_LEN] = {0};
    char action[MAX_STR_LEN] = {0};
    char dev_id[MAX_STR_LEN] = {0};
    char new_ip[MAX_STR_LEN] = {0};
    int new_port = 0;

    json_get_string(payload, "action", action, sizeof(action));
    if (strcmp(action, "release") == 0) {
        return;
    }

    bool target_changed = false;
    if (json_get_string(payload, "device_id", dev_id, sizeof(dev_id)) && dev_id[0]) {
        if (strcmp(s->device_id, dev_id) != 0) {
            snprintf(s->device_id, sizeof(s->device_id), "%s", dev_id);
        }
    }
    if (json_get_string(payload, "ip_address", new_ip, sizeof(new_ip)) && new_ip[0]) {
        if (strcmp(s->ip_address, new_ip) != 0) {
            snprintf(s->ip_address, sizeof(s->ip_address), "%s", new_ip);
            target_changed = true;
        }
    }
    if (json_get_int(payload, "port", &new_port) && new_port > 0) {
        if (s->port != new_port) {
            s->port = new_port;
            target_changed = true;
        }
    }

    if (target_changed) {
        session_close_tcp(s);
    }

    if (!json_get_string(payload, "command", cmd, sizeof(cmd)) || !cmd[0]) {
        return;
    }

    const char *oppo_code = lookup_oppo_code(cmd);
    if (!oppo_code) {
        fprintf(stderr, "[oppo-bluray] Unknown command: %s\n", cmd);
        return;
    }

    char wire[MAX_CMD_LEN];
    snprintf(wire, sizeof(wire), "#%s\r", oppo_code);
    if (!session_send_raw(s, wire)) {
        fprintf(stderr, "[oppo-bluray] Failed to send %s to %s:%d\n",
                oppo_code, s->ip_address, s->port);
    }
}

static int open_ipc_socket(const char *sock_path) {
    size_t path_len = strlen(sock_path);
    struct sockaddr_un addr;
    if (path_len >= sizeof(addr.sun_path)) {
        fprintf(stderr, "[oppo-bluray] Socket path too long: %s\n", sock_path);
        return -1;
    }

    unlink(sock_path);

    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0) {
        perror("[oppo-bluray] socket(AF_UNIX)");
        return -1;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, sock_path, path_len + 1);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("[oppo-bluray] bind(AF_UNIX)");
        close(fd);
        return -1;
    }

    return fd;
}

int main(int argc, char **argv) {
    memset(&g_session, 0, sizeof(g_session));
    g_session.tcp_fd = -1;
    g_session.port = 23;
    snprintf(g_session.power_state, sizeof(g_session.power_state), "unknown");
    snprintf(g_session.playback_state, sizeof(g_session.playback_state), "unknown");

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-v") == 0) {
            printf("oppo-bluray %s\n", PLUGIN_VERSION);
            return 0;
        }
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: oppo-bluray [--version] [--help] [--ip IP] [--port PORT]\n");
            return 0;
        }
        if (strcmp(argv[i], "--ip") == 0 && i + 1 < argc) {
            snprintf(g_session.ip_address, sizeof(g_session.ip_address), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            g_session.port = atoi(argv[++i]);
        }
    }

    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);
    signal(SIGPIPE, SIG_IGN);

    const char *env_sock = getenv("HARMONY_SOCKET");
    const char *sock_path = (env_sock && env_sock[0]) ? env_sock : DEFAULT_SOCK_PATH;

    int ipc_fd = open_ipc_socket(sock_path);
    if (ipc_fd < 0) {
        return 1;
    }

    while (g_running) {
        struct pollfd pfds[2];
        nfds_t nfds = 1;
        pfds[0].fd = ipc_fd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;

        if (g_session.tcp_fd >= 0) {
            pfds[1].fd = g_session.tcp_fd;
            pfds[1].events = POLLIN;
            pfds[1].revents = 0;
            nfds = 2;
        }

        int rc = poll(pfds, nfds, 1000);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (pfds[0].revents & POLLIN) {
            char buf[2048];
            ssize_t n = recvfrom(ipc_fd, buf, sizeof(buf) - 1, 0, NULL, NULL);
            if (n > 0) {
                buf[n] = '\0';
                handle_ipc_datagram(&g_session, buf);
            }
        }

        if (nfds == 2 && (pfds[1].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL))) {
            session_drain_tcp(&g_session);
        }

        if (g_session.tcp_fd >= 0) {
            time_t now = time(NULL);
            if (now - g_session.last_activity >= KEEPALIVE_INTERVAL_SEC) {
                session_send_raw(&g_session, "#QPW\r");
            }
        }
    }

    session_close_tcp(&g_session);
    close(ipc_fd);
    unlink(sock_path);
    return 0;
}
