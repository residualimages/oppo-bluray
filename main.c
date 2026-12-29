/*
 * OPPO / Magnetar Blu-ray IP Control Daemon for Harmony-NG
 * Author: residualimages
 * License: MIT
 *
 * Persistent single-connection TCP control and bidirectional status feedback
 * (QPW power state, QPL playback state) for OPPO (BDP-83, BDP-93/95,
 * BDP-103/105, UDP-203/205) and Magnetar Blu-ray players.
 */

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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define MAX_DEVICES         16
#define RECV_BUF_SIZE       2048
#define LINE_BUF_SIZE       512
#define KEEPALIVE_SEC       15
#define RECONNECT_SEC       3
#define CONNECT_TIMEOUT_MS  2000

typedef struct {
    char command[32];
    char code[16];
} command_map_t;

typedef struct {
    char device_id[64];
    char ip[64];
    int  port;
    char model[32];

    int    sock_fd;
    bool   connected;
    time_t last_connect_attempt;
    time_t last_tx;
    time_t last_rx;

    char   rx_buf[RECV_BUF_SIZE];
    size_t rx_len;

    char   power_state[16];
    char   playback_state[24];
} player_conn_t;

static volatile sig_atomic_t g_running = 1;
static player_conn_t g_players[MAX_DEVICES];
static size_t g_player_count = 0;

static const command_map_t k_command_table[] = {
    { "PowerOn",        "PON" },
    { "PowerOff",       "POF" },
    { "PowerToggle",    "POW" },
    { "Play",           "PLA" },
    { "Pause",          "PAU" },
    { "Stop",           "STP" },
    { "FastForward",    "FWD" },
    { "Rewind",         "REV" },
    { "NextTrack",      "NXT" },
    { "PreviousTrack",  "PRE" },
    { "DirectionUp",    "NUP" },
    { "DirectionDown",  "NDN" },
    { "DirectionLeft",  "NLT" },
    { "DirectionRight", "NRT" },
    { "Select",         "SEL" },
    { "Back",           "RET" },
    { "Home",           "HOM" },
    { "TopMenu",        "TTL" },
    { "PopUpMenu",      "MNU" },
    { "Eject",          "EJT" },
    { "Mute",           "MUT" },
    { "VolumeUp",       "VUP" },
    { "VolumeDown",     "VDN" },
    { "Audio",          "AUD" },
    { "Subtitle",       "SUB" },
    { "Info",           "OSD" },
    { "Display",        "OSD" },
    { "Setup",          "SET" },
    { "Red",            "RED" },
    { "Green",          "GRN" },
    { "Blue",           "BLU" },
    { "Yellow",         "YLW" },
    { "Number0",        "NU0" },
    { "Number1",        "NU1" },
    { "Number2",        "NU2" },
    { "Number3",        "NU3" },
    { "Number4",        "NU4" },
    { "Number5",        "NU5" },
    { "Number6",        "NU6" },
    { "Number7",        "NU7" },
    { "Number8",        "NU8" },
    { "Number9",        "NU9" },
    { "Clear",          "CLR" },
    { "Goto",           "GOT" },
    { "Repeat",         "RPT" },
    { "ABRepeat",       "RAB" },
    { "Zoom",           "ZOM" },
    { "Resolution",     "HDM" },
    { "PureAudio",      "PUR" },
    { "HDR",            "HDR" },
    { "3D",             "3D"  },
    { "PIP",            "PIP" },
    { "InputHDMIIn",    "INH" },
    { "InputBluRay",    "INB" },
    { "InputUSB",       "INU" },
    { "InputCoax",      "INC" },
    { "InputOptical",   "INO" },
    { "Dimmer",         "DIM" },
    { "PageUp",         "PUP" },
    { "PageDown",       "PDN" },
    { "Netflix",        "NFX" },
    { "Vudu",           "VDU" },
    { "QueryPower",     "QPW" },
    { "QueryPlayback",  "QPL" }
};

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
    if (!model || !model[0]) {
        return 23;
    }
    if (strcmp(model, "udp-20x") == 0) {
        return 23;
    }
    if (strcmp(model, "bdp-10x") == 0 || strcmp(model, "bdp-9x") == 0) {
        return 48360;
    }
    if (strcmp(model, "bdp-83") == 0) {
        return 19999;
    }
    if (strcmp(model, "magnetar") == 0) {
        return 8102;
    }
    return 23;
}

