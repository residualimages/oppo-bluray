#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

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

static const char *lookup_oppo_code(const char *cmd) {
    if (!cmd || !cmd[0]) return NULL;
    /* Allow raw 3-letter codes (e.g., "RAW:PON" or direct "PON") */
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

/* Minimal JSON string/int field extractor (zero external dependencies) */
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

static int send_oppo_tcp(const char *ip, int port, const char *code) {
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);

    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    if (getaddrinfo(ip, port_str, &hints, &res) != 0 || !res) {
        return -1;
    }

    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        freeaddrinfo(res);
        return -1;
    }

    struct timeval tv = {.tv_sec = 1, .tv_usec = 500000};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    int rc = connect(fd, res->ai_addr, res->ai_addrlen);
    if (rc < 0 && errno == EINPROGRESS) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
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

    fcntl(fd, F_SETFL, flags);

    char wire[32];
    int n = snprintf(wire, sizeof(wire), "#%s\r", code);
    ssize_t sent = send(fd, wire, (size_t)n, 0);

    /* Drain immediate ACK (@OK ...) so player does not see RST on close */
    char ack[64];
    (void)recv(fd, ack, sizeof(ack) - 1, 0);

    close(fd);
    return (sent == n) ? 0 : -1;
}

int main(int argc, char **argv) {
    signal(SIGTERM, handle_sig);
    signal(SIGINT, handle_sig);
    signal(SIGPIPE, SIG_IGN);

    const char *sock_path = (argc > 1 && argv[1][0]) ? argv[1] : getenv("HARMONY_SOCKET");
    if (!sock_path || !sock_path[0]) {
        sock_path = "/tmp/plugins/oppo-bluray.sock";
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

    char buf[2048];
    while (g_running) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(ufd, &rfds);
        struct timeval tv = {.tv_sec = 1, .tv_usec = 0};

        int sel = select(ufd + 1, &rfds, NULL, NULL, &tv);
        if (sel <= 0) continue;

        ssize_t r = recvfrom(ufd, buf, sizeof(buf) - 1, 0, NULL, NULL);
        if (r <= 0) continue;
        buf[r] = '\0';

        char action[32] = "tap";
        json_get_string(buf, "action", action, sizeof(action));
        /* Ignore release events so tap/press does not double-fire */
        if (strcmp(action, "release") == 0) continue;

        char cmd[64] = {0};
        char ip[64] = {0};
        if (!json_get_string(buf, "command", cmd, sizeof(cmd))) continue;
        if (!json_get_string(buf, "ip_address", ip, sizeof(ip))) continue;
        int port = json_get_int(buf, "port", 23);

        const char *code = lookup_oppo_code(cmd);
        if (!code) {
            fprintf(stderr, "[oppo-bluray] unknown command: %s\n", cmd);
            continue;
        }

        if (send_oppo_tcp(ip, port, code) != 0) {
            fprintf(stderr, "[oppo-bluray] failed %s:%d #%s\n", ip, port, code);
        }
    }

    close(ufd);
    unlink(sock_path);
    return 0;
}
