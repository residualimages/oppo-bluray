#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define PLUGIN_VERSION "1.1.9"
#define DEFAULT_SOCK_PATH "/tmp/plugins/oppo-bluray.sock"
#define KEEPALIVE_INTERVAL_SEC 15
#define CONNECT_TIMEOUT_SEC 3
#define RX_BUF_SIZE 2048
#define IPC_BUF_SIZE 4096

typedef struct {
    const char *name;
    const char *code;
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
    {"TopMenu",        "MNU"},
    {"PopUpMenu",      "TTL"},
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
    {"Yellow",         "YLW"},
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
    {"Number9",        "NU9"},
    {NULL,             NULL}
};

typedef struct {
    char device_id[64];
    char ip_address[128];
    int port;
    char model[32];
    int tcp_fd;
    time_t last_activity;
    char rx_buf[RX_BUF_SIZE];
    size_t rx_len;
    char power_state[32];
    char playback_state[32];
} PlayerState;

static volatile sig_atomic_t g_running = 1;

static void handle_signal(int sig) {
    (void)sig;
    g_running = 0;
}

static time_t now_monotonic(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return ts.tv_sec;
    }
    return time(NULL);
}

static int default_port_for_model(const char *model) {
    if (!model || !model[0]) return 23;
    if (strcmp(model, "bdp-10x") == 0 || strcmp(model, "bdp-9x") == 0) return 48360;
    if (strcmp(model, "bdp-83") == 0) return 19999;
    if (strcmp(model, "magnetar") == 0) return 8102;
    return 23;
}

static const char *lookup_command_code(const char *cmd_name) {
    if (!cmd_name || !cmd_name[0]) return NULL;
    const char *prefix = "PLUGIN:oppo-bluray:";
    size_t plen = strlen(prefix);
    if (strncmp(cmd_name, prefix, plen) == 0) {
        cmd_name += plen;
    }
    for (size_t i = 0; COMMAND_TABLE[i].name != NULL; i++) {
        if (strcmp(COMMAND_TABLE[i].name, cmd_name) == 0) {
            return COMMAND_TABLE[i].code;
        }
    }
    return NULL;
}

/* Strict JSON key finder requiring '"' + key + '"' followed by ':' */
static const char *json_find_value(const char *json, const char *key) {
    if (!json || !key) return NULL;
    char pattern[128];
    int n = snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    if (n <= 0 || (size_t)n >= sizeof(pattern)) return NULL;

    const char *p = json;
    while ((p = strstr(p, pattern)) != NULL) {
        const char *after = p + n;
        while (*after == ' ' || *after == '\t' || *after == '\r' || *after == '\n') {
            after++;
        }
        if (*after == ':') {
            after++;
            while (*after == ' ' || *after == '\t' || *after == '\r' || *after == '\n') {
                after++;
            }
            return after;
        }
        p += n;
    }
    return NULL;
}

static bool json_get_string(const char *json, const char *key, char *out, size_t out_size) {
    if (!out || out_size == 0) return false;
    out[0] = '\0';
    const char *v = json_find_value(json, key);
    if (!v || *v != '"') return false;
    v++;

    size_t i = 0;
    while (*v && *v != '"' && i + 1 < out_size) {
        if (*v == '\\' && *(v + 1)) {
            v++;
        }
        out[i++] = *v++;
    }
    out[i] = '\0';
    return (*v == '"');
}

static bool json_get_int(const char *json, const char *key, int *out_val) {
    const char *v = json_find_value(json, key);
    if (!v) return false;
    if (*v == '"') v++;
    if (!isdigit((unsigned char)*v) && *v != '-') return false;
    char *endptr = NULL;
    long val = strtol(v, &endptr, 10);
    if (endptr == v) return false;
    if (out_val) *out_val = (int)val;
    return true;
}

static void close_player_tcp(PlayerState *st) {
    if (st->tcp_fd >= 0) {
        close(st->tcp_fd);
        st->tcp_fd = -1;
    }
    st->rx_len = 0;
}

