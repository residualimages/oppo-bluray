#define _DEFAULT_SOURCE
#define _BSD_SOURCE
#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define MAX_PLAYERS        8
#define MAX_DISCOVERED     8
#define DISCOVERY_MCAST    "239.255.255.251"
#define DISCOVERY_PORT     7624
#define SSDP_PORT          1900
#define POLL_INTERVAL_SEC  5
#define PROBE_INTERVAL_SEC 15

struct oppo_ip_mreq {
    struct in_addr imr_multiaddr;
    struct in_addr imr_interface;
};

static volatile sig_atomic_t g_running = 1;

static void handle_sig(int sig) {
    (void)sig;
    g_running = 0;
}

typedef struct {
    const char *harmony_cmd;
    const char *oppo_code;
} cmd_map_t;

static const cmd_map_t k_cmd_map[] = {
    {"PowerOn",        "PON"},
    {"PowerOff",       "POF"},
    {"PowerToggle",    "POW"},
    {"Play",           "PLA"},
    {"Pause",          "PAU"},
    {"Stop",           "STP"},
    {"FastForward",    "FWD"},
    {"Rewind",         "REV"},
    {"SkipForward",    "NXT"},
    {"SkipBackward",   "PRE"},
    {"Step",           "STC"},
    {"Slow",           "SLW"},
    {"DirectionUp",    "NUP"},
    {"DirectionDown",  "NDN"},
    {"DirectionLeft",  "NLT"},
    {"DirectionRight", "NRT"},
    {"Select",         "SEL"},
    {"OK",             "SEL"},
    {"Home",           "HOM"},
    {"Menu",           "MNU"},
    {"PopupMenu",      "TTL"},
    {"TopMenu",        "TTL"},
    {"Return",         "RET"},
    {"Back",           "RET"},
    {"Setup",          "SET"},
    {"Option",         "OPT"},
    {"Info",           "OSD"},
    {"Display",        "OSD"},
    {"Eject",          "EJT"},
    {"OpenClose",      "EJT"},
    {"Audio",          "AUD"},
    {"Subtitle",       "SUB"},
    {"Angle",          "ANG"},
    {"Zoom",           "ZOM"},
    {"Repeat",         "RPT"},
    {"ABRepeat",       "ATB"},
    {"PureAudio",      "PUR"},
    {"Dimmer",         "DIM"},
    {"Resolution",     "HDM"},
    {"HDR",            "HDR"},
    {"3D",             "M3D"},
    {"Picture",        "SEH"},
    {"AVSync",         "AVS"},
    {"Input",          "SRC"},
    {"PageUp",         "PUP"},
    {"PageDown",       "PDN"},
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
    {"Red",            "RED"},
    {"Green",          "GRN"},
    {"Yellow",         "YLW"},
    {"Blue",           "BLU"},
    {"VolumeUp",       "VUP"},
    {"VolumeDown",     "VDN"},
    {"Mute",           "MUT"},
    {NULL, NULL}
};

typedef struct {
    int in_use;
    char ip[64];
    int port;
    char model[64];
    time_t last_seen;
} discovered_player_t;

typedef struct {
    int in_use;
    int fd;
    char ip[64];
    int port;
    char device_id[64];
    char power[16];
    char playback[24];
    char last_query[8];
    time_t last_poll;
    char rx_buf[512];
    size_t rx_len;
} player_conn_t;

static discovered_player_t g_discovered[MAX_DISCOVERED];
static player_conn_t g_conns[MAX_PLAYERS];
static struct sockaddr_un g_reply_addr;
static socklen_t g_reply_len = 0;

static const char *lookup_oppo_code(const char *cmd) {
    if (!cmd || !cmd[0]) return NULL;
    if (strncmp(cmd, "RAW:", 4) == 0 && strlen(cmd + 4) >= 3) {
        return cmd + 4;
    }
    for (int i = 0; k_cmd_map[i].harmony_cmd != NULL; i++) {
        if (strcmp(cmd, k_cmd_map[i].harmony_cmd) == 0) {
            return k_cmd_map[i].oppo_code;
        }
    }
    if (strlen(cmd) == 3 && cmd[0] >= 'A' && cmd[0] <= 'Z') {
        return cmd;
    }
    return NULL;
}

