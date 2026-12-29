#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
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
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define PLUGIN_VERSION "1.1.12"
#define DEFAULT_SOCKET_PATH "/tmp/plugins/oppo-bluray.sock"
#define DEFAULT_PORT 23
#define KEEPALIVE_INTERVAL_SEC 15
#define CONNECT_TIMEOUT_SEC 3
#define RECONNECT_BACKOFF_SEC 3
#define LINE_BUF_SIZE 2048
#define DGRAM_BUF_SIZE 4096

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
    char model[32];
    int port;
    int sock_fd;
    bool connected;
    time_t last_activity;
    time_t last_connect_attempt;
    char power_state[16];
    char playback_state[24];
    char rx_buf[LINE_BUF_SIZE];
    size_t rx_len;
} PlayerSession;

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
    if (!model || !model[0]) return DEFAULT_PORT;
    if (strcmp(model, "bdp-10x") == 0 || strcmp(model, "bdp-9x") == 0) return 48360;
    if (strcmp(model, "bdp-83") == 0) return 19999;
    if (strcmp(model, "magnetar") == 0) return 8102;
    return 23;
}

static const char *lookup_command_code(const char *cmd_name) {
    if (!cmd_name) return NULL;
    const char *prefix = "PLUGIN:oppo-bluray:";
    size_t prefix_len = strlen(prefix);
    if (strncmp(cmd_name, prefix, prefix_len) == 0) {
        cmd_name += prefix_len;
    }
    for (size_t i = 0; COMMAND_TABLE[i].name != NULL; ++i) {
        if (strcmp(COMMAND_TABLE[i].name, cmd_name) == 0) {
            return COMMAND_TABLE[i].code;
        }
    }
    return NULL;
}

static const char *find_json_key_value(const char *json, const char *key) {
    char pattern[96];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    size_t pat_len = strlen(pattern);
    const char *p = json;
    while ((p = strstr(p, pattern)) != NULL) {
        const char *after = p + pat_len;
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
        p += pat_len;
    }
    return NULL;
}

static bool json_get_string(const char *json, const char *key, char *out, size_t out_sz) {
    const char *val = find_json_key_value(json, key);
    if (!val || *val != '"') return false;
    val++;
    size_t idx = 0;
    while (*val && *val != '"' && idx + 1 < out_sz) {
        if (*val == '\\' && *(val + 1)) {
            val++;
        }
        out[idx++] = *val++;
    }
    out[idx] = '\0';
    return true;
}

static bool json_get_int(const char *json, const char *key, int *out) {
    const char *val = find_json_key_value(json, key);
    if (!val) return false;
    if (*val == '"') val++;
    char *endptr = NULL;
    long v = strtol(val, &endptr, 10);
    if (endptr == val) return false;
    *out = (int)v;
    return true;
}

static void close_player_socket(PlayerSession *s) {
    if (s->sock_fd >= 0) {
        close(s->sock_fd);
        s->sock_fd = -1;
    }
    s->connected = false;
    s->rx_len = 0;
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

static bool send_raw_oppo_command(PlayerSession *s, const char *code) {
    if (!s->connected || s->sock_fd < 0) return false;
    char wire[64];
    int len = snprintf(wire, sizeof(wire), "#%s\r", code);
    if (len <= 0 || (size_t)len >= sizeof(wire)) return false;
    if (!send_all(s->sock_fd, wire, (size_t)len)) {
        close_player_socket(s);
        return false;
    }
    s->last_activity = now_monotonic();
    return true;
}

static bool connect_player(PlayerSession *s) {
    if (s->connected && s->sock_fd >= 0) return true;
    if (s->ip_address[0] == '\0') return false;

    time_t now = now_monotonic();
    if (s->last_connect_attempt != 0 && (now - s->last_connect_attempt) < RECONNECT_BACKOFF_SEC) {
        return false;
    }
    s->last_connect_attempt = now;

    struct addrinfo hints;
    struct addrinfo *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    char port_str[16];
    int port = (s->port > 0 && s->port <= 65535) ? s->port : default_port_for_model(s->model);
    snprintf(port_str, sizeof(port_str), "%d", port);

    if (getaddrinfo(s->ip_address, port_str, &hints, &res) != 0 || !res) {
        return false;
    }

    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        freeaddrinfo(res);
        return false;
    }

    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }

    int rc = connect(fd, res->ai_addr, res->ai_addrlen);
    if (rc < 0 && errno != EINPROGRESS) {
        close(fd);
        freeaddrinfo(res);
        return false;
    }

    if (rc < 0) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        struct timeval tv;
        tv.tv_sec = CONNECT_TIMEOUT_SEC;
        tv.tv_usec = 0;

        rc = select(fd + 1, NULL, &wfds, NULL, &tv);
        if (rc <= 0) {
            close(fd);
            freeaddrinfo(res);
            return false;
        }
        int so_err = 0;
        socklen_t err_len = sizeof(so_err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &err_len) < 0 || so_err != 0) {
            close(fd);
            freeaddrinfo(res);
            return false;
        }
    }

    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));

    freeaddrinfo(res);
    s->sock_fd = fd;
    s->connected = true;
    s->rx_len = 0;
    s->last_activity = now_monotonic();

    send_raw_oppo_command(s, "QPW");
    send_raw_oppo_command(s, "QPL");
    return true;
}