static const char *lookup_command_code(const char *cmd) {
    size_t count = sizeof(k_command_table) / sizeof(k_command_table[0]);
    for (size_t i = 0; i < count; i++) {
        if (strcmp(k_command_table[i].command, cmd) == 0) {
            return k_command_table[i].code;
        }
    }
    /* Allow raw 3-character OPPO codes directly if passed */
    if (strlen(cmd) == 3 && isupper((unsigned char)cmd[0]) &&
        isupper((unsigned char)cmd[1]) && isalnum((unsigned char)cmd[2])) {
        return cmd;
    }
    return NULL;
}

static void emit_ipc_json(const char *json_line) {
    printf("%s\n", json_line);
    fflush(stdout);
}

static void emit_status_event(const player_conn_t *p) {
    char out[512];
    snprintf(out, sizeof(out),
             "{\"type\":\"status\",\"device_id\":\"%s\",\"connected\":%s,"
             "\"power\":\"%s\",\"playback\":\"%s\"}",
             p->device_id,
             p->connected ? "true" : "false",
             p->power_state[0] ? p->power_state : "unknown",
             p->playback_state[0] ? p->playback_state : "unknown");
    emit_ipc_json(out);
}

static void emit_ack_event(const char *device_id, const char *command, bool ok, const char *detail) {
    char out[512];
    snprintf(out, sizeof(out),
             "{\"type\":\"ack\",\"device_id\":\"%s\",\"command\":\"%s\","
             "\"ok\":%s,\"detail\":\"%s\"}",
             device_id, command, ok ? "true" : "false", detail ? detail : "");
    emit_ipc_json(out);
}

static void close_player_socket(player_conn_t *p) {
    if (p->sock_fd >= 0) {
        close(p->sock_fd);
        p->sock_fd = -1;
    }
    if (p->connected) {
        p->connected = false;
        emit_status_event(p);
    }
    p->rx_len = 0;
}

static bool send_raw_frame(player_conn_t *p, const char *code) {
    if (!p->connected || p->sock_fd < 0) {
        return false;
    }

    char frame[64];
    int len = snprintf(frame, sizeof(frame), "#%s\r", code);
    if (len <= 0 || (size_t)len >= sizeof(frame)) {
        return false;
    }

    ssize_t sent = send(p->sock_fd, frame, (size_t)len, MSG_NOSIGNAL);
    if (sent != len) {
        fprintf(stderr, "[oppo-bluray] send failed for %s (%s:%d): %s\n",
                p->device_id, p->ip, p->port, strerror(errno));
        close_player_socket(p);
        return false;
    }

    p->last_tx = now_monotonic();
    return true;
}

static bool connect_player_socket(player_conn_t *p) {
    time_t now = now_monotonic();
    if (p->connected && p->sock_fd >= 0) {
        return true;
    }
    if (p->ip[0] == '\0' || p->port <= 0 || p->port > 65535) {
        return false;
    }
    if (now - p->last_connect_attempt < RECONNECT_SEC) {
        return false;
    }
    p->last_connect_attempt = now;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return false;
    }

    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }

    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)p->port);
    if (inet_pton(AF_INET, p->ip, &addr.sin_addr) != 1) {
        close(fd);
        return false;
    }

    int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (rc < 0 && errno != EINPROGRESS) {
        close(fd);
        return false;
    }

    if (rc != 0) {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        int prc = poll(&pfd, 1, CONNECT_TIMEOUT_MS);
        if (prc <= 0) {
            close(fd);
            return false;
        }
        int so_err = 0;
        socklen_t slen = sizeof(so_err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) < 0 || so_err != 0) {
            close(fd);
            return false;
        }
    }

    p->sock_fd = fd;
    p->connected = true;
    p->rx_len = 0;
    p->last_rx = now;
    p->last_tx = now;

    fprintf(stderr, "[oppo-bluray] connected to %s at %s:%d\n",
            p->device_id, p->ip, p->port);

    /* Query initial power and playback states upon connect */
    send_raw_frame(p, "QPW");
    send_raw_frame(p, "QPL");
    emit_status_event(p);
    return true;
}