static int json_get_string(const char *json, const char *key, char *out, size_t out_sz) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return 0;
    p = strchr(p + strlen(pat), ':');
    if (!p) return 0;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != '"') return 0;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < out_sz) {
        if (*p == '\\' && *(p + 1)) p++;
        out[i++] = *p++;
    }
    out[i] = '\0';
    return i > 0;
}

static int json_get_int(const char *json, const char *key, int def_val) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return def_val;
    p = strchr(p + strlen(pat), ':');
    if (!p) return def_val;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '"') p++;
    char *end = NULL;
    long v = strtol(p, &end, 10);
    return (end != p) ? (int)v : def_val;
}

static int is_auto_ip(const char *ip) {
    if (!ip || !ip[0]) return 1;
    if (strcmp(ip, "auto") == 0 || strcmp(ip, "AUTO") == 0 || strcmp(ip, "Auto") == 0) return 1;
    return 0;
}

static void send_harmony_json(int ufd, const char *json) {
    const char *env_state = getenv("HARMONY_STATE_SOCKET");
    if (env_state && env_state[0]) {
        struct sockaddr_un dst;
        memset(&dst, 0, sizeof(dst));
        dst.sun_family = AF_UNIX;
        snprintf(dst.sun_path, sizeof(dst.sun_path), "%s", env_state);
        (void)sendto(ufd, json, strlen(json), 0, (struct sockaddr *)&dst, sizeof(dst));
    }
    if (g_reply_len > 0) {
        (void)sendto(ufd, json, strlen(json), 0, (struct sockaddr *)&g_reply_addr, g_reply_len);
    }
}

static void emit_state(int ufd, const player_conn_t *c) {
    char msg[512];
    snprintf(msg, sizeof(msg),
             "{\"type\":\"state\",\"plugin_id\":\"oppo-bluray\",\"device_id\":\"%s\","
             "\"ip_address\":\"%s\",\"port\":%d,\"power\":\"%s\",\"playback\":\"%s\"}",
             c->device_id[0] ? c->device_id : "default",
             c->ip, c->port, c->power, c->playback);
    send_harmony_json(ufd, msg);
}

static void emit_discovery(int ufd) {
    char msg[2048];
    size_t off = (size_t)snprintf(msg, sizeof(msg),
        "{\"type\":\"discovery\",\"plugin_id\":\"oppo-bluray\",\"devices\":[");
    int first = 1;
    for (int i = 0; i < MAX_DISCOVERED; i++) {
        if (!g_discovered[i].in_use) continue;
        off += (size_t)snprintf(msg + off, sizeof(msg) - off,
            "%s{\"ip_address\":\"%s\",\"port\":%d,\"model\":\"%s\"}",
            first ? "" : ",", g_discovered[i].ip, g_discovered[i].port, g_discovered[i].model);
        first = 0;
        if (off + 128 >= sizeof(msg)) break;
    }
    snprintf(msg + off, sizeof(msg) - off, "]}");
    send_harmony_json(ufd, msg);
}

static void record_discovered(int ufd, const char *ip, int port, const char *model) {
    int slot = -1;
    for (int i = 0; i < MAX_DISCOVERED; i++) {
        if (g_discovered[i].in_use && strcmp(g_discovered[i].ip, ip) == 0) {
            slot = i;
            break;
        }
        if (!g_discovered[i].in_use && slot < 0) slot = i;
    }
    if (slot < 0) slot = 0;
    int changed = (!g_discovered[slot].in_use || g_discovered[slot].port != port);
    g_discovered[slot].in_use = 1;
    snprintf(g_discovered[slot].ip, sizeof(g_discovered[slot].ip), "%s", ip);
    g_discovered[slot].port = port;
    snprintf(g_discovered[slot].model, sizeof(g_discovered[slot].model), "%s",
             (model && model[0]) ? model : "OPPO/Magnetar Player");
    g_discovered[slot].last_seen = time(NULL);
    if (changed) {
        fprintf(stderr, "[oppo-bluray] discovered %s at %s:%d\n",
                g_discovered[slot].model, ip, port);
        emit_discovery(ufd);
    }
}