static void parse_player_line(PlayerSession *s, const char *line) {
    if (!line || line[0] != '@') return;

    if (strncmp(line, "@QPW OK ", 8) == 0 || strncmp(line, "@UPW ", 5) == 0) {
        const char *val = (line[1] == 'Q') ? (line + 8) : (line + 5);
        if (strncmp(val, "ON", 2) == 0) {
            snprintf(s->power_state, sizeof(s->power_state), "on");
        } else if (strncmp(val, "OFF", 3) == 0) {
            snprintf(s->power_state, sizeof(s->power_state), "off");
        }
    } else if (strncmp(line, "@QPL OK ", 8) == 0 || strncmp(line, "@UPL ", 5) == 0) {
        const char *val = (line[1] == 'Q') ? (line + 8) : (line + 5);
        if (strncmp(val, "PLAY", 4) == 0) {
            snprintf(s->playback_state, sizeof(s->playback_state), "playing");
        } else if (strncmp(val, "PAUSE", 5) == 0) {
            snprintf(s->playback_state, sizeof(s->playback_state), "paused");
        } else if (strncmp(val, "STOP", 4) == 0) {
            snprintf(s->playback_state, sizeof(s->playback_state), "stopped");
        } else if (strncmp(val, "NO DISC", 7) == 0) {
            snprintf(s->playback_state, sizeof(s->playback_state), "no_disc");
        } else if (strncmp(val, "OPEN", 4) == 0) {
            snprintf(s->playback_state, sizeof(s->playback_state), "tray_open");
        }
    } else if (strncmp(line, "@OK ", 4) == 0) {
        const char *val = line + 4;
        if (strcmp(val, "ON") == 0) {
            snprintf(s->power_state, sizeof(s->power_state), "on");
        } else if (strcmp(val, "OFF") == 0) {
            snprintf(s->power_state, sizeof(s->power_state), "off");
        } else if (strcmp(val, "PLAY") == 0) {
            snprintf(s->playback_state, sizeof(s->playback_state), "playing");
        } else if (strcmp(val, "PAUSE") == 0) {
            snprintf(s->playback_state, sizeof(s->playback_state), "paused");
        } else if (strcmp(val, "STOP") == 0) {
            snprintf(s->playback_state, sizeof(s->playback_state), "stopped");
        }
    }
}