static int connect_tcp_nonblocking(const char *host, int port, int timeout_sec) {
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) {
        return -1;
    }

    int fd = -1;
    for (struct addrinfo *rp = res; rp != NULL; rp = rp->ai_next) {
        fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) continue;

        int flags = fcntl(fd, F_GETFL, 0);
        if (flags >= 0) {
            fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        }

        int rc = connect(fd, rp->ai_addr, rp->ai_addrlen);
        if (rc == 0) {
            if (flags >= 0) fcntl(fd, F_SETFL, flags);
            break;
        }
        if (errno == EINPROGRESS) {
            fd_set wfds;
            FD_ZERO(&wfds);
            FD_SET(fd, &wfds);
            struct timeval tv;
            tv.tv_sec = timeout_sec;
            tv.tv_usec = 0;
            rc = select(fd + 1, NULL, &wfds, NULL, &tv);
            if (rc > 0) {
                int so_err = 0;
                socklen_t len = sizeof(so_err);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len) == 0 && so_err == 0) {
                    if (flags >= 0) fcntl(fd, F_SETFL, flags);
                    break;
                }
            }
        }
        close(fd);
        fd = -1;
    }

    freeaddrinfo(res);

    if (fd >= 0) {
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
    }
    return fd;
}

static bool send_all(int fd, const char *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, buf + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += (size_t)n;
    }
    return true;
}

static bool send_oppo_raw(PlayerState *st, const char *code) {
    if (st->tcp_fd < 0) return false;
    char wire[64];
    int n = snprintf(wire, sizeof(wire), "#%s\r", code);
    if (n <= 0 || (size_t)n >= sizeof(wire)) return false;
    if (!send_all(st->tcp_fd, wire, (size_t)n)) {
        close_player_tcp(st);
        return false;
    }
    st->last_activity = now_monotonic();
    return true;
}

static bool ensure_connected(PlayerState *st) {
    if (st->tcp_fd >= 0) return true;
    if (!st->ip_address[0]) return false;

    int port = st->port > 0 ? st->port : default_port_for_model(st->model);
    st->tcp_fd = connect_tcp_nonblocking(st->ip_address, port, CONNECT_TIMEOUT_SEC);
    if (st->tcp_fd < 0) {
        fprintf(stderr, "[oppo-bluray] connect failed to %s:%d (%s)\n",
                st->ip_address, port, strerror(errno));
        return false;
    }

    st->rx_len = 0;
    st->last_activity = now_monotonic();
    fprintf(stderr, "[oppo-bluray] connected to %s:%d\n", st->ip_address, port);

    send_oppo_raw(st, "QPW");
    send_oppo_raw(st, "QPL");
    return (st->tcp_fd >= 0);
}

static void parse_oppo_line(PlayerState *st, const char *line) {
    while (*line == ' ' || *line == '\t' || *line == '\r' || *line == '\n') {
        line++;
    }
    if (!*line) return;

    if (line[0] == '@') {
        line++;
    }

    if (strncmp(line, "QPW OK ", 7) == 0 || strncmp(line, "UPW ", 4) == 0) {
        const char *val = (line[0] == 'Q') ? (line + 7) : (line + 4);
        if (strstr(val, "ON")) {
            snprintf(st->power_state, sizeof(st->power_state), "on");
        } else if (strstr(val, "OFF") || strstr(val, "STANDBY")) {
            snprintf(st->power_state, sizeof(st->power_state), "off");
        }
    } else if (strncmp(line, "QPL OK ", 7) == 0 || strncmp(line, "UPL ", 4) == 0) {
        const char *val = (line[0] == 'Q') ? (line + 7) : (line + 4);
        if (strstr(val, "PLAY")) {
            snprintf(st->playback_state, sizeof(st->playback_state), "playing");
        } else if (strstr(val, "PAUSE") || strstr(val, "STEP")) {
            snprintf(st->playback_state, sizeof(st->playback_state), "paused");
        } else if (strstr(val, "NO DISC")) {
            snprintf(st->playback_state, sizeof(st->playback_state), "no_disc");
        } else if (strstr(val, "STOP") || strstr(val, "DISC")) {
            snprintf(st->playback_state, sizeof(st->playback_state), "stopped");
        } else if (strstr(val, "OPEN")) {
            snprintf(st->playback_state, sizeof(st->playback_state), "tray_open");
        }
    } else if (strncmp(line, "OK ", 3) == 0) {
        const char *val = line + 3;
        if (strcmp(val, "ON") == 0) {
            snprintf(st->power_state, sizeof(st->power_state), "on");
        } else if (strcmp(val, "OFF") == 0) {
            snprintf(st->power_state, sizeof(st->power_state), "off");
        } else if (strcmp(val, "PLAY") == 0) {
            snprintf(st->playback_state, sizeof(st->playback_state), "playing");
        } else if (strcmp(val, "PAUSE") == 0) {
            snprintf(st->playback_state, sizeof(st->playback_state), "paused");
        } else if (strcmp(val, "STOP") == 0) {
            snprintf(st->playback_state, sizeof(st->playback_state), "stopped");
        }
    }
}