static int setup_discovery_socket(int bind_port, int join_mcast) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;

    int reuse = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    int bcast = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)bind_port);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }

    if (join_mcast) {
        struct oppo_ip_mreq mreq;
        memset(&mreq, 0, sizeof(mreq));
        mreq.imr_multiaddr.s_addr = inet_addr(DISCOVERY_MCAST);
        mreq.imr_interface.s_addr = htonl(INADDR_ANY);
        (void)setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));
    }

    return fd;
}

static void send_discovery_probes(int dfd, int oppo_port, int ssdp_port) {
    if (dfd < 0) return;

    const char *oppo_probe =
        "M-SEARCH * HTTP/1.1\r\n"
        "HOST: 239.255.255.251:7624\r\n"
        "MAN: \"ssdp:discover\"\r\n"
        "MX: 1\r\n"
        "ST: urn:schemas-oppo-com:service:BlurayControl:1\r\n\r\n";

    struct sockaddr_in maddr;
    memset(&maddr, 0, sizeof(maddr));
    maddr.sin_family = AF_INET;
    maddr.sin_addr.s_addr = inet_addr(DISCOVERY_MCAST);
    maddr.sin_port = htons((uint16_t)oppo_port);
    (void)sendto(dfd, oppo_probe, strlen(oppo_probe), 0, (struct sockaddr *)&maddr, sizeof(maddr));

    struct sockaddr_in baddr;
    memset(&baddr, 0, sizeof(baddr));
    baddr.sin_family = AF_INET;
    baddr.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    baddr.sin_port = htons((uint16_t)oppo_port);
    (void)sendto(dfd, oppo_probe, strlen(oppo_probe), 0, (struct sockaddr *)&baddr, sizeof(baddr));

    if (ssdp_port > 0) {
        const char *ssdp_probe =
            "M-SEARCH * HTTP/1.1\r\n"
            "HOST: 239.255.255.250:1900\r\n"
            "MAN: \"ssdp:discover\"\r\n"
            "MX: 1\r\n"
            "ST: urn:schemas-upnp-org:device:MediaRenderer:1\r\n\r\n";

        struct sockaddr_in saddr;
        memset(&saddr, 0, sizeof(saddr));
        saddr.sin_family = AF_INET;
        saddr.sin_addr.s_addr = inet_addr("239.255.255.250");
        saddr.sin_port = htons((uint16_t)ssdp_port);
        (void)sendto(dfd, ssdp_probe, strlen(ssdp_probe), 0, (struct sockaddr *)&saddr, sizeof(saddr));
    }
}

static int probe_tcp_port(const char *ip, int port) {
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);

    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    if (getaddrinfo(ip, port_str, &hints, &res) != 0 || !res) return 0;

    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        freeaddrinfo(res);
        return 0;
    }

    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    int rc = connect(fd, res->ai_addr, res->ai_addrlen);
    if (rc < 0 && errno == EINPROGRESS) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        struct timeval tv = {.tv_sec = 0, .tv_usec = 350000};
        rc = select(fd + 1, NULL, &wfds, NULL, &tv);
        if (rc > 0) {
            int so_err = 0;
            socklen_t len = sizeof(so_err);
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len);
            rc = (so_err == 0) ? 0 : -1;
        } else {
            rc = -1;
        }
    }
    freeaddrinfo(res);
    close(fd);
    return (rc == 0);
}

static int detect_player_port(const char *ip, int hint_port) {
    if (hint_port > 0 && probe_tcp_port(ip, hint_port)) return hint_port;
    static const int k_ports[] = {23, 8102, 48360};
    for (int i = 0; i < 3; i++) {
        if (k_ports[i] != hint_port && probe_tcp_port(ip, k_ports[i])) {
            return k_ports[i];
        }
    }
    return (hint_port > 0) ? hint_port : 23;
}