static const char *map_playback_token(const char *val) {
    if (strcmp(val, "PLAY") == 0)         return "playing";
    if (strcmp(val, "PAUSE") == 0)        return "paused";
    if (strcmp(val, "STEP") == 0)         return "paused";
    if (strcmp(val, "STOP") == 0)         return "stopped";
    if (strcmp(val, "DISC") == 0)         return "stopped";
    if (strcmp(val, "FFWD") == 0)         return "fast_forwarding";
    if (strcmp(val, "SFWD") == 0)         return "playing";
    if (strcmp(val, "FREV") == 0)         return "rewinding";
    if (strcmp(val, "SREV") == 0)         return "rewinding";
    if (strcmp(val, "SETUP") == 0)        return "menu";
    if (strcmp(val, "HOME") == 0)         return "menu";
    if (strcmp(val, "MEDIA CENTER") == 0) return "menu";
    if (strcmp(val, "NO DISC") == 0)      return "no_disc";
    if (strcmp(val, "OPEN") == 0)         return "tray_open";
    if (strcmp(val, "CLOSE") == 0)        return "loading";
    if (strcmp(val, "LOADING") == 0)      return "loading";
    return "unknown";
}

static void parse_player_response(player_conn_t *p, const char *line) {
    while (*line == ' ' || *line == '\t') {
        line++;
    }
    if (*line != '@') {
        return;
    }
    line++;

    /*
     * OPPO responses arrive in either verbose ("@QPW OK ON", "@QPL OK PLAY")
     * or concise ("@OK ON", "@UPW ON", "@UPL PLAY") formats depending on
     * firmware and RS232/IP verbosity mode (SVM).
     */
    char buf[LINE_BUF_SIZE];
    snprintf(buf, sizeof(buf), "%s", line);

    bool changed = false;

    if (strncmp(buf, "QPW ", 4) == 0) {
        const char *rest = buf + 4;
        if (strncmp(rest, "OK ", 3) == 0) {
            rest += 3;
        }
        if (strcmp(rest, "ON") == 0 && strcmp(p->power_state, "on") != 0) {
            snprintf(p->power_state, sizeof(p->power_state), "on");
            changed = true;
        } else if (strcmp(rest, "OFF") == 0 && strcmp(p->power_state, "off") != 0) {
            snprintf(p->power_state, sizeof(p->power_state), "off");
            snprintf(p->playback_state, sizeof(p->playback_state), "stopped");
            changed = true;
        }
    } else if (strncmp(buf, "UPW ", 4) == 0) {
        const char *rest = buf + 4;
        if (strcmp(rest, "ON") == 0 && strcmp(p->power_state, "on") != 0) {
            snprintf(p->power_state, sizeof(p->power_state), "on");
            changed = true;
        } else if (strcmp(rest, "OFF") == 0 && strcmp(p->power_state, "off") != 0) {
            snprintf(p->power_state, sizeof(p->power_state), "off");
            snprintf(p->playback_state, sizeof(p->playback_state), "stopped");
            changed = true;
        }
    } else if (strncmp(buf, "QPL ", 4) == 0) {
        const char *rest = buf + 4;
        if (strncmp(rest, "OK ", 3) == 0) {
            rest += 3;
        }
        const char *mapped = map_playback_token(rest);
        if (strcmp(mapped, "unknown") != 0 && strcmp(p->playback_state, mapped) != 0) {
            snprintf(p->playback_state, sizeof(p->playback_state), "%s", mapped);
            changed = true;
        }
    } else if (strncmp(buf, "UPL ", 4) == 0) {
        const char *rest = buf + 4;
        const char *mapped = map_playback_token(rest);
        if (strcmp(mapped, "unknown") != 0 && strcmp(p->playback_state, mapped) != 0) {
            snprintf(p->playback_state, sizeof(p->playback_state), "%s", mapped);
            changed = true;
        }
    } else if (strncmp(buf, "OK ", 3) == 0) {
        const char *rest = buf + 3;
        if (strcmp(rest, "ON") == 0) {
            if (strcmp(p->power_state, "on") != 0) {
                snprintf(p->power_state, sizeof(p->power_state), "on");
                changed = true;
            }
        } else if (strcmp(rest, "OFF") == 0) {
            if (strcmp(p->power_state, "off") != 0) {
                snprintf(p->power_state, sizeof(p->power_state), "off");
                snprintf(p->playback_state, sizeof(p->playback_state), "stopped");
                changed = true;
            }
        } else {
            const char *mapped = map_playback_token(rest);
            if (strcmp(mapped, "unknown") != 0 && strcmp(p->playback_state, mapped) != 0) {
                snprintf(p->playback_state, sizeof(p->playback_state), "%s", mapped);
                changed = true;
            }
        }
    }

    if (changed) {
        emit_status_event(p);
    }
}