static void drain_player_socket(PlayerSession *s) {
    if (!s->connected || s->sock_fd < 0) return;

    char tmp[512];
    for (;;) {
        ssize_t n = recv(s->sock_fd, tmp, sizeof(tmp), 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            close_player_socket(s);
            return;
        }
        if (n == 0) {
            close_player_socket(s);
            return;
        }

        s->last_activity = now_monotonic();
        for (ssize_t i = 0; i < n; ++i) {
            char c = tmp[i];
            if (c == '\r' || c == '\n') {
                if (s->rx_len > 0) {
                    s->rx_buf[s->rx_len] = '\0';
                    parse_player_line(s, s->rx_buf);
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

static void handle_ipc_datagram(PlayerSession *s, const char *dgram) {
    char cmd[64] = {0};
    char action[24] = {0};
    char dev_id[64] = {0};
    char new_ip[128] = {0};
    char new_model[32] = {0};
    int new_port = 0;

    if (json_get_string(dgram, "action", action, sizeof(action))) {
        if (strcmp(action, "release") == 0) {
            return;
        }
    }

    bool config_changed = false;
    if (json_get_string(dgram, "device_id", dev_id, sizeof(dev_id)) && dev_id[0]) {
        snprintf(s->device_id, sizeof(s->device_id), "%s", dev_id);
    }
    if (json_get_string(dgram, "model", new_model, sizeof(new_model)) && new_model[0]) {
        if (strcmp(s->model, new_model) != 0) {
            snprintf(s->model, sizeof(s->model), "%s", new_model);
            config_changed = true;
        }
    }
    if (json_get_string(dgram, "ip_address", new_ip, sizeof(new_ip)) && new_ip[0]) {
        if (strcmp(s->ip_address, new_ip) != 0) {
            snprintf(s->ip_address, sizeof(s->ip_address), "%s", new_ip);
            config_changed = true;
        }
    }
    if (json_get_int(dgram, "port", &new_port) && new_port > 0 && new_port <= 65535) {
        if (s->port != new_port) {
            s->port = new_port;
            config_changed = true;
        }
    } else if (s->port <= 0) {
        s->port = default_port_for_model(s->model);
    }

    if (config_changed) {
        close_player_socket(s);
        s->last_connect_attempt = 0;
    }

    if (!json_get_string(dgram, "command", cmd, sizeof(cmd)) || cmd[0] == '\0') {
        return;
    }

    if (strcmp(cmd, "Status") == 0 || strcmp(cmd, "Ping") == 0) {
        if (!s->connected) connect_player(s);
        if (s->connected) {
            send_raw_oppo_command(s, "QPW");
            send_raw_oppo_command(s, "QPL");
        }
        return;
    }

    const char *code = lookup_command_code(cmd);
    if (!code) {
        fprintf(stderr, "[oppo-bluray] unknown command: %s\n", cmd);
        return;
    }

    if (!s->connected) {
        s->last_connect_attempt = 0;
        if (!connect_player(s)) {
            fprintf(stderr, "[oppo-bluray] failed to connect to %s:%d\n", s->ip_address, s->port);
            return;
        }
    }

    if (!send_raw_oppo_command(s, code)) {
        s->last_connect_attempt = 0;
        if (connect_player(s)) {
            send_raw_oppo_command(s, code);
        }
    }
}

static int open_ipc_socket(const char *sock_path) {
    struct sockaddr_un addr;
    size_t path_len = strlen(sock_path);
    if (path_len == 0 || path_len >= sizeof(addr.sun_path)) {
        fprintf(stderr, "[oppo-bluray] invalid socket path length: %zu\n", path_len);
        return -1;
    }

    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0) return -1;

    unlink(sock_path);
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, sock_path, path_len + 1);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }

    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
    return fd;
}

int main(int argc, char **argv) {
    PlayerSession session;
    memset(&session, 0, sizeof(session));
    session.sock_fd = -1;
    session.port = DEFAULT_PORT;
    snprintf(session.device_id, sizeof(session.device_id), "oppo-bluray");
    snprintf(session.model, sizeof(session.model), "udp-20x");
    snprintf(session.power_state, sizeof(session.power_state), "unknown");
    snprintf(session.playback_state, sizeof(session.playback_state), "unknown");

    char sock_path[108];
    const char *env_sock = getenv("HARMONY_SOCKET");
    snprintf(sock_path, sizeof(sock_path), "%s", (env_sock && env_sock[0]) ? env_sock : DEFAULT_SOCKET_PATH);

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-v") == 0) {
            printf("oppo-bluray %s\n", PLUGIN_VERSION);
            return 0;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: %s [--socket PATH] [--ip IP] [--port PORT] [--model MODEL]\n", argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
            snprintf(sock_path, sizeof(sock_path), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--ip") == 0 && i + 1 < argc) {
            snprintf(session.ip_address, sizeof(session.ip_address), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            session.port = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--model") == 0 && i + 1 < argc) {
            snprintf(session.model, sizeof(session.model), "%s", argv[++i]);
        }
    }

    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);
    signal(SIGPIPE, SIG_IGN);

    int ipc_fd = open_ipc_socket(sock_path);
    if (ipc_fd < 0) {
        perror("open_ipc_socket");
        return 1;
    }

    if (session.ip_address[0] != '\0') {
        connect_player(&session);
    }

    char dgram_buf[DGRAM_BUF_SIZE];
    while (g_running) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(ipc_fd, &rfds);
        int max_fd = ipc_fd;

        if (session.connected && session.sock_fd >= 0) {
            FD_SET(session.sock_fd, &rfds);
            if (session.sock_fd > max_fd) max_fd = session.sock_fd;
        }

        struct timeval tv;
        tv.tv_sec = 1;
        tv.tv_usec = 0;

        int ready = select(max_fd + 1, &rfds, NULL, NULL, &tv);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (FD_ISSET(ipc_fd, &rfds)) {
            for (;;) {
                ssize_t n = recv(ipc_fd, dgram_buf, sizeof(dgram_buf) - 1, 0);
                if (n < 0) {
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    break;
                }
                if (n == 0) break;
                dgram_buf[n] = '\0';
                handle_ipc_datagram(&session, dgram_buf);
            }
        }

        if (session.connected && session.sock_fd >= 0 && FD_ISSET(session.sock_fd, &rfds)) {
            drain_player_socket(&session);
        }

        if (session.ip_address[0] != '\0') {
            if (!session.connected) {
                connect_player(&session);
            } else {
                time_t now = now_monotonic();
                if ((now - session.last_activity) >= KEEPALIVE_INTERVAL_SEC) {
                    send_raw_oppo_command(&session, "QPW");
                }
            }
        }
    }

    close_player_socket(&session);
    close(ipc_fd);
    unlink(sock_path);
    return 0;
}