static void handle_discovery_packet(int sock_fd, int ufd) {
    char buf[1536];
    struct sockaddr_in src;
    socklen_t slen = sizeof(src);
    ssize_t n = recvfrom(sock_fd, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&src, &slen);
    if (n <= 0) return;
    buf[n] = '\0';

    if (strncmp(buf, "M-SEARCH", 8) == 0) return;

    int is_oppo_family = (
        strstr(buf, "OPPO") != NULL || strstr(buf, "oppo") != NULL ||
        strstr(buf, "UDP-203") != NULL || strstr(buf, "UDP-205") != NULL ||
        strstr(buf, "BDP-103") != NULL || strstr(buf, "BDP-105") != NULL ||
        strstr(buf, "BDP-93") != NULL || strstr(buf, "BDP-95") != NULL ||
        strstr(buf, "Magnetar") != NULL || strstr(buf, "MAGNETAR") != NULL ||
        strstr(buf, "UDP800") != NULL || strstr(buf, "UDP900") != NULL ||
        strstr(buf, "Reavon") != NULL || strstr(buf, "REAVON") != NULL ||
        strstr(buf, "UBR-X") != NULL || strstr(buf, "BlurayControl") != NULL
    );
    if (!is_oppo_family) return;

    char ip[64];
    inet_ntop(AF_INET, &src.sin_addr, ip, sizeof(ip));

    int hint_port = 23;
    char model[64] = "OPPO UDP-203/205";
    if (strstr(buf, "Magnetar") || strstr(buf, "MAGNETAR") || strstr(buf, "UDP800") || strstr(buf, "UDP900") || strstr(buf, "8102")) {
        hint_port = 8102;
        snprintf(model, sizeof(model), "Magnetar UDP800/900");
    } else if (strstr(buf, "BDP-103") || strstr(buf, "BDP-105") || strstr(buf, "48360")) {
        hint_port = 48360;
        snprintf(model, sizeof(model), "OPPO BDP-103/105");
    } else if (strstr(buf, "Reavon") || strstr(buf, "REAVON") || strstr(buf, "UBR-X")) {
        hint_port = 23;
        snprintf(model, sizeof(model), "Reavon UBR-X100/X200");
    }

    const char *p_port = strstr(buf, "Port:");
    if (!p_port) p_port = strstr(buf, "PORT=");
    if (p_port) {
        int parsed = atoi(p_port + 5);
        if (parsed > 0 && parsed <= 65535) hint_port = parsed;
    }

    int verified_port = detect_player_port(ip, hint_port);
    record_discovered(ufd, ip, verified_port, model);
}

static void configure_keepalive(int fd) {
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &yes, sizeof(yes));
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
#ifdef TCP_KEEPIDLE
    int idle = 15;
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
#endif
#ifdef TCP_KEEPINTVL
    int intvl = 5;
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
#endif
#ifdef TCP_KEEPCNT
    int cnt = 3;
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
#endif
}

static int open_tcp_socket(const char *ip, int port) {
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);

    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    if (getaddrinfo(ip, port_str, &hints, &res) != 0 || !res) return -1;

    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        freeaddrinfo(res);
        return -1;
    }

    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    int rc = connect(fd, res->ai_addr, res->ai_addrlen);
    if (rc < 0 && errno == EINPROGRESS) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        struct timeval tv = {.tv_sec = 1, .tv_usec = 500000};
        rc = select(fd + 1, NULL, &wfds, NULL, &tv);
        if (rc > 0) {
            int so_err = 0;
            socklen_t len = sizeof(so_err);
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len);
            rc = (so_err == 0) ? 0 : -1;
        } else {
            rc = -1;
        }
    }
    freeaddrinfo(res);

    if (rc < 0) {
        close(fd);
        return -1;
    }

    configure_keepalive(fd);
    return fd;
}