static void drain_player_socket(player_conn_t *p) {
    if (!p->connected || p->sock_fd < 0) {
        return;
    }

    while (true) {
        if (p->rx_len >= sizeof(p->rx_buf) - 1) {
            p->rx_len = 0;
        }
        ssize_t n = recv(p->sock_fd, p->rx_buf + p->rx_len,
                         sizeof(p->rx_buf) - 1 - p->rx_len, 0);
        if (n > 0) {
            p->rx_len += (size_t)n;
            p->rx_buf[p->rx_len] = '\0';
            p->last_rx = now_monotonic();

            size_t start = 0;
            for (size_t i = 0; i < p->rx_len; i++) {
                if (p->rx_buf[i] == '\r' || p->rx_buf[i] == '\n') {
                    p->rx_buf[i] = '\0';
                    if (i > start) {
                        parse_player_response(p, p->rx_buf + start);
                    }
                    start = i + 1;
                }
            }
            if (start > 0) {
                size_t rem = p->rx_len - start;
                memmove(p->rx_buf, p->rx_buf + start, rem);
                p->rx_len = rem;
                p->rx_buf[p->rx_len] = '\0';
            }
        } else if (n == 0) {
            fprintf(stderr, "[oppo-bluray] remote closed connection for %s\n", p->device_id);
            close_player_socket(p);
            return;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            fprintf(stderr, "[oppo-bluray] recv error for %s: %s\n",
                    p->device_id, strerror(errno));
            close_player_socket(p);
            return;
        }
    }
}

static player_conn_t *find_or_create_player(const char *device_id) {
    for (size_t i = 0; i < g_player_count; i++) {
        if (strcmp(g_players[i].device_id, device_id) == 0) {
            return &g_players[i];
        }
    }
    if (g_player_count >= MAX_DEVICES) {
        return NULL;
    }
    player_conn_t *p = &g_players[g_player_count++];
    memset(p, 0, sizeof(*p));
    snprintf(p->device_id, sizeof(p->device_id), "%s", device_id);
    p->sock_fd = -1;
    p->port = 23;
    snprintf(p->power_state, sizeof(p->power_state), "unknown");
    snprintf(p->playback_state, sizeof(p->playback_state), "unknown");
    return p;
}