static void drain_player_rx(PlayerState *st) {
    if (st->tcp_fd < 0) return;
    if (st->rx_len >= sizeof(st->rx_buf) - 1) {
        st->rx_len = 0;
    }

    ssize_t n = recv(st->tcp_fd, st->rx_buf + st->rx_len,
                     sizeof(st->rx_buf) - 1 - st->rx_len, MSG_DONTWAIT);
    if (n == 0) {
        fprintf(stderr, "[oppo-bluray] player closed TCP connection\n");
        close_player_tcp(st);
        return;
    }
    if (n < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            fprintf(stderr, "[oppo-bluray] TCP recv error: %s\n", strerror(errno));
            close_player_tcp(st);
        }
        return;
    }

    st->rx_len += (size_t)n;
    st->rx_buf[st->rx_len] = '\0';
    st->last_activity = now_monotonic();

    size_t start = 0;
    for (size_t i = 0; i < st->rx_len; i++) {
        if (st->rx_buf[i] == '\r' || st->rx_buf[i] == '\n') {
            st->rx_buf[i] = '\0';
            if (i > start) {
                parse_oppo_line(st, st->rx_buf + start);
            }
            start = i + 1;
        }
    }

    if (start > 0) {
        size_t rem = st->rx_len - start;
        if (rem > 0) {
            memmove(st->rx_buf, st->rx_buf + start, rem);
        }
        st->rx_len = rem;
        st->rx_buf[st->rx_len] = '\0';
    }
}

static void handle_ipc_datagram(PlayerState *st, const char *payload) {
    char cmd[64];
    char action[32];
    char dev_id[64];
    char new_ip[128];
    char new_model[32];
    int new_port = 0;

    if (!json_get_string(payload, "command", cmd, sizeof(cmd)) || !cmd[0]) {
        return;
    }

    if (json_get_string(payload, "action", action, sizeof(action)) &&
        strcmp(action, "release") == 0) {
        return;
    }

    if (json_get_string(payload, "device_id", dev_id, sizeof(dev_id)) && dev_id[0]) {
        snprintf(st->device_id, sizeof(st->device_id), "%s", dev_id);
    }

    bool config_changed = false;
    const char *cfg = json_find_value(payload, "config");
    const char *cfg_scope = (cfg && *cfg == '{') ? cfg : payload;

    if (json_get_string(cfg_scope, "model", new_model, sizeof(new_model)) && new_model[0]) {
        if (strcmp(st->model, new_model) != 0) {
            snprintf(st->model, sizeof(st->model), "%s", new_model);
            config_changed = true;
        }
    }

    if (json_get_string(cfg_scope, "ip_address", new_ip, sizeof(new_ip)) && new_ip[0]) {
        if (strcmp(st->ip_address, new_ip) != 0) {
            snprintf(st->ip_address, sizeof(st->ip_address), "%s", new_ip);
            config_changed = true;
        }
    }

    if (json_get_int(cfg_scope, "port", &new_port) && new_port > 0) {
        if (st->port != new_port) {
            st->port = new_port;
            config_changed = true;
        }
    } else if (st->port <= 0) {
        st->port = default_port_for_model(st->model);
    }

    if (config_changed) {
        close_player_tcp(st);
    }

    const char *code = lookup_command_code(cmd);
    if (!code) {
        fprintf(stderr, "[oppo-bluray] unknown command: %s\n", cmd);
        return;
    }

    if (!ensure_connected(st)) {
        return;
    }

    if (!send_oppo_raw(st, code)) {
        if (ensure_connected(st)) {
            send_oppo_raw(st, code);
        }
    }
}