static void close_conn(player_conn_t *c) {
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
    c->rx_len = 0;
    c->last_query[0] = '\0';
}

static int send_wire(player_conn_t *c, const char *code) {
    if (c->fd < 0) {
        c->fd = open_tcp_socket(c->ip, c->port);
        if (c->fd < 0) return -1;
        const char *init_cmd = "#SVM 2\r";
        (void)send(c->fd, init_cmd, strlen(init_cmd), 0);
    }

    char wire[32];
    int n = snprintf(wire, sizeof(wire), "#%s\r", code);
    ssize_t sent = send(c->fd, wire, (size_t)n, 0);
    if (sent != n) {
        close_conn(c);
        c->fd = open_tcp_socket(c->ip, c->port);
        if (c->fd < 0) return -1;
        sent = send(c->fd, wire, (size_t)n, 0);
        if (sent != n) {
            close_conn(c);
            return -1;
        }
    }

    if (strcmp(code, "QPW") == 0 || strcmp(code, "QPL") == 0) {
        snprintf(c->last_query, sizeof(c->last_query), "%s", code);
    }
    return 0;
}

static void parse_oppo_line(int ufd, player_conn_t *c, const char *line) {
    int changed = 0;
    if (strncmp(line, "@UPW ", 5) == 0) {
        const char *v = line + 5;
        const char *np = (strncmp(v, "1", 1) == 0 || strncmp(v, "ON", 2) == 0) ? "on" : "off";
        if (strcmp(c->power, np) != 0) {
            snprintf(c->power, sizeof(c->power), "%s", np);
            changed = 1;
        }
    } else if (strncmp(line, "@UPL ", 5) == 0) {
        const char *v = line + 5;
        const char *ns = "unknown";
        if (strncmp(v, "PLAY", 4) == 0) ns = "playing";
        else if (strncmp(v, "PAUSE", 5) == 0) ns = "paused";
        else if (strncmp(v, "STOP", 4) == 0) ns = "stopped";
        else if (strncmp(v, "OPEN", 4) == 0) ns = "open";
        else if (strncmp(v, "LOAD", 4) == 0) ns = "disc_loading";
        if (strcmp(c->playback, ns) != 0) {
            snprintf(c->playback, sizeof(c->playback), "%s", ns);
            changed = 1;
        }
    } else if (strncmp(line, "@OK ", 4) == 0) {
        const char *v = line + 4;
        if (strcmp(v, "ON") == 0 || strcmp(v, "OFF") == 0) {
            const char *np = (strcmp(v, "ON") == 0) ? "on" : "off";
            if (strcmp(c->power, np) != 0) {
                snprintf(c->power, sizeof(c->power), "%s", np);
                changed = 1;
            }
        } else if (strcmp(v, "PLAY") == 0 || strcmp(v, "PAUSE") == 0 ||
                   strcmp(v, "STOP") == 0 || strcmp(v, "OPEN") == 0 ||
                   strncmp(v, "DISC", 4) == 0) {
            const char *ns = "stopped";
            if (strcmp(v, "PLAY") == 0) ns = "playing";
            else if (strcmp(v, "PAUSE") == 0) ns = "paused";
            else if (strcmp(v, "OPEN") == 0) ns = "open";
            else if (strncmp(v, "DISC", 4) == 0) ns = "disc_loading";
            if (strcmp(c->playback, ns) != 0) {
                snprintf(c->playback, sizeof(c->playback), "%s", ns);
                changed = 1;
            }
        }
    }

    if (changed) {
        emit_state(ufd, c);
    }
}