static bool extract_json_string(const char *json, const char *key, char *out, size_t out_sz) {
    char pattern[64];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char *k = strstr(json, pattern);
    if (!k) {
        return false;
    }
    const char *colon = strchr(k + strlen(pattern), ':');
    if (!colon) {
        return false;
    }
    const char *q1 = strchr(colon + 1, '"');
    if (!q1) {
        return false;
    }
    const char *q2 = strchr(q1 + 1, '"');
    if (!q2) {
        return false;
    }
    size_t len = (size_t)(q2 - (q1 + 1));
    if (len >= out_sz) {
        len = out_sz - 1;
    }
    memcpy(out, q1 + 1, len);
    out[len] = '\0';
    return true;
}

static bool extract_json_int(const char *json, const char *key, int *out_val) {
    char pattern[64];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char *k = strstr(json, pattern);
    if (!k) {
        return false;
    }
    const char *colon = strchr(k + strlen(pattern), ':');
    if (!colon) {
        return false;
    }
    const char *p = colon + 1;
    while (*p == ' ' || *p == '\t' || *p == '"') {
        p++;
    }
    if (!isdigit((unsigned char)*p)) {
        return false;
    }
    *out_val = atoi(p);
    return true;
}

static void handle_stdin_line(const char *line) {
    char type[32] = {0};
    char device_id[64] = {0};

    if (!extract_json_string(line, "type", type, sizeof(type))) {
        return;
    }
    if (!extract_json_string(line, "device_id", device_id, sizeof(device_id))) {
        snprintf(device_id, sizeof(device_id), "default");
    }

    if (strcmp(type, "configure") == 0 || strcmp(type, "init") == 0) {
        player_conn_t *p = find_or_create_player(device_id);
        if (!p) {
            return;
        }
        char new_ip[64] = {0};
        char new_model[32] = {0};
        int new_port = 0;

        extract_json_string(line, "ip_address", new_ip, sizeof(new_ip));
        if (new_ip[0] == '\0') {
            extract_json_string(line, "ip", new_ip, sizeof(new_ip));
        }
        extract_json_string(line, "model", new_model, sizeof(new_model));
        if (!extract_json_int(line, "port", &new_port) || new_port <= 0) {
            new_port = default_port_for_model(new_model);
        }

        bool endpoint_changed = (strcmp(p->ip, new_ip) != 0) || (p->port != new_port);
        snprintf(p->ip, sizeof(p->ip), "%s", new_ip);
        snprintf(p->model, sizeof(p->model), "%s", new_model);
        p->port = new_port;

        if (endpoint_changed) {
            close_player_socket(p);
            p->last_connect_attempt = 0;
        }
        connect_player_socket(p);
    } else if (strcmp(type, "command") == 0) {
        char command[32] = {0};
        if (!extract_json_string(line, "command", command, sizeof(command))) {
            return;
        }

        player_conn_t *p = find_or_create_player(device_id);
        if (!p) {
            emit_ack_event(device_id, command, false, "max_devices_reached");
            return;
        }

        const char *code = lookup_command_code(command);
        if (!code) {
            emit_ack_event(device_id, command, false, "unknown_command");
            return;
        }

        if (!p->connected) {
            p->last_connect_attempt = 0;
            if (!connect_player_socket(p)) {
                emit_ack_event(device_id, command, false, "connect_failed");
                return;
            }
        }

        bool ok = send_raw_frame(p, code);
        emit_ack_event(device_id, command, ok, ok ? "sent" : "send_failed");

        /* Refresh power/playback state immediately after power or transport commands */
        if (ok) {
            if (strcmp(code, "PON") == 0 || strcmp(code, "POF") == 0 || strcmp(code, "POW") == 0) {
                send_raw_frame(p, "QPW");
            } else if (strcmp(code, "PLA") == 0 || strcmp(code, "PAU") == 0 ||
                       strcmp(code, "STP") == 0 || strcmp(code, "EJT") == 0) {
                send_raw_frame(p, "QPL");
            }
        }
    } else if (strcmp(type, "remove") == 0) {
        for (size_t i = 0; i < g_player_count; i++) {
            if (strcmp(g_players[i].device_id, device_id) == 0) {
                close_player_socket(&g_players[i]);
                if (i + 1 < g_player_count) {
                    memmove(&g_players[i], &g_players[i + 1],
                            (g_player_count - i - 1) * sizeof(player_conn_t));
                }
                g_player_count--;
                break;
            }
        }
    }
}