static void ensure_parent_dir(const char *sock_path) {
    char dir[256];
    snprintf(dir, sizeof(dir), "%s", sock_path);
    char *slash = strrchr(dir, '/');
    if (slash && slash != dir) {
        *slash = '\0';
        mkdir(dir, 0755);
    }
}

static int open_ipc_socket(const char *sock_path) {
    ensure_parent_dir(sock_path);
    unlink(sock_path);

    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0) {
        perror("socket(AF_UNIX)");
        return -1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind(AF_UNIX)");
        close(fd);
        return -1;
    }
    chmod(sock_path, 0666);
    return fd;
}

int main(int argc, char **argv) {
    PlayerState st;
    memset(&st, 0, sizeof(st));
    st.tcp_fd = -1;
    snprintf(st.power_state, sizeof(st.power_state), "unknown");
    snprintf(st.playback_state, sizeof(st.playback_state), "unknown");

    const char *env_sock = getenv("HARMONY_SOCKET");
    char sock_path[256];
    snprintf(sock_path, sizeof(sock_path), "%s",
             (env_sock && env_sock[0]) ? env_sock : DEFAULT_SOCK_PATH);

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-v") == 0) {
            printf("oppo-bluray %s\n", PLUGIN_VERSION);
            return 0;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: %s [--socket PATH] [--ip IP] [--port PORT] [--model MODEL] [--version]\n", argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
            snprintf(sock_path, sizeof(sock_path), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--ip") == 0 && i + 1 < argc) {
            snprintf(st.ip_address, sizeof(st.ip_address), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            st.port = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--model") == 0 && i + 1 < argc) {
            snprintf(st.model, sizeof(st.model), "%s", argv[++i]);
        }
    }

    if (st.port <= 0) {
        st.port = default_port_for_model(st.model);
    }

    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);
    signal(SIGPIPE, SIG_IGN);

    int ipc_fd = open_ipc_socket(sock_path);
    if (ipc_fd < 0) {
        return 1;
    }

    fprintf(stderr, "[oppo-bluray] v%s listening on %s\n", PLUGIN_VERSION, sock_path);

    if (st.ip_address[0]) {
        ensure_connected(&st);
    }

    char ipc_buf[IPC_BUF_SIZE];
    while (g_running) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(ipc_fd, &rfds);
        int max_fd = ipc_fd;

        if (st.tcp_fd >= 0) {
            FD_SET(st.tcp_fd, &rfds);
            if (st.tcp_fd > max_fd) max_fd = st.tcp_fd;
        }

        struct timeval tv;
        tv.tv_sec = 1;
        tv.tv_usec = 0;

        int rc = select(max_fd + 1, &rfds, NULL, NULL, &tv);
        if (rc < 0) {
            if (errno == EINTR) continue;
            perror("select");
            break;
        }

        if (FD_ISSET(ipc_fd, &rfds)) {
            ssize_t n = recvfrom(ipc_fd, ipc_buf, sizeof(ipc_buf) - 1, 0, NULL, NULL);
            if (n > 0) {
                ipc_buf[n] = '\0';
                handle_ipc_datagram(&st, ipc_buf);
            }
        }

        if (st.tcp_fd >= 0 && FD_ISSET(st.tcp_fd, &rfds)) {
            drain_player_rx(&st);
        }

        time_t now = now_monotonic();
        if (st.tcp_fd >= 0 && (now - st.last_activity) >= KEEPALIVE_INTERVAL_SEC) {
            send_oppo_raw(&st, "QPW");
        } else if (st.tcp_fd < 0 && st.ip_address[0] && (now - st.last_activity) >= 5) {
            st.last_activity = now;
            ensure_connected(&st);
        }
    }

    close_player_tcp(&st);
    close(ipc_fd);
    unlink(sock_path);
    return 0;
}