static void drain_player_rx(int ufd, player_conn_t *c) {
    if (c->fd < 0) return;
    ssize_t n = recv(c->fd, c->rx_buf + c->rx_len, sizeof(c->rx_buf) - 1 - c->rx_len, 0);
    if (n <= 0) {
        if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
            close_conn(c);
        }
        return;
    }
    c->rx_len += (size_t)n;
    c->rx_buf[c->rx_len] = '\0';

    char *start = c->rx_buf;
    char *cr;
    while ((cr = strchr(start, '\r')) != NULL) {
        *cr = '\0';
        if (*start == '\n') start++;
        if (*start) {
            parse_oppo_line(ufd, c, start);
        }
        start = cr + 1;
    }

    size_t rem = strlen(start);
    memmove(c->rx_buf, start, rem + 1);
    c->rx_len = rem;
}

static player_conn_t *get_or_create_conn(const char *ip, int port, const char *device_id) {
    int free_slot = -1;
    for (int i = 0; i < MAX_PLAYERS; i++) {
        if (g_conns[i].in_use && strcmp(g_conns[i].ip, ip) == 0 && g_conns[i].port == port) {
            if (device_id && device_id[0]) {
                snprintf(g_conns[i].device_id, sizeof(g_conns[i].device_id), "%s", device_id);
            }
            return &g_conns[i];
        }
        if (!g_conns[i].in_use && free_slot < 0) free_slot = i;
    }
    if (free_slot < 0) {
        close_conn(&g_conns[0]);
        free_slot = 0;
    }
    player_conn_t *c = &g_conns[free_slot];
    memset(c, 0, sizeof(*c));
    c->in_use = 1;
    c->fd = -1;
    snprintf(c->ip, sizeof(c->ip), "%s", ip);
    c->port = port;
    snprintf(c->device_id, sizeof(c->device_id), "%s", (device_id && device_id[0]) ? device_id : "default");
    snprintf(c->power, sizeof(c->power), "unknown");
    snprintf(c->playback, sizeof(c->playback), "unknown");
    return c;
}