int main(int argc, char **argv) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    /* Optional CLI flags for standalone testing: --ip <ip> [--port <port>] [--model <model>] */
    const char *cli_ip = NULL;
    const char *cli_model = "udp-20x";
    int cli_port = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--ip") == 0 && i + 1 < argc) {
            cli_ip = argv[++i];
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            cli_port = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--model") == 0 && i + 1 < argc) {
            cli_model = argv[++i];
        }
    }

    if (cli_ip && cli_ip[0]) {
        player_conn_t *p = find_or_create_player("default");
        if (p) {
            snprintf(p->ip, sizeof(p->ip), "%s", cli_ip);
            snprintf(p->model, sizeof(p->model), "%s", cli_model);
            p->port = (cli_port > 0) ? cli_port : default_port_for_model(cli_model);
            connect_player_socket(p);
        }
    }

    char stdin_buf[RECV_BUF_SIZE];
    size_t stdin_len = 0;

    while (g_running) {
        struct pollfd pfds[MAX_DEVICES + 1];
        int pfd_player_idx[MAX_DEVICES + 1];
        nfds_t nfds = 0;

        pfds[nfds].fd = STDIN_FILENO;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        pfd_player_idx[nfds] = -1;
        nfds++;

        time_t now = now_monotonic();
        for (size_t i = 0; i < g_player_count; i++) {
            player_conn_t *p = &g_players[i];
            if (!p->connected) {
                connect_player_socket(p);
            } else if (now - p->last_tx >= KEEPALIVE_SEC) {
                if (send_raw_frame(p, "QPW")) {
                    send_raw_frame(p, "QPL");
                }
            }

            if (p->connected && p->sock_fd >= 0) {
                pfds[nfds].fd = p->sock_fd;
                pfds[nfds].events = POLLIN;
                pfds[nfds].revents = 0;
                pfd_player_idx[nfds] = (int)i;
                nfds++;
            }
        }

        int rc = poll(pfds, nfds, 1000);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }

        for (nfds_t i = 0; i < nfds; i++) {
            if (pfds[i].revents == 0) {
                continue;
            }

            if (pfd_player_idx[i] == -1) {
                if (pfds[i].revents & (POLLHUP | POLLERR)) {
                    g_running = 0;
                    break;
                }
                if (pfds[i].revents & POLLIN) {
                    ssize_t n = read(STDIN_FILENO, stdin_buf + stdin_len,
                                     sizeof(stdin_buf) - 1 - stdin_len);
                    if (n <= 0) {
                        g_running = 0;
                        break;
                    }
                    stdin_len += (size_t)n;
                    stdin_buf[stdin_len] = '\0';

                    size_t start = 0;
                    for (size_t j = 0; j < stdin_len; j++) {
                        if (stdin_buf[j] == '\n') {
                            stdin_buf[j] = '\0';
                            if (j > start) {
                                handle_stdin_line(stdin_buf + start);
                            }
                            start = j + 1;
                        }
                    }
                    if (start > 0) {
                        size_t rem = stdin_len - start;
                        memmove(stdin_buf, stdin_buf + start, rem);
                        stdin_len = rem;
                        stdin_buf[stdin_len] = '\0';
                    }
                }
            } else {
                player_conn_t *p = &g_players[pfd_player_idx[i]];
                if (pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) {
                    drain_player_socket(p);
                }
            }
        }
    }

    for (size_t i = 0; i < g_player_count; i++) {
        close_player_socket(&g_players[i]);
    }

    return 0;
}