int main(int argc, char **argv) {
    signal(SIGTERM, handle_sig);
    signal(SIGINT, handle_sig);
    signal(SIGPIPE, SIG_IGN);

    const char *sock_path = (argc > 1 && argv[1][0]) ? argv[1] : getenv("HARMONY_SOCKET");
    if (!sock_path || !sock_path[0]) {
        sock_path = "/tmp/plugins/oppo-bluray.sock";
    }

    int disc_port = DISCOVERY_PORT;
    const char *env_dport = getenv("OPPO_DISCOVERY_PORT");
    if (env_dport && atoi(env_dport) > 0) {
        disc_port = atoi(env_dport);
    }

    int ssdp_port = SSDP_PORT;
    const char *env_sport = getenv("OPPO_SSDP_PORT");
    if (env_sport) {
        ssdp_port = atoi(env_sport);
    }

    mkdir("/tmp/plugins", 0755);
    unlink(sock_path);

    int ufd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (ufd < 0) {
        perror("socket");
        return 1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);

    if (bind(ufd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(ufd);
        return 1;
    }

    int dfd = setup_discovery_socket(disc_port, 1);
    int pfd = setup_discovery_socket(0, 0);
    time_t last_probe = time(NULL);
    send_discovery_probes(pfd >= 0 ? pfd : dfd, disc_port, ssdp_port);

    char buf[2048];
    while (g_running) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(ufd, &rfds);
        int maxfd = ufd;

        if (dfd >= 0) {
            FD_SET(dfd, &rfds);
            if (dfd > maxfd) maxfd = dfd;
        }
        if (pfd >= 0) {
            FD_SET(pfd, &rfds);
            if (pfd > maxfd) maxfd = pfd;
        }

        for (int i = 0; i < MAX_PLAYERS; i++) {
            if (g_conns[i].in_use && g_conns[i].fd >= 0) {
                FD_SET(g_conns[i].fd, &rfds);
                if (g_conns[i].fd > maxfd) maxfd = g_conns[i].fd;
            }
        }

        struct timeval tv = {.tv_sec = 1, .tv_usec = 0};
        int sel = select(maxfd + 1, &rfds, NULL, NULL, &tv);

        if (sel > 0 && FD_ISSET(ufd, &rfds)) {
            struct sockaddr_un peer;
            socklen_t plen = sizeof(peer);
            ssize_t r = recvfrom(ufd, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&peer, &plen);
            if (r > 0) {
                buf[r] = '\0';
                if (plen > sizeof(sa_family_t)) {
                    memcpy(&g_reply_addr, &peer, plen);
                    g_reply_len = plen;
                }

                char action[32] = "tap";
                json_get_string(buf, "action", action, sizeof(action));

                char cmd[64] = {0};
                json_get_string(buf, "command", cmd, sizeof(cmd));

                if (strcmp(action, "discover") == 0 || strcmp(cmd, "Discover") == 0) {
                    send_discovery_probes(pfd >= 0 ? pfd : dfd, disc_port, ssdp_port);
                    emit_discovery(ufd);
                } else if (strcmp(action, "release") != 0 && cmd[0]) {
                    char ip[64] = {0};
                    char dev_id[64] = {0};
                    json_get_string(buf, "ip_address", ip, sizeof(ip));
                    json_get_string(buf, "device_id", dev_id, sizeof(dev_id));
                    int port = json_get_int(buf, "port", 0);

                    if (is_auto_ip(ip)) {
                        ip[0] = '\0';
                        for (int i = 0; i < MAX_DISCOVERED; i++) {
                            if (g_discovered[i].in_use) {
                                snprintf(ip, sizeof(ip), "%s", g_discovered[i].ip);
                                if (port <= 0 || port == 23) port = g_discovered[i].port;
                                break;
                            }
                        }
                    }
                    if (port <= 0) port = 23;

                    if (!is_auto_ip(ip)) {
                        player_conn_t *c = get_or_create_conn(ip, port, dev_id);
                        if (strcmp(cmd, "QueryStatus") == 0 || strcmp(cmd, "RefreshState") == 0) {
                            (void)send_wire(c, "QPW");
                            (void)send_wire(c, "QPL");
                            emit_state(ufd, c);
                        } else {
                            const char *code = lookup_oppo_code(cmd);
                            if (code && send_wire(c, code) == 0) {
                                c->last_poll = time(NULL) - (POLL_INTERVAL_SEC - 1);
                            }
                        }
                    } else {
                        fprintf(stderr, "[oppo-bluray] auto-discovery pending; sending probes\n");
                        send_discovery_probes(pfd >= 0 ? pfd : dfd, disc_port, ssdp_port);
                    }
                }
            }
        }

        if (sel > 0 && dfd >= 0 && FD_ISSET(dfd, &rfds)) {
            handle_discovery_packet(dfd, ufd);
        }
        if (sel > 0 && pfd >= 0 && FD_ISSET(pfd, &rfds)) {
            handle_discovery_packet(pfd, ufd);
        }

        time_t now = time(NULL);
        int have_discovered = 0;
        for (int i = 0; i < MAX_DISCOVERED; i++) {
            if (g_discovered[i].in_use) { have_discovered = 1; break; }
        }
        if (!have_discovered && (now - last_probe) >= PROBE_INTERVAL_SEC) {
            last_probe = now;
            send_discovery_probes(pfd >= 0 ? pfd : dfd, disc_port, ssdp_port);
        }

        for (int i = 0; i < MAX_PLAYERS; i++) {
            player_conn_t *c = &g_conns[i];
            if (!c->in_use) continue;

            if (sel > 0 && c->fd >= 0 && FD_ISSET(c->fd, &rfds)) {
                drain_player_rx(ufd, c);
            }

            if (c->fd >= 0 && (now - c->last_poll) >= POLL_INTERVAL_SEC) {
                c->last_poll = now;
                if (send_wire(c, "QPW") == 0) {
                    (void)send_wire(c, "QPL");
                }
            }
        }
    }

    for (int i = 0; i < MAX_PLAYERS; i++) {
        if (g_conns[i].in_use) close_conn(&g_conns[i]);
    }
    if (pfd >= 0) close(pfd);
    if (dfd >= 0) close(dfd);
    close(ufd);
    unlink(sock_path);
    return 0;
}
